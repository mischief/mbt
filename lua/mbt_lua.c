// SPDX-License-Identifier: ISC
/*
 * require("mbt"): run BitTorrent sessions from a Lua script. Sleeps and
 * torrent waits run in coroutines that the mbt event loop resumes while
 * mbt.run drives it. See lua/README.md.
 */
#include <sys/queue.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <lauxlib.h>
#include <lua.h>

#include "mbt/be.h"
#include "mbt/dht.h"
#include "mbt/ed25519.h"
#include "mbt/event.h"
#include "mbt/hex.h"
#include "mbt/infohash.h"
#include "mbt/log.h"
#include "mbt/magnet.h"
#include "mbt/mbt_lua.h"
#include "mbt/mbt.h"
#include "mbt/metainfo.h"
#include "mbt/peer.h"
#include "mbt/picker.h"
#include "mbt/session.h"
#ifdef HAVE_CURL
#include "mbt/http_curl.h"
#endif
#include "mbt/mse.h"
#include "mbt/state.h"
#include "mbt/storage.h"
#include "mbt/tracker_server.h"
#include "mbt/torrent.h"

#define SESSION_META "mbt.session"
#define STORAGE_META "mbt.storage"
#define DHT_META "mbt.dht"
#define TRACKER_META "mbt.tracker"
#define NODE_ID_LEN 20
#define BE_LUA_MAX_DEPTH 32
#define RUN_STEP_MS 100

#define TORRENT_FAILED "torrent failed"
#define WAIT_TIMEOUT "timeout"

/* User values of a session. */
#define UV_ON_COMPLETE 1
#define UV_ON_ERROR 2
#define UV_DHT 3                 /* the s:dht() handle */
#define SESSION_UVS 3
#define SET_INT(k, v) \
	do { lua_pushinteger(L, (lua_Integer)(v)); lua_setfield(L, -2, (k)); } while (0)
#define SET_BOOL(k, v) \
	do { lua_pushboolean(L, (v)); lua_setfield(L, -2, (k)); } while (0)
#define SET_STR(k, v) \
	do { lua_pushstring(L, (v)); lua_setfield(L, -2, (k)); } while (0)
#define TORRENT_META "mbt.torrent"
#define CTX_META "mbt.ctx"
#define CTX_KEY "mbt.context"
#define TASKS_KEY "mbt.tasks"
#define SESSIONS_KEY "mbt.sessions"


struct task;
struct lwaiter;
struct llookup;
struct ldone;
struct lsleep;
struct lfdwait;

/*
 * One per Lua state that loads the module, kept in its registry: the event
 * loop its sessions share and the state's main thread. Lua code never runs
 * under a libmbt call. Completions queue here, and the wake timer delivers
 * them from the top of the loop, so a callback can close its own session.
 */
struct cctx {
	struct mbt_ev *ev;
	lua_State *L;
	int in_loop; /* mbt.run or mbt.step under way */
	struct mbt_ev_timer *wake;
	bool wake_armed;
	TAILQ_HEAD(, task) tasks; /* tasks still running */
	TAILQ_HEAD(, lwaiter) ready;
	TAILQ_HEAD(, llookup) lookups;  /* finished DHT lookups */
	TAILQ_HEAD(, ldone) done;
	TAILQ_HEAD(, lsleep) sleeps;
	TAILQ_HEAD(, lfdwait) fdwaits;
	TAILQ_HEAD(, llog) logs;        /* messages for the mbt.log function */
	int log_count;
	unsigned log_dropped;
	int log_fn;                     /* registry refs, or LUA_NOREF */
	int log_thread;
	lua_State *log_co;
};

/* A log message, copied, for the mbt.log function. */
struct llog {
	TAILQ_ENTRY(llog) entries;
	enum mbt_log_level level;
	enum mbt_log_component comp;
	char msg[];
};

#define LOG_QUEUE_MAX 1024

/* The state whose mbt.log function gets the messages, or NULL. */
static struct cctx *log_ctx;

static struct cctx *
ctx_of(lua_State *L)
{
	struct cctx *c;

	lua_getfield(L, LUA_REGISTRYINDEX, CTX_KEY);
	c = lua_touserdata(L, -1);
	lua_pop(L, 1);
	return c;
}

/* libmbt returns -errno. Push nil, the message and the errno. */
static int
fail(lua_State *L, int rv)
{
	int e = rv < 0 ? -rv : EINVAL;

	lua_pushnil(L);
	lua_pushstring(L, strerror(e));
	lua_pushinteger(L, e);
	return 3;
}

/* ------------------------------------------------------------------ */
/* Tasks: coroutines this module starts                                */
/* ------------------------------------------------------------------ */

struct task {
	TAILQ_ENTRY(task) entries;
	struct cctx *c;
	lua_State *co;
	int ref;
	bool keep; /* the starter reads the result, then frees it */
	bool done;
	bool ok;
	char *err;
};

static void
report(const char *what, const char *msg)
{
	fprintf(stderr, "mbt: %s: %s\n", what, msg != NULL ? msg : "error");
}

static struct task *
task_of(struct cctx *c, lua_State *co)
{
	lua_State *mainL = c->L;
	struct task *t;

	lua_getfield(mainL, LUA_REGISTRYINDEX, TASKS_KEY);
	lua_pushthread(co);
	lua_xmove(co, mainL, 1);
	lua_rawget(mainL, -2);
	t = lua_touserdata(mainL, -1);
	lua_pop(mainL, 2);
	return t;
}

static void
task_forget(struct task *t)
{
	lua_State *mainL = t->c->L;

	lua_getfield(mainL, LUA_REGISTRYINDEX, TASKS_KEY);
	lua_pushthread(t->co);
	lua_xmove(t->co, mainL, 1);
	lua_pushnil(mainL);
	lua_rawset(mainL, -3);
	lua_pop(mainL, 1);
	luaL_unref(mainL, LUA_REGISTRYINDEX, t->ref);
	TAILQ_REMOVE(&t->c->tasks, t, entries);
}

/* Resume co with the nargs values on its stack. */
static void
co_resume(struct cctx *c, lua_State *co, int nargs)
{
	struct task *t = task_of(c, co);
	int nres = 0, rc = lua_resume(co, c->L, nargs, &nres);

	if (rc == LUA_YIELD)
		return;
	if (t == NULL) {
		if (rc != LUA_OK)
			report("coroutine", lua_tostring(co, -1));
		return;
	}
	t->done = true;
	t->ok = rc == LUA_OK;
	if (!t->ok) {
		const char *m = lua_tostring(co, -1);

		t->err = strdup(m != NULL ? m : "error");
		if (!t->keep)
			report("task", t->err);
	}
	task_forget(t);
	if (t->keep)
		return;
	free(t->err);
	free(t);
}

/* Start fn (below nargs arguments on L) in a new coroutine. */
static struct task *
task_start(struct cctx *c, lua_State *L, int nargs, bool keep)
{
	lua_State *mainL = c->L;
	struct task *t = calloc(1, sizeof(*t));

	if (t == NULL) {
		lua_pop(L, nargs + 1);
		return NULL;
	}
	t->c = c;
	t->keep = keep;
	t->co = lua_newthread(mainL);
	t->ref = luaL_ref(mainL, LUA_REGISTRYINDEX);
	lua_xmove(L, t->co, nargs + 1);
	lua_getfield(mainL, LUA_REGISTRYINDEX, TASKS_KEY);
	lua_pushthread(t->co);
	lua_xmove(t->co, mainL, 1);
	lua_pushlightuserdata(mainL, t);
	lua_rawset(mainL, -3);
	lua_pop(mainL, 1);
	TAILQ_INSERT_TAIL(&c->tasks, t, entries);
	co_resume(c, t->co, nargs);
	return t;
}

/* A coroutine parked until a callback resumes it. */
struct wait {
	struct cctx *c;
	lua_State *co;
	int ref;
};

static int
wait_begin(struct cctx *c, lua_State *L, struct wait *w)
{
	if (L == c->L || !lua_isyieldable(L))
		return -1;
	w->c = c;
	w->co = L;
	lua_pushthread(L);
	lua_xmove(L, c->L, 1);
	w->ref = luaL_ref(c->L, LUA_REGISTRYINDEX);
	return 0;
}

static void
wait_end(struct wait *w, int nargs)
{
	struct cctx *c = w->c;
	lua_State *co = w->co;

	luaL_unref(c->L, LUA_REGISTRYINDEX, w->ref);
	w->co = NULL;
	co_resume(c, co, nargs);
}

/* Continuation: return what the resumer pushed above the first ctx slots. */
static int
wait_k(lua_State *L, int status, lua_KContext ctx)
{
	(void)status;
	return lua_gettop(L) - (int)ctx;
}

/* ------------------------------------------------------------------ */
/* Deferred delivery                                                   */
/* ------------------------------------------------------------------ */

struct lsession;

enum wait_kind {
	WAIT_COMPLETE = 1 << 0,
	WAIT_METADATA = 1 << 1,
	WAIT_MOVE = 1 << 2,
	WAIT_ALL = WAIT_COMPLETE | WAIT_METADATA | WAIT_MOVE,
};

/* A parked call. On c->ready, err or errnum say how it ended; else it worked. */
struct lwaiter {
	TAILQ_ENTRY(lwaiter) entries;
	struct wait w;
	struct mbt_infohash *ih;
	struct lsession *ls;
	struct mbt_ev_timer *timer;  /* a timeout, or NULL */
	enum wait_kind kind;
	bool queued;                 /* on c->ready */
	int errnum;
	const char *err;
};

/* A completed or failed torrent, for on_complete or on_error. */
struct ldone {
	TAILQ_ENTRY(ldone) entries;
	struct lsession *ls;
	struct mbt_infohash *ih;
	int err;
};

/* Sessions and torrents hold their own references to st. */
struct lstorage {
	struct mbt_storage *st;
	char *dir;
};

/*
 * on_complete and on_error live in the userdata's user values, so a callback
 * that captures the session forms a cycle the collector can free.
 * SESSIONS_KEY maps each lsession to its userdata, weakly, for delivery.
 */
struct ldht;

struct lsession {
	struct cctx *c;
	struct mbt_session *s;
	char *dir;
	TAILQ_HEAD(, lwaiter) waiters;
	struct ldht *dht;            /* the s:dht() handle, in UV_DHT */
	lua_Integer dht_wait_ms;     /* wait_ms of that handle */
};

struct ltorrent {
	struct mbt_infohash *ih;
};

static void torrent_push(lua_State *L, int session_idx, struct mbt_infohash *ih);

static void
deliver_waiter(struct cctx *c, struct lwaiter *w)
{
	lua_State *co = w->w.co;
	int n = 1;

	TAILQ_REMOVE(&c->ready, w, entries);
	if (w->errnum != 0) {
		lua_pushnil(co);
		lua_pushstring(co, strerror(w->errnum));
		lua_pushinteger(co, w->errnum);
		n = 3;
	} else if (w->err == NULL) {
		lua_pushboolean(co, 1);
	} else {
		lua_pushnil(co);
		lua_pushstring(co, w->err);
		n = 2;
	}
	mbt_infohash_unref(w->ih);
	wait_end(&w->w, n);
	free(w);
}

static void
deliver_done(struct cctx *c, struct ldone *d)
{
	lua_State *L = c->L;

	TAILQ_REMOVE(&c->done, d, entries);
	lua_getfield(L, LUA_REGISTRYINDEX, SESSIONS_KEY);
	if (lua_rawgetp(L, -1, d->ls) == LUA_TUSERDATA) {
		lua_getiuservalue(L, -1, d->err != 0 ? UV_ON_ERROR : UV_ON_COMPLETE);
		if (lua_isfunction(L, -1)) {
			int nargs = 1;

			torrent_push(L, -2, d->ih);
			if (d->err != 0) {
				lua_pushstring(L, strerror(-d->err));
				lua_pushinteger(L, -d->err);
				nargs = 3;
			}
			(void)task_start(c, L, nargs, false);
		} else {
			lua_pop(L, 1);
		}
	}
	lua_pop(L, 2);
	mbt_infohash_unref(d->ih);
	free(d);
}

/* A d:get_peers call. It stays on ld->pending until the lookup ends. */
struct lpeer {
	char addr[INET6_ADDRSTRLEN];
	uint16_t port;
};

struct llookup {
	TAILQ_ENTRY(llookup) entries;
	struct wait w;
	struct ldht *ld;
	struct lpeer *peers;
	size_t count, cap;
	const char *err;
	bool is_query;                /* d:query, with reply or errnum */
	struct mbt_be_value *reply;
	int errnum;
	bool is_item;                 /* d:search, d:search_mutable or a publish */
	bool is_publish;
	int n;                        /* items found, or nodes that took the put */
	uint8_t *raw;                 /* the newest item: v bencoded */
	size_t rawlen;
	int64_t seq;
	bool has_k;
	uint8_t k[MBT_DHT_PUBKEY_LEN];
	uint8_t sig[MBT_DHT_SIG_LEN];
	char salt[64];
	size_t saltlen;
};

/*
 * A DHT handle. One from mbt.dht owns its node. One from s:dht() has ls set:
 * it finds the session's node at each call, and never frees it.
 */
struct ldht {
	struct cctx *c;
	struct mbt_dht *d;
	struct lsession *ls;
	TAILQ_HEAD(, llookup) pending;
	TAILQ_HEAD(, lslot) slots;    /* calls that wait for a lookup slot */
	struct mbt_ev_timer *slot_timer;
	int slot_ref;                /* holds this handle while slots wait */
	lua_Integer wait_ms;         /* how long a call waits for a slot */
	bool in_verify;  /* the verify function runs, under libmbt */
};

static void dht_pending_end(struct ldht *ld, bool resume, const char *err);
static void slots_end(struct ldht *ld, bool resume);

/* Push a parsed bencode value. Dict keys and strings stay binary safe. */
static void
be_push(lua_State *L, struct mbt_be_value *v)
{
	struct mbt_be_value *e;
	lua_Integer i = 0;

	luaL_checkstack(L, 4, "bencode too deep");
	switch (v->type) {
	case BE_STRING:
		lua_pushlstring(L, (const char *)v->string.buf, v->string.len);
		break;
	case BE_INTEGER:
		lua_pushinteger(L, v->integer);
		break;
	case BE_LIST:
		lua_newtable(L);
		TAILQ_FOREACH(e, &v->listhead, next) {
			be_push(L, e);
			lua_rawseti(L, -2, ++i);
		}
		break;
	default:
		lua_newtable(L);
		TAILQ_FOREACH(e, &v->listhead, next) {
			lua_pushlstring(L, e->key, e->key_len);
			be_push(L, e);
			lua_rawset(L, -3);
		}
		break;
	}
}

/* {v = value, raw = bencoded v}, and k, seq, sig and salt if mutable. */
static void
item_table(lua_State *L, struct llookup *l)
{
	struct mbt_be_value *v = NULL;

	lua_createtable(L, 0, 6);
	if (mbt_be_value_parse(l->raw, l->rawlen, &v) > 0) {
		be_push(L, v);
		mbt_be_unref(v);
		lua_setfield(L, -2, "v");
	}
	lua_pushlstring(L, (const char *)l->raw, l->rawlen);
	lua_setfield(L, -2, "raw");
	if (!l->has_k)
		return;
	lua_pushlstring(L, (const char *)l->k, MBT_DHT_PUBKEY_LEN);
	lua_setfield(L, -2, "k");
	lua_pushinteger(L, l->seq);
	lua_setfield(L, -2, "seq");
	lua_pushlstring(L, (const char *)l->sig, MBT_DHT_SIG_LEN);
	lua_setfield(L, -2, "sig");
	if (l->saltlen > 0) {
		lua_pushlstring(L, l->salt, l->saltlen);
		lua_setfield(L, -2, "salt");
	}
}

static void
deliver_lookup(struct cctx *c, struct llookup *l)
{
	lua_State *co = l->w.co;
	int n = 1;

	TAILQ_REMOVE(&c->lookups, l, entries);
	if (l->err != NULL) {
		lua_pushnil(co);
		lua_pushstring(co, l->err);
		n = 2;
	} else if (l->errnum != 0) {
		lua_pushnil(co);
		lua_pushstring(co, strerror(l->errnum));
		lua_pushinteger(co, l->errnum);
		n = 3;
	} else if (l->is_query) {
		be_push(co, l->reply);
		mbt_be_unref(l->reply);
	} else if (l->is_publish) {
		lua_pushinteger(co, l->n);
		if (l->raw != NULL) {
			lua_pushlstring(co, (const char *)l->raw, l->rawlen);
			n = 2;
		}
	} else if (l->is_item) {
		if (l->raw == NULL) {
			lua_pushnil(co);
			lua_pushstring(co, "not found");
			n = 2;
		} else {
			item_table(co, l);
		}
	} else {
		lua_createtable(co, (int)l->count, 0);
		for (size_t i = 0; i < l->count; i++) {
			lua_createtable(co, 0, 2);
			lua_pushstring(co, l->peers[i].addr);
			lua_setfield(co, -2, "addr");
			lua_pushinteger(co, l->peers[i].port);
			lua_setfield(co, -2, "port");
			lua_rawseti(co, -2, (lua_Integer)i + 1);
		}
	}
	free(l->peers);
	free(l->raw);
	wait_end(&l->w, n);
	free(l);
}

static void deliver_logs(struct cctx *c);

static void
wake_cb(struct mbt_ev_timer *timer, void *arg)
{
	struct cctx *c = arg;
	struct lwaiter *w;
	struct llookup *l;
	struct ldone *d;

	(void)timer;
	c->wake_armed = false;
	/* Messages that the function itself causes wait for the next wake. */
	deliver_logs(c);
	for (;;) {
		if ((w = TAILQ_FIRST(&c->ready)) != NULL)
			deliver_waiter(c, w);
		else if ((l = TAILQ_FIRST(&c->lookups)) != NULL)
			deliver_lookup(c, l);
		else if ((d = TAILQ_FIRST(&c->done)) != NULL)
			deliver_done(c, d);
		else
			break;
	}
}

static void
wake(struct cctx *c)
{
	int rv;

	if (c->wake_armed)
		return;
	if (c->wake == NULL)
		rv = mbt_ev_timer_new(c->ev, &c->wake, 0, wake_cb, c);
	else
		rv = mbt_ev_timer_mod(c->wake, 0);
	if (rv < 0)
		report("wake", strerror(-rv));
	else
		c->wake_armed = true;
}

static void
waiter_stop_timer(struct lwaiter *w)
{
	if (w->timer != NULL) {
		mbt_ev_timer_free(w->timer);
		w->timer = NULL;
	}
}

static void
waiter_queue(struct lsession *ls, struct lwaiter *w)
{
	TAILQ_REMOVE(&ls->waiters, w, entries);
	waiter_stop_timer(w);
	w->queued = true;
	TAILQ_INSERT_TAIL(&ls->c->ready, w, entries);
	wake(ls->c);
}

/* Queue the waiters of these kinds on ih (on every torrent for ih NULL). */
static void
waiters_ready(struct lsession *ls, struct mbt_infohash *ih, const char *err, int kinds)
{
	struct lwaiter *w, *next;

	for (w = TAILQ_FIRST(&ls->waiters); w != NULL; w = next) {
		next = TAILQ_NEXT(w, entries);
		if ((w->kind & kinds) == 0)
			continue;
		if (ih != NULL && mbt_infohash_cmp(w->ih, ih) != 0)
			continue;
		w->err = err;
		waiter_queue(ls, w);
	}
}

static void
done_queue(struct lsession *ls, struct mbt_infohash *ih, int err)
{
	struct ldone *d;

	if ((d = calloc(1, sizeof(*d))) == NULL)
		return;
	d->ls = ls;
	d->ih = mbt_infohash_ref(ih);
	d->err = err;
	TAILQ_INSERT_TAIL(&ls->c->done, d, entries);
	wake(ls->c);
}

/* Runs inside libmbt: queue only. */
static void
session_complete_cb(struct mbt_session *s, struct mbt_torrent *t, void *arg)
{
	struct lsession *ls = arg;
	struct mbt_infohash *ih = mbt_torrent_infohash(t);

	(void)s;
	waiters_ready(ls, ih, NULL, WAIT_COMPLETE);
	done_queue(ls, ih, 0);
}

/* Runs inside libmbt: queue only. */
static void
session_error_cb(struct mbt_session *s, struct mbt_torrent *t, int err, void *arg)
{
	struct lsession *ls = arg;
	struct mbt_infohash *ih = mbt_torrent_infohash(t);

	(void)s;
	waiters_ready(ls, ih, TORRENT_FAILED, WAIT_ALL);
	done_queue(ls, ih, err);
}

/* Runs inside libmbt: queue only. */
static void
session_metadata_cb(struct mbt_session *s, struct mbt_torrent *t, void *arg)
{
	(void)s;
	waiters_ready(arg, mbt_torrent_infohash(t), NULL, WAIT_METADATA);
}

/* Drop queued completions for ls, on ih only if ih is not NULL. */
static void
done_forget(struct lsession *ls, struct mbt_infohash *ih)
{
	struct cctx *c = ls->c;
	struct ldone *d, *next;

	for (d = TAILQ_FIRST(&c->done); d != NULL; d = next) {
		next = TAILQ_NEXT(d, entries);
		if (d->ls != ls || (ih != NULL && mbt_infohash_cmp(d->ih, ih) != 0))
			continue;
		TAILQ_REMOVE(&c->done, d, entries);
		mbt_infohash_unref(d->ih);
		free(d);
	}
}

/* ------------------------------------------------------------------ */
/* Storage                                                             */
/* ------------------------------------------------------------------ */

static struct lstorage *
check_storage(lua_State *L, int idx)
{
	struct lstorage *lst = luaL_checkudata(L, idx, STORAGE_META);

	if (lst->st == NULL)
		luaL_error(L, "mbt: storage is closed");
	return lst;
}

/* mbt.storage.file(dir): one directory, for any number of torrents. */
static int
l_storage_file(lua_State *L)
{
	const char *dir = luaL_checkstring(L, 1);
	struct lstorage *lst = lua_newuserdatauv(L, sizeof(*lst), 0);

	memset(lst, 0, sizeof(*lst));
	luaL_setmetatable(L, STORAGE_META);
	if ((lst->dir = strdup(dir)) == NULL ||
	    (lst->st = mbt_storage_file_new(dir)) == NULL)
		return fail(L, -ENOMEM);
	return 1;
}

static bool opt_bool(lua_State *L, int idx, const char *name, bool def);
static void fdwaits_free(struct cctx *c);
static lua_Integer opt_int(lua_State *L, int idx, const char *name, lua_Integer def);

/* Read opts.webseed = {mode =, no_peer_delay_ms =, ..., retry_min_ms =}. */
static void
opt_webseed(lua_State *L, int idx, struct mbt_webseed_policy *p)
{
	static const char *const modes[] = {"default", "off", "fallback", "always", NULL};

	lua_getfield(L, idx, "webseed");
	if (!lua_isnil(L, -1)) {
		int t = lua_gettop(L);

		luaL_checktype(L, t, LUA_TTABLE);
		lua_getfield(L, t, "mode");
		p->mode = (enum mbt_webseed_mode)luaL_checkoption(L, -1, "default", modes);
		lua_pop(L, 1);
		p->no_peer_delay_ms = (uint32_t)opt_int(L, t, "no_peer_delay_ms", 5000);
		p->low_rate_delay_ms = (uint32_t)opt_int(L, t, "low_rate_delay_ms", 10000);
		p->low_rate = (uint64_t)opt_int(L, t, "low_rate", 64 * 1024);
		p->run_min = (uint64_t)opt_int(L, t, "run_min", 0);
		p->run_max = (uint64_t)opt_int(L, t, "run_max", 0);
		p->retry_min_ms = (uint32_t)opt_int(L, t, "retry_min_ms", 0);
	}
	lua_pop(L, 1);
}

/* mbt.storage.fd(fd [, {readonly = true}]): one single-file torrent. */
static int
l_storage_fd(lua_State *L)
{
	int fd = (int)luaL_checkinteger(L, 1);
	int flags = 0;
	struct lstorage *lst;

	if (lua_istable(L, 2) && opt_bool(L, 2, "readonly", false))
		flags |= MBT_STORAGE_FD_READONLY;
	lst = lua_newuserdatauv(L, sizeof(*lst), 0);
	memset(lst, 0, sizeof(*lst));
	luaL_setmetatable(L, STORAGE_META);
	if ((lst->st = mbt_storage_fd_new(fd, flags)) == NULL)
		return fail(L, -EINVAL);
	return 1;
}

static int
l_storage_dir(lua_State *L)
{
	lua_pushstring(L, check_storage(L, 1)->dir);
	return 1;
}

/* st:close(): drop this reference. A torrent that uses st keeps its own. */
static int l_storage_gc(lua_State *L);

static int
l_storage_close(lua_State *L)
{
	return l_storage_gc(L);
}

static int
l_storage_gc(lua_State *L)
{
	struct lstorage *lst = luaL_checkudata(L, 1, STORAGE_META);

	if (lst->st != NULL)
		mbt_storage_unref(lst->st);
	lst->st = NULL;
	free(lst->dir);
	lst->dir = NULL;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Session                                                             */
/* ------------------------------------------------------------------ */

static struct lsession *
check_session(lua_State *L, int idx)
{
	struct lsession *ls = luaL_checkudata(L, idx, SESSION_META);

	if (ls->s == NULL)
		luaL_error(L, "mbt: session is closed");
	return ls;
}

/*
 * Free the session. With resume set, its waiters get an error. The state
 * close path clears it: their coroutines cannot run any more, and only a
 * closing state collects a session with waiters.
 */
static void
session_close(struct lsession *ls, bool resume)
{
	struct lwaiter *w;

	if (ls->s == NULL)
		return;
	mbt_session_free(ls->s);
	ls->s = NULL;
	if (ls->dht != NULL)
		dht_pending_end(ls->dht, resume, "session closed");
	done_forget(ls, NULL);
	if (resume) {
		waiters_ready(ls, NULL, "session closed", WAIT_ALL);
	} else {
		while ((w = TAILQ_FIRST(&ls->waiters)) != NULL) {
			TAILQ_REMOVE(&ls->waiters, w, entries);
			waiter_stop_timer(w);
			mbt_infohash_unref(w->ih);
			free(w);
		}
	}
	free(ls->dir);
	ls->dir = NULL;
}

static int
l_session_gc(lua_State *L)
{
	session_close(luaL_checkudata(L, 1, SESSION_META), false);
	return 0;
}

static int
l_session_close(lua_State *L)
{
	session_close(luaL_checkudata(L, 1, SESSION_META), true);
	return 0;
}

static lua_Integer
opt_int(lua_State *L, int idx, const char *name, lua_Integer def)
{
	lua_Integer v = def;

	lua_getfield(L, idx, name);
	if (!lua_isnil(L, -1)) {
		if (!lua_isinteger(L, -1))
			luaL_error(L, "mbt: %s must be an integer", name);
		if ((v = lua_tointeger(L, -1)) < 0)
			luaL_error(L, "mbt: %s must not be negative", name);
	}
	lua_pop(L, 1);
	return v;
}

static bool
opt_bool(lua_State *L, int idx, const char *name, bool def)
{
	bool v;

	lua_getfield(L, idx, name);
	v = lua_isnil(L, -1) ? def : lua_toboolean(L, -1);
	lua_pop(L, 1);
	return v;
}

static mbt_picker_fn
opt_picker(lua_State *L, int idx)
{
	static const char *const names[] = {"rarest", "random", "sequential", NULL};
	static const mbt_picker_fn fns[] = {
	    mbt_picker_rarest, mbt_picker_random, mbt_picker_sequential};
	mbt_picker_fn fn;

	lua_getfield(L, idx, "picker");
	fn = fns[luaL_checkoption(L, -1, "rarest", names)];
	lua_pop(L, 1);
	return fn;
}

static void
opt_timers(lua_State *L, int idx, struct mbt_timers *t)
{
	lua_getfield(L, idx, "timers");
	if (lua_istable(L, -1)) {
		int o = lua_gettop(L);

		t->maintain_interval = (int)opt_int(L, o, "maintain_interval", 0);
		t->choke_interval = (int)opt_int(L, o, "choke_interval", 0);
		t->pex_interval = (int)opt_int(L, o, "pex_interval", 0);
		t->request_timeout = (int)opt_int(L, o, "request_timeout", 0);
		t->keepalive_interval = (int)opt_int(L, o, "keepalive_interval", 0);
		t->snub_timeout = (int)opt_int(L, o, "snub_timeout", 0);
		t->dht_refresh = (int)opt_int(L, o, "dht_refresh", 0);
		t->lsd_interval = (int)opt_int(L, o, "lsd_interval", 0);
		t->tracker_interval = (int)opt_int(L, o, "tracker_interval", 0);
		t->connect_timeout = (int)opt_int(L, o, "connect_timeout", 0);
		t->accept_timeout = (int)opt_int(L, o, "accept_timeout", 0);
		t->announce_retry = (int)opt_int(L, o, "announce_retry", 0);
		t->dht_retry = (int)opt_int(L, o, "dht_retry", 0);
		t->tracker_min_interval = (int)opt_int(L, o, "tracker_min_interval", 0);
	}
	lua_pop(L, 1);
}

/* Bootstrap from opts.dht_bootstrap = {"host:port", ...}, at index 1. */
static int
session_bootstrap_list(lua_State *L, struct lsession *ls)
{
	int rv = 0;

	lua_getfield(L, 1, "dht_bootstrap");
	if (lua_istable(L, -1)) {
		lua_Integer n = luaL_len(L, -1);

		for (lua_Integer i = 1; i <= n && rv == 0; i++) {
			char host[256];
			const char *entry, *colon;
			long port;

			lua_geti(L, -1, i);
			entry = lua_tostring(L, -1);
			colon = entry ? strrchr(entry, ':') : NULL;
			if (colon == NULL || (size_t)(colon - entry) >= sizeof(host) ||
			    (port = strtol(colon + 1, NULL, 10)) <= 0 || port > UINT16_MAX) {
				rv = -EINVAL;
			} else {
				memcpy(host, entry, (size_t)(colon - entry));
				host[colon - entry] = '\0';
				rv = mbt_session_dht_bootstrap(ls->s, host, (uint16_t)port);
			}
			lua_pop(L, 1);
		}
	}
	lua_pop(L, 1);
	return rv;
}

/* mbt.session{...}: see README.md for the options. */
static enum mbt_encryption
opt_encryption(lua_State *L, int idx)
{
	static const char *const names[] = {"prefer", "require", "disable", NULL};
	static const enum mbt_encryption vals[] = {
		MBT_ENCRYPTION_PREFER, MBT_ENCRYPTION_REQUIRE, MBT_ENCRYPTION_DISABLE,
	};
	int i;

	lua_getfield(L, idx, "encryption");
	i = luaL_checkoption(L, -1, "prefer", names);
	lua_pop(L, 1);
	return vals[i];
}

static int
l_session(lua_State *L)
{
	struct cctx *c = ctx_of(L);
	struct mbt_session_config cfg = {.ev = c->ev};
	struct mbt_session_callbacks cb = {
		.on_torrent_complete = session_complete_cb,
		.on_torrent_error = session_error_cb,
		.on_torrent_metadata = session_metadata_cb,
	};
	struct lstorage *lst = NULL;
	struct lsession *ls;
	const char *dir;
	bool lsd, dht, no_storage = false;
	struct mbt_state *state = NULL;
	int rv;

	if (lua_isnoneornil(L, 1)) {
		lua_settop(L, 0);
		lua_newtable(L);
	}
	luaL_checktype(L, 1, LUA_TTABLE);
	lua_getfield(L, 1, "storage");
	if (lua_isboolean(L, -1) && !lua_toboolean(L, -1))
		no_storage = true;
	else if (!lua_isnil(L, -1))
		lst = check_storage(L, -1);
	lua_getfield(L, 1, "dir");
	if (lst != NULL && !lua_isnil(L, -1))
		return luaL_error(L, "mbt.session: use dir or storage, not both");
	dir = lst != NULL && lst->dir != NULL ? lst->dir : luaL_optstring(L, -1, ".");
	opt_webseed(L, 1, &cfg.webseed);
	cfg.webseed_max_requests = (int)opt_int(L, 1, "webseed_max_requests", 0);
	cfg.listen_port = (uint16_t)opt_int(L, 1, "port", 0);
	cfg.disable_tcp = !opt_bool(L, 1, "tcp", true);
	cfg.disable_utp = !opt_bool(L, 1, "utp", true);
	cfg.max_peers = (int)opt_int(L, 1, "max_peers", 0);
	cfg.max_connections = (int)opt_int(L, 1, "max_connections", 0);
	cfg.max_pieces_per_peer = (int)opt_int(L, 1, "max_pieces_per_peer", 0);
	cfg.min_peers_before_download =
	    (int)opt_int(L, 1, "min_peers_before_download", 0);
	cfg.reqq = (int)opt_int(L, 1, "reqq", 0);
	cfg.max_pipeline = (int)opt_int(L, 1, "max_pipeline", 0);
	cfg.upload_rate = (uint64_t)opt_int(L, 1, "upload_rate", 0);
	cfg.download_rate = (uint64_t)opt_int(L, 1, "download_rate", 0);
	cfg.utp_window_pkts = (uint32_t)opt_int(L, 1, "utp_window_pkts", 0);
	cfg.encryption = opt_encryption(L, 1);
	cfg.mbt_lsd_announce = opt_bool(L, 1, "lsd", false);
	cfg.enable_pcp = opt_bool(L, 1, "pcp", false);
	cfg.picker = opt_picker(L, 1);
	cfg.dht.max_stored = (int)opt_int(L, 1, "dht_max_stored", 0);
	cfg.dht.send_rate = (int)opt_int(L, 1, "dht_send_rate", 0);
	cfg.dht.max_lookups = (int)opt_int(L, 1, "dht_max_lookups", 0);
	cfg.dht.node_timeout_ms = (int)opt_int(L, 1, "dht_node_timeout_ms", 0);
	cfg.dht.query_timeout_ms = (int)opt_int(L, 1, "dht_query_timeout_ms", 0);
	cfg.dht_session_lookups = (int)opt_int(L, 1, "dht_session_lookups", 0);
	cfg.dht_no_torrents = !opt_bool(L, 1, "dht_torrents", true);
	lua_getfield(L, 1, "dht_state");
	cfg.dht.state = luaL_optlstring(L, -1, NULL, &cfg.dht.state_len);
	lua_pop(L, 1);
	cfg.announce_rate = (int)opt_int(L, 1, "announce_rate", 0);
	opt_timers(L, 1, &cfg.timers);
	lsd = cfg.mbt_lsd_announce != 0;
	dht = opt_bool(L, 1, "dht", false);
	lua_getfield(L, 1, "dht_bootstrap");
	cfg.dht_no_bootstrap = lua_istable(L, -1) || (lua_isboolean(L, -1) && !lua_toboolean(L, -1));
	lua_pop(L, 1);

	ls = lua_newuserdatauv(L, sizeof(*ls), SESSION_UVS);
	memset(ls, 0, sizeof(*ls));
	ls->c = c;
	TAILQ_INIT(&ls->waiters);
	ls->dht_wait_ms = opt_int(L, 1, "dht_wait_ms", 0);
	luaL_setmetatable(L, SESSION_META);
	lua_getfield(L, 1, "on_complete");
	lua_setiuservalue(L, -2, UV_ON_COMPLETE);
	lua_getfield(L, 1, "on_error");
	lua_setiuservalue(L, -2, UV_ON_ERROR);

	if ((ls->dir = strdup(dir)) == NULL)
		return luaL_error(L, "mbt.session: out of memory");
	cfg.default_data_dir = ls->dir;
	if (!no_storage)
		cfg.default_storage = lst != NULL ? mbt_storage_ref(lst->st) :
		    mbt_storage_file_new(ls->dir);
	if (!no_storage && cfg.default_storage == NULL) {
		free(ls->dir);
		ls->dir = NULL;
		return fail(L, -ENOMEM);
	}
#ifdef HAVE_CURL
	if (opt_bool(L, 1, "http", true)) {
		struct mbt_http_curl *http = NULL;

		if ((rv = mbt_http_curl_new(&http, c->ev)) < 0) {
			mbt_storage_unref(cfg.default_storage);
			free(ls->dir);
			ls->dir = NULL;
			return fail(L, rv);
		}
		lua_getfield(L, 1, "ca");
		if (lua_isstring(L, -1)) {
			size_t calen;
			const char *ca = lua_tolstring(L, -1, &calen);

			if ((rv = mbt_http_curl_set_ca(http, ca, calen)) < 0) {
				mbt_http_curl_free(http);
				mbt_storage_unref(cfg.default_storage);
				free(ls->dir);
				ls->dir = NULL;
				return fail(L, rv);
			}
		}
		lua_pop(L, 1);
		if (opt_int(L, 1, "http_low_speed", 0) > 0)
			mbt_http_curl_set_low_speed(http, (long)opt_int(L, 1, "http_low_speed", 0),
			                            (long)opt_int(L, 1, "http_low_speed_sec", 30));
		lua_getfield(L, 1, "http_max_host_conns");
		if (!lua_isnil(L, -1))
			mbt_http_curl_set_max_host_conns(http, (long)opt_int(L, 1, "http_max_host_conns", 0));
		lua_pop(L, 1);
		cfg.http = mbt_http_curl_fn;
		cfg.http_arg = http;
		cfg.http_range = mbt_http_curl_range_fn;
		cfg.http_range_cancel = mbt_http_curl_range_cancel;
		cfg.http_range_arg = http;
		cfg.http_free = mbt_http_curl_free;
	}
#endif
	lua_getfield(L, 1, "state");
	if (lua_isstring(L, -1)) {
		if ((rv = mbt_state_open(&state, lua_tostring(L, -1))) < 0) {
#ifdef HAVE_CURL
			if (cfg.http_arg != NULL)
				mbt_http_curl_free(cfg.http_arg);
#endif
			mbt_storage_unref(cfg.default_storage);
			free(ls->dir);
			ls->dir = NULL;
			return fail(L, rv);
		}
		cfg.state_ops = mbt_state_file_ops();
		cfg.state_ctx = state;
	}
	lua_pop(L, 1);
	rv = mbt_session_new(&ls->s, &cfg);
	mbt_storage_unref(cfg.default_storage);
	if (rv < 0) {
#ifdef HAVE_CURL
		mbt_http_curl_free(cfg.http_arg);
#endif
		ls->s = NULL;
		free(ls->dir);
		ls->dir = NULL;
		return fail(L, rv);
	}
	cb.arg = ls;
	mbt_session_set_callbacks(ls->s, &cb);
	if (lsd && (rv = mbt_session_enable_lsd(ls->s)) < 0) {
		session_close(ls, false);
		return fail(L, rv);
	}
	if (dht && (rv = mbt_session_enable_dht(ls->s)) < 0) {
		session_close(ls, false);
		return fail(L, rv);
	}
	if (dht && (rv = session_bootstrap_list(L, ls)) < 0) {
		session_close(ls, false);
		return fail(L, rv);
	}
	lua_getfield(L, LUA_REGISTRYINDEX, SESSIONS_KEY);
	lua_pushvalue(L, -2);
	lua_rawsetp(L, -2, ls);
	lua_pop(L, 1);
	return 1;
}

/*
 * The options of an add call. Their values stay on the stack. A dir option
 * makes a storage that the caller must drop in add_done.
 */
static int
add_opts(lua_State *L, int idx, struct mbt_add_torrent_cfg *cfg,
    struct mbt_storage **own)
{
	struct lstorage *lst = NULL;
	const char *dir;

	*own = NULL;
	if (lua_istable(L, idx)) {
		opt_webseed(L, idx, &cfg->webseed);
		cfg->no_upload = opt_bool(L, idx, "no_upload", false);
		cfg->seed = opt_bool(L, idx, "seed", false);
		lua_getfield(L, idx, "dht");
		if (!lua_isnil(L, -1))
			cfg->dht = lua_toboolean(L, -1) ? 1 : -1;
		lua_pop(L, 1);
	}
	if (lua_isnoneornil(L, idx))
		return 0;
	luaL_checktype(L, idx, LUA_TTABLE);
	lua_getfield(L, idx, "storage");
	cfg->no_storage = lua_isboolean(L, -1) && !lua_toboolean(L, -1);
	if (!lua_isnil(L, -1) && !cfg->no_storage)
		lst = check_storage(L, -1);
	lua_getfield(L, idx, "dir");
	dir = luaL_optstring(L, -1, NULL);
	if ((lst != NULL || cfg->no_storage) && dir != NULL)
		return luaL_error(L, "mbt: use dir or storage, not both");
	if (lst != NULL) {
		cfg->storage = lst->st;
		cfg->data_dir = lst->dir;
	} else if (dir != NULL) {
		if ((*own = mbt_storage_file_new(dir)) == NULL)
			return -ENOMEM;
		cfg->storage = *own;
		cfg->data_dir = dir;
	}
	return 0;
}

/* Finish an add. The session is at index 1. */
static int
add_done(lua_State *L, struct mbt_storage *own, int rv, struct mbt_torrent *t)
{
	if (own != NULL)
		mbt_storage_unref(own);
	if (rv < 0)
		return fail(L, rv);
	torrent_push(L, 1, mbt_torrent_infohash(t));
	return 1;
}

static int
l_add_torrent_buf(lua_State *L)
{
	struct lsession *ls = check_session(L, 1);
	size_t len;
	const char *data = luaL_checklstring(L, 2, &len);
	struct mbt_add_torrent_cfg cfg = {0};
	struct mbt_storage *own;
	struct mbt_torrent *t = NULL;
	int rv = add_opts(L, 3, &cfg, &own);

	if (rv == 0)
		rv = mbt_session_add_torrent_buf(ls->s, data, len, &cfg, &t);
	return add_done(L, own, rv, t);
}

static int
l_add_torrent_file(lua_State *L)
{
	struct lsession *ls = check_session(L, 1);
	const char *path = luaL_checkstring(L, 2);
	struct mbt_add_torrent_cfg cfg = {0};
	struct mbt_storage *own;
	struct mbt_torrent *t = NULL;
	int rv = add_opts(L, 3, &cfg, &own);

	if (rv == 0)
		rv = mbt_session_add_torrent_file(ls->s, path, &cfg, &t);
	return add_done(L, own, rv, t);
}

static int
l_add_magnet(lua_State *L)
{
	struct lsession *ls = check_session(L, 1);
	const char *uri = luaL_checkstring(L, 2);
	struct mbt_add_torrent_cfg cfg = {0};
	struct mbt_storage *own;
	struct mbt_torrent *t = NULL;
	int rv = add_opts(L, 3, &cfg, &own);

	if (rv == 0)
		rv = mbt_session_add_magnet(ls->s, uri, &cfg, &t);
	return add_done(L, own, rv, t);
}

static int
l_add_infohash(lua_State *L)
{
	struct lsession *ls = check_session(L, 1);
	const char *hex = luaL_checkstring(L, 2);
	struct mbt_add_torrent_cfg cfg = {0};
	struct mbt_infohash *ih = NULL;
	struct mbt_storage *own;
	struct mbt_torrent *t = NULL;
	int rv = add_opts(L, 3, &cfg, &own);

	if (rv == 0)
		rv = mbt_infohash_new(&ih, MBT_INFOHASH_SHA1, hex);
	if (rv == 0) {
		rv = mbt_session_add_infohash(ls->s, ih, &cfg, &t);
		mbt_infohash_unref(ih);
	}
	return add_done(L, own, rv, t);
}

static int
l_find(lua_State *L)
{
	struct lsession *ls = check_session(L, 1);
	struct mbt_infohash *ih = NULL;
	int rv = mbt_infohash_new(&ih, MBT_INFOHASH_SHA1, luaL_checkstring(L, 2));

	if (rv < 0)
		return fail(L, rv);
	if (mbt_session_find_torrent(ls->s, ih) == NULL)
		lua_pushnil(L);
	else
		torrent_push(L, 1, ih);
	mbt_infohash_unref(ih);
	return 1;
}

static int
l_torrents(lua_State *L)
{
	struct lsession *ls = check_session(L, 1);
	struct mbt_torrent *t;
	lua_Integer i = 1;

	lua_newtable(L);
	for (t = mbt_session_torrent_first(ls->s); t != NULL;
	    t = mbt_session_torrent_next(ls->s, t)) {
		torrent_push(L, 1, mbt_torrent_infohash(t));
		lua_rawseti(L, -2, i++);
	}
	return 1;
}

static int
l_session_listen_port(lua_State *L)
{
	lua_pushinteger(L, mbt_session_listen_port(check_session(L, 1)->s));
	return 1;
}

static int
l_session_dht_port(lua_State *L)
{
	lua_pushinteger(L, mbt_session_dht_port(check_session(L, 1)->s));
	return 1;
}

/*
 * s:pcp_status(): the port map, as {enabled, gateway, error, result,
 * external_addr, external_port}. Unknown fields are nil.
 */
static int
l_session_pcp_status(lua_State *L)
{
	struct mbt_pcp_status ps;

	mbt_session_pcp_status(check_session(L, 1)->s, &ps);
	lua_createtable(L, 0, 6);
	SET_BOOL("enabled", ps.enabled);
	if (ps.gateway[0] != '\0')
		SET_STR("gateway", ps.gateway);
	if (ps.error != 0)
		SET_STR("error", strerror(-ps.error));
	if (ps.result >= 0)
		SET_INT("result", ps.result);
	if (ps.external_addr[0] != '\0')
		SET_STR("external_addr", ps.external_addr);
	if (ps.external_port != 0)
		SET_INT("external_port", ps.external_port);
	return 1;
}

static int
l_session_enable_dht(lua_State *L)
{
	int rv = mbt_session_enable_dht(check_session(L, 1)->s);

	if (rv < 0)
		return fail(L, rv);
	lua_pushboolean(L, 1);
	return 1;
}

static int
l_session_disable_dht(lua_State *L)
{
	struct lsession *ls = check_session(L, 1);

	mbt_session_disable_dht(ls->s);
	if (ls->dht != NULL)
		dht_pending_end(ls->dht, true, "dht closed");
	return 0;
}

static int
l_session_enable_lsd(lua_State *L)
{
	int rv = mbt_session_enable_lsd(check_session(L, 1)->s);

	if (rv < 0)
		return fail(L, rv);
	lua_pushboolean(L, 1);
	return 1;
}

static int
l_session_disable_lsd(lua_State *L)
{
	mbt_session_disable_lsd(check_session(L, 1)->s);
	return 0;
}

static int
l_session_stop_announce(lua_State *L)
{
	lua_pushinteger(L, mbt_session_stop_announce(check_session(L, 1)->s));
	return 1;
}

static int
l_session_stops_pending(lua_State *L)
{
	lua_pushinteger(L, mbt_session_stops_pending(check_session(L, 1)->s));
	return 1;
}

/* Push { tracker = { downloaded = n, uploaded = n }, dht = ..., ... }. */
static void
push_by_source(lua_State *L, const struct mbt_source_bytes *b)
{
	lua_createtable(L, 0, MBT_SOURCE_COUNT);
	for (int i = 0; i < MBT_SOURCE_COUNT; i++) {
		lua_createtable(L, 0, 2);
		lua_pushinteger(L, (lua_Integer)b[i].downloaded);
		lua_setfield(L, -2, "downloaded");
		lua_pushinteger(L, (lua_Integer)b[i].uploaded);
		lua_setfield(L, -2, "uploaded");
		lua_setfield(L, -2, mbt_peer_source_str((enum mbt_peer_source)i));
	}
}

static int
l_session_bytes_by_source(lua_State *L)
{
	struct mbt_source_bytes b[MBT_SOURCE_COUNT];

	mbt_session_bytes_by_source(check_session(L, 1)->s, b);
	push_by_source(L, b);
	return 1;
}

/* s:stats(): counts for the whole session. dht_nodes is nil when DHT is off. */
static int
l_session_stats(lua_State *L)
{
	struct mbt_session_stats st;

	mbt_session_stats(check_session(L, 1)->s, &st);
	lua_createtable(L, 0, 12);
	SET_INT("torrents", st.torrents);
	if (st.dht_nodes >= 0)
		SET_INT("dht_nodes", st.dht_nodes);
	SET_INT("lsd_announces", st.lsd_announces);
	SET_INT("lsd_peers", st.lsd_peers);
	SET_INT("bytes_downloaded", st.bytes_downloaded);
	SET_INT("bytes_uploaded", st.bytes_uploaded);
	SET_INT("connections", st.connections);
	SET_INT("dials_capped", st.dials_capped);
	SET_INT("accepts_capped", st.accepts_capped);
	SET_INT("webseed_requests", st.webseed_requests);
	SET_INT("webseed_waiting", st.webseed_waiting);
	SET_INT("webseed_waits", st.webseed_waits);
	SET_INT("same_nat_skipped", st.same_nat_skipped);
	if (st.hairpin >= 0)
		SET_BOOL("hairpin", st.hairpin);
	return 1;
}

/* s:set_external_addr(addr[, port]): our public address. */
static int
l_session_set_external_addr(lua_State *L)
{
	struct lsession *ls = check_session(L, 1);
	lua_Integer port = luaL_optinteger(L, 3, 0);
	int rv;

	luaL_argcheck(L, port >= 0 && port <= 65535, 3, "bad port");
	rv = mbt_session_set_external_addr(ls->s, luaL_checkstring(L, 2), (uint16_t)port);
	if (rv < 0)
		return fail(L, rv);
	lua_pushboolean(L, 1);
	return 1;
}

static int
l_session_bytes_downloaded(lua_State *L)
{
	lua_pushinteger(L, (lua_Integer)mbt_session_bytes_downloaded(check_session(L, 1)->s));
	return 1;
}

static int
l_session_bytes_uploaded(lua_State *L)
{
	lua_pushinteger(L, (lua_Integer)mbt_session_bytes_uploaded(check_session(L, 1)->s));
	return 1;
}

static int
l_session_dht_bootstrap(lua_State *L)
{
	struct lsession *ls = check_session(L, 1);
	const char *addr = luaL_checkstring(L, 2);
	lua_Integer port = luaL_checkinteger(L, 3);
	int rv;

	luaL_argcheck(L, port > 0 && port <= UINT16_MAX, 3, "bad port");
	rv = mbt_session_dht_bootstrap(ls->s, addr, (uint16_t)port);
	if (rv < 0)
		return fail(L, rv);
	lua_pushboolean(L, 1);
	return 1;
}

static int
l_session_reannounce(lua_State *L)
{
	int rv = mbt_session_reannounce(check_session(L, 1)->s, NULL);

	if (rv < 0)
		return fail(L, rv);
	lua_pushboolean(L, 1);
	return 1;
}

static uint64_t
check_rate(lua_State *L, int idx)
{
	lua_Integer v = luaL_checkinteger(L, idx);

	luaL_argcheck(L, v >= 0, idx, "must not be negative");
	return (uint64_t)v;
}

static int
l_session_set_upload_rate(lua_State *L)
{
	mbt_session_set_upload_rate(check_session(L, 1)->s, check_rate(L, 2));
	return 0;
}

static int
l_session_set_download_rate(lua_State *L)
{
	mbt_session_set_download_rate(check_session(L, 1)->s, check_rate(L, 2));
	return 0;
}

static int
l_session_upload_rate(lua_State *L)
{
	lua_pushinteger(L, (lua_Integer)mbt_session_upload_rate(check_session(L, 1)->s));
	return 1;
}

static int
l_session_download_rate(lua_State *L)
{
	lua_pushinteger(L, (lua_Integer)mbt_session_download_rate(check_session(L, 1)->s));
	return 1;
}

/* ------------------------------------------------------------------ */
/* Torrent                                                             */
/* ------------------------------------------------------------------ */

/*
 * A torrent handle names its torrent by infohash, so a removed torrent or a
 * closed session raises an error and never reaches freed memory. The user
 * value keeps the session userdata alive.
 */
static void
torrent_push(lua_State *L, int session_idx, struct mbt_infohash *ih)
{
	struct ltorrent *lt;

	session_idx = lua_absindex(L, session_idx);
	lt = lua_newuserdatauv(L, sizeof(*lt), 1);
	lt->ih = mbt_infohash_ref(ih);
	luaL_setmetatable(L, TORRENT_META);
	lua_pushvalue(L, session_idx);
	lua_setiuservalue(L, -2, 1);
}

static struct lsession *
torrent_session(lua_State *L, int idx)
{
	struct lsession *ls;

	lua_getiuservalue(L, idx, 1);
	ls = lua_touserdata(L, -1);
	lua_pop(L, 1);
	return ls;
}

static struct mbt_torrent *
check_torrent(lua_State *L, int idx, struct lsession **lsp)
{
	struct ltorrent *lt = luaL_checkudata(L, idx, TORRENT_META);
	struct lsession *ls = torrent_session(L, idx);
	struct mbt_torrent *t;

	if (ls->s == NULL)
		luaL_error(L, "mbt: session is closed");
	if ((t = mbt_session_find_torrent(ls->s, lt->ih)) == NULL)
		luaL_error(L, "mbt: torrent was removed");
	if (lsp != NULL)
		*lsp = ls;
	return t;
}

static int
l_torrent_gc(lua_State *L)
{
	struct ltorrent *lt = luaL_checkudata(L, 1, TORRENT_META);

	mbt_infohash_unref(lt->ih);
	lt->ih = NULL;
	return 0;
}

static int
l_torrent_eq(lua_State *L)
{
	struct ltorrent *a = luaL_checkudata(L, 1, TORRENT_META);
	struct ltorrent *b = luaL_checkudata(L, 2, TORRENT_META);

	lua_pushboolean(L, torrent_session(L, 1) == torrent_session(L, 2) &&
	    mbt_infohash_cmp(a->ih, b->ih) == 0);
	return 1;
}

static void
push_infohash(lua_State *L, struct mbt_infohash *ih)
{
	char hex[MBT_MBT_INFOHASH_SHA1HEXLEN + 1];

	if (mbt_infohash_string(ih, hex, sizeof(hex)) < 0)
		lua_pushnil(L);
	else
		lua_pushstring(L, hex);
}

static int
l_torrent_tostring(lua_State *L)
{
	struct ltorrent *lt = luaL_checkudata(L, 1, TORRENT_META);

	lua_pushliteral(L, "mbt.torrent: ");
	push_infohash(L, lt->ih);
	lua_concat(L, 2);
	return 1;
}

static int
l_infohash(lua_State *L)
{
	push_infohash(L, ((struct ltorrent *)luaL_checkudata(L, 1, TORRENT_META))->ih);
	return 1;
}

static int
l_name(lua_State *L)
{
	lua_pushstring(L, mbt_torrent_name(check_torrent(L, 1, NULL)));
	return 1;
}

static const char *
state_name(enum mbt_torrent_state s)
{
	switch (s) {
	case MBT_TORRENT_INIT:		return "init";
	case MBT_TORRENT_VERIFYING:	return "verifying";
	case MBT_TORRENT_DOWNLOADING:	return "downloading";
	case MBT_TORRENT_STALLED:	return "stalled";
	case MBT_TORRENT_SEEDING:	return "seeding";
	case MBT_TORRENT_ERROR:		return "error";
	case MBT_TORRENT_NO_STORAGE:	return "no_storage";
	}
	return "unknown";
}

static int
l_state(lua_State *L)
{
	lua_pushstring(L, state_name(mbt_torrent_state(check_torrent(L, 1, NULL))));
	return 1;
}

static int
l_progress(lua_State *L)
{
	lua_pushnumber(L, mbt_torrent_progress(check_torrent(L, 1, NULL)));
	return 1;
}

static int
l_complete(lua_State *L)
{
	lua_pushboolean(L, mbt_torrent_complete(check_torrent(L, 1, NULL)));
	return 1;
}

static int
l_has_metadata(lua_State *L)
{
	lua_pushboolean(L, mbt_torrent_has_metadata(check_torrent(L, 1, NULL)));
	return 1;
}

static int
l_stats(lua_State *L)
{
	struct mbt_torrent *t = check_torrent(L, 1, NULL);

	lua_createtable(L, 0, 20);
	SET_STR("name", mbt_torrent_name(t));
	SET_STR("state", state_name(mbt_torrent_state(t)));
	lua_pushnumber(L, mbt_torrent_progress(t));
	lua_setfield(L, -2, "progress");
	SET_BOOL("complete", mbt_torrent_complete(t));
	SET_BOOL("has_metadata", mbt_torrent_has_metadata(t));
	SET_BOOL("private", mbt_torrent_is_private(t));
	SET_INT("piece_count", mbt_torrent_piece_count(t));
	SET_INT("piece_length", mbt_torrent_piece_length(t));
	SET_INT("have_count", mbt_torrent_have_count(t));
	SET_INT("bytes_downloaded", mbt_torrent_bytes_downloaded(t));
	SET_INT("bytes_uploaded", mbt_torrent_bytes_uploaded(t));
	SET_INT("hash_failures", mbt_torrent_hash_failures(t));
	SET_INT("webseed_bytes", mbt_torrent_webseed_bytes(t));
	SET_INT("webseed_requests", mbt_torrent_webseed_requests(t));
	SET_BOOL("webseed_waiting", mbt_torrent_webseed_waiting(t));
	{
		struct mbt_source_bytes b[MBT_SOURCE_COUNT];

		mbt_torrent_bytes_by_source(t, b);
		push_by_source(L, b);
		lua_setfield(L, -2, "bytes_by_source");
	}
	SET_INT("peer_count", mbt_torrent_peer_count(t));
	SET_INT("upload_rate", mbt_torrent_upload_rate(t));
	SET_INT("download_rate", mbt_torrent_download_rate(t));
	SET_STR("dir", mbt_torrent_data_dir(t));
	if (mbt_torrent_error(t) != 0)
		SET_STR("error", strerror(-mbt_torrent_error(t)));
	return 1;
}

/* t:piece_map(): one "0" or "1" per piece, "" before metadata. */
static int
l_piece_map(lua_State *L)
{
	struct mbt_torrent *t = check_torrent(L, 1, NULL);
	uint32_t n = mbt_torrent_has_metadata(t) ? mbt_torrent_piece_count(t) : 0;
	luaL_Buffer b;
	char *p = luaL_buffinitsize(L, &b, n);

	for (uint32_t i = 0; i < n; i++)
		p[i] = mbt_torrent_has_piece(t, i) ? '1' : '0';
	luaL_pushresultsize(&b, n);
	return 1;
}

/* t:read_piece(index): the bytes of a verified piece. index starts at 0. */
static int
l_read_piece(lua_State *L)
{
	struct mbt_torrent *t = check_torrent(L, 1, NULL);
	lua_Integer i = luaL_checkinteger(L, 2);
	luaL_Buffer b;
	size_t len;
	char *p;
	int rv;

	luaL_argcheck(L, i >= 0 && i <= UINT32_MAX, 2, "out of range");
	len = mbt_torrent_piece_size(t, (uint32_t)i);
	if (len == 0)
		return fail(L, -ERANGE);
	p = luaL_buffinitsize(L, &b, len);
	rv = mbt_torrent_read_piece(t, (uint32_t)i, p, len);
	luaL_pushresultsize(&b, rv < 0 ? 0 : len);
	if (rv < 0) {
		lua_pop(L, 1);
		return fail(L, rv);
	}
	return 1;
}

/* t:error(): nil, or the message and errno that stopped the torrent. */
static int
l_error(lua_State *L)
{
	int err = mbt_torrent_error(check_torrent(L, 1, NULL));

	if (err == 0) {
		lua_pushnil(L);
		return 1;
	}
	lua_pushstring(L, strerror(-err));
	lua_pushinteger(L, -err);
	return 2;
}

static const char *
source_name(enum mbt_peer_source s)
{
	switch (s) {
	case MBT_SOURCE_TRACKER:	return "tracker";
	case MBT_SOURCE_DHT:		return "dht";
	case MBT_SOURCE_PEX:		return "pex";
	case MBT_SOURCE_LSD:		return "lsd";
	case MBT_SOURCE_INCOMING:	return "incoming";
	case MBT_SOURCE_MANUAL:		return "manual";
	case MBT_SOURCE_MAGNET:		return "magnet";
	}
	return "unknown";
}

static int
l_peers(lua_State *L)
{
	struct mbt_torrent *t = check_torrent(L, 1, NULL);
	int i, n = mbt_torrent_peer_count(t);
	lua_Integer out = 1;

	lua_createtable(L, n, 0);
	for (i = 0; i < n; i++) {
		struct mbt_peer_stats ps;

		if (mbt_torrent_peer_stats(t, i, &ps) < 0)
			continue;
		lua_createtable(L, 0, 15);
		SET_STR("addr", ps.addr);
		SET_STR("client", ps.client_version);
		SET_INT("port", ps.port);
		SET_INT("conn_port", ps.conn_port);
		if (ps.dial_port > 0)
			SET_INT("dial_port", ps.dial_port);
		SET_BOOL("choked", ps.choked);
		SET_BOOL("interested", ps.interested);
		SET_BOOL("snubbed", ps.snubbed);
		SET_BOOL("utp", ps.utp);
		SET_STR("encryption", ps.encryption == MBT_MSE_RC4 ? "rc4" :
		        ps.encryption == MBT_MSE_PLAINTEXT ? "mse_plaintext" : "none");
		SET_INT("outstanding", ps.outstanding);
		SET_INT("done_pct", ps.done_pct);
		SET_INT("hash_failures", ps.hash_failures);
		SET_INT("score", ps.score);
		SET_STR("source", source_name(ps.source));
		SET_INT("downloaded", ps.downloaded);
		SET_INT("uploaded", ps.uploaded);
		lua_rawseti(L, -2, out++);
	}
	return 1;
}

/* t:peer_totals(): bytes by peer address, with the last peers that left. */
static int
l_peer_totals(lua_State *L)
{
	struct mbt_torrent *t = check_torrent(L, 1, NULL);
	int max = MBT_PEER_TOTALS + mbt_torrent_peer_count(t);
	struct mbt_peer_total *tot = lua_newuserdatauv(L, (size_t)max * sizeof(*tot), 0);
	int n = mbt_torrent_peer_totals(t, tot, max);

	lua_createtable(L, n > 0 ? n : 0, 0);
	for (int i = 0; i < n; i++) {
		lua_createtable(L, 0, 4);
		SET_STR("addr", tot[i].addr);
		if (tot[i].port > 0)
			SET_INT("port", tot[i].port);
		SET_INT("downloaded", tot[i].downloaded);
		SET_INT("uploaded", tot[i].uploaded);
		lua_rawseti(L, -2, i + 1);
	}
	return 1;
}

static int
l_files(lua_State *L)
{
	struct mbt_torrent *t = check_torrent(L, 1, NULL);
	int i, n = mbt_torrent_file_count(t);

	lua_createtable(L, n, 0);
	for (i = 0; i < n; i++) {
		const struct mbt_file *f = mbt_torrent_file(t, i);

		lua_createtable(L, 0, 3);
		SET_STR("path", f->path);
		SET_INT("offset", f->offset);
		SET_INT("length", f->length);
		lua_rawseti(L, -2, i + 1);
	}
	return 1;
}

static int
l_trackers(lua_State *L)
{
	struct lsession *ls;
	struct mbt_torrent *t = check_torrent(L, 1, &ls);
	int i, n = mbt_session_torrent_tracker_count(ls->s, t);

	lua_createtable(L, n, 0);
	for (i = 0; i < n; i++) {
		lua_pushstring(L, mbt_session_torrent_tracker(ls->s, t, i));
		lua_rawseti(L, -2, i + 1);
	}
	return 1;
}

/* t:tracker_status(): one table per tracker, in the order of t:trackers(). */
static int
l_tracker_status(lua_State *L)
{
	struct lsession *ls;
	struct mbt_torrent *t = check_torrent(L, 1, &ls);
	struct mbt_tracker_status ts;
	int n = mbt_session_torrent_tracker_count(ls->s, t);

	lua_createtable(L, n, 0);
	for (int i = 0; i < n; i++) {
		if (mbt_session_torrent_tracker_status(ls->s, t, i, &ts) < 0)
			break;
		lua_createtable(L, 0, 8);
		SET_STR("url", ts.url);
		SET_INT("last_announce", ts.last_announce);
		SET_INT("last_reply", ts.last_reply);
		if (ts.error != 0)
			SET_STR("error", strerror(-ts.error));
		SET_INT("failures", ts.failures);
		SET_INT("interval", ts.interval);
		SET_INT("peers", ts.peers);
		SET_BOOL("pending", ts.pending);
		lua_rawseti(L, -2, i + 1);
	}
	return 1;
}

static int
l_add_tracker(lua_State *L)
{
	struct lsession *ls;
	struct mbt_torrent *t = check_torrent(L, 1, &ls);
	int rv = mbt_session_add_tracker(ls->s, t, luaL_checkstring(L, 2));

	if (rv < 0)
		return fail(L, rv);
	lua_pushboolean(L, 1);
	return 1;
}

/* t:add_peer(addr, port[, utp]) */
/* t:webseeds(): {url =, failures =, error =} for each web seed. */
static int
l_webseeds(lua_State *L)
{
	struct mbt_torrent *t = check_torrent(L, 1, NULL);
	int n = mbt_torrent_webseed_count(t);

	lua_createtable(L, n, 0);
	for (int i = 0; i < n; i++) {
		lua_createtable(L, 0, 3);
		SET_STR("url", mbt_torrent_webseed(t, i));
		SET_INT("failures", mbt_torrent_webseed_failures(t, i));
		SET_STR("error", mbt_torrent_webseed_error(t, i));
		lua_rawseti(L, -2, i + 1);
	}
	return 1;
}

/* t:piece_avail(i): peers with piece i, from 0. */
static int
l_piece_avail(lua_State *L)
{
	lua_pushinteger(L, mbt_torrent_piece_avail(check_torrent(L, 1, NULL),
	                                           (uint32_t)luaL_checkinteger(L, 2)));
	return 1;
}

/* t:metadata(): the raw info dictionary, or nil before it is known. */
static int
l_metadata(lua_State *L)
{
	size_t len = 0;
	const void *m = mbt_torrent_metadata(check_torrent(L, 1, NULL), &len);

	if (m == NULL)
		return 0;
	lua_pushlstring(L, m, len);
	return 1;
}

/* t:set_no_upload(on): send no pieces to peers. */
static int
l_set_no_upload(lua_State *L)
{
	mbt_torrent_set_no_upload(check_torrent(L, 1, NULL), lua_toboolean(L, 2));
	return 0;
}

/* t:add_webseed(url): a BEP 19 web seed. */
static int
l_add_webseed(lua_State *L)
{
	struct mbt_torrent *t = check_torrent(L, 1, NULL);
	int rv = mbt_torrent_add_webseed(t, luaL_checkstring(L, 2));

	if (rv < 0)
		return fail(L, rv);
	lua_pushboolean(L, 1);
	return 1;
}

static int
l_webseed_bytes(lua_State *L)
{
	lua_pushinteger(L, (lua_Integer)mbt_torrent_webseed_bytes(check_torrent(L, 1, NULL)));
	return 1;
}

/* t:add_fallback_trackers(): public trackers, announced now. */
static int
l_add_fallback_trackers(lua_State *L)
{
	struct lsession *ls;
	struct mbt_torrent *t = check_torrent(L, 1, &ls);

	mbt_session_add_tracker_fallbacks(ls->s, t);
	return 0;
}

static int
l_add_peer(lua_State *L)
{
	struct lsession *ls;
	struct mbt_torrent *t = check_torrent(L, 1, &ls);
	const char *addr = luaL_checkstring(L, 2);
	lua_Integer port = luaL_checkinteger(L, 3);
	int rv;

	luaL_argcheck(L, port > 0 && port <= UINT16_MAX, 3, "bad port");
	rv = mbt_session_add_peer(ls->s, mbt_torrent_infohash(t), addr,
	    (uint16_t)port, MBT_SOURCE_MANUAL, lua_toboolean(L, 4) ? 0x04 : 0);
	if (rv < 0)
		return fail(L, rv);
	lua_pushboolean(L, 1);
	return 1;
}

static int
l_reannounce(lua_State *L)
{
	struct lsession *ls;
	struct mbt_torrent *t = check_torrent(L, 1, &ls);
	int rv = mbt_session_reannounce(ls->s, mbt_torrent_infohash(t));

	if (rv < 0)
		return fail(L, rv);
	lua_pushboolean(L, 1);
	return 1;
}

static int
l_set_upload_rate(lua_State *L)
{
	mbt_torrent_set_upload_rate(check_torrent(L, 1, NULL), check_rate(L, 2));
	return 0;
}

static int
l_set_download_rate(lua_State *L)
{
	mbt_torrent_set_download_rate(check_torrent(L, 1, NULL), check_rate(L, 2));
	return 0;
}

static void
wait_timeout_cb(struct mbt_ev_timer *timer, void *arg)
{
	struct lwaiter *w = arg;

	(void)timer;
	w->err = WAIT_TIMEOUT;
	waiter_queue(w->ls, w);
}

/* Park the coroutine until the kind of event happens. It holds a torrent at 1. */
static int
wait_park(lua_State *L, struct lsession *ls, lua_Integer ms, enum wait_kind kind)
{
	struct ltorrent *lt = lua_touserdata(L, 1);
	struct lwaiter *w;

	if ((w = calloc(1, sizeof(*w))) == NULL)
		return luaL_error(L, "mbt: out of memory");
	if (wait_begin(ls->c, L, &w->w) < 0) {
		free(w);
		return luaL_error(L, "mbt: call wait inside mbt.run");
	}
	if (ms >= 0 && mbt_ev_timer_new(ls->c->ev, &w->timer, (uint64_t)ms * 1000,
	    wait_timeout_cb, w) < 0) {
		luaL_unref(ls->c->L, LUA_REGISTRYINDEX, w->w.ref);
		free(w);
		return luaL_error(L, "mbt: cannot make a timer");
	}
	w->ls = ls;
	w->kind = kind;
	w->ih = mbt_infohash_ref(lt->ih);
	TAILQ_INSERT_TAIL(&ls->waiters, w, entries);
	return lua_yieldk(L, 0, lua_gettop(L), wait_k);
}

/* t:wait([timeout_ms]): park the coroutine until the torrent completes. */
static int
l_wait(lua_State *L)
{
	struct lsession *ls;
	struct mbt_torrent *t = check_torrent(L, 1, &ls);
	lua_Integer ms = luaL_optinteger(L, 2, -1);

	luaL_argcheck(L, lua_isnoneornil(L, 2) || ms >= 0, 2, "must not be negative");
	if (mbt_torrent_complete(t)) {
		lua_pushboolean(L, 1);
		return 1;
	}
	if (mbt_torrent_error(t) != 0) {
		lua_pushnil(L);
		lua_pushstring(L, TORRENT_FAILED);
		return 2;
	}
	return wait_park(L, ls, ms, WAIT_COMPLETE);
}

/* t:wait_metadata([timeout_ms]): park until the torrent has its metadata. */
static int
l_wait_metadata(lua_State *L)
{
	struct lsession *ls;
	struct mbt_torrent *t = check_torrent(L, 1, &ls);
	lua_Integer ms = luaL_optinteger(L, 2, -1);

	luaL_argcheck(L, lua_isnoneornil(L, 2) || ms >= 0, 2, "must not be negative");
	if (mbt_torrent_has_metadata(t)) {
		lua_pushboolean(L, 1);
		return 1;
	}
	if (mbt_torrent_error(t) != 0) {
		lua_pushnil(L);
		lua_pushstring(L, TORRENT_FAILED);
		return 2;
	}
	return wait_park(L, ls, ms, WAIT_METADATA);
}

/* t:set_storage(st): give storage to a torrent added with storage = false. */
static int
l_set_storage(lua_State *L)
{
	struct mbt_torrent *t = check_torrent(L, 1, NULL);
	struct lstorage *lst = check_storage(L, 2);
	int rv = mbt_torrent_set_storage(t, lst->st, lst->dir);

	if (rv < 0)
		return fail(L, rv);
	lua_pushboolean(L, 1);
	return 1;
}

/* Runs inside libmbt, or under a close or remove that queued w: queue only. */
static void
move_done_cb(struct mbt_torrent *t, int err, void *arg)
{
	struct lwaiter *w = arg;

	(void)t;
	if (w->queued)
		return;
	w->errnum = -err;
	waiter_queue(w->ls, w);
}

/* t:move(st): park until the torrent is on st and gone from its old storage. */
static int
l_move(lua_State *L)
{
	struct lsession *ls;
	struct mbt_torrent *t = check_torrent(L, 1, &ls);
	struct ltorrent *lt = lua_touserdata(L, 1);
	struct lstorage *lst = check_storage(L, 2);
	struct lwaiter *w;
	int rv;

	if ((w = calloc(1, sizeof(*w))) == NULL)
		return luaL_error(L, "mbt: out of memory");
	if (wait_begin(ls->c, L, &w->w) < 0) {
		free(w);
		return luaL_error(L, "mbt: call move inside mbt.run");
	}
	w->ls = ls;
	w->kind = WAIT_MOVE;
	rv = mbt_torrent_move_storage(t, lst->st, lst->dir, move_done_cb, w);
	if (rv < 0) {
		luaL_unref(ls->c->L, LUA_REGISTRYINDEX, w->w.ref);
		free(w);
		return fail(L, rv);
	}
	w->ih = mbt_infohash_ref(lt->ih);
	TAILQ_INSERT_TAIL(&ls->waiters, w, entries);
	return lua_yieldk(L, 0, lua_gettop(L), wait_k);
}

static int
l_remove(lua_State *L)
{
	struct lsession *ls;
	struct mbt_torrent *t = check_torrent(L, 1, &ls);
	struct mbt_infohash *ih = mbt_infohash_ref(mbt_torrent_infohash(t));
	int rv;

	waiters_ready(ls, ih, "torrent removed", WAIT_ALL);
	done_forget(ls, ih);
	rv = mbt_session_remove_torrent(ls->s, ih);
	mbt_infohash_unref(ih);
	if (rv < 0)
		return fail(L, rv);
	lua_pushboolean(L, 1);
	return 1;
}

/* ------------------------------------------------------------------ */
/* DHT                                                                 */
/* ------------------------------------------------------------------ */

static struct ldht *
check_dht(lua_State *L, int idx)
{
	struct ldht *ld = luaL_checkudata(L, idx, DHT_META);

	if (ld->ls != NULL) {
		if (ld->ls->s == NULL)
			luaL_error(L, "mbt: session is closed");
		if ((ld->d = mbt_session_dht(ld->ls->s)) == NULL)
			luaL_error(L, "mbt: dht is off");
	}
	if (ld->d == NULL)
		luaL_error(L, "mbt: dht is closed");
	return ld;
}

static void
lookup_queue(struct llookup *l)
{
	struct ldht *ld = l->ld;

	TAILQ_REMOVE(&ld->pending, l, entries);
	TAILQ_INSERT_TAIL(&ld->c->lookups, l, entries);
	wake(ld->c);
}

/*
 * Call after the node is freed. A search or publish has moved on already,
 * since a freed node ends them. The rest get err, or go without resume.
 */
static void
dht_pending_end(struct ldht *ld, bool resume, const char *err)
{
	struct llookup *l;

	slots_end(ld, resume);
	while ((l = TAILQ_FIRST(&ld->pending)) != NULL) {
		if (resume) {
			l->err = err;
			lookup_queue(l);
		} else {
			TAILQ_REMOVE(&ld->pending, l, entries);
			free(l->peers);
			free(l->raw);
			free(l);
		}
	}
}

/* With resume set, pending lookups get an error, as in session_close. */
static void
dht_close(struct ldht *ld, bool resume)
{
	if (ld->ls != NULL || ld->d == NULL)
		return;
	mbt_dht_free(ld->d);
	ld->d = NULL;
	dht_pending_end(ld, resume, "dht closed");
}

static int
l_dht_gc(lua_State *L)
{
	struct ldht *ld = luaL_checkudata(L, 1, DHT_META);

	dht_close(ld, false);
	slots_end(ld, false);
	if (ld->slot_timer != NULL) {
		mbt_ev_timer_free(ld->slot_timer);
		ld->slot_timer = NULL;
	}
	return 0;
}

static int
l_dht_close(lua_State *L)
{
	struct ldht *ld = luaL_checkudata(L, 1, DHT_META);

	if (ld->in_verify)
		return luaL_error(L, "mbt: cannot close a dht in its verify function");
	/* This does nothing for a handle from s:dht(): the session owns that node. */
	dht_close(ld, true);
	return 0;
}

/* s:dht(): a handle on the session's node, or nil when DHT is off. */
static int
l_session_dht(lua_State *L)
{
	struct lsession *ls = check_session(L, 1);
	struct ldht *ld;

	if (mbt_session_dht(ls->s) == NULL) {
		lua_pushnil(L);
		lua_pushstring(L, "dht is off");
		return 2;
	}
	if (lua_getiuservalue(L, 1, UV_DHT) == LUA_TUSERDATA)
		return 1;
	lua_pop(L, 1);
	ld = lua_newuserdatauv(L, sizeof(*ld), 1);
	memset(ld, 0, sizeof(*ld));
	ld->c = ls->c;
	ld->ls = ls;
	TAILQ_INIT(&ld->pending);
	TAILQ_INIT(&ld->slots);
	ld->slot_ref = LUA_NOREF;
	ld->wait_ms = ls->dht_wait_ms;
	luaL_setmetatable(L, DHT_META);
	/* Each holds the other, so the session lives as long as the handle. */
	lua_pushvalue(L, 1);
	lua_setiuservalue(L, -2, 1);
	lua_pushvalue(L, -1);
	lua_setiuservalue(L, 1, UV_DHT);
	ls->dht = ld;
	return 1;
}

/*
 * The verify option. libmbt needs its answer at once, so this Lua code runs
 * under libmbt, on the main thread, and it must not yield. An error rejects.
 */
static int
dht_verify_cb(const uint8_t k[MBT_DHT_PUBKEY_LEN], const uint8_t sig[MBT_DHT_SIG_LEN],
    const void *buf, size_t buflen, void *arg)
{
	struct ldht *ld = arg;
	lua_State *L = ld->c->L;
	int top = lua_gettop(L), ok = 0;

	if (!lua_checkstack(L, 8))
		return 0;
	lua_getfield(L, LUA_REGISTRYINDEX, SESSIONS_KEY);
	if (lua_rawgetp(L, -1, ld) == LUA_TUSERDATA) {
		lua_getiuservalue(L, -1, 1);
		lua_pushlstring(L, (const char *)k, MBT_DHT_PUBKEY_LEN);
		lua_pushlstring(L, (const char *)sig, MBT_DHT_SIG_LEN);
		lua_pushlstring(L, buf, buflen);
		ld->in_verify = true;
		if (lua_pcall(L, 3, 1, 0) == LUA_OK)
			ok = lua_toboolean(L, -1);
		else
			report("verify", lua_tostring(L, -1));
		ld->in_verify = false;
	}
	lua_settop(L, top);
	return ok;
}

static void
parse_node_id(lua_State *L, int idx, uint8_t id[NODE_ID_LEN])
{
	size_t len;
	const char *hex = luaL_checklstring(L, idx, &len);

	luaL_argcheck(L, len == NODE_ID_LEN * 2 &&
	    mbt_hex_decode(id, NODE_ID_LEN, hex) >= 0, idx, "want 40 hex digits");
}

/* mbt.dht{port = 0, id = hex, verify = fn}: a DHT node with no session. */
static int
l_dht(lua_State *L)
{
	struct cctx *c = ctx_of(L);
	struct mbt_dht_config cfg = {.ev = c->ev};
	uint8_t id[NODE_ID_LEN];
	bool has_verify = false;
	struct ldht *ld;
	int rv;

	if (!lua_isnoneornil(L, 1)) {
		luaL_checktype(L, 1, LUA_TTABLE);
		cfg.port = (uint16_t)opt_int(L, 1, "port", 0);
		cfg.peer_ttl = (int)opt_int(L, 1, "peer_ttl", 0);
		cfg.max_stored = (int)opt_int(L, 1, "max_stored", 0);
		cfg.max_items = (int)opt_int(L, 1, "max_items", 0);
		cfg.send_rate = (int)opt_int(L, 1, "send_rate", 0);
		cfg.max_lookups = (int)opt_int(L, 1, "max_lookups", 0);
		cfg.node_timeout_ms = (int)opt_int(L, 1, "node_timeout_ms", 0);
		cfg.query_timeout_ms = (int)opt_int(L, 1, "query_timeout_ms", 0);
		lua_getfield(L, 1, "id");
		if (!lua_isnil(L, -1)) {
			parse_node_id(L, -1, id);
			cfg.node_id = id;
		}
		lua_getfield(L, 1, "verify");
		has_verify = lua_isfunction(L, -1);
		lua_getfield(L, 1, "state");
		cfg.state = luaL_optlstring(L, -1, NULL, &cfg.state_len);
		lua_pop(L, 3);
	}
	ld = lua_newuserdatauv(L, sizeof(*ld), 1);
	memset(ld, 0, sizeof(*ld));
	ld->c = c;
	TAILQ_INIT(&ld->pending);
	TAILQ_INIT(&ld->slots);
	ld->slot_ref = LUA_NOREF;
	ld->wait_ms = lua_istable(L, 1) ? opt_int(L, 1, "wait_ms", 0) : 0;
	luaL_setmetatable(L, DHT_META);
	if (has_verify) {
		cfg.verify = dht_verify_cb;
		cfg.verify_arg = ld;
	}
	rv = mbt_dht_new(&ld->d, &cfg);
	if (rv < 0) {
		ld->d = NULL;
		return fail(L, rv);
	}
	if (has_verify) {
		lua_getfield(L, 1, "verify");
		lua_setiuservalue(L, -2, 1);
		lua_getfield(L, LUA_REGISTRYINDEX, SESSIONS_KEY);
		lua_pushvalue(L, -2);
		lua_rawsetp(L, -2, ld);
		lua_pop(L, 1);
	}
	return 1;
}

static int
l_dht_port(lua_State *L)
{
	lua_pushinteger(L, mbt_dht_port(check_dht(L, 1)->d));
	return 1;
}

static int
l_dht_node_count(lua_State *L)
{
	lua_pushinteger(L, mbt_dht_node_count(check_dht(L, 1)->d));
	return 1;
}

static int
l_dht_bootstrap(lua_State *L)
{
	struct ldht *ld = check_dht(L, 1);
	const char *addr = luaL_checkstring(L, 2);
	lua_Integer port = luaL_checkinteger(L, 3);
	int rv;

	luaL_argcheck(L, port > 0 && port <= UINT16_MAX, 3, "bad port");
	rv = mbt_dht_bootstrap(ld->d, addr, (uint16_t)port);
	if (rv < 0)
		return fail(L, rv);
	lua_pushboolean(L, 1);
	return 1;
}

struct node_iter {
	lua_State *L;
	lua_Integer n;
};

static void
node_push(const uint8_t id[20], const char *addr, uint16_t port, void *arg)
{
	struct node_iter *it = arg;
	lua_State *L = it->L;
	char hex[NODE_ID_LEN * 2 + 1];

	mbt_hex_encode((unsigned char *)id, NODE_ID_LEN, hex, sizeof(hex));
	lua_createtable(L, 0, 3);
	lua_pushstring(L, hex);
	lua_setfield(L, -2, "id");
	lua_pushstring(L, addr);
	lua_setfield(L, -2, "addr");
	lua_pushinteger(L, port);
	lua_setfield(L, -2, "port");
	lua_rawseti(L, -2, ++it->n);
}

/* d:nodes(): the routing table. */
static int
l_dht_nodes(lua_State *L)
{
	struct ldht *ld = check_dht(L, 1);
	struct node_iter it = {.L = L};

	lua_newtable(L);
	mbt_dht_foreach_node(ld->d, node_push, &it);
	return 1;
}

/* Runs inside libmbt: copy only. A peer can appear in several replies. */
static void
lookup_peer_cb(const char *addr, uint16_t port, void *arg)
{
	struct llookup *l = arg;

	for (size_t i = 0; i < l->count; i++)
		if (l->peers[i].port == port && strcmp(l->peers[i].addr, addr) == 0)
			return;
	if (l->count == l->cap) {
		size_t cap = l->cap == 0 ? 16 : l->cap * 2;
		struct lpeer *p = realloc(l->peers, cap * sizeof(*p));

		if (p == NULL)
			return;
		l->peers = p;
		l->cap = cap;
	}
	snprintf(l->peers[l->count].addr, sizeof(l->peers[0].addr), "%s", addr);
	l->peers[l->count++].port = port;
}

static void
lookup_done_cb(void *arg)
{
	lookup_queue(arg);
}

/*
 * Slot waits. A DHT call that finds each lookup slot in use waits here, first
 * in, first out, for up to wait_ms. Then it runs again from its arguments.
 */
#define SLOT_TICK_US (50 * 1000ULL)

struct lslot {
	TAILQ_ENTRY(lslot) entries;
	struct wait w;
};

static uint64_t
mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* The node of ld, or NULL once it or its session is closed. */
static struct mbt_dht *
ldht_node(struct ldht *ld)
{
	if (ld->ls != NULL)
		return ld->ls->s != NULL ? mbt_session_dht(ld->ls->s) : NULL;
	return ld->d;
}

static void
slot_unhold(struct ldht *ld)
{
	if (TAILQ_EMPTY(&ld->slots) && ld->slot_ref != LUA_NOREF) {
		luaL_unref(ld->c->L, LUA_REGISTRYINDEX, ld->slot_ref);
		ld->slot_ref = LUA_NOREF;
	}
}

/*
 * Resume each waiting call that can go on: true when a slot is free, false
 * when its time ran out, a message when the node closed. A call that gets
 * EBUSY again goes back to the head.
 */
static void
slot_tick(struct mbt_ev_timer *timer, void *arg)
{
	struct ldht *ld = arg;  /* slot_ref holds it while the loop resumes calls */
	struct lslot *sl;

	(void)timer;
	for (int pass = 0; (sl = TAILQ_FIRST(&ld->slots)) != NULL && pass < 256; pass++) {
		struct mbt_dht *d = ldht_node(ld);
		lua_State *co = sl->w.co;
		uint64_t deadline = (uint64_t)lua_tointeger(co, -1);

		if (d == NULL)
			lua_pushstring(co, "dht closed");
		else if (mbt_dht_lookup_count(d) < mbt_dht_max_lookups(d))
			lua_pushboolean(co, 1);
		else if (mono_ms() >= deadline)
			lua_pushboolean(co, 0);
		else
			break;
		TAILQ_REMOVE(&ld->slots, sl, entries);
		wait_end(&sl->w, 1);
		free(sl);
	}
	if (!TAILQ_EMPTY(&ld->slots))
		mbt_ev_timer_mod(ld->slot_timer, SLOT_TICK_US);
	slot_unhold(ld);
}

static int slot_k(lua_State *L, int status, lua_KContext ctx);

/* Park the call fn, with its nargs arguments, until slot_tick resumes it. */
static int
slot_park(lua_State *L, struct ldht *ld, lua_CFunction fn, int nargs, uint64_t deadline,
    bool head)
{
	struct lslot *sl = calloc(1, sizeof(*sl));
	int rv = 0;

	if (sl == NULL)
		return luaL_error(L, "mbt: out of memory");
	if (wait_begin(ld->c, L, &sl->w) < 0) {
		free(sl);
		return fail(L, -EBUSY);
	}
	if (ld->slot_timer == NULL)
		rv = mbt_ev_timer_new(ld->c->ev, &ld->slot_timer, SLOT_TICK_US, slot_tick, ld);
	else if (TAILQ_EMPTY(&ld->slots))
		rv = mbt_ev_timer_mod(ld->slot_timer, SLOT_TICK_US);
	if (rv < 0) {
		luaL_unref(ld->c->L, LUA_REGISTRYINDEX, sl->w.ref);
		free(sl);
		return fail(L, rv);
	}
	if (head)
		TAILQ_INSERT_HEAD(&ld->slots, sl, entries);
	else
		TAILQ_INSERT_TAIL(&ld->slots, sl, entries);
	if (ld->slot_ref == LUA_NOREF) {
		lua_pushvalue(L, 1);
		ld->slot_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	}
	lua_pushcfunction(L, fn);
	lua_pushinteger(L, (lua_Integer)deadline);
	return lua_yieldk(L, 0, nargs, slot_k);
}

/* fn returned nil, a message and EBUSY: the three values on the top. */
static bool
slot_busy(lua_State *L, int n)
{
	return n == 3 && lua_isinteger(L, -1) && lua_tointeger(L, -1) == EBUSY;
}

static int
slot_k(lua_State *L, int status, lua_KContext ctx)
{
	int nargs = (int)ctx, n;
	lua_CFunction fn = lua_tocfunction(L, nargs + 1);
	uint64_t deadline = (uint64_t)lua_tointeger(L, nargs + 2);

	(void)status;
	if (lua_type(L, -1) == LUA_TSTRING) {
		lua_pushnil(L);
		lua_insert(L, -2);
		return 2;
	}
	if (!lua_toboolean(L, -1)) {
		lua_settop(L, nargs);
		return fail(L, -EBUSY);
	}
	lua_settop(L, nargs);
	n = fn(L);
	if (slot_busy(L, n) && mono_ms() < deadline) {
		lua_settop(L, nargs);
		return slot_park(L, check_dht(L, 1), fn, nargs, deadline, true);
	}
	return n;
}

/* Run fn. On EBUSY, and with wait_ms set, wait for a slot and run it again. */
static int
slot_call(lua_State *L, lua_CFunction fn)
{
	struct ldht *ld = check_dht(L, 1);
	int nargs = lua_gettop(L), n = fn(L);

	if (!slot_busy(L, n) || ld->wait_ms <= 0)
		return n;
	lua_settop(L, nargs);
	return slot_park(L, ld, fn, nargs, mono_ms() + (uint64_t)ld->wait_ms, false);
}

/* At close: with resume, the waiting calls get "dht closed"; else they go. */
static void
slots_end(struct ldht *ld, bool resume)
{
	struct lslot *sl;

	if (resume && !TAILQ_EMPTY(&ld->slots)) {
		mbt_ev_timer_mod(ld->slot_timer, 0);
		return;
	}
	while ((sl = TAILQ_FIRST(&ld->slots)) != NULL) {
		TAILQ_REMOVE(&ld->slots, sl, entries);
		luaL_unref(ld->c->L, LUA_REGISTRYINDEX, sl->w.ref);
		free(sl);
	}
	slot_unhold(ld);
}

/* d:get_peers(infohash): park until the lookup ends, return a list of peers. */
static int
l_dht_get_peers(lua_State *L)
{
	struct ldht *ld = check_dht(L, 1);
	const char *hex = luaL_checkstring(L, 2);
	struct mbt_infohash *ih = NULL;
	struct llookup *l;
	int rv;

	if ((rv = mbt_infohash_new(&ih, MBT_INFOHASH_SHA1, hex)) < 0)
		return fail(L, rv);
	if ((l = calloc(1, sizeof(*l))) == NULL) {
		mbt_infohash_unref(ih);
		return luaL_error(L, "mbt: out of memory");
	}
	if (wait_begin(ld->c, L, &l->w) < 0) {
		mbt_infohash_unref(ih);
		free(l);
		return luaL_error(L, "mbt: call get_peers inside mbt.run");
	}
	l->ld = ld;
	TAILQ_INSERT_TAIL(&ld->pending, l, entries);
	rv = mbt_dht_get_peers(ld->d, ih, lookup_peer_cb, lookup_done_cb, l);
	mbt_infohash_unref(ih);
	if (rv < 0) {
		TAILQ_REMOVE(&ld->pending, l, entries);
		luaL_unref(ld->c->L, LUA_REGISTRYINDEX, l->w.ref);
		free(l);
		return fail(L, rv);
	}
	return lua_yieldk(L, 0, lua_gettop(L), wait_k);
}

/* mbt.errno: the errno values that calls return, by name. */
static void
push_errno(lua_State *L)
{
	static const struct {
		const char *name;
		int value;
	} names[] = {
	    {"EACCES", EACCES}, {"EADDRINUSE", EADDRINUSE}, {"EAGAIN", EAGAIN},
	    {"EBADMSG", EBADMSG}, {"EBUSY", EBUSY}, {"ECANCELED", ECANCELED},
	    {"ECONNREFUSED", ECONNREFUSED}, {"ECONNRESET", ECONNRESET},
	    {"EEXIST", EEXIST}, {"EFBIG", EFBIG}, {"EHOSTUNREACH", EHOSTUNREACH},
	    {"EINVAL", EINVAL}, {"EIO", EIO}, {"EMSGSIZE", EMSGSIZE},
	    {"ENETUNREACH", ENETUNREACH}, {"ENOBUFS", ENOBUFS}, {"ENOENT", ENOENT},
	    {"ENOMEM", ENOMEM}, {"ENOSPC", ENOSPC}, {"ENOTSUP", ENOTSUP},
	    {"EPERM", EPERM}, {"EPROTO", EPROTO}, {"ETIMEDOUT", ETIMEDOUT},
	};

	lua_createtable(L, 0, (int)(sizeof(names) / sizeof(names[0])));
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		lua_pushinteger(L, names[i].value);
		lua_setfield(L, -2, names[i].name);
	}
}

/* mbt.empty_list: a table with no [1] encodes as a dict, so a list needs this. */
static const char empty_list_key;

/* Convert a Lua value at idx. Tables with [1] are lists, others are dicts. */
static int
be_from_lua(lua_State *L, int idx, int depth, struct mbt_be_value **out)
{
	int rv;

	idx = lua_absindex(L, idx);
	if (depth > BE_LUA_MAX_DEPTH || !lua_checkstack(L, 4))
		return -EINVAL;
	switch (lua_type(L, idx)) {
	case LUA_TNUMBER:
		if (!lua_isinteger(L, idx))
			return -EINVAL;
		return mbt_be_integer_new(out, lua_tointeger(L, idx));
	case LUA_TSTRING: {
		size_t len;
		const char *s = lua_tolstring(L, idx, &len);

		return mbt_be_string_new(out, s, len);
	}
	case LUA_TLIGHTUSERDATA:
		if (lua_touserdata(L, idx) != (void *)&empty_list_key)
			return -EINVAL;
		return mbt_be_list_new(out);
	case LUA_TTABLE:
		break;
	default:
		return -EINVAL;
	}

	lua_rawgeti(L, idx, 1);
	bool is_list = !lua_isnil(L, -1);
	lua_pop(L, 1);
	if ((rv = is_list ? mbt_be_list_new(out) : mbt_be_dict_new(out)) < 0)
		return rv;
	if (is_list) {
		for (lua_Integer i = 1; lua_rawgeti(L, idx, i) != LUA_TNIL; i++) {
			struct mbt_be_value *e = NULL;

			rv = be_from_lua(L, -1, depth + 1, &e);
			lua_pop(L, 1);
			if (rv < 0)
				goto fail;
			mbt_be_list_append(*out, e);
			mbt_be_unref(e);
		}
		lua_pop(L, 1);
		return 0;
	}
	lua_pushnil(L);
	while (lua_next(L, idx) != 0) {
		struct mbt_be_value *e = NULL;

		if (lua_type(L, -2) != LUA_TSTRING) {
			lua_pop(L, 2);
			rv = -EINVAL;
			goto fail;
		}
		rv = be_from_lua(L, -1, depth + 1, &e);
		if (rv == 0) {
			size_t key_len;
			const char *key = lua_tolstring(L, -2, &key_len);

			rv = mbt_be_dict_append_key(*out, key, key_len, e);
			mbt_be_unref(e);
		}
		lua_pop(L, 1);
		if (rv < 0) {
			lua_pop(L, 1);
			goto fail;
		}
	}
	return 0;

fail:
	mbt_be_unref(*out);
	*out = NULL;
	return rv;
}

/* Runs inside libmbt: keep a reference to the reply. */
static void
query_cb(struct mbt_be_value *reply, int err, void *arg)
{
	struct llookup *l = arg;

	l->errnum = -err;
	l->reply = reply != NULL ? mbt_be_ref(reply) : NULL;
	lookup_queue(l);
}

/*
 * d:query(addr, port, name, args): park until the reply, and return it as a
 * table. args.id defaults to our id. args.id = false leaves it out.
 */
static int
l_dht_query(lua_State *L)
{
	struct ldht *ld = check_dht(L, 1);
	const char *addr = luaL_checkstring(L, 2);
	lua_Integer port = luaL_checkinteger(L, 3);
	const char *name = luaL_checkstring(L, 4);
	struct mbt_be_value *args = NULL;
	struct llookup *l;
	int rv;

	luaL_argcheck(L, port > 0 && port <= UINT16_MAX, 3, "bad port");
	if (lua_isnoneornil(L, 5)) {
		lua_settop(L, 4);
		lua_newtable(L);
	}
	luaL_checktype(L, 5, LUA_TTABLE);
	lua_getfield(L, 5, "id");
	if (lua_isnil(L, -1)) {
		lua_pushlstring(L, (const char *)mbt_dht_node_id(ld->d), NODE_ID_LEN);
		lua_setfield(L, 5, "id");
	} else if (lua_isboolean(L, -1) && !lua_toboolean(L, -1)) {
		lua_pushnil(L);
		lua_setfield(L, 5, "id");
	}
	lua_pop(L, 1);
	if ((rv = be_from_lua(L, 5, 0, &args)) < 0)
		return fail(L, rv);
	if ((l = calloc(1, sizeof(*l))) == NULL) {
		mbt_be_unref(args);
		return luaL_error(L, "mbt: out of memory");
	}
	if (wait_begin(ld->c, L, &l->w) < 0) {
		mbt_be_unref(args);
		free(l);
		return luaL_error(L, "mbt: call query inside mbt.run");
	}
	l->ld = ld;
	l->is_query = true;
	TAILQ_INSERT_TAIL(&ld->pending, l, entries);
	rv = mbt_dht_query(ld->d, addr, (uint16_t)port, name, args, query_cb, l);
	mbt_be_unref(args);
	if (rv < 0) {
		TAILQ_REMOVE(&ld->pending, l, entries);
		luaL_unref(ld->c->L, LUA_REGISTRYINDEX, l->w.ref);
		free(l);
		return fail(L, rv);
	}
	return lua_yieldk(L, 0, lua_gettop(L), wait_k);
}

/* d:send_raw(addr, port, bytes): send with no reply expected. */
static int
l_dht_send_raw(lua_State *L)
{
	struct ldht *ld = check_dht(L, 1);
	const char *addr = luaL_checkstring(L, 2);
	lua_Integer port = luaL_checkinteger(L, 3);
	size_t len;
	const char *data = luaL_checklstring(L, 4, &len);
	int rv;

	luaL_argcheck(L, port > 0 && port <= UINT16_MAX, 3, "bad port");
	rv = mbt_dht_send_raw(ld->d, addr, (uint16_t)port, data, len);
	if (rv < 0)
		return fail(L, rv);
	lua_pushboolean(L, 1);
	return 1;
}

/* Encode the Lua value at idx. On success the bytes are on top of the stack. */
static int
bencode_push(lua_State *L, int idx)
{
	struct mbt_be_value *v = NULL;
	unsigned char *enc = NULL;
	size_t len = 0;
	int rv = be_from_lua(L, idx, 0, &v);

	if (rv < 0)
		return rv;
	rv = mbt_be_value_encode(v, &enc, &len);
	mbt_be_unref(v);
	if (rv < 0)
		return rv;
	lua_pushlstring(L, (const char *)enc, len);
	free(enc);
	return 0;
}

/* mbt.now_ms(): a monotonic clock, for intervals. */
static int
l_now_ms(lua_State *L)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	lua_pushinteger(L, (lua_Integer)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
	return 1;
}

/* mbt.bencode(value): bencoded bytes. */
static int
l_bencode(lua_State *L)
{
	int rv;

	luaL_checkany(L, 1);
	if ((rv = bencode_push(L, 1)) < 0)
		return fail(L, rv);
	return 1;
}

/* mbt.bdecode(bytes): the value, and how many bytes it used. */
static int
l_bdecode(lua_State *L)
{
	size_t len;
	const char *s = luaL_checklstring(L, 1, &len);
	struct mbt_be_value *v = NULL;
	int rv = mbt_be_value_parse((const unsigned char *)s, len, &v);

	if (rv < 0)
		return fail(L, rv);
	be_push(L, v);
	mbt_be_unref(v);
	lua_pushinteger(L, rv);
	return 2;
}

static void
push_target(lua_State *L, const uint8_t target[NODE_ID_LEN])
{
	char hex[NODE_ID_LEN * 2 + 1];

	mbt_hex_encode((unsigned char *)target, NODE_ID_LEN, hex, sizeof(hex));
	lua_pushstring(L, hex);
}

/* mbt.ed25519_public_key(seed): the 32-byte key of a 32-byte seed. */
static int
l_ed25519_public_key(lua_State *L)
{
	size_t len;
	const char *seed = luaL_checklstring(L, 1, &len);
	uint8_t pk[MBT_ED25519_KEY_LEN];

	luaL_argcheck(L, len == MBT_ED25519_KEY_LEN, 1, "seed must be 32 bytes");
	mbt_ed25519_public_key(pk, (const uint8_t *)seed);
	lua_pushlstring(L, (const char *)pk, sizeof(pk));
	return 1;
}

/* mbt.ed25519_sign(seed, msg): a 64-byte signature. */
static int
l_ed25519_sign(lua_State *L)
{
	size_t len, mlen;
	const char *seed = luaL_checklstring(L, 1, &len);
	const char *msg = luaL_checklstring(L, 2, &mlen);
	uint8_t sig[MBT_ED25519_SIG_LEN];

	luaL_argcheck(L, len == MBT_ED25519_KEY_LEN, 1, "seed must be 32 bytes");
	mbt_ed25519_sign(sig, (const uint8_t *)seed, msg, mlen);
	lua_pushlstring(L, (const char *)sig, sizeof(sig));
	return 1;
}

/* mbt.ed25519_verify(pk, sig, msg): false for a wrong length, never an error. */
static int
l_ed25519_verify(lua_State *L)
{
	size_t pklen, siglen, mlen;
	const char *pk = luaL_checklstring(L, 1, &pklen);
	const char *sig = luaL_checklstring(L, 2, &siglen);
	const char *msg = luaL_checklstring(L, 3, &mlen);

	lua_pushboolean(L, pklen == MBT_ED25519_KEY_LEN && siglen == MBT_ED25519_SIG_LEN &&
	    mbt_ed25519_verify((const uint8_t *)pk, (const uint8_t *)sig, msg, mlen));
	return 1;
}

/* mbt.sha1(bytes): the digest in hex. */
static int
l_sha1(lua_State *L)
{
	size_t len;
	const char *s = luaL_checklstring(L, 1, &len);
	uint8_t digest[NODE_ID_LEN];

	mbt_dht_immutable_target(s, len, digest);
	push_target(L, digest);
	return 1;
}

/* d:put(value): keep an immutable item to serve, and return its target. */
static int
l_dht_put(lua_State *L)
{
	struct ldht *ld = check_dht(L, 1);
	uint8_t target[NODE_ID_LEN];
	size_t len;
	const char *enc;
	int rv;

	luaL_checkany(L, 2);
	if ((rv = bencode_push(L, 2)) < 0)
		return fail(L, rv);
	enc = lua_tolstring(L, -1, &len);
	if ((rv = mbt_dht_put_immutable(ld->d, enc, len, NULL, NULL)) < 0)
		return fail(L, rv);
	mbt_dht_immutable_target(enc, len, target);
	push_target(L, target);
	return 1;
}

/* d:put_mutable{k, sig, seq, v, salt}: as a put from the network. */
static int
l_dht_put_mutable(lua_State *L)
{
	struct ldht *ld = check_dht(L, 1);
	uint8_t target[NODE_ID_LEN];
	const char *k, *sig, *salt, *enc;
	size_t klen, siglen, saltlen = 0, len;
	lua_Integer seq;
	int rv;

	luaL_checktype(L, 2, LUA_TTABLE);
	lua_getfield(L, 2, "k");
	k = luaL_checklstring(L, -1, &klen);
	lua_getfield(L, 2, "sig");
	sig = luaL_checklstring(L, -1, &siglen);
	lua_getfield(L, 2, "seq");
	seq = luaL_checkinteger(L, -1);
	lua_getfield(L, 2, "salt");
	salt = luaL_optlstring(L, -1, NULL, &saltlen);
	luaL_argcheck(L, klen == MBT_DHT_PUBKEY_LEN && siglen == MBT_DHT_SIG_LEN, 2,
	    "k must be 32 bytes and sig 64");
	lua_getfield(L, 2, "v");
	if ((rv = bencode_push(L, -1)) < 0)
		return fail(L, rv);
	enc = lua_tolstring(L, -1, &len);
	rv = mbt_dht_put_mutable(ld->d, (const uint8_t *)k, (const uint8_t *)sig, seq,
	    salt, saltlen, enc, len, NULL, NULL);
	if (rv < 0)
		return fail(L, rv);
	mbt_dht_mutable_target((const uint8_t *)k, salt, saltlen, target);
	push_target(L, target);
	return 1;
}

/* Runs inside libmbt, with no Lua code: push the item. */
static void
item_push(const uint8_t *value, size_t vlen, int64_t seq, const uint8_t *k, void *arg)
{
	lua_State *L = arg;
	struct mbt_be_value *v = NULL;

	lua_createtable(L, 0, 3);
	if (mbt_be_value_parse(value, vlen, &v) > 0) {
		be_push(L, v);
		mbt_be_unref(v);
		lua_setfield(L, -2, "v");
	}
	if (k != NULL) {
		lua_pushlstring(L, (const char *)k, MBT_DHT_PUBKEY_LEN);
		lua_setfield(L, -2, "k");
		lua_pushinteger(L, seq);
		lua_setfield(L, -2, "seq");
	}
}

/* d:get(target): the stored item as a table with v, and k and seq if mutable. */
static int
l_dht_get(lua_State *L)
{
	struct ldht *ld = check_dht(L, 1);
	uint8_t target[NODE_ID_LEN];
	int rv;

	parse_node_id(L, 2, target);
	if ((rv = mbt_dht_get_item(ld->d, target, item_push, L)) < 0)
		return fail(L, rv);
	return 1;
}

/* Runs inside libmbt: keep a copy of the newest item. */
static void
item_found_cb(const struct mbt_dht_item *it, void *arg)
{
	struct llookup *l = arg;
	uint8_t *raw = malloc(it->vlen);

	if (raw == NULL)
		return;
	memcpy(raw, it->v, it->vlen);
	free(l->raw);
	l->raw = raw;
	l->rawlen = it->vlen;
	l->seq = it->seq;
	if (it->sig != NULL)
		memcpy(l->sig, it->sig, MBT_DHT_SIG_LEN);
}

static void
item_done_cb(int err, int n, void *arg)
{
	struct llookup *l = arg;

	l->n = n;
	if (err == -ECANCELED)
		l->err = "dht closed";
	else
		l->errnum = -err;
	lookup_queue(l);
}

/* A new item lookup on ld->pending, or NULL with an error pushed. */
static struct llookup *
item_begin(lua_State *L, struct ldht *ld, bool publish)
{
	struct llookup *l = calloc(1, sizeof(*l));

	if (l == NULL) {
		luaL_error(L, "mbt: out of memory");
		return NULL;
	}
	if (wait_begin(ld->c, L, &l->w) < 0) {
		free(l);
		luaL_error(L, "mbt: call this inside mbt.run");
		return NULL;
	}
	l->ld = ld;
	l->is_item = true;
	l->is_publish = publish;
	TAILQ_INSERT_TAIL(&ld->pending, l, entries);
	return l;
}

/* Yield for the result, or undo item_begin when the call failed. */
static int
item_wait(lua_State *L, struct llookup *l, int rv)
{
	if (rv < 0) {
		TAILQ_REMOVE(&l->ld->pending, l, entries);
		luaL_unref(l->ld->c->L, LUA_REGISTRYINDEX, l->w.ref);
		free(l->raw);
		free(l);
		return fail(L, rv);
	}
	return lua_yieldk(L, 0, lua_gettop(L), wait_k);
}

struct item_key {
	uint8_t k[MBT_DHT_PUBKEY_LEN];
	char salt[64];
	size_t saltlen;
};

/* The k and salt fields of the table at idx. Call it before item_begin, as it can raise. */
static void
item_key(lua_State *L, int idx, struct item_key *key)
{
	size_t klen;
	const char *k, *salt;

	lua_getfield(L, idx, "k");
	k = luaL_checklstring(L, -1, &klen);
	luaL_argcheck(L, klen == MBT_DHT_PUBKEY_LEN, idx, "k must be 32 bytes");
	lua_getfield(L, idx, "salt");
	salt = luaL_optlstring(L, -1, NULL, &key->saltlen);
	luaL_argcheck(L, key->saltlen <= sizeof(key->salt), idx, "salt is over 64 bytes");
	if (key->saltlen > 0)
		memcpy(key->salt, salt, key->saltlen);
	memcpy(key->k, k, MBT_DHT_PUBKEY_LEN);
	lua_pop(L, 2);
}

static void
item_set_key(struct llookup *l, const struct item_key *key)
{
	memcpy(l->k, key->k, MBT_DHT_PUBKEY_LEN);
	memcpy(l->salt, key->salt, key->saltlen);
	l->saltlen = key->saltlen;
	l->has_k = true;
}

/* d:search(target): ask the network for an immutable item. */
static int
l_dht_search(lua_State *L)
{
	struct ldht *ld = check_dht(L, 1);
	uint8_t target[NODE_ID_LEN];
	struct llookup *l;

	parse_node_id(L, 2, target);
	l = item_begin(L, ld, false);
	return item_wait(L, l, mbt_dht_search_immutable(ld->d, target, item_found_cb,
	    item_done_cb, l));
}

/*
 * d:search_mutable{k, salt}: the newest item with a good signature, as
 * {v, raw, k, seq, sig, salt}. raw is the bencoded v that the signature covers.
 * With seq, only an item above it, so nodes with no newer item send no value.
 */
static int
l_dht_search_mutable(lua_State *L)
{
	struct ldht *ld = check_dht(L, 1);
	struct item_key key = {0};
	lua_Integer seq = -1;
	struct llookup *l;

	luaL_checktype(L, 2, LUA_TTABLE);
	item_key(L, 2, &key);
	lua_getfield(L, 2, "seq");
	if (!lua_isnil(L, -1)) {
		seq = luaL_checkinteger(L, -1);
		luaL_argcheck(L, seq >= 0, 2, "seq must be 0 or more");
	}
	lua_pop(L, 1);
	l = item_begin(L, ld, false);
	item_set_key(l, &key);
	if (seq >= 0)
		return item_wait(L, l, mbt_dht_search_mutable_newer(ld->d, key.k, key.salt,
		    key.saltlen, seq, item_found_cb, item_done_cb, l));
	return item_wait(L, l, mbt_dht_search_mutable(ld->d, key.k, key.salt, key.saltlen,
	    item_found_cb, item_done_cb, l));
}

/* d:publish(value): store and put an immutable item. Returns nodes, target. */
static int
l_dht_publish(lua_State *L)
{
	struct ldht *ld = check_dht(L, 1);
	uint8_t target[NODE_ID_LEN];
	struct llookup *l;
	const char *enc;
	size_t len;
	int rv;

	luaL_checkany(L, 2);
	if ((rv = bencode_push(L, 2)) < 0)
		return fail(L, rv);
	enc = lua_tolstring(L, -1, &len);
	mbt_dht_immutable_target(enc, len, target);
	l = item_begin(L, ld, true);
	/* raw carries the target in hex, to return with the count. */
	if ((l->raw = malloc(NODE_ID_LEN * 2 + 1)) != NULL) {
		mbt_hex_encode(target, NODE_ID_LEN, (char *)l->raw, NODE_ID_LEN * 2 + 1);
		l->rawlen = NODE_ID_LEN * 2;
	}
	return item_wait(L, l, mbt_dht_publish_immutable(ld->d, enc, len, item_done_cb, l));
}

/*
 * d:publish_mutable{k, sig, seq, v | raw, salt}: put an item that is signed
 * already. raw, if set, is the bencoded v as signed. Returns the nodes.
 */
static int
l_dht_publish_mutable(lua_State *L)
{
	struct ldht *ld = check_dht(L, 1);
	struct item_key key = {0};
	struct llookup *l;
	const char *sig, *enc;
	size_t siglen, len;
	lua_Integer seq;
	int rv;

	luaL_checktype(L, 2, LUA_TTABLE);
	lua_getfield(L, 2, "sig");
	sig = luaL_checklstring(L, -1, &siglen);
	luaL_argcheck(L, siglen == MBT_DHT_SIG_LEN, 2, "sig must be 64 bytes");
	lua_getfield(L, 2, "seq");
	seq = luaL_checkinteger(L, -1);
	lua_getfield(L, 2, "raw");
	if (lua_isnil(L, -1)) {
		lua_pop(L, 1);
		lua_getfield(L, 2, "v");
		if ((rv = bencode_push(L, -1)) < 0)
			return fail(L, rv);
	}
	enc = luaL_checklstring(L, -1, &len);
	item_key(L, 2, &key);
	l = item_begin(L, ld, true);
	item_set_key(l, &key);
	return item_wait(L, l, mbt_dht_publish_mutable(ld->d, key.k, (const uint8_t *)sig, seq,
	    key.salt, key.saltlen, enc, len, item_done_cb, l));
}

/* d:id(): our node id in hex. */
static int
l_dht_id(lua_State *L)
{
	struct ldht *ld = check_dht(L, 1);
	char hex[NODE_ID_LEN * 2 + 1];

	mbt_hex_encode((unsigned char *)mbt_dht_node_id(ld->d), NODE_ID_LEN, hex, sizeof(hex));
	lua_pushstring(L, hex);
	return 1;
}

/* d:export(): our id and the nodes that answered us, as a string to save. */
static int
l_dht_export(lua_State *L)
{
	struct ldht *ld = check_dht(L, 1);
	uint8_t *buf;
	size_t len;
	int rv;

	if ((rv = mbt_dht_export(ld->d, &buf, &len)) < 0)
		return fail(L, rv);
	lua_pushlstring(L, (const char *)buf, len);
	free(buf);
	return 1;
}

/* d:import(state): add the saved nodes. Our id stays. */
static int
l_dht_import(lua_State *L)
{
	struct ldht *ld = check_dht(L, 1);
	size_t len;
	const char *state = luaL_checklstring(L, 2, &len);
	int rv;

	if ((rv = mbt_dht_import(ld->d, state, len)) < 0)
		return fail(L, rv);
	lua_pushboolean(L, 1);
	return 1;
}

/* d:announce(infohash, port): uses the tokens of the last get_peers. */
static int
l_dht_announce(lua_State *L)
{
	struct ldht *ld = check_dht(L, 1);
	const char *hex = luaL_checkstring(L, 2);
	lua_Integer port = luaL_checkinteger(L, 3);
	struct mbt_infohash *ih = NULL;
	int rv;

	luaL_argcheck(L, port > 0 && port <= UINT16_MAX, 3, "bad port");
	if ((rv = mbt_infohash_new(&ih, MBT_INFOHASH_SHA1, hex)) < 0)
		return fail(L, rv);
	rv = mbt_dht_announce(ld->d, ih, (uint16_t)port);
	mbt_infohash_unref(ih);
	if (rv < 0)
		return fail(L, rv);
	lua_pushinteger(L, rv);
	return 1;
}

/* ------------------------------------------------------------------ */
/* Metainfo and magnet                                                 */
/* ------------------------------------------------------------------ */

/* mbt.metainfo(data): parse .torrent bytes into a table. */
static int
l_metainfo(lua_State *L)
{
	size_t len;
	const char *data = luaL_checklstring(L, 1, &len);
	struct mbt_metainfo *mi = NULL;
	int i, n, rv = mbt_metainfo_parse(&mi, data, len);

	if (rv < 0)
		return fail(L, rv);
	lua_createtable(L, 0, 12);
	SET_STR("name", mbt_metainfo_name(mi));
	SET_STR("infohash", mbt_metainfo_infohash_hex(mi));
	SET_STR("comment", mbt_metainfo_comment(mi));
	SET_INT("piece_count", mbt_metainfo_piece_count(mi));
	SET_INT("piece_length", mbt_metainfo_piece_length(mi));
	SET_INT("length", mbt_metainfo_total_length(mi));
	SET_BOOL("private", mbt_metainfo_is_private(mi));
	n = mbt_metainfo_tracker_count(mi);
	lua_createtable(L, n, 0);
	for (i = 0; i < n; i++) {
		lua_pushstring(L, mbt_metainfo_tracker(mi, i));
		lua_rawseti(L, -2, i + 1);
	}
	lua_setfield(L, -2, "trackers");
	n = mbt_metainfo_webseed_count(mi);
	lua_createtable(L, n, 0);
	for (i = 0; i < n; i++) {
		lua_pushstring(L, mbt_metainfo_webseed(mi, i));
		lua_rawseti(L, -2, i + 1);
	}
	lua_setfield(L, -2, "webseeds");
	n = mbt_metainfo_file_count(mi);
	lua_createtable(L, n, 0);
	for (i = 0; i < n; i++) {
		lua_createtable(L, 0, 2);
		SET_STR("path", mbt_metainfo_file_path(mi, i));
		SET_INT("length", mbt_metainfo_file_length(mi, i));
		lua_rawseti(L, -2, i + 1);
	}
	lua_setfield(L, -2, "files");
	mbt_metainfo_free(mi);
	return 1;
}

/* mbt.create(path[, opts]): hash path, return .torrent bytes. Blocks. */
static int
l_create(lua_State *L)
{
	const char *path = luaL_checkstring(L, 1);
	struct mbt_metainfo *mi = NULL;
	lua_Integer plen = 256 * 1024;
	unsigned char *out = NULL;
	size_t len = 0;
	int rv;

	if (!lua_isnoneornil(L, 2)) {
		luaL_checktype(L, 2, LUA_TTABLE);
		plen = opt_int(L, 2, "piece_length", plen);
	}
	luaL_argcheck(L, plen > 0 && plen <= UINT32_MAX, 2, "bad piece_length");
	if ((rv = mbt_metainfo_new(&mi)) < 0)
		return fail(L, rv);
	if (lua_istable(L, 2)) {
		lua_Integer i;

		lua_getfield(L, 2, "comment");
		if (lua_isstring(L, -1))
			mbt_metainfo_set_comment(mi, lua_tostring(L, -1));
		lua_pop(L, 1);
		lua_getfield(L, 2, "private");
		mbt_metainfo_set_private(mi, lua_toboolean(L, -1));
		lua_pop(L, 1);
		lua_getfield(L, 2, "trackers");
		if (lua_istable(L, -1)) {
			for (i = 1; rv >= 0 && lua_rawgeti(L, -1, i) == LUA_TSTRING; i++) {
				rv = mbt_metainfo_add_tracker(mi, lua_tostring(L, -1));
				lua_pop(L, 1);
			}
		}
		lua_settop(L, 2);
		lua_getfield(L, 2, "webseeds");
		if (lua_istable(L, -1)) {
			for (i = 1; rv >= 0 && lua_rawgeti(L, -1, i) == LUA_TSTRING; i++) {
				rv = mbt_metainfo_add_webseed(mi, lua_tostring(L, -1));
				lua_pop(L, 1);
			}
		}
		lua_settop(L, 2);
	}
	if (rv >= 0)
		rv = mbt_metainfo_set_content(mi, path, (uint32_t)plen);
	if (rv >= 0)
		rv = mbt_metainfo_encode(mi, &out, &len);
	mbt_metainfo_free(mi);
	if (rv < 0)
		return fail(L, rv);
	lua_pushlstring(L, (const char *)out, len);
	free(out);
	return 1;
}

/* mbt.magnet(uri): parse a magnet URI into a table. */
static int
l_magnet(lua_State *L)
{
	const char *uri = luaL_checkstring(L, 1);
	struct mbt_magnet m;
	int i, rv;

	memset(&m, 0, sizeof(m));
	if ((rv = mbt_magnet_parse(uri, &m)) < 0)
		return fail(L, rv);
	lua_createtable(L, 0, 4);
	SET_STR("infohash", m.infohash_hex);
	SET_STR("name", m.display_name);
	lua_createtable(L, m.tracker_count, 0);
	for (i = 0; i < m.tracker_count; i++) {
		lua_pushstring(L, m.trackers[i]);
		lua_rawseti(L, -2, i + 1);
	}
	lua_setfield(L, -2, "trackers");
	lua_createtable(L, m.peer_count, 0);
	for (i = 0; i < m.peer_count; i++) {
		lua_createtable(L, 0, 2);
		SET_STR("addr", m.peers[i].addr);
		SET_INT("port", m.peers[i].port);
		lua_rawseti(L, -2, i + 1);
	}
	lua_setfield(L, -2, "peers");
	mbt_magnet_free(&m);
	return 1;
}

/* ------------------------------------------------------------------ */
/* Logging                                                             */
/* ------------------------------------------------------------------ */

static uint32_t
log_mask(lua_State *L, int idx, const char *field)
{
	static const struct {
		const char *name;
		uint32_t bit;
	} comps[] = {
	    {"session", MBT_LOG_SESSION}, {"torrent", MBT_LOG_TORRENT},
	    {"peer", MBT_LOG_PEER}, {"conn", MBT_LOG_CONN},
	    {"lsd", MBT_LOG_LSD}, {"dht", MBT_LOG_DHT},
	    {"storage", MBT_LOG_STORAGE}, {"picker", MBT_LOG_PICKER},
	    {"tracker", MBT_LOG_TRACKER}, {"trackerd", MBT_LOG_TRACKERD},
	    {"utp", MBT_LOG_UTP}, {"all", MBT_LOG_ALL},
	};
	size_t ncomps = sizeof(comps) / sizeof(comps[0]);
	uint32_t mask = 0;
	lua_Integer i;

	lua_getfield(L, idx, field);
	if (lua_istable(L, -1)) {
		for (i = 1; lua_rawgeti(L, -1, i) != LUA_TNIL; i++) {
			const char *s = lua_tostring(L, -1);
			size_t j;

			for (j = 0; j < ncomps; j++)
				if (s != NULL && strcmp(s, comps[j].name) == 0)
					break;
			if (j == ncomps)
				luaL_error(L, "mbt.log: bad component in %s", field);
			mask |= comps[j].bit;
			lua_pop(L, 1);
		}
		lua_pop(L, 1);
	}
	lua_pop(L, 1);
	return mask;
}

static void wake(struct cctx *c);

/* The libmbt hook: copy the message. Lua must not run under a libmbt call. */
static void
log_queue(enum mbt_log_level level, enum mbt_log_component comp, const char *fmt,
          va_list ap, void *arg)
{
	struct cctx *c = arg;
	struct llog *m;
	va_list ap2;
	int n;

	va_copy(ap2, ap);
	n = vsnprintf(NULL, 0, fmt, ap2);
	va_end(ap2);
	if (n < 0 || c->log_count >= LOG_QUEUE_MAX ||
	    (m = malloc(sizeof(*m) + (size_t)n + 1)) == NULL) {
		c->log_dropped++;
		return;
	}
	m->level = level;
	m->comp = comp;
	vsnprintf(m->msg, (size_t)n + 1, fmt, ap);
	TAILQ_INSERT_TAIL(&c->logs, m, entries);
	c->log_count++;
	wake(c);
}

static void
log_call(struct cctx *c, const char *level, const char *comp, const char *msg)
{
	lua_State *co = c->log_co;

	lua_rawgeti(co, LUA_REGISTRYINDEX, c->log_fn);
	lua_pushstring(co, level);
	lua_pushstring(co, comp);
	lua_pushstring(co, msg);
	if (lua_pcall(co, 3, 0, 0) != LUA_OK) {
		report("mbt.log function", lua_tostring(co, -1));
		lua_settop(co, 0);
	}
}

static void
log_free_queue(struct cctx *c)
{
	struct llog *m;

	while ((m = TAILQ_FIRST(&c->logs)) != NULL) {
		TAILQ_REMOVE(&c->logs, m, entries);
		free(m);
	}
	c->log_count = 0;
	c->log_dropped = 0;
}

/* Give the queued messages to the function. Messages that it causes wait. */
static void
deliver_logs(struct cctx *c)
{
	TAILQ_HEAD(, llog) batch = TAILQ_HEAD_INITIALIZER(batch);
	unsigned dropped = c->log_dropped;
	struct llog *m;

	if (c->log_fn == LUA_NOREF) {
		log_free_queue(c);
		return;
	}
	TAILQ_CONCAT(&batch, &c->logs, entries);
	c->log_count = 0;
	c->log_dropped = 0;
	while ((m = TAILQ_FIRST(&batch)) != NULL) {
		TAILQ_REMOVE(&batch, m, entries);
		if (c->log_fn != LUA_NOREF)
			log_call(c, mbt_log_level_str(m->level), mbt_log_component_str(m->comp),
			         m->msg);
		free(m);
	}
	if (dropped > 0 && c->log_fn != LUA_NOREF) {
		char msg[64];

		snprintf(msg, sizeof(msg), "%u log messages dropped", dropped);
		log_call(c, "warn", "mbt", msg);
	}
}

static void
log_unref(struct cctx *c)
{
	luaL_unref(c->L, LUA_REGISTRYINDEX, c->log_fn);
	c->log_fn = LUA_NOREF;
}

static enum mbt_log_level
log_level(lua_State *L, int idx)
{
	static const char *const names[] = {"error", "warn", "info", "debug", "trace", NULL};

	lua_getfield(L, idx, "level");
	int lv = luaL_checkoption(L, -1, "warn", names);
	lua_pop(L, 1);
	return (enum mbt_log_level)lv;
}

/*
 * mbt.log(false) is silent, mbt.log(true) logs info and above to stderr.
 * mbt.log{level=, fn=, debug={...}, trace={...}} sets the level, the debug
 * and trace components, and a function for the messages. libmbt logging is
 * per process, not per Lua state.
 */
static int
l_log(lua_State *L)
{
	struct cctx *c = ctx_of(L);
	enum mbt_log_level level = MBT_LOG_INFO;
	uint32_t debug = 0, trace = 0;
	bool fn = false;

	if (lua_istable(L, 1)) {
		level = log_level(L, 1);
		debug = log_mask(L, 1, "debug");
		trace = log_mask(L, 1, "trace");
		if (level >= MBT_LOG_DEBUG && debug == 0)
			debug = MBT_LOG_ALL;
		if (level == MBT_LOG_TRACE && trace == 0)
			trace = MBT_LOG_ALL;
		lua_getfield(L, 1, "fn");
		if (!lua_isnil(L, -1)) {
			luaL_checktype(L, -1, LUA_TFUNCTION);
			fn = true;
		}
	}
	if (log_ctx != NULL && log_ctx != c) {
		log_unref(log_ctx);
		log_free_queue(log_ctx);
	}
	log_unref(c);
	log_ctx = NULL;
	if (fn) {
		if (c->log_co == NULL) {
			c->log_co = lua_newthread(L);
			c->log_thread = luaL_ref(L, LUA_REGISTRYINDEX);
		}
		c->log_fn = luaL_ref(L, LUA_REGISTRYINDEX);
		log_ctx = c;
		mbt_log_set(log_queue, c);
	} else if (lua_istable(L, 1) || lua_toboolean(L, 1)) {
		mbt_log_set(mbt_log_stderr, NULL);
	} else {
		mbt_log_set(NULL, NULL);
	}
	mbt_log_set_level(level < MBT_LOG_INFO ? level : MBT_LOG_INFO);
	mbt_log_set_debug(debug);
	mbt_log_set_trace(trace);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Event loop                                                          */
/* ------------------------------------------------------------------ */

struct lsleep {
	TAILQ_ENTRY(lsleep) entries;
	struct wait w;
	struct mbt_ev_timer *timer;
};

static void
sleep_cb(struct mbt_ev_timer *timer, void *arg)
{
	struct lsleep *s = arg;
	struct cctx *c = s->w.c;

	TAILQ_REMOVE(&c->sleeps, s, entries);
	mbt_ev_timer_free(timer);
	wait_end(&s->w, 0);
	free(s);
}

/* mbt.sleep(ms): wait inside a coroutine. */
static int
l_sleep(lua_State *L)
{
	struct cctx *c = ctx_of(L);
	lua_Integer ms = luaL_checkinteger(L, 1);
	struct lsleep *s;
	int rv;

	luaL_argcheck(L, ms >= 0, 1, "must not be negative");
	if ((s = calloc(1, sizeof(*s))) == NULL)
		return luaL_error(L, "mbt.sleep: out of memory");
	if (wait_begin(c, L, &s->w) < 0) {
		free(s);
		return luaL_error(L, "mbt.sleep: call it inside mbt.run");
	}
	rv = mbt_ev_timer_new(c->ev, &s->timer, (uint64_t)ms * 1000, sleep_cb, s);
	if (rv < 0) {
		luaL_unref(c->L, LUA_REGISTRYINDEX, s->w.ref);
		free(s);
		return fail(L, rv);
	}
	TAILQ_INSERT_TAIL(&c->sleeps, s, entries);
	return lua_yieldk(L, 0, lua_gettop(L), wait_k);
}

struct lfdwait {
	TAILQ_ENTRY(lfdwait) entries;
	struct wait w;
	struct mbt_ev_io *io;
	struct mbt_ev_timer *timer;  /* a timeout, or NULL */
};

static void
fdwait_release(struct cctx *c, struct lfdwait *f)
{
	TAILQ_REMOVE(&c->fdwaits, f, entries);
	mbt_ev_io_free(f->io);
	if (f->timer != NULL)
		mbt_ev_timer_free(f->timer);
}

static void
fdwait_io_cb(struct mbt_ev_io *io, int fd, uint32_t events, void *arg)
{
	struct lfdwait *f = arg;
	lua_State *co = f->w.co;
	struct wait w = f->w;

	(void)io; (void)fd;
	fdwait_release(w.c, f);
	free(f);
	if ((events & MBT_EV_READ) && (events & MBT_EV_WRITE))
		lua_pushliteral(co, "rw");
	else if (events & MBT_EV_WRITE)
		lua_pushliteral(co, "w");
	else
		lua_pushliteral(co, "r");
	wait_end(&w, 1);
}

static void
fdwait_timer_cb(struct mbt_ev_timer *timer, void *arg)
{
	struct lfdwait *f = arg;
	lua_State *co = f->w.co;
	struct wait w = f->w;

	(void)timer;
	fdwait_release(w.c, f);
	free(f);
	lua_pushnil(co);
	lua_pushliteral(co, "timeout");
	lua_pushinteger(co, ETIMEDOUT);
	wait_end(&w, 3);
}

/*
 * mbt.wait_fd(fd, mode [, ms]): wait inside a coroutine until fd is ready.
 * mode is "r", "w" or "rw". Returns the ready mode, or nil, "timeout" and an
 * errno. Close fd only after the wait ends.
 */
static int
l_wait_fd(lua_State *L)
{
	static const char *const modes[] = {"r", "w", "rw", NULL};
	static const uint32_t events[] = {MBT_EV_READ, MBT_EV_WRITE, MBT_EV_READ | MBT_EV_WRITE};
	struct cctx *c = ctx_of(L);
	int fd = (int)luaL_checkinteger(L, 1);
	int mode = luaL_checkoption(L, 2, NULL, modes);
	lua_Integer ms = luaL_optinteger(L, 3, -1);
	struct lfdwait *f;
	int rv;

	luaL_argcheck(L, fd >= 0, 1, "must not be negative");
	if ((f = calloc(1, sizeof(*f))) == NULL)
		return luaL_error(L, "mbt.wait_fd: out of memory");
	if (wait_begin(c, L, &f->w) < 0) {
		free(f);
		return luaL_error(L, "mbt.wait_fd: call it inside mbt.run");
	}
	rv = mbt_ev_io_new(c->ev, &f->io, fd, events[mode], fdwait_io_cb, f);
	if (rv == 0 && ms >= 0) {
		rv = mbt_ev_timer_new(c->ev, &f->timer, (uint64_t)ms * 1000, fdwait_timer_cb, f);
		if (rv < 0) {
			f->timer = NULL;
			mbt_ev_io_free(f->io);
		}
	}
	if (rv < 0) {
		luaL_unref(c->L, LUA_REGISTRYINDEX, f->w.ref);
		free(f);
		return fail(L, rv);
	}
	TAILQ_INSERT_TAIL(&c->fdwaits, f, entries);
	return lua_yieldk(L, 0, lua_gettop(L), wait_k);
}

static void
fdwaits_free(struct cctx *c)
{
	struct lfdwait *f;

	while ((f = TAILQ_FIRST(&c->fdwaits)) != NULL) {
		fdwait_release(c, f);
		free(f);
	}
}

/* ------------------------------------------------------------------ */
/* Tracker server                                                      */
/* ------------------------------------------------------------------ */

struct ltracker {
	struct mbt_tracker_store *store;
	struct mbt_tracker_server *udp;
	struct mbt_tracker_http *http;
};

static void
tracker_close(struct ltracker *lt)
{
	if (lt->http != NULL)
		mbt_tracker_http_free(lt->http);
	if (lt->udp != NULL)
		mbt_tracker_server_free(lt->udp);
	if (lt->store != NULL)
		mbt_tracker_store_free(lt->store);
	lt->http = NULL;
	lt->udp = NULL;
	lt->store = NULL;
}

static struct ltracker *
check_tracker(lua_State *L, int idx)
{
	struct ltracker *lt = luaL_checkudata(L, idx, TRACKER_META);

	if (lt->store == NULL)
		luaL_error(L, "mbt: tracker is closed");
	return lt;
}

/* mbt.tracker{port = 0, http = false, http_port = 0}: UDP, and HTTP if asked. */
static int
l_tracker(lua_State *L)
{
	struct cctx *c = ctx_of(L);
	uint16_t port = 0, http_port = 0;
	bool http = false;
	int interval = 0, expire = 0, max_torrents = 0;
	struct ltracker *lt;
	int rv;

	if (!lua_isnoneornil(L, 1)) {
		luaL_checktype(L, 1, LUA_TTABLE);
		port = (uint16_t)opt_int(L, 1, "port", 0);
		http = opt_bool(L, 1, "http", false);
		http_port = (uint16_t)opt_int(L, 1, "http_port", 0);
		interval = (int)opt_int(L, 1, "interval", 0);
		expire = (int)opt_int(L, 1, "expire", 0);
		max_torrents = (int)opt_int(L, 1, "max_torrents", 0);
	}
	lt = lua_newuserdatauv(L, sizeof(*lt), 0);
	memset(lt, 0, sizeof(*lt));
	luaL_setmetatable(L, TRACKER_META);
	if (mbt_tracker_store_new(&lt->store) < 0) {
		lt->store = NULL;
		return fail(L, -ENOMEM);
	}
	mbt_tracker_store_set_interval(lt->store, interval);
	mbt_tracker_store_set_expire(lt->store, expire);
	mbt_tracker_store_set_max_torrents(lt->store, max_torrents);
	if ((rv = mbt_tracker_server_new(&lt->udp, c->ev, port, lt->store)) < 0) {
		lt->udp = NULL;
		tracker_close(lt);
		return fail(L, rv);
	}
	if (http && (rv = mbt_tracker_http_new(&lt->http, c->ev, http_port, lt->store)) < 0) {
		lt->http = NULL;
		tracker_close(lt);
		return fail(L, rv);
	}
	return 1;
}

static int
l_tracker_port(lua_State *L)
{
	lua_pushinteger(L, mbt_tracker_server_port(check_tracker(L, 1)->udp));
	return 1;
}

static int
l_tracker_http_port(lua_State *L)
{
	struct ltracker *lt = check_tracker(L, 1);

	if (lt->http == NULL)
		return 0;
	lua_pushinteger(L, mbt_tracker_http_port(lt->http));
	return 1;
}

static int
l_tracker_peers(lua_State *L)
{
	lua_pushinteger(L, mbt_tracker_store_num_peers(check_tracker(L, 1)->store));
	return 1;
}

static int
l_tracker_torrents(lua_State *L)
{
	lua_pushinteger(L, mbt_tracker_store_num_torrents(check_tracker(L, 1)->store));
	return 1;
}

static int
l_tracker_gc(lua_State *L)
{
	tracker_close(luaL_checkudata(L, 1, TRACKER_META));
	return 0;
}

static const luaL_Reg tracker_methods[] = {
    {"port", l_tracker_port},
    {"http_port", l_tracker_http_port},
    {"peers", l_tracker_peers},
    {"torrents", l_tracker_torrents},
    {"close", l_tracker_gc},
    {NULL, NULL},
};

/* mbt.spawn(fn, ...) runs fn in a new coroutine; errors are printed. */
static int
l_spawn(lua_State *L)
{
	int n = lua_gettop(L);

	luaL_checktype(L, 1, LUA_TFUNCTION);
	(void)task_start(ctx_of(L), L, n - 1, false);
	return 0;
}

/* The loop callbacks push on the main thread, so it must be the caller. */
static struct cctx *
check_loop_caller(lua_State *L, const char *what)
{
	struct cctx *c = ctx_of(L);

	if (L != c->L)
		luaL_error(L, "%s: call it from the main chunk", what);
	if (c->in_loop > 0)
		luaL_error(L, "%s: the loop is already running", what);
	return c;
}

/*
 * mbt.run(fn, ...): run fn in a coroutine, driving the loop until it
 * returns. Raises fn's error.
 */
/*
 * The lua program answers SIGINT with a count hook on the main thread. That
 * thread sits in the loop here and runs no Lua code, so run the hook from C.
 */
static bool
interrupted(lua_State *L)
{
	return lua_gethook(L) != NULL && (lua_gethookmask(L) & LUA_MASKCOUNT) != 0 &&
	    lua_gethookcount(L) == 1;
}

static int
l_run(lua_State *L)
{
	struct cctx *c = check_loop_caller(L, "mbt.run");
	int n = lua_gettop(L);
	struct task *t;
	char *err;
	bool ok;

	luaL_checktype(L, 1, LUA_TFUNCTION);
	/* Busy from the first resume on, so fn cannot start a second run. */
	c->in_loop++;
	t = task_start(c, L, n - 1, true);
	if (t == NULL) {
		c->in_loop--;
		return luaL_error(L, "mbt.run: out of memory");
	}
	while (!t->done) {
		mbt_ev_step(c->ev, RUN_STEP_MS);
		if (interrupted(L)) {
			lua_Hook hook = lua_gethook(L);
			lua_Debug ar = {.event = LUA_HOOKCOUNT};

			/* The hook raises. fn stays parked and no longer reports here. */
			c->in_loop--;
			t->keep = false;
			hook(L, &ar);
			c->in_loop++;
			t->keep = true;
		}
	}
	c->in_loop--;
	ok = t->ok;
	err = t->err;
	free(t);
	if (!ok) {
		lua_pushstring(L, err != NULL ? err : "error");
		free(err);
		return lua_error(L);
	}
	return 0;
}

/* mbt.loop_fd(): run ready work, then return a pollable fd and a timeout in ms. */
static int
l_loop_fd(lua_State *L)
{
	struct cctx *c = check_loop_caller(L, "mbt.loop_fd");
	int ms = -1, fd;

	c->in_loop++;
	fd = mbt_ev_watch(c->ev, &ms);
	c->in_loop--;
	if (fd < 0)
		return fail(L, fd);
	lua_pushinteger(L, fd);
	lua_pushinteger(L, ms);
	return 2;
}

/* mbt.step([ms]): run one loop iteration, waiting at most ms. */
static int
l_step(lua_State *L)
{
	struct cctx *c = check_loop_caller(L, "mbt.step");
	lua_Integer ms = luaL_optinteger(L, 1, 0);

	luaL_argcheck(L, ms >= 0 && ms <= INT32_MAX, 1, "out of range");
	c->in_loop++;
	mbt_ev_step(c->ev, (int)ms);
	c->in_loop--;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Module                                                              */
/* ------------------------------------------------------------------ */

static const luaL_Reg session_methods[] = {
    {"add_torrent_file", l_add_torrent_file},
    {"add_torrent_buf", l_add_torrent_buf},
    {"add_magnet", l_add_magnet},
    {"add_infohash", l_add_infohash},
    {"find", l_find},
    {"torrents", l_torrents},
    {"listen_port", l_session_listen_port},
    {"dht_port", l_session_dht_port},
    {"pcp_status", l_session_pcp_status},
    {"set_external_addr", l_session_set_external_addr},
    {"dht_bootstrap", l_session_dht_bootstrap},
    {"enable_dht", l_session_enable_dht},
    {"dht", l_session_dht},
    {"disable_dht", l_session_disable_dht},
    {"enable_lsd", l_session_enable_lsd},
    {"disable_lsd", l_session_disable_lsd},
    {"stop_announce", l_session_stop_announce},
    {"stops_pending", l_session_stops_pending},
    {"bytes_downloaded", l_session_bytes_downloaded},
    {"bytes_uploaded", l_session_bytes_uploaded},
    {"bytes_by_source", l_session_bytes_by_source},
    {"stats", l_session_stats},
    {"reannounce", l_session_reannounce},
    {"set_upload_rate", l_session_set_upload_rate},
    {"set_download_rate", l_session_set_download_rate},
    {"upload_rate", l_session_upload_rate},
    {"download_rate", l_session_download_rate},
    {"close", l_session_close},
    {NULL, NULL},
};

static const luaL_Reg torrent_methods[] = {
    {"infohash", l_infohash},
    {"name", l_name},
    {"state", l_state},
    {"progress", l_progress},
    {"complete", l_complete},
    {"has_metadata", l_has_metadata},
    {"error", l_error},
    {"piece_map", l_piece_map},
    {"read_piece", l_read_piece},
    {"stats", l_stats},
    {"peers", l_peers},
    {"files", l_files},
    {"peer_totals", l_peer_totals},
    {"trackers", l_trackers},
    {"tracker_status", l_tracker_status},
    {"add_tracker", l_add_tracker},
    {"add_webseed", l_add_webseed},
    {"set_no_upload", l_set_no_upload},
    {"webseeds", l_webseeds},
    {"piece_avail", l_piece_avail},
    {"metadata", l_metadata},
    {"webseed_bytes", l_webseed_bytes},
    {"add_fallback_trackers", l_add_fallback_trackers},
    {"add_peer", l_add_peer},
    {"reannounce", l_reannounce},
    {"set_upload_rate", l_set_upload_rate},
    {"set_download_rate", l_set_download_rate},
    {"wait", l_wait},
    {"wait_metadata", l_wait_metadata},
    {"set_storage", l_set_storage},
    {"move", l_move},
    {"remove", l_remove},
    {NULL, NULL},
};

/* The lookup calls, with a wait for a free slot. */
#define SLOT_WAITING(fn) \
static int fn##_w(lua_State *L) { return slot_call(L, fn); }
SLOT_WAITING(l_dht_get_peers)
SLOT_WAITING(l_dht_search)
SLOT_WAITING(l_dht_search_mutable)
SLOT_WAITING(l_dht_publish)
SLOT_WAITING(l_dht_publish_mutable)

static const luaL_Reg dht_methods[] = {
    {"port", l_dht_port},
    {"node_count", l_dht_node_count},
    {"nodes", l_dht_nodes},
    {"bootstrap", l_dht_bootstrap},
    {"get_peers", l_dht_get_peers_w},
    {"announce", l_dht_announce},
    {"query", l_dht_query},
    {"send_raw", l_dht_send_raw},
    {"id", l_dht_id},
    {"export", l_dht_export},
    {"import", l_dht_import},
    {"put", l_dht_put},
    {"put_mutable", l_dht_put_mutable},
    {"get", l_dht_get},
    {"search", l_dht_search_w},
    {"search_mutable", l_dht_search_mutable_w},
    {"publish", l_dht_publish_w},
    {"publish_mutable", l_dht_publish_mutable_w},
    {"close", l_dht_close},
    {NULL, NULL},
};

static const luaL_Reg storage_methods[] = {
    {"dir", l_storage_dir},
    {"close", l_storage_close},
    {NULL, NULL},
};

static const luaL_Reg storage_fns[] = {
    {"file", l_storage_file},
    {"fd", l_storage_fd},
    {NULL, NULL},
};

static const luaL_Reg module_fns[] = {
    {"session", l_session},
    {"dht", l_dht},
    {"bencode", l_bencode},
    {"bdecode", l_bdecode},
    {"sha1", l_sha1},
    {"ed25519_public_key", l_ed25519_public_key},
    {"ed25519_sign", l_ed25519_sign},
    {"ed25519_verify", l_ed25519_verify},
    {"now_ms", l_now_ms},
    {"run", l_run},
    {"spawn", l_spawn},
    {"sleep", l_sleep},
    {"wait_fd", l_wait_fd},
    {"tracker", l_tracker},
    {"loop_fd", l_loop_fd},
    {"step", l_step},
    {"metainfo", l_metainfo},
    {"create", l_create},
    {"magnet", l_magnet},
    {"log", l_log},
    {NULL, NULL},
};

/* The state is closing: its sessions went first, so only the loop is left. */
static int
ctx_gc(lua_State *L)
{
	struct cctx *c = luaL_checkudata(L, 1, CTX_META);
	struct lwaiter *w;
	struct llookup *l;
	struct lsleep *s;
	struct task *t;

	if (c->L == NULL)
		return 0;
	if (log_ctx == c) {
		mbt_log_set(NULL, NULL);
		log_ctx = NULL;
	}
	log_free_queue(c);
	while ((t = TAILQ_FIRST(&c->tasks)) != NULL) {
		TAILQ_REMOVE(&c->tasks, t, entries);
		free(t);
	}
	while ((s = TAILQ_FIRST(&c->sleeps)) != NULL) {
		TAILQ_REMOVE(&c->sleeps, s, entries);
		mbt_ev_timer_free(s->timer);
		free(s);
	}
	fdwaits_free(c);
	while ((w = TAILQ_FIRST(&c->ready)) != NULL) {
		TAILQ_REMOVE(&c->ready, w, entries);
		mbt_infohash_unref(w->ih);
		free(w);
	}
	while ((l = TAILQ_FIRST(&c->lookups)) != NULL) {
		TAILQ_REMOVE(&c->lookups, l, entries);
		if (l->reply != NULL)
			mbt_be_unref(l->reply);
		free(l->peers);
		free(l->raw);
		free(l);
	}
	if (c->wake != NULL)
		mbt_ev_timer_free(c->wake);
	mbt_ev_destroy(c->ev);
	c->L = NULL;
	return 0;
}

/*
 * d:wait_nodes(n, ms [, steady_ms]): wait inside a coroutine until the node
 * knows n nodes, or with steady_ms until it knows some and that count holds
 * for steady_ms, or until ms runs out. Returns the node count.
 */
static const char wait_nodes_src[] =
    "local mbt = ...\n"
    "return function(d, n, ms, steady_ms)\n"
    "\tassert(math.type(n) == 'integer' and math.type(ms) == 'integer',\n"
    "\t    'wait_nodes: n and ms must be integers')\n"
    "\tlocal start = mbt.now_ms()\n"
    "\tlocal last, since = -1, start\n"
    "\twhile mbt.now_ms() - start < ms do\n"
    "\t\tlocal c = d:node_count()\n"
    "\t\tif c >= n then return c end\n"
    "\t\tif c ~= last then\n"
    "\t\t\tlast, since = c, mbt.now_ms()\n"
    "\t\telseif steady_ms and c > 0 and mbt.now_ms() - since >= steady_ms then\n"
    "\t\t\treturn c\n"
    "\t\tend\n"
    "\t\tmbt.sleep(50)\n"
    "\tend\n"
    "\treturn d:node_count()\n"
    "end\n";

/* Add d:wait_nodes to the dht methods. The module table is on the top. */
static void
add_wait_nodes(lua_State *L)
{
	if (luaL_loadbuffer(L, wait_nodes_src, sizeof(wait_nodes_src) - 1, "=mbt.wait_nodes") != LUA_OK)
		lua_error(L);
	lua_pushvalue(L, -2);
	lua_call(L, 1, 1);
	luaL_getmetatable(L, DHT_META);
	lua_getfield(L, -1, "__index");
	lua_pushvalue(L, -3);
	lua_setfield(L, -2, "wait_nodes");
	lua_pop(L, 3);
}

int
luaopen_mbt(lua_State *L)
{
	/* Made before any session, so the state closes the sessions first. */
	if (ctx_of(L) == NULL) {
		struct cctx *c = lua_newuserdatauv(L, sizeof(*c), 0);
		int rv;

		memset(c, 0, sizeof(*c));
		TAILQ_INIT(&c->tasks);
		TAILQ_INIT(&c->ready);
		TAILQ_INIT(&c->lookups);
		TAILQ_INIT(&c->done);
		TAILQ_INIT(&c->sleeps);
		TAILQ_INIT(&c->fdwaits);
		TAILQ_INIT(&c->logs);
		c->log_fn = c->log_thread = LUA_NOREF;
		if ((rv = mbt_ev_new_default(&c->ev)) < 0)
			return luaL_error(L, "mbt: cannot make an event loop: %s",
			    strerror(-rv));
		lua_rawgeti(L, LUA_REGISTRYINDEX, LUA_RIDX_MAINTHREAD);
		c->L = lua_tothread(L, -1);
		lua_pop(L, 1);
		luaL_newmetatable(L, CTX_META);
		lua_pushcfunction(L, ctx_gc);
		lua_setfield(L, -2, "__gc");
		lua_setmetatable(L, -2);
		lua_setfield(L, LUA_REGISTRYINDEX, CTX_KEY);
		lua_newtable(L);
		lua_setfield(L, LUA_REGISTRYINDEX, TASKS_KEY);
		lua_newtable(L);
		lua_createtable(L, 0, 1);
		lua_pushstring(L, "v");
		lua_setfield(L, -2, "__mode");
		lua_setmetatable(L, -2);
		lua_setfield(L, LUA_REGISTRYINDEX, SESSIONS_KEY);
		/* Peer sockets use plain write: a reset peer must not kill Lua. */
		signal(SIGPIPE, SIG_IGN);
	}
	if (luaL_newmetatable(L, SESSION_META)) {
		lua_newtable(L);
		luaL_setfuncs(L, session_methods, 0);
		lua_setfield(L, -2, "__index");
		lua_pushcfunction(L, l_session_gc);
		lua_setfield(L, -2, "__gc");
		lua_pushcfunction(L, l_session_close);
		lua_setfield(L, -2, "__close");
	}
	lua_pop(L, 1);
	if (luaL_newmetatable(L, TORRENT_META)) {
		lua_newtable(L);
		luaL_setfuncs(L, torrent_methods, 0);
		lua_setfield(L, -2, "__index");
		lua_pushcfunction(L, l_torrent_gc);
		lua_setfield(L, -2, "__gc");
		lua_pushcfunction(L, l_torrent_eq);
		lua_setfield(L, -2, "__eq");
		lua_pushcfunction(L, l_torrent_tostring);
		lua_setfield(L, -2, "__tostring");
	}
	lua_pop(L, 1);
	if (luaL_newmetatable(L, TRACKER_META)) {
		lua_newtable(L);
		luaL_setfuncs(L, tracker_methods, 0);
		lua_setfield(L, -2, "__index");
		lua_pushcfunction(L, l_tracker_gc);
		lua_setfield(L, -2, "__gc");
		lua_pushcfunction(L, l_tracker_gc);
		lua_setfield(L, -2, "__close");
	}
	lua_pop(L, 1);
	if (luaL_newmetatable(L, STORAGE_META)) {
		lua_newtable(L);
		luaL_setfuncs(L, storage_methods, 0);
		lua_setfield(L, -2, "__index");
		lua_pushcfunction(L, l_storage_gc);
		lua_setfield(L, -2, "__gc");
		lua_pushcfunction(L, l_storage_gc);
		lua_setfield(L, -2, "__close");
	}
	lua_pop(L, 1);
	if (luaL_newmetatable(L, DHT_META)) {
		lua_newtable(L);
		luaL_setfuncs(L, dht_methods, 0);
		lua_setfield(L, -2, "__index");
		lua_pushcfunction(L, l_dht_gc);
		lua_setfield(L, -2, "__gc");
		lua_pushcfunction(L, l_dht_close);
		lua_setfield(L, -2, "__close");
	}
	lua_pop(L, 1);
	luaL_newlib(L, module_fns);
	luaL_newlib(L, storage_fns);
	lua_setfield(L, -2, "storage");
	lua_pushlightuserdata(L, (void *)&empty_list_key);
	lua_setfield(L, -2, "empty_list");
	push_errno(L);
	lua_setfield(L, -2, "errno");
	lua_pushstring(L, mbt_version());
	lua_setfield(L, -2, "version");
	add_wait_nodes(L);
	return 1;
}
