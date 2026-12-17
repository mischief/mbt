// SPDX-License-Identifier: ISC
#include <sys/queue.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#include "mbt/event.h"
#include "mbt/conn.h"
#include "mbt/utp.h"
#include "mbt/infohash.h"
#include "mbt/hex.h"
#include "mbt/torrent.h"
#include "mbt/peer.h"
#include "mbt/session.h"
#include "mbt/ratelimit.h"
#include "mbt/pcp.h"
#include "net.h"
#include "udp_mux.h"
#include "mbt/log.h"
#include "mbt/lsd.h"
#include "mbt/mse.h"
#include "mbt/sha1_compat.h"
#include "mbt/dht.h"
#include "mbt/metainfo.h"
#include "internal.h"
#include "mbt/magnet.h"
#include "mbt/tracker.h"
#include "mbt/state.h"
#include "mbt/peer_source.h"
#include "mbt/picker.h"
#include "mbt/storage.h"
#include "mbt/timers.h"
#include "backoff.h"
#include "version.h"
#include "cleanup.h"

#define TORRENT_FILE_MAX (64 * 1024 * 1024)

static int session_state_restore_cb(const struct mbt_state_entry *e, void *arg);
static void session_save(struct mbt_session *s, struct mbt_torrent *t);

/* --- Torrent list entry --- */

#include "mbt/peerdb.h"
#include "mbt/useful.h"
#include "banned.h"

struct mbt_ev_io;
struct mbt_ev_timer;
struct mbt_torrent;

struct session_torrent {
	struct mbt_session *session;
	uint64_t lsd_last;       /* time of our last LSD announce, 0 for never */
	struct mbt_torrent *torrent;
	struct mbt_infohash *ih;
	char *trackers[16];
	struct mbt_tracker_status tracker_status[16]; /* by index in trackers */
	int tracker_count;
	int tracker_answers;
	int stop_sent;       /* no more announces */
	uint32_t fallback_mask;  /* trackers[i] came from the fallback list */
	struct mbt_ev_timer *reannounce_timer;
	int announce_interval;
	uint64_t last_dht_lookup;   /* ms, session_now_ms */
	uint64_t last_dht_announce;
	uint64_t announce_lookup;   /* a lookup for the next announce started here */
	int dht_want;            /* DHT_WANT_ bits; nonzero while on a dht_queue */
	int dht_class;           /* DHT_Q_ index of that queue */
	int no_dht;              /* the session runs no DHT lookup for it */
	TAILQ_ENTRY(session_torrent) dht_entry;
	TAILQ_ENTRY(session_torrent) announce_entry;
	int announce_class;      /* ANNOUNCE_Q_ index while queued, -1 when not */
	int started_announced;   /* sent event=started on first announce */
	int started_acked;       /* a tracker answered event=started */
	int announce_settled;    /* this round has a reply, or a retry timer */
	struct mbt_backoff announce_backoff;
	int completed_announced; /* sent event=completed to tracker */
	int emergency_reannounce; /* fired one early reannounce due to dry peerdb */
	uint64_t last_save;      /* usec of the last state save */
	int save_pending;        /* a piece came after the last state save */
	STAILQ_ENTRY(session_torrent) next;
};

STAILQ_HEAD(session_torrent_list, session_torrent);

/* --- Pending connect --- */

struct pending_connect {
	struct mbt_session *session;
	struct mbt_torrent *torrent;
	struct mbt_ev_io *io;
	struct mbt_ev_timer *timeout;
	int fd;
	char addr[INET6_ADDRSTRLEN];
	uint16_t port;
	enum mbt_peer_source source;
	bool hairpin_probe;     /* a dial to our public address */
	STAILQ_ENTRY(pending_connect) next;
};

STAILQ_HEAD(pending_connect_list, pending_connect);

/* Does a dial to our public address come back to the LAN? */
enum hairpin { HAIRPIN_UNKNOWN, HAIRPIN_PROBING, HAIRPIN_YES, HAIRPIN_NO };

#define HAIRPIN_RETRY_SEC 1800
#define HAIRPIN_PROBE_SLACK_SEC 5

struct self_addr;
static struct self_addr *self_add(struct mbt_session *s, const char *addr);
static void self_set_public(struct self_addr *e, uint16_t port);
static int session_hairpin_state(struct mbt_session *s);
static void session_hairpin_result(struct mbt_session *s, const char *addr, bool ok);

/*
 * One of our addresses. A public one comes from PCP, from the API, or from
 * the BEP 10 "yourip" of peers at two IPs. Other hosts behind our NAT share
 * it. Without hairpin NAT, a dial to it fails, so after one failed dial the
 * session skips it for HAIRPIN_RETRY_SEC.
 */
struct self_addr {
	char addr[INET6_ADDRSTRLEN];
	time_t seen;
	char reporter[INET6_ADDRSTRLEN];  /* the first peer that said so */
	bool public;
	uint16_t port;                    /* our mapped port there, or 0 */
	enum hairpin hairpin;
	time_t until;                     /* end of a probe, or of HAIRPIN_NO */
};

/* Outgoing uTP connect: conn already established by utp stack,
 * eventcb fires when connected or on error. */
struct pending_utp_connect {
	struct mbt_session *session;
	struct mbt_torrent *torrent;
	struct mbt_conn    *conn;
	char                addr[INET6_ADDRSTRLEN];
	uint16_t            port;
	enum mbt_peer_source source;
	int                 holepunch; /* BEP 55 attempt: failure must not mark utp_cap NO */
	STAILQ_ENTRY(pending_utp_connect) next;
};

STAILQ_HEAD(pending_utp_connect_list, pending_utp_connect);

#define LISTEN_TRIES 8
/* A download looks up before a seed announces. */
enum { DHT_Q_DOWNLOAD, DHT_Q_SEED, DHT_Q_COUNT };
/* Torrents with no started announce yet go first. */
enum { ANNOUNCE_Q_NEW, ANNOUNCE_Q_AGAIN, ANNOUNCE_Q_COUNT };
#define ANNOUNCE_RATE 20

#define DHT_WANT_PEERS 1
#define DHT_WANT_ANNOUNCE 2
#define WEBSEED_NO_PEER_DELAY_MS 5000
#define WEBSEED_LOW_RATE_DELAY_MS 10000
#define WEBSEED_LOW_RATE (64 * 1024)
#define WEBSEED_MAX_REQUESTS 16

struct pending_utp_accept;
LIST_HEAD(pending_accept_list, pending_utp_accept);
struct pending_accept;
LIST_HEAD(pending_tcp_accept_list, pending_accept);

/* --- Session --- */

struct mbt_session {
	struct mbt_ev *ev;
	int own_ev; /* mbt_session_default made ev */

	struct mbt_storage *default_storage;
	const char *default_data_dir;
	const struct mbt_state_ops *state_ops;
	void *state_ctx;
	mbt_picker_fn picker;
	void *picker_ctx;

	uint16_t listen_port;
	int disable_tcp;
	int disable_utp;
	enum mbt_encryption encryption;
	mbt_http_range_fn http_range;
	mbt_http_range_cancel_fn http_range_cancel;
	void *http_range_arg;
	struct mbt_webseed_policy webseed;
	int webseed_max;
	int webseed_active;
	struct webseed_wait *webseed_wait; /* sets that wait for a request slot, oldest first */
	int webseed_nwait, webseed_wait_cap;
	uint64_t webseed_waits;  /* asks that found no slot */
	int stops_pending;
	int adding_fallbacks;
	int dht_no_bootstrap;
	int dht_no_torrents;
	int dht_session_lookups;   /* 0 = from the node */
	int dht_running;           /* lookups of ours in flight */
	uint64_t down_gone;       /* totals of removed torrents */
	uint64_t up_gone;
	struct mbt_source_bytes gone_by_source[MBT_SOURCE_COUNT];
	struct mbt_timers timers;
	int max_peers;
	int max_connections;
	uint64_t dials_capped;
	uint64_t accepts_capped;
	int max_pieces_per_peer;
	int min_peers_before_download;
	int reqq;
	int max_pipeline;
	struct mbt_utp_config utp_cfg;
	mbt_http_fn http;
	void *http_arg;
	void (*http_free)(void *arg);
	struct mbt_tracker_group *tracker_group;
	struct mbt_dht_config dht_cfg;
	uint8_t peer_id[20];

	struct mbt_session_callbacks cb;

	/* LSD */
	struct mbt_lsd *lsd;
	struct mbt_ev_io *lsd_io;

	/* DHT */
	struct mbt_dht *dht;

	/* PCP */
	struct mbt_pcp *pcp;
	struct mbt_pcp *pcp_udp;
	struct mbt_ev_timer *pcp_retry_timer;
	const char *pcp_gateway;
	int enable_pcp;
	int pcp_err;             /* -errno from the last gateway search, or 0 */
	char external_addr[INET6_ADDRSTRLEN]; /* our external IP from PCP, empty if unknown */
	uint16_t external_port;               /* our external TCP port from PCP, 0 if unknown */

	/*
	 * Our own addresses, to avoid dialing ourselves: a tracker, DHT or PEX
	 * hands us our own external address, and the connect then fails (no
	 * hairpin NAT) or loops back to us and is rejected on peer id. Learned
	 * from PCP, from peers' BEP 10 "yourip", and from rejected self
	 * connections. Advisory only: a stale or wrong entry can only make us
	 * skip one address on our own listen port.
	 */
#define SELF_ADDRS 8
	struct self_addr self_addrs[SELF_ADDRS];
	uint64_t same_nat_skipped;
	/* Listen socket (TCP) */
	struct mbt_listener listener;

	/* Shared UDP socket (mux) for uTP + DHT on the listen port */
	struct mbt_udp_mux *udp_mux;

	/* uTP context (UDP, same port as TCP listener) */
	struct mbt_utp_ctx *utp_ctx;

	/* Maintenance timer (refill peers from pool) */
	struct mbt_ev_timer *maintain_timer;

	/* LSD announcer timer (optional) */
	struct mbt_ev_timer *lsd_announce_timer;
	uint64_t lsd_last_send;  /* time of the last LSD packet, 0 for never */
	int lsd_cursor;          /* index in torrents where the next round starts, -1 for random */
	int lsd_soon;            /* timer is armed early for a new torrent */

	/* Torrents */
	struct session_torrent_list torrents;
	TAILQ_HEAD(dht_queue_head, session_torrent) dht_queue[DHT_Q_COUNT];
	LIST_HEAD(, dht_lookup_ctx) dht_lookups; /* in flight */
	LIST_HEAD(, announce_ctx) announces;    /* in flight, one per tracker */
	uint64_t lsd_announces;
	uint64_t lsd_peers;
	struct mbt_ev_timer *dht_pump;
	TAILQ_HEAD(announce_queue_head, session_torrent) announce_queue[ANNOUNCE_Q_COUNT];
	struct mbt_ev_timer *announce_pump;
	int announce_pump_armed;
	uint64_t announce_next;  /* earliest time of the next queued announce */
	int announce_rate;

	/* Pending outgoing connections */
	struct pending_connect_list pending;
	struct pending_utp_connect_list pending_utp;
	struct pending_accept_list pending_accepts; /* conns waiting for a BT handshake */
	struct pending_tcp_accept_list pending_tcp_accepts; /* sockets not yet identified */

	/* Rate limiting */
	struct mbt_ratelimit *upload_limit;
	struct mbt_ratelimit *download_limit;
};

/* --- Forward declarations --- */

static void session_pcp_start(struct mbt_session *s);
static void session_announces_free(struct mbt_session *s);
static void
session_pcp_retry_cb(struct mbt_ev_timer *timer, void *v)
{
	struct mbt_session *s = v;
	(void)timer;
	session_pcp_start(s);
}

static void session_reannounce_arm(struct mbt_session *s, struct session_torrent *st,
                                   uint64_t delay);

/* The port and address to announce: the PCP mapping when we have one. */
static uint16_t
session_announce_port(const struct mbt_session *s)
{
	return s->external_port ? s->external_port : s->listen_port;
}

static const char *
session_announce_ip(const struct mbt_session *s)
{
	return s->external_addr[0] ? s->external_addr : NULL;
}

/* Tell the trackers a new external address soon, but spread the load. */
static void
session_reannounce_all(struct mbt_session *s)
{
	struct session_torrent *st;
	uint64_t delay = 0;

	STAILQ_FOREACH(st, &s->torrents, next) {
		if (st->tracker_count == 0 || !st->started_announced || st->stop_sent)
			continue;
		session_reannounce_arm(s, st, delay);
		delay += 20000;
	}
}

static void
session_pcp_on_map(const char *addr, uint16_t port, uint32_t lifetime, void *arg)
{
	struct mbt_session *s = arg;
	(void)lifetime;
	mbt_log_info(MBT_LOG_SESSION, "PCP: external %s:%hu", addr, port);
	int changed = strcmp(s->external_addr, addr) != 0 || s->external_port != port;
	snprintf(s->external_addr, sizeof(s->external_addr), "%s", addr);
	s->external_port = port;
	self_set_public(self_add(s, addr), port);
	if (changed)
		session_reannounce_all(s);
	/* Success — cancel retry timer */
	if (s->pcp_retry_timer) {
		mbt_ev_timer_free(s->pcp_retry_timer);
		s->pcp_retry_timer = NULL;
	}
}

static void
session_pcp_start(struct mbt_session *s)
{
	if (!s->pcp) {
		int rv = mbt_pcp_new(&s->pcp, s->ev, s->pcp_gateway);
		s->pcp_err = rv < 0 ? rv : 0;
		if (rv < 0) {
			mbt_log_debug(MBT_LOG_SESSION, "PCP: no gateway (%s), retry in 30s",
			              strerror(-rv));
			if (!s->pcp_retry_timer)
				mbt_ev_timer_new(s->ev, &s->pcp_retry_timer,
				                 30 * 1000000ULL, session_pcp_retry_cb, s);
			else
				mbt_ev_timer_mod(s->pcp_retry_timer, 30 * 1000000ULL);
			return;
		}
	}
	mbt_pcp_map(s->pcp, 6 /* TCP */, s->listen_port, 300,
	            session_pcp_on_map, s);
}

static uint64_t
session_now_usec(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL + 1;
}

/* Never 0, so 0 can mean "not yet". */
static uint64_t
session_now_ms(void)
{
	return session_now_usec() / 1000 + 1;
}

/*
 * Time between LSD packets, in usec: five per interval, at most the one a
 * minute of BEP 14. It is not less than 200 ms, as for an lsd_interval
 * under 1 s in tests.
 */
#define LSD_TICK_MIN_US 200000ULL
#define LSD_TICK_MAX_US 60000000ULL

static uint64_t
session_lsd_tick(const struct mbt_session *s)
{
	uint64_t tick = (uint64_t)s->timers.lsd_interval_ms * 1000ULL / 5;

	if (tick < LSD_TICK_MIN_US)
		return LSD_TICK_MIN_US;
	return tick > LSD_TICK_MAX_US ? LSD_TICK_MAX_US : tick;
}

#define LSD_BATCH 32

/*
 * Send at most one packet. New torrents go first, then torrents whose
 * last announce is lsd_interval old, round-robin from lsd_cursor.
 */
static void
session_lsd_announce_cb(struct mbt_ev_timer *timer, void *v)
{
	struct mbt_session *s = v;
	struct session_torrent *st, *pick[LSD_BATCH];
	char hex[LSD_BATCH][MBT_MBT_INFOHASH_SHA1HEXLEN + 1];
	const char *hashes[LSD_BATCH];
	int pick_idx[LSD_BATCH];
	int n = 0, count = 0, i;
	uint64_t now = session_now_usec();
	uint64_t period = (uint64_t)s->timers.lsd_interval_ms * 1000ULL;

	s->lsd_soon = 0;
	if (!s->lsd || s->listen_port == 0)
		goto reschedule;

	STAILQ_FOREACH(st, &s->torrents, next)
		count++;
	if (count == 0)
		goto reschedule;
	/*
	 * Start at a random place, so nodes with the same torrents in the same
	 * order announce different ones. The list can also shrink below it.
	 */
	if (s->lsd_cursor < 0 || s->lsd_cursor >= count)
		s->lsd_cursor = (int)arc4random_uniform((uint32_t)count);

	/* New torrents, then due ones. Each walks from the cursor, then wraps. */
	for (int due = 0; due < 2; due++) {
		for (int pass = 0; pass < 2 && n < LSD_BATCH; pass++) {
			i = 0;
			STAILQ_FOREACH(st, &s->torrents, next) {
				int in_pass = pass == 0 ? i >= s->lsd_cursor : i < s->lsd_cursor;
				int want = due ? st->lsd_last != 0 && now - st->lsd_last >= period
				               : st->lsd_last == 0;

				if (n < LSD_BATCH && in_pass && want &&
				    !mbt_torrent_is_private(st->torrent)) {
					pick_idx[n] = i;
					pick[n++] = st;
				}
				i++;
			}
		}
	}
	if (n == 0)
		goto reschedule;

	for (i = 0; i < n; i++) {
		mbt_infohash_string(pick[i]->ih, hex[i], sizeof(hex[i]));
		hashes[i] = hex[i];
	}
	int sent = mbt_lsd_announce_multi(s->lsd, hashes, n, s->listen_port);
	if (sent <= 0)
		goto reschedule;
	s->lsd_last_send = now;
	for (i = 0; i < sent; i++) {
		pick[i]->lsd_last = now;
		s->lsd_cursor = pick_idx[i] + 1;
	}
	mbt_log_debug(MBT_LOG_LSD, "LSD announce: %d of %d torrents on port %hu",
	              sent, count, s->listen_port);

reschedule:
	mbt_ev_timer_mod(timer, session_lsd_tick(s));
}

/* A new torrent: send soon if the rate allows, so a burst of adds shares a packet. */
static void
session_lsd_wake(struct mbt_session *s)
{
	uint64_t tick = session_lsd_tick(s);
	uint64_t now = session_now_usec(), wait = tick < 1000000ULL ? tick : 1000000ULL;

	if (!s->lsd_announce_timer || s->lsd_soon)
		return;
	if (s->lsd_last_send && now - s->lsd_last_send < tick)
		return;
	mbt_ev_timer_mod(s->lsd_announce_timer, wait);
	s->lsd_soon = 1;
}

static void session_dht_request(struct mbt_session *s, struct session_torrent *st, int want);
static int session_at_cap(struct mbt_session *s);
static int session_conn_count(struct mbt_session *s);
static int session_webseed_nwaiting(const struct mbt_session *s);

/* The session runs DHT lookups for st. */
static int
session_dht_for(struct session_torrent *st)
{
	return !st->no_dht && !mbt_torrent_is_private(st->torrent);
}
static void session_dht_schedule(struct mbt_session *s);
static void session_dht_unqueue(struct mbt_session *s, struct session_torrent *st);
static void session_dht_close(struct mbt_session *s);

static void
session_maintain_cb(struct mbt_ev_timer *timer, void *v)
{
	struct mbt_session *s = v;
	struct session_torrent *st;
	/* Sockets left under max_connections for this pass. */
	int room = s->max_connections > 0 ? s->max_connections - session_conn_count(s) : INT_MAX;

	/* Another user of the node can hold the lookup slots. */
	session_dht_schedule(s);
	STAILQ_FOREACH(st, &s->torrents, next) {
		/* Refill peers from peerdb if below cap */
		int need_peers = 0;
		while (mbt_torrent_peer_count(st->torrent) +
		       mbt_peerdb_count(mbt_torrent_peerdb(st->torrent), MBT_PEERDB_CONNECTING) < s->max_peers &&
		       room > 0) {
			struct mbt_peer_entry *pe = mbt_peerdb_select(mbt_torrent_peerdb(st->torrent));
			if (!pe) {
				need_peers = 1;
				break;
			}
			pe->state = MBT_PEERDB_CONNECTING;
			mbt_session_add_peer(s, st->ih, pe->addr, pe->port, pe->source, pe->flags);
			room--;
		}

		/* Peerdb exhausted and no active peers — fire one early re-announce */
		if (need_peers && mbt_torrent_peer_count(st->torrent) == 0 &&
		    !mbt_torrent_complete(st->torrent) && st->reannounce_timer &&
		    !st->emergency_reannounce) {
			st->emergency_reannounce = 1;
			mbt_ev_timer_mod(st->reannounce_timer, 5 * 1000000ULL);
		}

		/* BEP 3: no event=completed for a torrent complete at start. */
		if (mbt_torrent_complete(st->torrent) && !st->completed_announced &&
		    mbt_torrent_bytes_downloaded(st->torrent) == 0 &&
		    mbt_torrent_webseed_bytes(st->torrent) == 0)
			st->completed_announced = 1;

		/* Announce event=completed once when torrent finishes */
		if (mbt_torrent_complete(st->torrent) && !st->completed_announced &&
		    st->tracker_count > 0 && !st->stop_sent) {
			st->completed_announced = 1;
			struct mbt_tracker_request treq = {
				.ev = s->ev, .ih = st->ih, .peer_id = s->peer_id,
				.group = s->tracker_group,
				.listen_port = session_announce_port(s), .ip = session_announce_ip(s),
				.left = 0,
				.event = MBT_TRACKER_EVENT_COMPLETED,
			};
			for (int i = 0; i < st->tracker_count; i++)
				mbt_tracker_announce(st->trackers[i], &treq, s->http, s->http_arg);
		}

		/* An incomplete torrent looks up peers on the DHT again. */
		if (s->dht && !mbt_torrent_complete(st->torrent) && session_dht_for(st)) {
			uint64_t now = session_now_ms();
			/* Look up again soon while few peers, else at dht_refresh. */
			uint64_t interval = (uint64_t)(mbt_torrent_peer_count(st->torrent) < 5 ?
			    s->timers.dht_retry_ms : s->timers.dht_refresh_ms);
			if (st->last_dht_lookup == 0 || now - st->last_dht_lookup >= interval)
				session_dht_request(s, st, DHT_WANT_PEERS);
		}

		/* DHT announce: tell the network we have this torrent (every 15 min) */
		if (s->dht && mbt_torrent_have_count(st->torrent) > 0 &&
		    session_dht_for(st)) {
			uint64_t now = session_now_ms();

			/* An announce needs fresh tokens, so it follows a lookup. */
			if ((st->last_dht_announce == 0 ||
			     now - st->last_dht_announce >= (uint64_t)s->timers.dht_refresh_ms) &&
			    st->announce_lookup == 0) {
				st->announce_lookup = now;
				session_dht_request(s, st, DHT_WANT_ANNOUNCE);
			}
		}
	}

	mbt_ev_timer_mod(timer, (uint64_t)s->timers.maintain_interval_ms * 1000ULL);
}

static void session_generate_peer_id(uint8_t *id);
static void pending_accept_mse(struct mbt_session *s, struct mbt_conn *conn,
                               const void *seed, size_t len);

/* The hash to dial a peer with: the v2 swarm hash for a peer found in that swarm. */
static struct mbt_infohash *
session_dial_ih(struct mbt_torrent *t, const char *addr, uint16_t port)
{
	struct mbt_peer_entry *pe = mbt_peerdb_find(mbt_torrent_peerdb(t), addr, port);
	struct mbt_infohash *v2 = torrent_swarm_v2(t);

	return pe && pe->v2 && v2 ? v2 : mbt_torrent_infohash(t);
}

/* Note a peer from a tracker or DHT reply for ih in the peerdb. */
static void
session_note_peer(struct session_torrent *st, struct mbt_infohash *ih, const char *addr,
                  uint16_t port, enum mbt_peer_source source)
{
	struct mbt_peer_entry *pe = mbt_peerdb_insert(mbt_torrent_peerdb(st->torrent), addr, port,
	                                              source);
	struct mbt_infohash *v2 = torrent_swarm_v2(st->torrent);

	if (pe && v2 && mbt_infohash_cmp(ih, v2) == 0)
		pe->v2 = 1;
}

/* Wrap a new outgoing conn in MSE if the policy calls for it. */
static int
session_wrap_dial(struct mbt_session *s, struct mbt_torrent *t, const char *addr,
                  uint16_t port, struct mbt_conn **conn)
{
	struct mbt_peer_entry *pe = mbt_peerdb_find(mbt_torrent_peerdb(t), addr, port);
	unsigned provide = MBT_MSE_RC4;
	struct mbt_conn *wrapped;
	int rv;

	if (s->encryption == MBT_ENCRYPTION_DISABLE)
		return 0;
	if (s->encryption == MBT_ENCRYPTION_PREFER) {
		if (pe && pe->mse_no)
			return 0;
		provide |= MBT_MSE_PLAINTEXT;
	}
	rv = mbt_mse_client(s->ev, *conn, session_dial_ih(t, addr, port)->hash_sha1, provide,
	                    &wrapped);
	if (rv < 0)
		return rv;
	*conn = wrapped;
	return 0;
}

/* --- Pending connect handler --- */

static void
pending_connect_mark_failed(struct pending_connect *pc)
{
	struct mbt_session *s = pc->session;
	struct session_torrent *st;

	if (pc->hairpin_probe)
		session_hairpin_result(s, pc->addr, false);
	STAILQ_FOREACH(st, &s->torrents, next) {
		if (st->torrent != pc->torrent)
			continue;
		struct mbt_peer_entry *pe = mbt_peerdb_find(
			mbt_torrent_peerdb(st->torrent), pc->addr, pc->port);
		if (pe) {
			pe->state = MBT_PEERDB_FAILED;
			pe->failures++;
		}
		break;
	}
}

static void
pending_connect_timeout(struct mbt_ev_timer *timer, void *v)
{
	struct pending_connect *pc = v;
	struct mbt_session *s = pc->session;
	(void)timer;

	mbt_log_debug(MBT_LOG_SESSION, "connect to %s:%hu timed out", pc->addr, pc->port);
	mbt_ev_io_free(pc->io);
	pc->io = NULL;
	mbt_ev_timer_free(pc->timeout);
	pc->timeout = NULL;
	close(pc->fd);
	pending_connect_mark_failed(pc);
	STAILQ_REMOVE(&s->pending, pc, pending_connect, next);
	free(pc);
}

static void
pending_connect_cb(struct mbt_ev_io *io, int fd, uint32_t events, void *v)
{
	struct pending_connect *pc = v;
	struct mbt_session *s = pc->session;
	socklen_t slen;
	int error, rv;
	struct mbt_conn *conn;

	(void)io;
	(void)fd;
	(void)events;

	slen = sizeof(error);
	rv = getsockopt(pc->fd, SOL_SOCKET, SO_ERROR, &error, &slen);
	if (rv < 0 || error != 0) {
		mbt_log_debug(MBT_LOG_SESSION, "connect to %s:%hu failed: %s",
		             pc->addr, pc->port, strerror(error ? error : errno));
		goto fail;
	}

	mbt_log_debug(MBT_LOG_SESSION, "connected to %s:%hu", pc->addr, pc->port);
	if (pc->hairpin_probe) {
		session_hairpin_result(s, pc->addr, true);
		pc->hairpin_probe = false;
	}

	/* Free connect watcher before creating conn (conn registers its own) */
	mbt_ev_io_free(pc->io);
	pc->io = NULL;

	/* Connection succeeded — create mbt_conn */
	rv = mbt_conn_new(s->ev, &conn, pc->fd, NULL, NULL, NULL);
	if (rv < 0) {
		mbt_log_warn(MBT_LOG_SESSION, "mbt_conn_new failed: %s", strerror(-rv));
		goto fail;
	}

	rv = session_wrap_dial(s, pc->torrent, pc->addr, pc->port, &conn);
	if (rv < 0) {
		mbt_conn_free(conn);
		pc->fd = -1;
		goto fail;
	}

	/* Hand to torrent — torrent takes ownership of conn */
	rv = torrent_add_peer_ih(pc->torrent, conn, pc->source,
	                         session_dial_ih(pc->torrent, pc->addr, pc->port));
	if (rv < 0) {
		mbt_conn_free(conn);
		pc->fd = -1;
		goto fail;
	}

	/* Clean up pending */
	if (pc->timeout)
		mbt_ev_timer_free(pc->timeout);
	STAILQ_REMOVE(&s->pending, pc, pending_connect, next);
	free(pc);
	return;

fail:
	if (pc->fd >= 0)
		close(pc->fd);
	if (pc->io)
		mbt_ev_io_free(pc->io);
	if (pc->timeout)
		mbt_ev_timer_free(pc->timeout);
	pending_connect_mark_failed(pc);
	STAILQ_REMOVE(&s->pending, pc, pending_connect, next);
	free(pc);
}

/* --- Outgoing uTP connect --- */

static void
pending_utp_connect_free(struct pending_utp_connect *pc, int close_conn)
{
	if (close_conn)
		mbt_conn_free(pc->conn);
	free(pc);
}

static void
pending_utp_connected(struct mbt_conn *c, void *v)
{
	/* readcb fires if data arrives before eventcb — ignore, peer layer handles it */
	(void)c; (void)v;
}

static void
pending_utp_connect_event(struct mbt_conn *c, int err, void *v)
{
	struct pending_utp_connect *pc = v;
	struct mbt_session *s = pc->session;
	(void)c;

	STAILQ_REMOVE(&s->pending_utp, pc, pending_utp_connect, next);

	if (err < 0 && pc->holepunch) {
		/* The far side's NAT/firewall never let our SYN through (or
		 * the target chose to ignore the connect). Nothing learned
		 * about uTP support; leave the peerdb entry alone. */
		mbt_log_debug(MBT_LOG_SESSION, "holepunch uTP connect to %s:%hu failed: %s",
		             pc->addr, pc->port, strerror(-err));
		pending_utp_connect_free(pc, 1);
		return;
	}

	if (err < 0) {
		mbt_log_debug(MBT_LOG_SESSION, "uTP connect to %s:%hu failed: %s (will try TCP)",
		             pc->addr, pc->port, strerror(-err));
		/* Speculative uTP attempt failed -- record uTP_NO so we never retry
		 * uTP for this peer, and requeue KNOWN so the maintainer re-dials it
		 * over TCP. */
		struct mbt_peer_entry *pe = mbt_peerdb_find(mbt_torrent_peerdb(pc->torrent),
		                                            pc->addr, pc->port);
		if (pe) {
			pe->utp_cap = MBT_UTP_NO;
			pe->state = MBT_PEERDB_KNOWN;
		}
		/* BEP 55: the peer may be behind a NAT or firewall that drops
		 * unsolicited SYNs. If a connected peer told us about it and
		 * both support holepunch, ask for an introduction (rate
		 * limited per target in torrent.c). */
		mbt_torrent_holepunch_rendezvous(pc->torrent, pc->addr, pc->port);
		pending_utp_connect_free(pc, 1);
		return;
	}

	mbt_log_debug(MBT_LOG_SESSION, "uTP connected to %s:%hu", pc->addr, pc->port);

	/* uTP works for this peer -- remember it. */
	{
		struct mbt_peer_entry *pe = mbt_peerdb_find(mbt_torrent_peerdb(pc->torrent),
		                                            pc->addr, pc->port);
		if (pe)
			pe->utp_cap = MBT_UTP_YES;
	}

	struct mbt_conn *conn = pc->conn;
	struct mbt_torrent *torrent = pc->torrent;
	enum mbt_peer_source source = pc->source;
	struct mbt_infohash *dial_ih = session_dial_ih(torrent, pc->addr, pc->port);
	int rv = session_wrap_dial(s, torrent, pc->addr, pc->port, &conn);

	free(pc); /* conn ownership passes to torrent */
	if (rv == 0)
		rv = torrent_add_peer_ih(torrent, conn, source, dial_ih);
	if (rv < 0)
		mbt_conn_free(conn);
}

/* --- Helpers --- */

static void
session_generate_peer_id(uint8_t *id)
{
	/* The version prefix, then 12 random bytes. */
	memcpy(id, MBT_PEER_ID_PREFIX, 8);
	arc4random_buf(id + 8, 12);
}

/* A hybrid torrent is in two swarms: the v1 hash and the BEP 52 v2 hash. */
static struct session_torrent *
session_find(struct mbt_session *s, struct mbt_infohash *ih)
{
	struct session_torrent *st;
	STAILQ_FOREACH(st, &s->torrents, next) {
		struct mbt_infohash *v2 = st->torrent ? torrent_swarm_v2(st->torrent) : NULL;

		if (mbt_infohash_cmp(st->ih, ih) == 0 || (v2 && mbt_infohash_cmp(v2, ih) == 0))
			return st;
	}
	return NULL;
}

/* The torrent and swarm hash that a handshake asks for. */
static struct session_torrent *
session_find_hash(struct mbt_session *s, const uint8_t hash[20], struct mbt_infohash **ih)
{
	struct session_torrent *st;
	STAILQ_FOREACH(st, &s->torrents, next) {
		struct mbt_infohash *v2 = st->torrent ? torrent_swarm_v2(st->torrent) : NULL;

		if (memcmp(st->ih->hash_sha1, hash, 20) == 0) {
			*ih = st->ih;
			return st;
		}
		if (v2 && memcmp(v2->hash_sha1, hash, 20) == 0) {
			*ih = v2;
			return st;
		}
	}
	return NULL;
}


/* --- Listen socket (async handshake) --- */

#define HANDSHAKE_SIZE 68

struct pending_accept {
	struct mbt_session *session;
	int fd;
	struct mbt_ev_io *io;
	struct sockaddr_storage addr;
	unsigned char hs[HANDSHAKE_SIZE];
	size_t hs_got;
	struct mbt_ev_timer *timeout;
	LIST_ENTRY(pending_accept) next;
};

static void
pending_accept_free(struct pending_accept *pa, int close_fd)
{
	LIST_REMOVE(pa, next);
	if (pa->timeout)
		mbt_ev_timer_free(pa->timeout);
	mbt_ev_io_free(pa->io);
	if (close_fd)
		close(pa->fd);
	free(pa);
}

static void
pending_accept_timeout(struct mbt_ev_timer *timer, void *v)
{
	struct pending_accept *pa = v;

	(void)timer;
	pending_accept_free(pa, 1);
}

static void
pending_accept_cb(struct mbt_ev_io *io, int fd, uint32_t events, void *v)
{
	struct pending_accept *pa = v;
	struct mbt_session *s = pa->session;
	(void)io; (void)fd; (void)events;

	ssize_t n = recv(pa->fd, pa->hs + pa->hs_got, HANDSHAKE_SIZE - pa->hs_got, 0);
	if (n <= 0) {
		pending_accept_free(pa, 1);
		return;
	}
	pa->hs_got += n;
	if (pa->hs_got < HANDSHAKE_SIZE)
		return;

	int plain = pa->hs[0] == 19 && memcmp(pa->hs + 1, "BitTorrent protocol", 19) == 0;

	if (plain ? s->encryption == MBT_ENCRYPTION_REQUIRE
	          : s->encryption == MBT_ENCRYPTION_DISABLE) {
		pending_accept_free(pa, 1);
		return;
	}
	if (!plain) {
		struct mbt_conn *mc;
		int sock = pa->fd;
		unsigned char hs[HANDSHAKE_SIZE];

		memcpy(hs, pa->hs, sizeof(hs));
		pending_accept_free(pa, 0);
		if (mbt_conn_new(s->ev, &mc, sock, NULL, NULL, NULL) < 0)
			close(sock);
		else
			pending_accept_mse(s, mc, hs, sizeof(hs));
		return;
	}

	uint8_t hash[20], ext[8], their_id[20];
	memcpy(ext, pa->hs + 20, 8);
	memcpy(hash, pa->hs + 28, 20);
	memcpy(their_id, pa->hs + 48, 20);

	/* Reject self-connections */
	if (memcmp(their_id, s->peer_id, MBT_PEER_ID_LEN) == 0) {
		char hex[MBT_PEER_ID_STRLEN + 1];
		mbt_hex_encode(s->peer_id, MBT_PEER_ID_LEN, hex, sizeof(hex));
		mbt_log_debug(MBT_LOG_SESSION, "self-connection rejected: peer_id=%s", hex);
		/* We dialed ourselves through a hairpinning NAT; the source is
		 * our external (or own) address. Remember it so the dialing side,
		 * which only sees us close, stops trying. */
		{
			char saddr[INET6_ADDRSTRLEN];
			uint16_t sport;
			mbt_sockaddr_split(&pa->addr, saddr, sizeof(saddr), &sport);
			mbt_session_note_self_addr(s, saddr);
		}
		pending_accept_free(pa, 1);
		return;
	}

	struct mbt_infohash *want = NULL;
	struct session_torrent *st = session_find_hash(s, hash, &want);
	if (!st) {
		pending_accept_free(pa, 1);
		return;
	}

	/* Duplicate peer_id: keep one of the two by the symmetric rule in
	 * mbt_torrent_resolve_duplicate (BEP 55 simultaneous opens). */
	if (!mbt_torrent_resolve_duplicate(st->torrent, NULL, their_id, 0)) {
		pending_accept_free(pa, 1);
		return;
	}

	/* Enforce peer limit */
	if (mbt_torrent_peer_count(st->torrent) >= s->max_peers) {
		pending_accept_free(pa, 1);
		return;
	}

	char paddr[INET6_ADDRSTRLEN];
	uint16_t pport;
	mbt_sockaddr_split(&pa->addr, paddr, sizeof(paddr), &pport);
	mbt_log_debug(MBT_LOG_SESSION, "incoming peer %s:%hu", paddr, pport);

	int cfd = pa->fd;

	pending_accept_free(pa, 0);

	struct mbt_conn *conn;
	int rv = mbt_conn_new(s->ev, &conn, cfd, NULL, NULL, NULL);
	if (rv < 0) { close(cfd); return; }

	rv = torrent_add_peer_incoming_ih(st->torrent, conn, ext, their_id, want);
	if (rv < 0)
		mbt_conn_free(conn);
}

/* --- uTP incoming (async BT handshake over uTP conn) --- */

struct pending_utp_accept {
	struct mbt_session *session;
	struct mbt_conn    *conn;
	unsigned char       hs[HANDSHAKE_SIZE];
	size_t              hs_got;
	int                 mse;     /* conn is an MSE conn */
	struct mbt_ev_timer *timeout;
	LIST_ENTRY(pending_utp_accept) next;
};

static void
pending_utp_accept_free(struct pending_utp_accept *pa, int close_conn)
{
	LIST_REMOVE(pa, next);
	if (pa->timeout)
		mbt_ev_timer_free(pa->timeout);
	if (close_conn)
		mbt_conn_free(pa->conn);
	free(pa);
}

static void
pending_utp_timeout(struct mbt_ev_timer *timer, void *v)
{
	(void)timer;
	pending_utp_accept_free(v, 1);
}

static uint64_t
session_accept_usec(const struct mbt_session *s)
{
	return (uint64_t)s->timers.accept_timeout_ms * 1000ULL;
}

/* MSE: find the torrent with SHA1("req2" + infohash) == hash. */
static int
session_mse_lookup(const uint8_t hash[20], uint8_t skey[20], void *arg)
{
	struct mbt_session *s = arg;
	struct session_torrent *st;

	STAILQ_FOREACH(st, &s->torrents, next) {
		struct mbt_infohash *ids[2] = {st->ih, torrent_swarm_v2(st->torrent)};

		for (int i = 0; i < 2 && ids[i]; i++) {
			uint8_t got[20];
			SHA1_CTX ctx;

			SHA1Init(&ctx);
			SHA1Update(&ctx, (const uint8_t *)"req2", 4);
			SHA1Update(&ctx, ids[i]->hash_sha1, 20);
			SHA1Final(got, &ctx);
			if (memcmp(got, hash, 20) == 0) {
				memcpy(skey, ids[i]->hash_sha1, 20);
				return 0;
			}
		}
	}
	return -ENOENT;
}

static int
session_accept_mse(struct mbt_session *s, struct mbt_conn *conn, const void *seed,
                   size_t len, struct mbt_conn **out)
{
	unsigned provide = MBT_MSE_RC4;

	if (s->encryption == MBT_ENCRYPTION_PREFER)
		provide |= MBT_MSE_PLAINTEXT;
	return mbt_mse_server(s->ev, conn, seed, len, session_mse_lookup, s, provide, out);
}

static void pending_utp_event(struct mbt_conn *c, int err, void *v);

static void
pending_utp_read(struct mbt_conn *c, void *v)
{
	struct pending_utp_accept *pa = v;
	struct mbt_session *s = pa->session;

	ssize_t n = mbt_conn_read(c, pa->hs + pa->hs_got,
	                          HANDSHAKE_SIZE - pa->hs_got);
	if (n <= 0)
		return;
	pa->hs_got += n;
	if (pa->hs_got < HANDSHAKE_SIZE)
		return;

	/* Validate BT handshake */
	int plain = pa->hs[0] == 19 && memcmp(pa->hs + 1, "BitTorrent protocol", 19) == 0;

	if (!pa->mse && !plain && s->encryption != MBT_ENCRYPTION_DISABLE) {
		struct mbt_conn *mc;

		if (session_accept_mse(s, pa->conn, pa->hs, pa->hs_got, &mc) < 0) {
			pending_utp_accept_free(pa, 1);
			return;
		}
		pa->conn = mc;
		pa->mse = 1;
		pa->hs_got = 0;
		mbt_conn_set_callbacks(mc, pending_utp_read, pending_utp_event, pa);
		return;
	}
	if (!plain || (!pa->mse && s->encryption == MBT_ENCRYPTION_REQUIRE)) {
		pending_utp_accept_free(pa, 1);
		return;
	}

	uint8_t ext[8], hash[20], their_id[20];
	memcpy(ext,      pa->hs + 20, 8);
	memcpy(hash,     pa->hs + 28, 20);
	memcpy(their_id, pa->hs + 48, 20);

	if (memcmp(their_id, s->peer_id, MBT_PEER_ID_LEN) == 0) {
		char saddr[INET6_ADDRSTRLEN];
		uint16_t sport;
		mbt_conn_peer_addr(pa->conn, saddr, sizeof(saddr), &sport);
		mbt_session_note_self_addr(s, saddr);
		pending_utp_accept_free(pa, 1);
		return;
	}

	struct mbt_infohash *want = NULL;
	struct session_torrent *st = session_find_hash(s, hash, &want);
	if (!st) {
		pending_utp_accept_free(pa, 1);
		return;
	}

	if (!mbt_torrent_resolve_duplicate(st->torrent, NULL, their_id, 0)) {
		pending_utp_accept_free(pa, 1);
		return;
	}

	if (mbt_torrent_peer_count(st->torrent) >= s->max_peers) {
		pending_utp_accept_free(pa, 1);
		return;
	}

	char paddr[INET6_ADDRSTRLEN];
	uint16_t pport;
	mbt_conn_peer_addr(pa->conn, paddr, sizeof(paddr), &pport);
	mbt_log_debug(MBT_LOG_SESSION, "incoming %s peer %s:%hu", mbt_conn_transport_name(pa->conn),
	             paddr, pport);

	struct mbt_conn *conn = pa->conn;
	pending_utp_accept_free(pa, 0); /* conn ownership transferred to torrent */

	int rv = torrent_add_peer_incoming_ih(st->torrent, conn, ext, their_id, want);
	if (rv < 0)
		mbt_conn_free(conn);
}

static void
pending_utp_event(struct mbt_conn *c, int err, void *v)
{
	struct pending_utp_accept *pa = v;
	(void)c; (void)err;
	pending_utp_accept_free(pa, 1);
}

/* Sockets for peers now: connected peers, dials and accepts. */
static int
session_conn_count(struct mbt_session *s)
{
	struct session_torrent *st;
	struct pending_connect *pc;
	struct pending_utp_connect *uc;
	struct pending_utp_accept *ua;
	struct pending_accept *ta;
	int n = 0;

	STAILQ_FOREACH(st, &s->torrents, next)
		n += mbt_torrent_peer_count(st->torrent);
	STAILQ_FOREACH(pc, &s->pending, next)
		n++;
	STAILQ_FOREACH(uc, &s->pending_utp, next)
		n++;
	LIST_FOREACH(ua, &s->pending_accepts, next)
		n++;
	LIST_FOREACH(ta, &s->pending_tcp_accepts, next)
		n++;
	return n;
}

/* The session holds max_connections sockets for peers. */
static int
session_at_cap(struct mbt_session *s)
{
	return s->max_connections > 0 && session_conn_count(s) >= s->max_connections;
}

static void
utp_accept_cb(struct mbt_utp_ctx *ctx, struct mbt_conn *conn,
              const struct sockaddr *addr, socklen_t addrlen, void *arg)
{
	struct mbt_session *s = arg;
	(void)ctx; (void)addr; (void)addrlen;

	if (session_at_cap(s)) {
		s->accepts_capped++;
		mbt_conn_free(conn);
		return;
	}
	struct pending_utp_accept *pa = calloc(1, sizeof(*pa));
	if (!pa) { mbt_conn_free(conn); return; }
	pa->session = s;
	pa->conn = conn;
	LIST_INSERT_HEAD(&s->pending_accepts, pa, next);
	if (mbt_ev_timer_new(s->ev, &pa->timeout, session_accept_usec(s), pending_utp_timeout, pa) < 0) {
		pa->timeout = NULL;
		pending_utp_accept_free(pa, 1);
		return;
	}

	mbt_conn_set_watermark(conn, 1);
	mbt_conn_set_callbacks(conn, pending_utp_read, pending_utp_event, pa);
}

/* conn sent bytes that are not a plaintext handshake. Takes ownership. */
static void
pending_accept_mse(struct mbt_session *s, struct mbt_conn *conn, const void *seed, size_t len)
{
	struct pending_utp_accept *pa = calloc(1, sizeof(*pa));
	struct mbt_conn *mc;

	if (!pa || session_accept_mse(s, conn, seed, len, &mc) < 0) {
		free(pa);
		mbt_conn_free(conn);
		return;
	}
	pa->session = s;
	pa->conn = mc;
	pa->mse = 1;
	LIST_INSERT_HEAD(&s->pending_accepts, pa, next);
	if (mbt_ev_timer_new(s->ev, &pa->timeout, session_accept_usec(s), pending_utp_timeout, pa) < 0) {
		pa->timeout = NULL;
		pending_utp_accept_free(pa, 1);
		return;
	}
	mbt_conn_set_watermark(mc, 1);
	mbt_conn_set_callbacks(mc, pending_utp_read, pending_utp_event, pa);
}

static void
listen_accept_cb(struct mbt_ev_io *io, int fd, uint32_t events, void *v)
{
	struct mbt_session *s = v;
	struct sockaddr_storage addr;
	socklen_t alen = sizeof(addr);
	int cfd;
	(void)io; (void)events;

	cfd = accept(fd, (struct sockaddr *)&addr, &alen);
	if (cfd < 0)
		return;
	fcntl(cfd, F_SETFD, FD_CLOEXEC);
	fcntl(cfd, F_SETFL, fcntl(cfd, F_GETFL) | O_NONBLOCK);

	if (session_at_cap(s)) {
		s->accepts_capped++;
		close(cfd);
		return;
	}
	struct pending_accept *pa = calloc(1, sizeof(*pa));
	if (!pa) { close(cfd); return; }
	pa->session = s;
	pa->fd = cfd;
	memcpy(&pa->addr, &addr, sizeof(pa->addr));

	int rv = mbt_ev_io_new(s->ev, &pa->io, cfd, MBT_EV_READ, pending_accept_cb, pa);
	if (rv < 0) { close(cfd); free(pa); return; }
	LIST_INSERT_HEAD(&s->pending_tcp_accepts, pa, next);
	if (mbt_ev_timer_new(s->ev, &pa->timeout, session_accept_usec(s), pending_accept_timeout, pa) < 0) {
		pa->timeout = NULL;
		pending_accept_free(pa, 1);
	}
}

/*
 * Lazily create the one shared UDP mux (uTP + DHT share it on the listen port).
 * Returns NULL on failure. After creation, s->listen_port reflects the bound
 * port (so an ephemeral port is resolved once and reused by both consumers).
 */
static int
session_open_mux(struct mbt_session *s)
{
	int rv;

	if (s->udp_mux)
		return 0;
	if ((rv = mbt_udp_mux_new(&s->udp_mux, s->ev, s->listen_port)) < 0) {
		s->udp_mux = NULL;
		return rv;
	}
	if (s->listen_port == 0)
		s->listen_port = mbt_udp_mux_port(s->udp_mux);
	return 0;
}

static struct mbt_udp_mux *
session_get_mux(struct mbt_session *s)
{
	int rv = session_open_mux(s);

	if (rv < 0)
		mbt_log_warn(MBT_LOG_SESSION, "udp mux bind failed: %s", strerror(-rv));
	return s->udp_mux;
}

/*
 * Bind TCP and, for uTP, UDP on one port. A fixed port that another socket
 * holds fails with EADDRINUSE. With no fixed port, a port that is free for
 * one protocol only gets another try.
 */
static int
session_listen(struct mbt_session *s)
{
	int any_port = s->listen_port == 0;

	for (int i = 0;; i++) {
		int rv = 0;

		if (!s->disable_tcp &&
		    (rv = mbt_listen_tcp(&s->listener, s->ev, s->listen_port, listen_accept_cb, s)) == 0)
			s->listen_port = s->listener.port;
		if (rv == 0 && !s->disable_utp)
			rv = session_open_mux(s);
		if (rv == 0)
			break;
		if (s->udp_mux)
			mbt_udp_mux_free(s->udp_mux);
		s->udp_mux = NULL;
		mbt_listener_close(&s->listener);
		if (!any_port || rv != -EADDRINUSE || i == LISTEN_TRIES - 1)
			return rv;
		s->listen_port = 0;
	}
	if (!s->disable_tcp)
		mbt_log_info(MBT_LOG_SESSION, "TCP listening on port %hu", s->listen_port);

	if (!s->disable_utp) {
		struct mbt_udp_mux *mux = s->udp_mux;
		if (!mux) {
			s->utp_ctx = NULL;
		} else {
			struct mbt_utp_config ucfg = s->utp_cfg;
			int rv;

			ucfg.ev = s->ev;
			ucfg.accept_cb = utp_accept_cb;
			ucfg.accept_arg = s;
			rv = mbt_utp_ctx_new_mux(&s->utp_ctx, &ucfg, mux);
			if (rv < 0) {
				mbt_log_warn(MBT_LOG_SESSION, "uTP init failed: %s", strerror(-rv));
				s->utp_ctx = NULL;
			} else {
				mbt_log_info(MBT_LOG_SESSION, "uTP listening on port %hu",
				             mbt_utp_ctx_port(s->utp_ctx));
			}
		}
	}

	return 0;
}

/* --- Public API --- */

/* A failed mbt_session_new takes nothing: the caller still owns the http client. */
static void
session_new_fail(struct mbt_session *s)
{
	s->http_free = NULL;
	mbt_session_free(s);
}

int
mbt_session_new(struct mbt_session **out, struct mbt_session_config *cfg)
{
	ASSERT_RETURN(out, -EINVAL);
	ASSERT_RETURN(cfg, -EINVAL);
	ASSERT_RETURN(cfg->ev, -EINVAL);
	struct mbt_session *s;

	s = calloc(1, sizeof(*s));
	if (!s)
		return -ENOMEM;
	/* No listener yet: fd 0 is not ours to close. */
	s->listener.fd4 = s->listener.fd6 = -1;

	/* A bad uTP config fails here, before any part of the session exists. */
	if (cfg->utp.stall_timeout_ms < 0 || cfg->utp.connect_timeout_ms < 0 ||
	    (cfg->utp.window_pkts != 0 &&
	    (cfg->utp.window_pkts < 8 || cfg->utp.window_pkts > 1024))) {
		mbt_log_warn(MBT_LOG_SESSION,
		    "invalid utp config: window_pkts=%u (must be 0 or 8..1024), "
		    "stall_timeout_ms=%d, connect_timeout_ms=%d", cfg->utp.window_pkts,
		    cfg->utp.stall_timeout_ms, cfg->utp.connect_timeout_ms);
		free(s);
		return -EINVAL;
	}
	if (cfg->dht_session_lookups < 0) {
		free(s);
		return -EINVAL;
	}

	s->ev = cfg->ev;
	s->default_storage = mbt_storage_ref(cfg->default_storage);
	s->default_data_dir = cfg->default_data_dir;
	s->state_ops = cfg->state_ops;
	s->state_ctx = cfg->state_ctx;
	s->picker = cfg->picker;
	s->picker_ctx = cfg->picker_ctx;
	s->listen_port = cfg->listen_port;
	s->disable_tcp = cfg->disable_tcp;
	s->disable_utp = cfg->disable_utp;
	s->encryption = cfg->encryption;
	s->timers = cfg->timers;
	if (cfg->upload_rate)
		mbt_ratelimit_new(&s->upload_limit, cfg->upload_rate, 0);
	if (cfg->download_rate)
		mbt_ratelimit_new(&s->download_limit, cfg->download_rate, 0);
	/* Apply defaults for zero values */
	if (!s->timers.maintain_interval_ms) s->timers.maintain_interval_ms = 5000;
	if (!s->timers.choke_interval_ms) s->timers.choke_interval_ms = 10000;
	if (!s->timers.pex_interval_ms) s->timers.pex_interval_ms = 60000;
	if (!s->timers.request_timeout_ms) s->timers.request_timeout_ms = 15000;
	if (!s->timers.keepalive_interval_ms) s->timers.keepalive_interval_ms = 120000;
	if (!s->timers.snub_timeout_ms) s->timers.snub_timeout_ms = 60000;
	if (!s->timers.dht_refresh_ms) s->timers.dht_refresh_ms = 900000;
	if (!s->timers.lsd_interval_ms) s->timers.lsd_interval_ms = 300000;
	if (!s->timers.tracker_interval_ms) s->timers.tracker_interval_ms = 1800000;
	if (!s->timers.connect_timeout_ms) s->timers.connect_timeout_ms = 10000;
	if (!s->timers.accept_timeout_ms) s->timers.accept_timeout_ms = 30000;
	if (!s->timers.announce_retry_ms) s->timers.announce_retry_ms = 5000;
	if (!s->timers.dht_retry_ms) s->timers.dht_retry_ms = 10000;
	if (!s->timers.tracker_min_interval_ms) s->timers.tracker_min_interval_ms = 5000;
	s->max_peers = cfg->max_peers ? cfg->max_peers : 30;
	s->max_connections = cfg->max_connections > 0 ? cfg->max_connections : 0;
	s->max_pieces_per_peer = cfg->max_pieces_per_peer ? cfg->max_pieces_per_peer : 4;
	s->min_peers_before_download = cfg->min_peers_before_download;
	s->reqq = cfg->reqq ? cfg->reqq : 500;
	s->max_pipeline = cfg->max_pipeline;
	s->utp_cfg = cfg->utp;
	s->http = cfg->http;
	if (cfg->http_range && cfg->http_range_cancel) {
		s->http_range = cfg->http_range;
		s->http_range_cancel = cfg->http_range_cancel;
		s->http_range_arg = cfg->http_range_arg;
	}
	s->webseed = cfg->webseed;
	if (s->webseed.mode == MBT_WEBSEED_DEFAULT) {
		s->webseed.mode = MBT_WEBSEED_FALLBACK;
		s->webseed.no_peer_delay_ms = WEBSEED_NO_PEER_DELAY_MS;
		s->webseed.low_rate_delay_ms = WEBSEED_LOW_RATE_DELAY_MS;
		s->webseed.low_rate = WEBSEED_LOW_RATE;
	}
	s->webseed_max = cfg->webseed_max_requests ? cfg->webseed_max_requests : WEBSEED_MAX_REQUESTS;
	s->http_arg = cfg->http_arg;
	s->http_free = cfg->http_free;
	s->dht_cfg = cfg->dht;
	/* The caller can free the state after this call. A later enable_dht reads it. */
	s->dht_cfg.state = NULL;
	s->dht_cfg.state_len = 0;
	s->dht_no_bootstrap = cfg->dht_no_bootstrap;
	s->dht_no_torrents = cfg->dht_no_torrents;
	s->dht_session_lookups = cfg->dht_session_lookups;

	STAILQ_INIT(&s->torrents);
	s->lsd_cursor = -1;
	LIST_INIT(&s->dht_lookups);
	LIST_INIT(&s->announces);
	for (int i = 0; i < DHT_Q_COUNT; i++)
		TAILQ_INIT(&s->dht_queue[i]);
	for (int i = 0; i < ANNOUNCE_Q_COUNT; i++)
		TAILQ_INIT(&s->announce_queue[i]);
	s->announce_rate = cfg->announce_rate > 0 ? cfg->announce_rate : ANNOUNCE_RATE;
	STAILQ_INIT(&s->pending);
	STAILQ_INIT(&s->pending_utp);
	LIST_INIT(&s->pending_accepts);
	LIST_INIT(&s->pending_tcp_accepts);
	if (cfg->dht.state && cfg->dht.state_len > 0) {
		void *state = malloc(cfg->dht.state_len);

		if (!state) {
			session_new_fail(s);
			return -ENOMEM;
		}
		memcpy(state, cfg->dht.state, cfg->dht.state_len);
		s->dht_cfg.state = state;
		s->dht_cfg.state_len = cfg->dht.state_len;
	}

	session_generate_peer_id(s->peer_id);
	{
		char hex[41];
		mbt_hex_encode(s->peer_id, 20, hex, sizeof(hex));
		mbt_log_debug(MBT_LOG_SESSION, "our peer_id: %s", hex);
	}

	/* Maintenance timer: refill peers from pool every 5s */
	mbt_ev_timer_new(s->ev, &s->maintain_timer, (uint64_t)s->timers.maintain_interval_ms * 1000ULL, session_maintain_cb, s);

	/* Listen socket for incoming peers */
	int lrv = session_listen(s);
	if (lrv < 0) {
		mbt_log_warn(MBT_LOG_SESSION, "listen on port %hu: %s", s->listen_port, strerror(-lrv));
		session_new_fail(s);
		return lrv;
	}

	/* LSD announcer: multicast our infohashes every 5 min */
	if (cfg->mbt_lsd_announce && s->lsd && s->listen_port > 0)
		mbt_ev_timer_new(s->ev, &s->lsd_announce_timer, 15 * 1000000ULL,
		                 session_lsd_announce_cb, s);

	/* PCP port mapping */
	if (cfg->enable_pcp && s->listen_port > 0) {
		s->enable_pcp = 1;
		s->pcp_gateway = cfg->pcp_gateway;
		session_pcp_start(s);
	}

	if (mbt_tracker_group_new(&s->tracker_group) < 0) {
		mbt_session_free(s);
		return -ENOMEM;
	}
	/* One source port for all UDP trackers: the one that PCP maps. */
	if (session_get_mux(s))
		mbt_tracker_group_set_mux(s->tracker_group, s->udp_mux);

	/* Restore persisted torrents */
	if (s->state_ops && s->state_ops->enumerate) {
		s->state_ops->enumerate(s->state_ctx,
		    session_state_restore_cb, s);
	}

	*out = s;
	return 0;
}

void
mbt_session_free(struct mbt_session *s)
{
	if (!s)
		return;

	/* Pending announces report to s. */
	if (s->http_free) {
		s->http_free(s->http_arg);
		s->http_range = NULL;
	}
	mbt_tracker_group_free(s->tracker_group);
	session_announces_free(s);

	mbt_listener_close(&s->listener);
	if (s->lsd_announce_timer)
		mbt_ev_timer_free(s->lsd_announce_timer);
	if (s->lsd_io)
		mbt_ev_io_free(s->lsd_io);
	if (s->lsd)
		mbt_lsd_freep(&s->lsd);
	if (s->dht)
		session_dht_close(s);
	if (s->pcp_retry_timer)
		mbt_ev_timer_free(s->pcp_retry_timer);
	if (s->pcp)
		mbt_pcp_free(s->pcp);
	if (s->pcp_udp)
		mbt_pcp_free(s->pcp_udp);

	/* Free pending connects */
	struct pending_connect *pc;
	while ((pc = STAILQ_FIRST(&s->pending))) {
		STAILQ_REMOVE_HEAD(&s->pending, next);
		mbt_ev_io_free(pc->io);
		close(pc->fd);
		free(pc);
	}
	struct pending_utp_connect *puc;
	while ((puc = STAILQ_FIRST(&s->pending_utp))) {
		STAILQ_REMOVE_HEAD(&s->pending_utp, next);
		pending_utp_connect_free(puc, 1);
	}

	struct pending_utp_accept *pua;
	while ((pua = LIST_FIRST(&s->pending_accepts)))
		pending_utp_accept_free(pua, 1);

	struct pending_accept *pta;
	while ((pta = LIST_FIRST(&s->pending_tcp_accepts)))
		pending_accept_free(pta, 1);

	/* Free torrents before utp_ctx: peers hold uTP conns; peer_free calls
	 * conn_free which transitions them to FIN_SENT (removing from ctx).
	 * Then utp_ctx_free sweeps any remaining sockets cleanly. */
	struct session_torrent *st;
	if (s->dht_pump) {
		mbt_ev_timer_free(s->dht_pump);
		s->dht_pump = NULL;
	}
	if (s->announce_pump) {
		mbt_ev_timer_free(s->announce_pump);
		s->announce_pump = NULL;
	}
	while ((st = STAILQ_FIRST(&s->torrents))) {
		if (st->save_pending)
			session_save(s, st->torrent);
		STAILQ_REMOVE_HEAD(&s->torrents, next);
		session_dht_unqueue(s, st);
		mbt_torrent_free(st->torrent);
		mbt_infohash_unref(st->ih);
		if (st->reannounce_timer)
			mbt_ev_timer_free(st->reannounce_timer);
		for (int i = 0; i < st->tracker_count; i++)
			free(st->trackers[i]);
		free(st);
	}

	if (s->maintain_timer)
		mbt_ev_timer_free(s->maintain_timer);

	/* uTP ctx freed after torrents so peer conn_free runs first */
	if (s->utp_ctx)
		mbt_utp_ctx_free(s->utp_ctx);

	/* Both uTP and DHT have detached from the shared mux by now; free it. */
	if (s->udp_mux)
		mbt_udp_mux_free(s->udp_mux);

	mbt_ratelimit_free(s->upload_limit);
	mbt_ratelimit_free(s->download_limit);
	mbt_storage_unref(s->default_storage);
	if (s->state_ops && s->state_ops->close)
		s->state_ops->close(s->state_ctx);
	free((void *)s->dht_cfg.state);
	free(s->webseed_wait);
	if (s->own_ev)
		mbt_ev_destroy(s->ev);
	free(s);
}

int
mbt_session_default(struct mbt_session **out, const char *path)
{
	ASSERT_RETURN(out, -EINVAL);
	ASSERT_RETURN(path, -EINVAL);
	struct mbt_ev *ev;
	int rv;

	rv = mbt_ev_new_default(&ev);
	if (rv < 0)
		return rv;

	struct mbt_session_config cfg = {
		.ev = ev,
		.default_storage = mbt_storage_file_new(path),
		.default_data_dir = path,
		.listen_port = 6881,
	};

	rv = mbt_session_new(out, &cfg);
	mbt_storage_unref(cfg.default_storage);
	if (rv < 0) {
		mbt_ev_destroy(ev);
		return rv;
	}
	(*out)->own_ev = 1;
	return 0;
}

int
mbt_session_run(struct mbt_session *s)
{
	return mbt_ev_run(s->ev);
}

void
mbt_session_stop(struct mbt_session *s)
{
	mbt_ev_stop(s->ev);
}

int
mbt_session_set_callbacks(struct mbt_session *s, struct mbt_session_callbacks *cb)
{
	s->cb = *cb;
	return 0;
}

/* --- LSD --- */

static void
session_lsd_io_cb(struct mbt_ev_io *io, int fd, uint32_t events, void *v)
{
	struct mbt_session *s = v;
	int rv;
	__attribute__((cleanup(mbt_lsd_frame_freep))) struct mbt_lsd_frame *frame = NULL;
	__attribute__((cleanup(mbt_lsd_frame_info_freep))) struct mbt_lsd_frame_info *info = NULL;
	struct mbt_infohash *ih;

	(void)io;
	(void)fd;
	(void)events;

	rv = mbt_lsd_recv(s->lsd, &frame);
	if (rv < 0)
		return;

	rv = mbt_lsd_frame_parse(frame, &info);
	if (rv < 0)
		return;

	mbt_log_debug(MBT_LOG_LSD, "LSD received from %s:%hu", info->remote, info->port);

	/* Ignore our own announcements (cookie match) */
	if (info->cookie && s->lsd && strcmp(info->cookie, s->lsd->cookie) == 0) {
		mbt_log_debug(MBT_LOG_LSD, "LSD self-filter: cookie=%s", info->cookie);
		return;
	}
	mbt_log_debug(MBT_LOG_LSD, "LSD cookie: ours=%s theirs=%s",
	              s->lsd ? s->lsd->cookie : "(null)",
	              info->cookie ? info->cookie : "(null)");

	s->lsd_announces++;
	STAILQ_FOREACH(ih, &info->infohashes, next) {
		struct session_torrent *st = session_find(s, ih);

		if (st)
			s->lsd_peers++;

		if (s->cb.on_lsd_announce) {
			if (s->cb.on_lsd_announce(s, ih, info->remote, info->port, s->cb.arg)) {
				if (!st) {
					mbt_session_add_infohash(s, ih, NULL, NULL);
					st = session_find(s, ih);
				}
				if (st)
					mbt_peerdb_insert(mbt_torrent_peerdb(st->torrent), info->remote, info->port, MBT_SOURCE_LSD);
				mbt_session_add_peer(s, ih, info->remote, info->port, MBT_SOURCE_LSD, 0);
			}
		} else {
			if (st) {
				mbt_log_debug(MBT_LOG_LSD, "LSD peer %s:%hu for known torrent", info->remote, info->port);
				mbt_peerdb_insert(mbt_torrent_peerdb(st->torrent), info->remote, info->port, MBT_SOURCE_LSD);
				mbt_session_add_peer(s, ih, info->remote, info->port, MBT_SOURCE_LSD, 0);
			}
		}
	}
}

int
mbt_session_enable_lsd(struct mbt_session *s)
{
	int rv;

	if (s->lsd)
		return 0;

	rv = mbt_lsd_init(&s->lsd, O_NONBLOCK);
	if (rv < 0)
		return rv;

	rv = mbt_ev_io_new(s->ev, &s->lsd_io, s->lsd->fd, MBT_EV_READ,
	                   session_lsd_io_cb, s);
	if (rv < 0) {
		mbt_lsd_freep(&s->lsd);
		return rv;
	}

	/* Start announce timer if we have a listen port */
	if (!s->lsd_announce_timer && s->listen_port > 0)
		mbt_ev_timer_new(s->ev, &s->lsd_announce_timer, 15 * 1000000ULL,
		                 session_lsd_announce_cb, s);

	return 0;
}

void
mbt_session_disable_lsd(struct mbt_session *s)
{
	if (s->lsd_io) { mbt_ev_io_free(s->lsd_io); s->lsd_io = NULL; }
	if (s->lsd) { mbt_lsd_freep(&s->lsd); s->lsd = NULL; }
	if (s->lsd_announce_timer) { mbt_ev_timer_free(s->lsd_announce_timer); s->lsd_announce_timer = NULL; }
	s->lsd_soon = 0;
}

/* --- DHT --- */

struct dht_lookup_ctx {
	struct mbt_session *session;
	struct mbt_infohash *ih;
	int announce;
	LIST_ENTRY(dht_lookup_ctx) entry;
};

static void
dht_peers_cb(const char *addr, uint16_t port, void *arg)
{
	struct dht_lookup_ctx *ctx = arg;
	struct session_torrent *st = session_find(ctx->session, ctx->ih);
	if (st)
		session_note_peer(st, ctx->ih, addr, port, MBT_SOURCE_DHT);
}

static void
dht_done_cb(int err, int peers, int announced, void *arg)
{
	struct dht_lookup_ctx *ctx = arg;
	struct mbt_session *s = ctx->session;

	(void)peers;
	s->dht_running--;
	LIST_REMOVE(ctx, entry);
	if (ctx->announce && err != -ECANCELED) {
		struct session_torrent *st = session_find(s, ctx->ih);

		if (st) {
			st->announce_lookup = 0;
			if (announced > 0)
				st->last_dht_announce = session_now_ms();
		}
	}
	mbt_infohash_unref(ctx->ih);
	free(ctx);
	/* -ECANCELED: the node is being freed. */
	if (err != -ECANCELED)
		session_dht_schedule(s);
}

static void
session_dht_close(struct mbt_session *s)
{
	struct dht_lookup_ctx *ctx;

	mbt_dht_free(s->dht);
	s->dht = NULL;
	s->dht_running = 0;
	while ((ctx = LIST_FIRST(&s->dht_lookups)) != NULL) {
		LIST_REMOVE(ctx, entry);
		mbt_infohash_unref(ctx->ih);
		free(ctx);
	}
}

static int
session_dht_start(struct mbt_session *s, struct mbt_infohash *ih, int announce, int background)
{
	struct dht_lookup_ctx *ctx = malloc(sizeof(*ctx));
	struct mbt_dht_find_opts opts = {.port = s->listen_port};
	int rv;

	if (!ctx)
		return -ENOMEM;
	ctx->session = s;
	ctx->ih = mbt_infohash_ref(ih);
	ctx->announce = announce;
	LIST_INSERT_HEAD(&s->dht_lookups, ctx, entry);
	s->dht_running++;
	if (announce)
		opts.flags |= MBT_DHT_ANNOUNCE;
	if (background)
		opts.flags |= MBT_DHT_BACKGROUND;
	if ((rv = mbt_dht_find_peers(s->dht, ih, &opts, dht_peers_cb, dht_done_cb, ctx, NULL)) < 0) {
		s->dht_running--;
		LIST_REMOVE(ctx, entry);
		mbt_infohash_unref(ctx->ih);
		free(ctx);
	}
	return rv;
}

/* A torrent can finish while it waits, and a verify can show a full torrent. */
static struct session_torrent *
session_dht_next(struct mbt_session *s)
{
	struct session_torrent *st;

	while ((st = TAILQ_FIRST(&s->dht_queue[DHT_Q_DOWNLOAD])) != NULL) {
		if (!mbt_torrent_complete(st->torrent))
			return st;
		TAILQ_REMOVE(&s->dht_queue[DHT_Q_DOWNLOAD], st, dht_entry);
		TAILQ_INSERT_TAIL(&s->dht_queue[DHT_Q_SEED], st, dht_entry);
		st->dht_class = DHT_Q_SEED;
	}
	return TAILQ_FIRST(&s->dht_queue[DHT_Q_SEED]);
}

#define DHT_SESSION_LOOKUPS 6

static int
session_dht_share(struct mbt_session *s)
{
	return s->dht_session_lookups > 0 ? s->dht_session_lookups : DHT_SESSION_LOOKUPS;
}

/* Start queued lookups. The node has a few slots, and a session can hold many torrents. */
static void
session_dht_pump_cb(struct mbt_ev_timer *timer, void *v)
{
	struct mbt_session *s = v;
	struct session_torrent *st;

	/* dht_done_cb starts the pump again. */
	while (s->dht && s->dht_running < session_dht_share(s) &&
	       (st = session_dht_next(s)) != NULL) {
		int announce = (st->dht_want & DHT_WANT_ANNOUNCE) != 0;
		int rv = session_dht_start(s, st->ih, announce, st->dht_class == DHT_Q_SEED);
		struct mbt_infohash *v2 = torrent_swarm_v2(st->torrent);

		if (rv >= 0 && v2)
			session_dht_start(s, v2, announce, st->dht_class == DHT_Q_SEED);

		TAILQ_REMOVE(&s->dht_queue[st->dht_class], st, dht_entry);
		st->dht_want = 0;
		if (rv < 0 && announce)
			st->announce_lookup = 0;
	}
}

/* A lookup finishes in its own callback, so the slot is free on the next pass. */
static void
session_dht_schedule(struct mbt_session *s)
{
	if (TAILQ_EMPTY(&s->dht_queue[DHT_Q_DOWNLOAD]) && TAILQ_EMPTY(&s->dht_queue[DHT_Q_SEED]))
		return;
	if (s->dht_pump)
		mbt_ev_timer_mod(s->dht_pump, 0);
	else if (mbt_ev_timer_new(s->ev, &s->dht_pump, 0, session_dht_pump_cb, s) < 0)
		s->dht_pump = NULL;
}

static void
session_dht_request(struct mbt_session *s, struct session_torrent *st, int want)
{
	if (!s->dht)
		return;
	if (!st->dht_want) {
		st->dht_class = mbt_torrent_complete(st->torrent) ? DHT_Q_SEED : DHT_Q_DOWNLOAD;
		TAILQ_INSERT_TAIL(&s->dht_queue[st->dht_class], st, dht_entry);
	}
	st->dht_want |= want;
	if (want & DHT_WANT_PEERS)
		st->last_dht_lookup = session_now_ms();
	session_dht_schedule(s);
}

static void
session_dht_unqueue(struct mbt_session *s, struct session_torrent *st)
{
	if (st->dht_want)
		TAILQ_REMOVE(&s->dht_queue[st->dht_class], st, dht_entry);
	st->dht_want = 0;
}

static void
session_add_by_source(struct mbt_source_bytes *sum, struct mbt_torrent *t)
{
	struct mbt_source_bytes b[MBT_SOURCE_COUNT];

	mbt_torrent_bytes_by_source(t, b);
	for (int i = 0; i < MBT_SOURCE_COUNT; i++) {
		sum[i].downloaded += b[i].downloaded;
		sum[i].uploaded += b[i].uploaded;
	}
}

void
mbt_session_bytes_by_source(struct mbt_session *s, struct mbt_source_bytes *out)
{
	struct session_torrent *st;

	memcpy(out, s->gone_by_source, sizeof(s->gone_by_source));
	STAILQ_FOREACH(st, &s->torrents, next)
		session_add_by_source(out, st->torrent);
}

uint64_t
mbt_session_bytes_downloaded(struct mbt_session *s)
{
	uint64_t total = s->down_gone;
	struct session_torrent *st;

	STAILQ_FOREACH(st, &s->torrents, next)
		total += mbt_torrent_bytes_downloaded(st->torrent);
	return total;
}

uint64_t
mbt_session_bytes_uploaded(struct mbt_session *s)
{
	uint64_t total = s->up_gone;
	struct session_torrent *st;

	STAILQ_FOREACH(st, &s->torrents, next)
		total += mbt_torrent_bytes_uploaded(st->torrent);
	return total;
}

/* Several routers: one can be down, and each knows other parts of the DHT. */
static const struct {
	const char *host;
	uint16_t port;
} dht_routers[] = {
	{"router.bittorrent.com", 6881},
	{"router.utorrent.com", 6881},
	{"dht.libtorrent.org", 25401},
	{"dht.transmissionbt.com", 6881},
};

int
mbt_session_enable_dht(struct mbt_session *s)
{
	if (s->dht)
		return 0;

	struct mbt_udp_mux *mux = session_get_mux(s);
	if (!mux)
		return -EADDRINUSE;
	struct mbt_dht_config dht_cfg = s->dht_cfg;

	dht_cfg.ev = s->ev;
	dht_cfg.port = s->listen_port ? s->listen_port : 6881;
	int rv = mbt_dht_new_mux(&s->dht, &dht_cfg, mux);
	if (rv < 0)
		return rv;

	/* Default bootstrap nodes. The last call also starts the peer lookups. */
	if (!s->dht_no_bootstrap) {
		size_t n = sizeof(dht_routers) / sizeof(dht_routers[0]);

		for (size_t i = 0; i + 1 < n; i++)
			(void)mbt_dht_bootstrap(s->dht, dht_routers[i].host, dht_routers[i].port);
		mbt_session_dht_bootstrap(s, dht_routers[n - 1].host, dht_routers[n - 1].port);
	}

	/* Map UDP port if PCP is active */
	if (s->pcp_udp)
		; /* already mapped */
	else if (s->enable_pcp) {
		mbt_pcp_new(&s->pcp_udp, s->ev, s->pcp_gateway);
		if (s->pcp_udp)
			mbt_pcp_map(s->pcp_udp, 17 /* UDP */, s->listen_port, 300, NULL, NULL);
	}

	return 0;
}

int
mbt_session_enable_dht_local(struct mbt_session *s)
{
	if (s->dht)
		return 0;

	struct mbt_udp_mux *mux = session_get_mux(s);
	if (!mux)
		return -EADDRINUSE;
	struct mbt_dht_config dht_cfg = s->dht_cfg;

	dht_cfg.ev = s->ev;
	dht_cfg.port = s->listen_port ? s->listen_port : 6881;
	int rv = mbt_dht_new_mux(&s->dht, &dht_cfg, mux);
	if (rv < 0)
		return rv;

	/* No bootstrap — relies on PORT messages from peers */
	return 0;
}
void
mbt_session_disable_dht(struct mbt_session *s)
{
	struct session_torrent *st;

	if (s->dht)
		session_dht_close(s);
	STAILQ_FOREACH(st, &s->torrents, next) {
		session_dht_unqueue(s, st);
		st->announce_lookup = 0;
	}
}

int
mbt_session_dht_bootstrap(struct mbt_session *s, const char *addr, uint16_t port)
{
	if (!s->dht)
		return -EINVAL;

	int rv = mbt_dht_bootstrap(s->dht, addr, port);
	if (rv < 0)
		return rv;

	/* A new node can find peers for downloads. Seeds announce from the maintain pass. */
	struct session_torrent *st;
	STAILQ_FOREACH(st, &s->torrents, next)
		if (!mbt_torrent_complete(st->torrent))
			mbt_session_dht_get_peers(s, st->ih);

	return 0;
}

void
mbt_session_stats(struct mbt_session *s, struct mbt_session_stats *out)
{
	struct session_torrent *st;

	memset(out, 0, sizeof(*out));
	STAILQ_FOREACH(st, &s->torrents, next)
		out->torrents++;
	out->dht_nodes = s->dht ? mbt_dht_node_count(s->dht) : -1;
	out->lsd_announces = s->lsd_announces;
	out->lsd_peers = s->lsd_peers;
	out->bytes_downloaded = mbt_session_bytes_downloaded(s);
	out->bytes_uploaded = mbt_session_bytes_uploaded(s);
	out->connections = session_conn_count(s);
	out->dials_capped = s->dials_capped;
	out->same_nat_skipped = s->same_nat_skipped;
	out->hairpin = session_hairpin_state(s);
	out->accepts_capped = s->accepts_capped;
	out->webseed_requests = s->webseed_active;
	out->webseed_waiting = session_webseed_nwaiting(s);
	out->webseed_waits = s->webseed_waits;
}

int
mbt_session_torrent_tracker_status(struct mbt_session *s, struct mbt_torrent *t, int idx,
                                   struct mbt_tracker_status *out)
{
	struct session_torrent *st;

	ASSERT_RETURN(s, -EINVAL);
	ASSERT_RETURN(t, -EINVAL);
	ASSERT_RETURN(out, -EINVAL);
	STAILQ_FOREACH(st, &s->torrents, next) {
		if (st->torrent != t)
			continue;
		if (idx < 0 || idx >= st->tracker_count)
			return -ENOENT;
		*out = st->tracker_status[idx];
		out->url = st->trackers[idx];
		return 0;
	}
	return -ENOENT;
}

struct mbt_dht *
mbt_session_dht(struct mbt_session *s)
{
	return s ? s->dht : NULL;
}

uint16_t
mbt_session_dht_port(struct mbt_session *s)
{
	return (s && s->dht) ? s->listen_port : 0;
}

uint16_t
mbt_session_listen_port(struct mbt_session *s)
{
	return s ? s->listen_port : 0;
}
void
mbt_session_dht_get_peers(struct mbt_session *s, struct mbt_infohash *ih)
{
	struct session_torrent *st;

	if (!s->dht) return;
	if ((st = session_find(s, ih)) != NULL) {
		if (session_dht_for(st))
			session_dht_request(s, st, DHT_WANT_PEERS);
	} else {
		(void)session_dht_start(s, ih, 0, 0);
	}
}

/* --- Tracker callbacks --- */

/* One announce to one tracker. The session frees what the trackers drop. */
struct announce_ctx {
	LIST_ENTRY(announce_ctx) entry;
	struct mbt_session *s;
	char *url;
	int peers;
	int in_call;             /* inside mbt_tracker_announce */
	int done;
	int v2;                  /* BEP 52 swarm announce: peers only, no status */
};

static void
session_announces_free(struct mbt_session *s)
{
	struct announce_ctx *ctx;

	while ((ctx = LIST_FIRST(&s->announces)) != NULL) {
		LIST_REMOVE(ctx, entry);
		free(ctx->url);
		free(ctx);
	}
}

/* The status entry of url, if the torrent still has that tracker. */
static struct mbt_tracker_status *
session_tracker_status(struct session_torrent *st, const char *url)
{
	for (int i = 0; st && i < st->tracker_count; i++)
		if (strcmp(st->trackers[i], url) == 0)
			return &st->tracker_status[i];
	return NULL;
}

static void
session_tracker_peer_cb(struct mbt_infohash *ih, const char *addr, uint16_t port, void *arg)
{
	struct announce_ctx *ctx = arg;
	struct mbt_session *s = ctx->s;
	struct session_torrent *st = session_find(s, ih);

	ctx->peers++;
	if (!st) return;

	/* Insert into peerdb (deduplicates automatically) */
	session_note_peer(st, ih, addr, port, MBT_SOURCE_TRACKER);

	/* If below cap, connect immediately */
	if (mbt_torrent_peer_count(st->torrent) < s->max_peers)
		mbt_session_add_peer(s, ih, addr, port, MBT_SOURCE_TRACKER, 0);
}

static void session_reannounce_timer_cb(struct mbt_ev_timer *timer, void *v);

#define ANNOUNCE_RETRY_MAX_USEC (300 * 1000000ULL)
#define ANNOUNCE_LEFT_UNKNOWN 16384 /* left, with no metadata */

/* No connected peer, and none to try. */
static int
session_peers_absent(struct mbt_torrent *t)
{
	struct mbt_peerdb *db = mbt_torrent_peerdb(t);

	return mbt_torrent_peer_count(t) == 0 && mbt_peerdb_count(db, MBT_PEERDB_KNOWN) == 0 &&
	       mbt_peerdb_count(db, MBT_PEERDB_CONNECTING) == 0;
}

int
session_torrent_no_sources(struct mbt_session *s, struct mbt_torrent *t)
{
	struct session_torrent *st;

	if (!s || s->dht)
		return 0;
	STAILQ_FOREACH(st, &s->torrents, next)
		if (st->torrent == t)
			return st->tracker_count == 0 && session_peers_absent(t);
	return 0;
}

int
session_webseed_hook(struct mbt_session *s, mbt_http_range_fn *fn,
                     mbt_http_range_cancel_fn *cancel, void **arg)
{
	if (!s || !s->http_range)
		return 0;
	*fn = s->http_range;
	*cancel = s->http_range_cancel;
	*arg = s->http_range_arg;
	return 1;
}

/*
 * Web seed request slots go first come, first served across torrents. A set
 * that finds no slot waits in line and keeps its place while it asks again.
 * A set that stops asking for WEBSEED_WAIT_STALE_MS leaves the line.
 */
#define WEBSEED_WAIT_STALE_MS 600

struct webseed_wait {
	struct mbt_webseed_set *set;
	uint64_t asked_ms;
};

static int
webseed_wait_find(const struct mbt_session *s, const struct mbt_webseed_set *set)
{
	for (int i = 0; i < s->webseed_nwait; i++)
		if (s->webseed_wait[i].set == set)
			return i;
	return -1;
}

static void
webseed_wait_remove(struct mbt_session *s, int i)
{
	memmove(&s->webseed_wait[i], &s->webseed_wait[i + 1],
	        (size_t)(s->webseed_nwait - i - 1) * sizeof(s->webseed_wait[0]));
	s->webseed_nwait--;
}

int
session_webseed_acquire(struct mbt_session *s, struct mbt_webseed_set *set)
{
	uint64_t now = session_now_usec() / 1000;
	int i;

	while (s->webseed_nwait > 0 && s->webseed_wait[0].set != set &&
	       now - s->webseed_wait[0].asked_ms >= WEBSEED_WAIT_STALE_MS)
		webseed_wait_remove(s, 0);
	i = webseed_wait_find(s, set);
	if (s->webseed_active < s->webseed_max && (s->webseed_nwait == 0 || i == 0)) {
		if (i == 0)
			webseed_wait_remove(s, 0);
		s->webseed_active++;
		if (s->webseed_nwait > 0 && s->webseed_active < s->webseed_max)
			webseed_set_kick(s->webseed_wait[0].set);
		return 0;
	}
	s->webseed_waits++;
	if (i < 0) {
		if (s->webseed_nwait == s->webseed_wait_cap) {
			int cap = s->webseed_wait_cap ? s->webseed_wait_cap * 2 : 16;
			struct webseed_wait *w = reallocarray(s->webseed_wait, (size_t)cap, sizeof(*w));

			if (!w)
				return -EBUSY;
			s->webseed_wait = w;
			s->webseed_wait_cap = cap;
		}
		i = s->webseed_nwait++;
		s->webseed_wait[i].set = set;
	}
	s->webseed_wait[i].asked_ms = now;
	return -EBUSY;
}

void
session_webseed_release(struct mbt_session *s)
{
	if (s && s->webseed_active > 0)
		s->webseed_active--;
	if (s && s->webseed_nwait > 0)
		webseed_set_kick(s->webseed_wait[0].set);
}

void
session_webseed_forget(struct mbt_session *s, struct mbt_webseed_set *set)
{
	int i = s ? webseed_wait_find(s, set) : -1;

	if (i >= 0)
		webseed_wait_remove(s, i);
}

/* Waiting: in line, and asked again in the last WEBSEED_WAIT_STALE_MS. */
static int
webseed_wait_fresh(const struct mbt_session *s, int i)
{
	return i >= 0 && session_now_usec() / 1000 - s->webseed_wait[i].asked_ms < WEBSEED_WAIT_STALE_MS;
}

int
session_webseed_waiting(struct mbt_session *s, const struct mbt_webseed_set *set)
{
	return s && webseed_wait_fresh(s, webseed_wait_find(s, set));
}

static int
session_webseed_nwaiting(const struct mbt_session *s)
{
	int n = 0;

	for (int i = 0; i < s->webseed_nwait; i++)
		n += webseed_wait_fresh(s, i);
	return n;
}

static void
session_reannounce_arm(struct mbt_session *s, struct session_torrent *st, uint64_t delay)
{
	if (!st->reannounce_timer)
		mbt_ev_timer_new(s->ev, &st->reannounce_timer, delay,
		                 session_reannounce_timer_cb, st);
	else
		mbt_ev_timer_mod(st->reannounce_timer, delay);
}

/* All trackers failed so far in this round. A later success sets the interval. */
static void
session_announce_retry(struct mbt_session *s, struct session_torrent *st)
{
	if (st->announce_settled || st->stop_sent)
		return;
	st->announce_settled = 1;
	session_reannounce_arm(s, st, mbt_backoff_next(&st->announce_backoff));
}

static void
session_tracker_done_cb(struct mbt_infohash *ih, int err, int interval, void *arg)
{
	struct announce_ctx *ctx = arg;
	struct mbt_session *s = ctx->s;
	struct session_torrent *st = session_find(s, ih);
	struct mbt_tracker_status *ts = session_tracker_status(st, ctx->url);

	/* The v1 announce to the same tracker keeps the status and the timer. */
	if (ctx->v2) {
		ctx->done = 1;
		if (!ctx->in_call) {
			LIST_REMOVE(ctx, entry);
			free(ctx->url);
			free(ctx);
		}
		return;
	}

	if (ts) {
		ts->pending = 0;
		ts->last_reply = time(NULL);
		ts->error = err < 0 ? err : 0;
		if (err < 0) {
			ts->failures++;
		} else {
			ts->failures = 0;
			ts->interval = interval;
			ts->peers = ctx->peers;
		}
	}
	if (err < 0)
		mbt_log_info(MBT_LOG_SESSION, "tracker announce failed: %s: %s", ctx->url,
		             err == -ENOENT ? "host not found" : strerror(-err));
	ctx->done = 1;
	if (!ctx->in_call) {
		LIST_REMOVE(ctx, entry);
		free(ctx->url);
		free(ctx);
	}

	if (st && ++st->tracker_answers >= st->tracker_count && !s->dht &&
	    session_peers_absent(st->torrent))
		torrent_webseed_sources_empty(st->torrent);

	if (err < 0) {
		if (st)
			session_announce_retry(s, st);
		return;
	}

	/* Schedule re-announce */
	if (st) {
		st->emergency_reannounce = 0; /* fresh peers — allow one more emergency if needed */
		st->announce_settled = 1;
		st->started_acked = 1;
		mbt_backoff_reset(&st->announce_backoff);
	}
	if (st && interval > 0 && !st->stop_sent) {
		/* Use configured interval if shorter than server's */
		uint64_t ms = (uint64_t)interval * 1000;
		if (s->timers.tracker_interval_ms > 0 && (uint64_t)s->timers.tracker_interval_ms < ms)
			ms = (uint64_t)s->timers.tracker_interval_ms;
		if (ms < (uint64_t)s->timers.tracker_min_interval_ms)
			ms = (uint64_t)s->timers.tracker_min_interval_ms;
		if (ms > 3600 * 1000) ms = 3600 * 1000;
		st->announce_interval = (int)((ms + 999) / 1000);
		/* Add jitter: 75%-125% of interval to prevent thundering herd */
		uint64_t base = ms * 1000;
		uint64_t jitter = base / 4;
		uint64_t delay = base - jitter / 2 + arc4random_uniform(jitter);
		session_reannounce_arm(s, st, delay);
		mbt_log_debug(MBT_LOG_SESSION, "next announce in %llums",
		              (unsigned long long)(delay / 1000));
	}
}

static void
session_stop_done_cb(struct mbt_infohash *ih, int err, int interval, void *arg)
{
	struct mbt_session *s = arg;

	(void)ih; (void)err; (void)interval;
	if (s->stops_pending > 0)
		s->stops_pending--;
}

/* A hybrid torrent also announces its BEP 52 swarm hash to each tracker. */
static void
session_announce_v2(struct mbt_session *s, struct session_torrent *st,
                    const struct mbt_tracker_request *v1, int i)
{
	struct mbt_infohash *v2 = torrent_swarm_v2(st->torrent);
	struct mbt_tracker_request treq = *v1;
	struct announce_ctx *ctx;
	int rv;

	if (!v2 || (ctx = calloc(1, sizeof(*ctx))) == NULL)
		return;
	if ((ctx->url = strdup(st->trackers[i])) == NULL) {
		free(ctx);
		return;
	}
	ctx->s = s;
	ctx->v2 = 1;
	LIST_INSERT_HEAD(&s->announces, ctx, entry);
	treq.ih = v2;
	treq.arg = ctx;
	ctx->in_call = 1;
	rv = mbt_tracker_announce(st->trackers[i], &treq, s->http, s->http_arg);
	ctx->in_call = 0;
	if (rv < 0 || ctx->done) {
		LIST_REMOVE(ctx, entry);
		free(ctx->url);
		free(ctx);
	}
}

/* Tell trackers that this client left. The torrent can go before the reply. */
static void
session_send_stopped(struct mbt_session *s, struct session_torrent *st)
{
	struct mbt_tracker_request treq = {
		.ev = s->ev,
		.ih = st->ih,
		.peer_id = s->peer_id,
		.listen_port = session_announce_port(s),
		.ip = session_announce_ip(s),
		.downloaded = mbt_torrent_bytes_downloaded(st->torrent),
		.uploaded = mbt_torrent_bytes_uploaded(st->torrent),
		.event = MBT_TRACKER_EVENT_STOPPED,
		.done_cb = session_stop_done_cb,
		.arg = s,
		.group = s->tracker_group,
	};

	if (st->stop_sent || !st->started_announced)
		return;
	st->stop_sent = 1;
	if (st->reannounce_timer) {
		mbt_ev_timer_free(st->reannounce_timer);
		st->reannounce_timer = NULL;
	}
	for (int i = 0; i < st->tracker_count; i++) {
		s->stops_pending++;
		if (mbt_tracker_announce(st->trackers[i], &treq, s->http, s->http_arg) < 0)
			s->stops_pending--;
	}
	if ((treq.ih = torrent_swarm_v2(st->torrent)) != NULL) {
		for (int i = 0; i < st->tracker_count; i++) {
			s->stops_pending++;
			if (mbt_tracker_announce(st->trackers[i], &treq, s->http, s->http_arg) < 0)
				s->stops_pending--;
		}
	}
}

int
mbt_session_stop_announce(struct mbt_session *s)
{
	struct session_torrent *st;

	ASSERT_RETURN(s, -EINVAL);
	STAILQ_FOREACH(st, &s->torrents, next)
		session_send_stopped(s, st);
	return s->stops_pending;
}

int
mbt_session_stops_pending(struct mbt_session *s)
{
	return s->stops_pending;
}

static void session_announce_now(struct mbt_session *s, struct session_torrent *st);

/* Send queued announces at announce_rate, so many torrents do not flood a tracker. */
static void
session_announce_pump_cb(struct mbt_ev_timer *timer, void *v)
{
	struct mbt_session *s = v;
	struct session_torrent *st = NULL;
	uint64_t gap = 1000000ULL / (uint64_t)s->announce_rate;

	s->announce_pump_armed = 0;
	for (int q = 0; q < ANNOUNCE_Q_COUNT && !st; q++)
		st = TAILQ_FIRST(&s->announce_queue[q]);
	if (!st)
		return;
	TAILQ_REMOVE(&s->announce_queue[st->announce_class], st, announce_entry);
	st->announce_class = -1;
	s->announce_next = session_now_usec() + gap;
	session_announce_now(s, st);
	for (int q = 0; q < ANNOUNCE_Q_COUNT; q++) {
		if (!TAILQ_EMPTY(&s->announce_queue[q])) {
			mbt_ev_timer_mod(timer, gap);
			s->announce_pump_armed = 1;
			break;
		}
	}
}

static void
session_do_announce(struct mbt_session *s, struct session_torrent *st)
{
	int q = st->started_acked ? ANNOUNCE_Q_AGAIN : ANNOUNCE_Q_NEW;
	uint64_t now, delay = 0;

	if (st->tracker_count == 0 || st->stop_sent)
		return;
	if (st->announce_class == q)
		return;
	now = session_now_usec();
	/* Within the rate and nothing waits: send now, in call order. */
	if (st->announce_class < 0 && !s->announce_pump_armed && s->announce_next <= now) {
		s->announce_next = now + 1000000ULL / (uint64_t)s->announce_rate;
		session_announce_now(s, st);
		return;
	}
	if (st->announce_class >= 0)
		TAILQ_REMOVE(&s->announce_queue[st->announce_class], st, announce_entry);
	TAILQ_INSERT_TAIL(&s->announce_queue[q], st, announce_entry);
	st->announce_class = q;
	if (s->announce_pump_armed)
		return;
	if (s->announce_next > now)
		delay = s->announce_next - now;
	if (s->announce_pump)
		mbt_ev_timer_mod(s->announce_pump, delay);
	else if (mbt_ev_timer_new(s->ev, &s->announce_pump, delay, session_announce_pump_cb, s) < 0)
		return;
	s->announce_pump_armed = 1;
}

static void
session_announce_unqueue(struct mbt_session *s, struct session_torrent *st)
{
	if (st->announce_class >= 0)
		TAILQ_REMOVE(&s->announce_queue[st->announce_class], st, announce_entry);
	st->announce_class = -1;
}

static void
session_announce_now(struct mbt_session *s, struct session_torrent *st)
{
	if (st->tracker_count == 0 || st->stop_sent)
		return;

	struct mbt_torrent *t = st->torrent;
	uint64_t left = 0;
	int event = st->started_acked ? MBT_TRACKER_EVENT_NONE : MBT_TRACKER_EVENT_STARTED;

	st->started_announced = 1;
	st->announce_settled = 0;
	if (st->announce_backoff.initial_us == 0)
		mbt_backoff_init(&st->announce_backoff,
		                 (uint64_t)s->timers.announce_retry_ms * 1000ULL,
		                 ANNOUNCE_RETRY_MAX_USEC, 200, 25);

	/* With no metadata, the size is not known. left 0 tells the tracker we
	 * seed, and a tracker sends no seeds to a seed. */
	if (t == NULL || !mbt_torrent_has_metadata(t))
		left = ANNOUNCE_LEFT_UNKNOWN;
	if (t && mbt_torrent_piece_count(t) > 0) {
		uint64_t total = (uint64_t)mbt_torrent_piece_length(t) * mbt_torrent_piece_count(t);
		uint64_t have = (uint64_t)mbt_torrent_piece_length(t) * mbt_torrent_have_count(t);
		left = (total > have) ? total - have : 0;
	}

	struct mbt_tracker_request treq = {
		.ev = s->ev,
		.ih = st->ih,
		.peer_id = s->peer_id,
		.listen_port = session_announce_port(s),
		.ip = session_announce_ip(s),
		.left = left,
		.event = event,
		.peer_cb = session_tracker_peer_cb,
		.done_cb = session_tracker_done_cb,
		.group = s->tracker_group,
	};

	for (int i = 0; i < st->tracker_count; i++) {
		struct mbt_tracker_status *ts = &st->tracker_status[i];
		struct announce_ctx *ctx = calloc(1, sizeof(*ctx));
		int rv;

		mbt_log_debug(MBT_LOG_SESSION, "announcing to tracker[%d]: %s", i, st->trackers[i]);
		if (!ctx || (ctx->url = strdup(st->trackers[i])) == NULL) {
			free(ctx);
			continue;
		}
		ctx->s = s;
		LIST_INSERT_HEAD(&s->announces, ctx, entry);
		ts->last_announce = time(NULL);
		ts->pending = 1;
		treq.arg = ctx;
		/* A tracker can answer inside the call. The ctx is then freed here. */
		ctx->in_call = 1;
		rv = mbt_tracker_announce(st->trackers[i], &treq, s->http, s->http_arg);
		ctx->in_call = 0;
		if (rv < 0 && !ctx->done) {
			ts->pending = 0;
			ts->last_reply = ts->last_announce;
			ts->error = rv;
			ts->failures++;
		}
		if (rv < 0 || ctx->done) {
			LIST_REMOVE(ctx, entry);
			free(ctx->url);
			free(ctx);
		}
		session_announce_v2(s, st, &treq, i);
	}
}

static void
session_reannounce_timer_cb(struct mbt_ev_timer *timer, void *v)
{
	struct session_torrent *st = v;
	(void)timer;

	mbt_log_debug(MBT_LOG_SESSION, "re-announcing to tracker");
	session_do_announce(st->session, st);
}

/* --- Torrent management --- */

static int
session_state_restore_cb(const struct mbt_state_entry *e, void *arg)
{
	struct mbt_session *s = arg;
	if (!e->metadata || e->metadata_len == 0)
		return 0;
	struct mbt_storage *own = e->data_dir ? mbt_storage_file_new(e->data_dir) : NULL;
	struct mbt_add_torrent_cfg cfg = {
		.data_dir   = e->data_dir,
		.storage    = own,
		.resume     = e->resume,
		.resume_len = e->resume_len,
	};
	struct mbt_torrent *t = NULL;
	int rv = mbt_session_add_torrent_buf(s, e->metadata, e->metadata_len, &cfg, &t);

	mbt_storage_unref(own);
	if (rv == 0) {
		struct session_torrent *st = session_find(s, mbt_torrent_infohash(t));
		int before = st ? st->tracker_count : 0;

		for (int i = 0; i < e->tracker_count; i++)
			(void)mbt_session_add_tracker(s, t, e->trackers[i]);
		for (int i = 0; i < e->webseed_count; i++)
			(void)mbt_torrent_add_webseed(t, e->webseeds[i]);
		if (st && st->tracker_count > before)
			session_do_announce(s, st);
	}
	if (rv < 0)
		mbt_log_warn(MBT_LOG_SESSION, "state restore: failed to add torrent: %s", strerror(-rv));
	return 0; /* continue enumeration even on error */
}

#define SAVE_GAP_USEC 1000000ULL

static void
session_save(struct mbt_session *s, struct mbt_torrent *t)
{
	struct session_torrent *st = session_find(s, mbt_torrent_infohash(t));

	if (!s->state_ops || !s->state_ops->save)
		return;
	s->state_ops->save(s->state_ctx, t);
	if (st) {
		st->last_save = session_now_usec();
		st->save_pending = 0;
	}
}

static void
session_on_complete(struct mbt_torrent *t, void *arg)
{
	struct mbt_session *s = arg;

	session_save(s, t);
	if (s->cb.on_torrent_complete)
		s->cb.on_torrent_complete(s, t, s->cb.arg);
}

/* A save stats each file, so save at most once a second while pieces come. */
static void
session_on_piece_complete(struct mbt_torrent *t, uint32_t piece, void *arg)
{
	struct mbt_session *s = arg;
	struct session_torrent *st = session_find(s, mbt_torrent_infohash(t));

	(void)piece;
	if (st && session_now_usec() - st->last_save < SAVE_GAP_USEC)
		st->save_pending = 1;
	else
		session_save(s, t);
}

/* Save the have bits that the verify found. */
static void
session_on_verify_complete(struct mbt_torrent *t, void *arg)
{
	session_save(arg, t);
}

static void
session_on_metadata(struct mbt_torrent *t, void *arg)
{
	struct mbt_session *s = arg;

	if (s->cb.on_torrent_metadata)
		s->cb.on_torrent_metadata(s, t, s->cb.arg);
}

/* A durable save, for a step that a crash must not undo. */
int
mbt_session_save_torrent(struct mbt_session *s, struct mbt_torrent *t)
{
	if (!s->state_ops)
		return 0;
	if (s->state_ops->save_sync)
		return s->state_ops->save_sync(s->state_ctx, t);
	return s->state_ops->save ? s->state_ops->save(s->state_ctx, t) : 0;
}

static void
session_on_error(struct mbt_torrent *t, int err, void *arg)
{
	struct mbt_session *s = arg;
	if (s->cb.on_torrent_error)
		s->cb.on_torrent_error(s, t, err, s->cb.arg);
}

int
mbt_session_add_infohash(struct mbt_session *s, struct mbt_infohash *ih,
    struct mbt_add_torrent_cfg *acfg, struct mbt_torrent **out)
{
	ASSERT_RETURN(s, -EINVAL);
	ASSERT_RETURN(ih, -EINVAL);
	struct session_torrent *st = session_find(s, ih);

	if (st) {
		if (out)
			*out = st->torrent;
		return 0;
	}

	st = calloc(1, sizeof(*st));
	if (!st)
		return -ENOMEM;
	st->announce_class = -1;
	st->no_dht = acfg && acfg->dht ? acfg->dht < 0 : s->dht_no_torrents;

	struct mbt_storage *stor = (acfg && acfg->storage) ? acfg->storage : s->default_storage;

	if (acfg && acfg->no_storage)
		stor = NULL;
	const char *ddir = (acfg && acfg->data_dir) ? acfg->data_dir : s->default_data_dir;
	struct mbt_torrent_config tcfg = {
		.ev = s->ev,
		.ih = ih,
		.peer_id = s->peer_id,
		.storage = stor,
		.data_dir = ddir,
		.picker = s->picker,
		.picker_ctx = s->picker_ctx,
		.timers = s->timers,
		.webseed = (acfg && acfg->webseed.mode != MBT_WEBSEED_DEFAULT) ?
		           acfg->webseed : s->webseed,
		.no_upload = acfg && acfg->no_upload,
		.seed = acfg && acfg->seed,
		.resume = acfg ? acfg->resume : NULL,
		.resume_len = acfg ? acfg->resume_len : 0,
	};

	int rv = mbt_torrent_new(&st->torrent, &tcfg);
	if (rv < 0) {
		free(st);
		return rv;
	}
	mbt_torrent_set_session(st->torrent, s);

	struct mbt_torrent_callbacks tcb = {
		.on_complete       = session_on_complete,
		.on_piece_complete = session_on_piece_complete,
		.on_error          = session_on_error,
		.on_metadata       = session_on_metadata,
		.on_verify_complete = session_on_verify_complete,
	};
	mbt_torrent_set_callbacks(st->torrent, &tcb, s);

	st->session = s;
	st->ih = mbt_infohash_ref(ih);
	STAILQ_INSERT_TAIL(&s->torrents, st, next);

	if (s->dht && st->torrent && session_dht_for(st))
		mbt_session_dht_get_peers(s, ih);

	if (s->lsd && s->listen_port > 0 && !mbt_torrent_is_private(st->torrent))
		session_lsd_wake(s);

	if (out)
		*out = st->torrent;
	return 0;
}

int
mbt_session_add_torrent_buf(struct mbt_session *s, const void *data, size_t len,
    struct mbt_add_torrent_cfg *cfg, struct mbt_torrent **out)
{
	ASSERT_RETURN(s, -EINVAL);
	ASSERT_RETURN(data, -EINVAL);
	int rv;
	struct mbt_metainfo *mi = NULL;
	struct mbt_infohash *ih;
	struct mbt_torrent *t = NULL;
	struct session_torrent *sta;
	size_t raw_len;

	rv = mbt_metainfo_parse(&mi, data, len);
	if (rv < 0) return rv;

	ih = mbt_metainfo_infohash(mi);
	if (!ih) { mbt_metainfo_free(mi); return -EINVAL; }

	sta = session_find(s, ih);
	int existed = sta != NULL;

	/* The torrent has its metadata: a second add changes nothing. */
	if (existed && mbt_torrent_has_metadata(sta->torrent)) {
		if (out)
			*out = sta->torrent;
		mbt_metainfo_free(mi);
		return 0;
	}

	rv = mbt_session_add_infohash(s, ih, cfg, &t);
	if (rv < 0) { mbt_metainfo_free(mi); return rv; }

	/* The state keeps this file as it came. */
	if (s->state_ops && (rv = torrent_set_source(t, data, len)) < 0) {
		mbt_metainfo_free(mi);
		return rv;
	}

	const void *raw = mbt_metainfo_raw_info(mi, &raw_len);
	rv = mbt_torrent_set_metadata(t, raw, raw_len);
	if (rv >= 0 && (raw = mbt_metainfo_piece_layers(mi, &raw_len)) != NULL)
		rv = torrent_set_piece_layers(t, raw, raw_len);
	if (rv >= 0)
		rv = torrent_fetch_layers(t);
	if (rv < 0) {
		if (!existed)
			mbt_session_remove_torrent(s, ih);
		mbt_metainfo_free(mi);
		return rv;
	}
	if (s->state_ops && s->state_ops->save)
		s->state_ops->save(s->state_ctx, t);

	/* Extract tracker URLs */
	sta = session_find(s, ih);
	if (!sta) {
		/* The state save callback removed the torrent. */
		mbt_metainfo_free(mi);
		return -ENOENT;
	}
	int before = sta->tracker_count;

	for (int i = 0; i < mbt_metainfo_tracker_count(mi); i++)
		(void)mbt_session_add_tracker(s, t, mbt_metainfo_tracker(mi, i));
	if (sta->tracker_count > before)
		session_do_announce(s, sta);
	for (int i = 0; i < mbt_metainfo_webseed_count(mi); i++)
		(void)mbt_torrent_add_webseed(t, mbt_metainfo_webseed(mi, i));

	/* Bootstrap DHT from torrent's nodes list */
	if (s->dht) {
		for (int i = 0; i < mbt_metainfo_node_count(mi); i++)
			mbt_dht_bootstrap(s->dht, mbt_metainfo_node_host(mi, i),
			                  mbt_metainfo_node_port(mi, i));
	}

	if (out)
		*out = t;
	mbt_metainfo_free(mi);
	return 0;
}

/* Read a whole file, up to TORRENT_FILE_MAX bytes. */
static int
read_torrent_file(const char *path, unsigned char **out, size_t *lenp)
{
	FILE *fp = fopen(path, "rb");
	unsigned char *buf = NULL;
	size_t cap = 0, len = 0;
	int rv = 0;

	if (!fp)
		return -errno;
	for (;;) {
		if (len == cap) {
			unsigned char *nb;

			if (cap == TORRENT_FILE_MAX) {
				rv = -EFBIG;
				break;
			}
			cap = cap == 0 ? 64 * 1024 : cap * 2;
			if ((nb = realloc(buf, cap)) == NULL) {
				rv = -ENOMEM;
				break;
			}
			buf = nb;
		}
		size_t n = fread(buf + len, 1, cap - len, fp);

		len += n;
		if (n == 0) {
			if (ferror(fp))
				rv = -EIO;
			break;
		}
	}
	fclose(fp);
	if (rv == 0 && len == 0)
		rv = -EIO;
	if (rv < 0) {
		free(buf);
		return rv;
	}
	*out = buf;
	*lenp = len;
	return 0;
}

int
mbt_session_add_torrent_file(struct mbt_session *s, const char *path,
    struct mbt_add_torrent_cfg *cfg, struct mbt_torrent **out)
{
	ASSERT_RETURN(s, -EINVAL);
	ASSERT_RETURN(path, -EINVAL);
	autofree unsigned char *buf = NULL;
	size_t len = 0;
	int rv = read_torrent_file(path, &buf, &len);

	if (rv < 0)
		return rv;
	return mbt_session_add_torrent_buf(s, buf, len, cfg, out);
}

int
mbt_session_add_magnet(struct mbt_session *s, const char *uri,
    struct mbt_add_torrent_cfg *cfg, struct mbt_torrent **out)
{
	ASSERT_RETURN(s, -EINVAL);
	ASSERT_RETURN(uri, -EINVAL);
	struct mbt_magnet m;
	struct mbt_infohash *ih = NULL;
	struct mbt_torrent *t = NULL;
	int rv;

	rv = mbt_magnet_parse(uri, &m);
	if (rv < 0)
		return rv;

	rv = mbt_infohash_new(&ih, m.infohash_type, m.infohash_hex);
	if (rv < 0) {
		mbt_magnet_free(&m);
		return rv;
	}

	rv = mbt_session_add_infohash(s, ih, cfg, &t);
	if (rv < 0) {
		mbt_infohash_unref(ih);
		mbt_magnet_free(&m);
		return rv;
	}

	/* BEP 52: a hybrid magnet joins the v2 swarm before the metadata comes. */
	if (m.infohash_v2_hex[0]) {
		uint8_t v2[32];

		if (mbt_hex_decode(v2, sizeof(v2), m.infohash_v2_hex) == sizeof(v2))
			(void)torrent_set_v2(t, v2);
	}

	/* Connect peer hints (from x.pe in magnet URI) */
	for (int i = 0; i < m.peer_count; i++)
		mbt_session_add_peer(s, ih, m.peers[i].addr, m.peers[i].port, MBT_SOURCE_MAGNET, 0);

	/* Announce to trackers from magnet */
	struct session_torrent *st = session_find(s, ih);
	if (st) {
		int before = st->tracker_count;

		for (int i = 0; i < m.tracker_count; i++)
			(void)mbt_session_add_tracker(s, t, m.trackers[i]);
		if (st->tracker_count > before)
			session_do_announce(s, st);
	}

	if (out)
		*out = t;
	mbt_infohash_unref(ih);
	mbt_magnet_free(&m);
	return 0;
}

/* Connects in flight hold a pointer to t and report to it when they end. */
static void
session_cancel_connects(struct mbt_session *s, struct mbt_torrent *t)
{
	struct pending_connect *pc, *pc_next;
	struct pending_utp_connect *puc, *puc_next;

	for (pc = STAILQ_FIRST(&s->pending); pc != NULL; pc = pc_next) {
		pc_next = STAILQ_NEXT(pc, next);
		if (pc->torrent != t)
			continue;
		STAILQ_REMOVE(&s->pending, pc, pending_connect, next);
		if (pc->io)
			mbt_ev_io_free(pc->io);
		if (pc->timeout)
			mbt_ev_timer_free(pc->timeout);
		close(pc->fd);
		free(pc);
	}
	for (puc = STAILQ_FIRST(&s->pending_utp); puc != NULL; puc = puc_next) {
		puc_next = STAILQ_NEXT(puc, next);
		if (puc->torrent != t)
			continue;
		STAILQ_REMOVE(&s->pending_utp, puc, pending_utp_connect, next);
		pending_utp_connect_free(puc, 1);
	}
}

int
mbt_session_remove_torrent(struct mbt_session *s, struct mbt_infohash *ih)
{
	ASSERT_RETURN(s, -EINVAL);
	ASSERT_RETURN(ih, -EINVAL);
	struct session_torrent *st = session_find(s, ih);
	if (!st)
		return -ENOENT;

	session_send_stopped(s, st);
	STAILQ_REMOVE(&s->torrents, st, session_torrent, next);
	session_dht_unqueue(s, st);
	session_announce_unqueue(s, st);
	session_cancel_connects(s, st->torrent);
	s->down_gone += mbt_torrent_bytes_downloaded(st->torrent);
	s->up_gone += mbt_torrent_bytes_uploaded(st->torrent);
	session_add_by_source(s->gone_by_source, st->torrent);
	mbt_torrent_free(st->torrent);
	mbt_infohash_unref(st->ih);
	if (st->reannounce_timer)
		mbt_ev_timer_free(st->reannounce_timer);
	for (int i = 0; i < st->tracker_count; i++)
		free(st->trackers[i]);
	free(st);
	return 0;
}

struct mbt_torrent *
mbt_session_find_torrent(struct mbt_session *s, struct mbt_infohash *ih)
{
	struct session_torrent *st = session_find(s, ih);
	return st ? st->torrent : NULL;
}

int
mbt_session_torrent_count(struct mbt_session *s)
{
	int n = 0;
	struct session_torrent *st;
	STAILQ_FOREACH(st, &s->torrents, next)
		n++;
	return n;
}

struct mbt_torrent *
mbt_session_torrent_first(struct mbt_session *s)
{
	struct session_torrent *st = STAILQ_FIRST(&s->torrents);
	return st ? st->torrent : NULL;
}

struct mbt_torrent *
mbt_session_torrent_next(struct mbt_session *s, struct mbt_torrent *after)
{
	struct session_torrent *st;
	STAILQ_FOREACH(st, &s->torrents, next) {
		if (st->torrent == after) {
			st = STAILQ_NEXT(st, next);
			return st ? st->torrent : NULL;
		}
	}
	return NULL;
}

static const char *mbt_fallback_trackers[] = {
	"udp://tracker.opentrackr.org:1337/announce",
	"udp://open.demonii.com:1337/announce",
	"udp://open.stealth.si:80/announce",
	"udp://explodie.org:6969/announce",
	"udp://tracker.torrent.eu.org:451/announce",
	NULL,
};

int
mbt_session_add_tracker(struct mbt_session *s, struct mbt_torrent *t, const char *url)
{
	ASSERT_RETURN(s, -EINVAL);
	ASSERT_RETURN(t, -EINVAL);
	ASSERT_RETURN(url, -EINVAL);
	struct session_torrent *st;
	STAILQ_FOREACH(st, &s->torrents, next) {
		if (st->torrent != t) continue;
		if (st->tracker_count >= 16) return -ENOSPC;
		/* Skip if already present */
		for (int i = 0; i < st->tracker_count; i++)
			if (strcmp(st->trackers[i], url) == 0) return 0;
		char *u = strdup(url);
		if (!u) return -ENOMEM;
		st->trackers[st->tracker_count++] = u;
		if (!s->adding_fallbacks)
			mbt_session_save_torrent(s, t);
		return 0;
	}
	return -ENOENT;
}

/* A tracker to save: the caller adds fallback trackers again at each start. */
const char *
session_saved_tracker(struct mbt_session *s, struct mbt_torrent *t, int idx)
{
	struct session_torrent *st;

	if (!s)
		return NULL;
	STAILQ_FOREACH(st, &s->torrents, next) {
		if (st->torrent != t)
			continue;
		if (idx >= st->tracker_count || (st->fallback_mask >> idx & 1))
			return NULL;
		return st->trackers[idx];
	}
	return NULL;
}

void
mbt_session_add_tracker_fallbacks(struct mbt_session *s, struct mbt_torrent *t)
{
	struct session_torrent *st;

	/* BEP 27: a private torrent uses only its own trackers. */
	if (mbt_torrent_is_private(t))
		return;
	STAILQ_FOREACH(st, &s->torrents, next) {
		int before = st->tracker_count;

		if (st->torrent != t)
			continue;
		s->adding_fallbacks = 1;
		for (int i = 0; mbt_fallback_trackers[i]; i++) {
			int n = st->tracker_count;

			(void)mbt_session_add_tracker(s, t, mbt_fallback_trackers[i]);
			if (st->tracker_count > n)
				st->fallback_mask |= 1U << n;
		}
		s->adding_fallbacks = 0;
		if (st->tracker_count > before)
			session_do_announce(s, st);
		return;
	}
}

int
mbt_session_torrent_tracker_count(struct mbt_session *s, struct mbt_torrent *t)
{
	struct session_torrent *st;
	STAILQ_FOREACH(st, &s->torrents, next)
		if (st->torrent == t) return st->tracker_count;
	return 0;
}

const char *
mbt_session_torrent_tracker(struct mbt_session *s, struct mbt_torrent *t, int idx)
{
	struct session_torrent *st;
	STAILQ_FOREACH(st, &s->torrents, next)
		if (st->torrent == t)
			return (idx < st->tracker_count) ? st->trackers[idx] : NULL;
	return NULL;
}

/* --- Peer connection --- */

/*
 * BEP 55 target / initiator side: a relay told us to start a uTP connection
 * to addr:port, the endpoint it sees for the other peer. Unlike
 * mbt_session_add_peer this always uses uTP (the whole point is the
 * simultaneous UDP open through both NATs), dials even while seeding, and
 * ignores a learned utp_cap of NO (that came from a direct attempt the far
 * NAT dropped). Returns 0 if a connect was started or is already pending or
 * established, <0 on error.
 */
int
mbt_session_holepunch_connect(struct mbt_session *s, struct mbt_torrent *t,
                              const char *addr, uint16_t port)
{
	struct session_torrent *st;
	struct pending_utp_connect *puc;

	if (!s || !s->utp_ctx || s->disable_utp)
		return -ENOTSUP;
	STAILQ_FOREACH(st, &s->torrents, next)
		if (st->torrent == t)
			break;
	if (!st)
		return -ENOENT;

	STAILQ_FOREACH(puc, &s->pending_utp, next)
		if (puc->torrent == t && puc->port == port &&
		    strcmp(puc->addr, addr) == 0)
			return 0;
	for (int i = 0; i < mbt_torrent_peer_count(t); i++) {
		struct mbt_peer *p = mbt_torrent_peer_at(t, i);
		if (p && strcmp(mbt_peer_addr(p), addr) == 0 &&
		    (mbt_peer_port(p) == port || mbt_peer_conn_port(p) == port))
			return 0; /* BEP 55: already connected, ignore */
	}
	if (mbt_torrent_peer_count(t) >= s->max_peers)
		return -EBUSY;

	struct sockaddr_storage dst;
	socklen_t dstlen;
	if (mbt_sockaddr_build(addr, port, &dst, &dstlen) < 0)
		return -EINVAL;

	puc = calloc(1, sizeof(*puc));
	if (!puc)
		return -ENOMEM;
	puc->session   = s;
	puc->torrent   = t;
	puc->source    = MBT_SOURCE_PEX;
	puc->holepunch = 1;
	snprintf(puc->addr, sizeof(puc->addr), "%s", addr);
	puc->port = port;

	mbt_log_debug(MBT_LOG_SESSION, "holepunch: uTP connecting to %s:%hu", addr, port);
	int rv = mbt_utp_connect(s->utp_ctx, &puc->conn,
	                         (struct sockaddr *)&dst, dstlen,
	                         pending_utp_connected, pending_utp_connect_event, puc);
	if (rv < 0) {
		free(puc);
		return rv;
	}
	STAILQ_INSERT_TAIL(&s->pending_utp, puc, next);
	return 0;
}

struct mbt_utp_ctx *
mbt_session_utp_ctx(struct mbt_session *s)
{
	return s ? s->utp_ctx : NULL;
}

static struct self_addr *
self_find(struct mbt_session *s, const char *addr)
{
	for (int i = 0; i < SELF_ADDRS; i++)
		if (s->self_addrs[i].addr[0] && strcmp(s->self_addrs[i].addr, addr) == 0)
			return &s->self_addrs[i];
	return NULL;
}

/* Find or add addr. A new entry takes the oldest slot, public ones last. */
static struct self_addr *
self_add(struct mbt_session *s, const char *addr)
{
	struct self_addr *e = self_find(s, addr), *slot = &s->self_addrs[0];

	if (e == NULL) {
		for (int i = 1; i < SELF_ADDRS; i++) {
			struct self_addr *c = &s->self_addrs[i];

			if (c->public != slot->public ? !c->public : c->seen < slot->seen)
				slot = c;
		}
		mbt_log_info(MBT_LOG_SESSION, "learned own address %s", addr);
		e = slot;
		memset(e, 0, sizeof(*e));
		snprintf(e->addr, sizeof(e->addr), "%s", addr);
	}
	e->seen = time(NULL);
	return e;
}

/* Not loopback, link-local, RFC 1918 or a unique local IPv6 address. */
static bool
addr_is_global(const char *addr)
{
	struct in_addr a4;
	struct in6_addr a6;

	if (inet_pton(AF_INET, addr, &a4) == 1) {
		uint32_t a = ntohl(a4.s_addr);

		return (a >> 24) != 127 && (a >> 24) != 10 && (a >> 16) != 0xa9fe &&
		       (a >> 20) != 0xac1 && (a >> 16) != 0xc0a8 && (a >> 24) != 0;
	}
	if (inet_pton(AF_INET6, addr, &a6) == 1)
		return !IN6_IS_ADDR_LOOPBACK(&a6) && !IN6_IS_ADDR_LINKLOCAL(&a6) &&
		       (a6.s6_addr[0] & 0xfe) != 0xfc && !IN6_IS_ADDR_UNSPECIFIED(&a6);
	return false;
}

static void
self_set_public(struct self_addr *e, uint16_t port)
{
	if (!e->public)
		mbt_log_info(MBT_LOG_SESSION, "public address %s", e->addr);
	e->public = true;
	if (port)
		e->port = port;
}

/* A connection to ourselves came from addr. A dial to it reached us. */
void
mbt_session_note_self_addr(struct mbt_session *s, const char *addr)
{
	struct self_addr *e;

	if (!s || !addr || !addr[0])
		return;
	e = self_add(s, addr);
	if (e->public)
		e->hairpin = HAIRPIN_YES;
}

/* The peer at reporter sees us at addr. Peers at two IPs make it public. */
void
mbt_session_note_yourip(struct mbt_session *s, const char *addr, const char *reporter)
{
	struct self_addr *e;

	if (!s || !addr || !addr[0] || !reporter)
		return;
	e = self_add(s, addr);
	if (e->public || !addr_is_global(addr))
		return;
	if (e->reporter[0] == '\0')
		snprintf(e->reporter, sizeof(e->reporter), "%s", reporter);
	else if (strcmp(e->reporter, reporter) != 0)
		self_set_public(e, 0);
}

int
mbt_session_set_external_addr(struct mbt_session *s, const char *addr, uint16_t port)
{
	struct in6_addr a6;

	ASSERT_RETURN(s, -EINVAL);
	ASSERT_RETURN(addr, -EINVAL);
	if (inet_pton(AF_INET, addr, &a6) != 1 && inet_pton(AF_INET6, addr, &a6) != 1)
		return -EINVAL;
	self_set_public(self_add(s, addr), port);
	return 0;
}

/* -1 unknown, 0 no hairpin, 1 hairpin, for the public address seen last. */
static int
session_hairpin_state(struct mbt_session *s)
{
	struct self_addr *last = NULL;

	for (int i = 0; i < SELF_ADDRS; i++) {
		struct self_addr *e = &s->self_addrs[i];

		if (e->public && (last == NULL || e->seen > last->seen))
			last = e;
	}
	if (last == NULL || last->hairpin == HAIRPIN_UNKNOWN || last->hairpin == HAIRPIN_PROBING)
		return -1;
	return last->hairpin == HAIRPIN_YES;
}

/*
 * A dial to addr: 1 to skip it, as no hairpin is known. Else 0, and *probe
 * says the dial tells if hairpin works. One probe runs at a time.
 */
static int
session_hairpin_check(struct mbt_session *s, const char *addr, bool *probe)
{
	struct self_addr *e = self_find(s, addr);
	time_t now = time(NULL);

	*probe = false;
	if (e == NULL || !e->public || e->hairpin == HAIRPIN_YES)
		return 0;
	if (e->hairpin != HAIRPIN_UNKNOWN && now >= e->until)
		e->hairpin = HAIRPIN_UNKNOWN;
	if (e->hairpin == HAIRPIN_UNKNOWN) {
		e->hairpin = HAIRPIN_PROBING;
		e->until = now + (time_t)(s->timers.connect_timeout_ms / 1000) + 1 +
		           HAIRPIN_PROBE_SLACK_SEC;
		*probe = true;
		return 0;
	}
	return 1;
}

static void
session_hairpin_result(struct mbt_session *s, const char *addr, bool ok)
{
	struct self_addr *e = self_find(s, addr);

	if (e == NULL || !e->public || e->hairpin == HAIRPIN_YES)
		return;
	if (ok) {
		mbt_log_info(MBT_LOG_SESSION, "hairpin NAT works at %s", addr);
		e->hairpin = HAIRPIN_YES;
		return;
	}
	mbt_log_info(MBT_LOG_SESSION, "no hairpin NAT at %s: no dials to it for %d s", addr,
	             HAIRPIN_RETRY_SEC);
	e->hairpin = HAIRPIN_NO;
	e->until = time(NULL) + HAIRPIN_RETRY_SEC;
}

/*
 * Is addr:port us? Only our own listen port, or our mapped port, counts:
 * another host behind the same NAT shares the address on another port.
 */
int
mbt_session_is_self(struct mbt_session *s, const char *addr, uint16_t port)
{
	struct self_addr *e;

	if (!s)
		return 0;
	if (s->external_addr[0] && strcmp(addr, s->external_addr) == 0 &&
	    (port == s->listen_port || port == s->external_port))
		return 1;
	e = self_find(s, addr);
	return e != NULL && (port == s->listen_port || (e->port != 0 && port == e->port));
}

/* Our external address from PCP ("" if unknown), for BEP 55 NoSelf. */
const char *
mbt_session_external_addr(struct mbt_session *s)
{
	return s ? s->external_addr : "";
}

/* Our own peer id, for the BEP 55 duplicate-connection tie break. */
const uint8_t *
mbt_session_peer_id(struct mbt_session *s)
{
	return s->peer_id;
}

int
mbt_session_reannounce(struct mbt_session *s, struct mbt_infohash *ih)
{
	if (ih) {
		struct session_torrent *st = session_find(s, ih);
		if (!st)
			return -ENOENT;
		session_do_announce(s, st);
	} else {
		struct session_torrent *st;
		STAILQ_FOREACH(st, &s->torrents, next)
			session_do_announce(s, st);
	}
	return 0;
}

int
mbt_session_add_peer(struct mbt_session *s, struct mbt_infohash *ih,
                     const char *addr, uint16_t port, enum mbt_peer_source source,
                     uint8_t flags)
{
	ASSERT_RETURN(s, -EINVAL);
	ASSERT_RETURN(ih, -EINVAL);
	ASSERT_RETURN(addr, -EINVAL);
	int rv, fd;
	struct session_torrent *st;
	struct pending_connect *pc;

	/* Find or create torrent */
	st = session_find(s, ih);
	if (!st) {
		rv = mbt_session_add_infohash(s, ih, NULL, NULL);
		if (rv < 0)
			return rv;
		st = session_find(s, ih);
		if (!st)
			return -ENOMEM;
	}

	/* A peer named under the v2 swarm hash gets that hash when dialed. */
	struct mbt_infohash *v2 = torrent_swarm_v2(st->torrent);
	if (v2 && mbt_infohash_cmp(ih, v2) == 0)
		session_note_peer(st, ih, addr, port, source);

	/* Check peer limit (active + pending connects) */
	int pending = 0;

	/* Don't initiate outbound connections when seeding (except LSD) */
	if (mbt_torrent_complete(st->torrent) && source != MBT_SOURCE_LSD)
		return 0;

	struct pending_connect *pcc;
	STAILQ_FOREACH(pcc, &s->pending, next) {
		if (pcc->torrent == st->torrent)
			pending++;
	}
	if (mbt_torrent_peer_count(st->torrent) + pending >= s->max_peers)
		return 0;
	if (session_at_cap(s)) {
		s->dials_capped++;
		return 0;
	}

	/* Skip self-connect (our own external address via PCP, yourip, or a
	 * previous self connection) */
	if (mbt_session_is_self(s, addr, port)) {
		mbt_log_debug(MBT_LOG_SESSION, "not dialing %s:%hu: it is us", addr, port);
		struct mbt_peer_entry *self = mbt_peerdb_find(mbt_torrent_peerdb(st->torrent), addr, port);
		if (self)
			self->state = MBT_PEERDB_BANNED;
		return 0;
	}
	bool probe = false;

	if (!s->disable_tcp && session_hairpin_check(s, addr, &probe)) {
		s->same_nat_skipped++;
		mbt_log_debug(MBT_LOG_SESSION, "not dialing %s:%hu: our public address, no hairpin NAT",
		              addr, port);
		return 0;
	}

	/* Skip if already connected or connecting to this address */
	STAILQ_FOREACH(pcc, &s->pending, next) {
		if (pcc->torrent == st->torrent &&
		    strcmp(pcc->addr, addr) == 0 && pcc->port == port)
			return 0;
	}
	for (int i = 0; i < mbt_torrent_peer_count(st->torrent); i++) {
		struct mbt_peer *p = mbt_torrent_peer_at(st->torrent, i);
		uint16_t lp = mbt_peer_port(p);
		if (p && lp != 0 && lp == port && strcmp(mbt_peer_addr(p), addr) == 0)
			return 0;
	}

	/*
	 * Transport choice. We try uTP first for any peer that is not known to be
	 * uTP-incapable: the peerdb's learned utp_cap is YES (PEX 0x04 or a past
	 * success) or UNKNOWN (DHT/tracker/LSD -- the wire gives no hint, so we
	 * speculatively try uTP and fall back to TCP on failure). Only utp_cap==NO
	 * (a prior uTP attempt failed) forces TCP. --disable-utp forces TCP too.
	 */
	struct mbt_peer_entry *pe = mbt_peerdb_find(mbt_torrent_peerdb(st->torrent), addr, port);
	int utp_no = pe && pe->utp_cap == MBT_UTP_NO;
	/* A probe needs a clear answer, and only TCP gives one. */
	if (!s->disable_utp && !utp_no && !probe && s->utp_ctx) {
		struct sockaddr_storage dst;
		socklen_t dstlen;
		if (mbt_sockaddr_build(addr, port, &dst, &dstlen) < 0)
			return -EINVAL;

		struct pending_utp_connect *puc = calloc(1, sizeof(*puc));
		if (!puc)
			return -ENOMEM;
		puc->session = s;
		puc->torrent = st->torrent;
		puc->source  = source;
		snprintf(puc->addr, sizeof(puc->addr), "%s", addr);
		puc->port = port;

		mbt_log_debug(MBT_LOG_SESSION, "uTP connecting to %s:%hu (cap=%d)",
		              addr, port, pe ? pe->utp_cap : MBT_UTP_UNKNOWN);

		int rv2 = mbt_utp_connect(s->utp_ctx, &puc->conn,
		                          (struct sockaddr *)&dst, dstlen,
		                          pending_utp_connected, pending_utp_connect_event, puc);
		if (rv2 == 0) {
			STAILQ_INSERT_TAIL(&s->pending_utp, puc, next);
			return 0;
		}
		mbt_log_debug(MBT_LOG_SESSION, "uTP dial to %s:%hu failed: %s", addr, port,
		             strerror(-rv2));
		free(puc);
		if (s->disable_tcp)
			return rv2;
	}

	if (s->disable_tcp)
		return 0; /* no TCP and peer has no uTP flag — skip */

	/* Set up non-blocking TCP connect */
	fd = mbt_connect_tcp(addr, port);
	if (fd < 0) {
		mbt_log_debug(MBT_LOG_SESSION, "connect to %s:%hu failed: %s", addr, port, strerror(-fd));
		if (probe)
			session_hairpin_result(s, addr, false);
		return fd;
	}

	/* Enable TCP keepalive */
	int yes = 1;
	setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &yes, sizeof(yes));

	mbt_log_debug(MBT_LOG_SESSION, "connecting to %s:%hu from %s", addr, port,
	              mbt_peer_source_str(source));

	/* Wait for writable (handles both instant connect and EINPROGRESS) */
	pc = calloc(1, sizeof(*pc));
	if (!pc) {
		close(fd);
		return -ENOMEM;
	}

	pc->session = s;
	pc->torrent = st->torrent;
	pc->fd = fd;
	pc->source = source;
	pc->hairpin_probe = probe;
	snprintf(pc->addr, sizeof(pc->addr), "%s", addr);
	pc->port = port;

	rv = mbt_ev_io_new(s->ev, &pc->io, fd, MBT_EV_WRITE, pending_connect_cb, pc);
	if (rv < 0) {
		mbt_log_warn(MBT_LOG_SESSION, "mbt_ev_io_new failed: %s", strerror(-rv));
		close(fd);
		free(pc);
		return rv;
	}

	mbt_log_debug(MBT_LOG_SESSION, "pending connect registered for %s:%hu", addr, port);

	/* 10s connect timeout */
	mbt_ev_timer_new(s->ev, &pc->timeout, (uint64_t)s->timers.connect_timeout_ms * 1000ULL, pending_connect_timeout, pc);

	STAILQ_INSERT_TAIL(&s->pending, pc, next);
	return 0;
}

struct mbt_ratelimit *
mbt_session_get_upload_limit(struct mbt_session *s)
{
	return s ? s->upload_limit : NULL;
}

struct mbt_ratelimit *
mbt_session_get_download_limit(struct mbt_session *s)
{
	return s ? s->download_limit : NULL;
}

int
mbt_session_max_pieces_per_peer(struct mbt_session *s)
{
	return s ? s->max_pieces_per_peer : 4;
}

int
mbt_session_min_peers_before_download(struct mbt_session *s)
{
	return s ? s->min_peers_before_download : 0;
}

int
mbt_session_reqq(struct mbt_session *s)
{
	return s ? s->reqq : 0;
}

int
mbt_session_max_pipeline(struct mbt_session *s)
{
	return (s && s->max_pipeline > 0) ? s->max_pipeline : 0;
}

void
mbt_session_set_upload_rate(struct mbt_session *s, uint64_t bytes_per_sec)
{
	if (!s->upload_limit && bytes_per_sec)
		mbt_ratelimit_new(&s->upload_limit, bytes_per_sec, 0);
	else if (s->upload_limit)
		mbt_ratelimit_set_rate(s->upload_limit, bytes_per_sec);
}

void
mbt_session_set_download_rate(struct mbt_session *s, uint64_t bytes_per_sec)
{
	if (!s->download_limit && bytes_per_sec)
		mbt_ratelimit_new(&s->download_limit, bytes_per_sec, 0);
	else if (s->download_limit)
		mbt_ratelimit_set_rate(s->download_limit, bytes_per_sec);
}

uint64_t
mbt_session_upload_rate(struct mbt_session *s)
{
	return mbt_ratelimit_rate(s->upload_limit);
}

uint64_t
mbt_session_download_rate(struct mbt_session *s)
{
	return mbt_ratelimit_rate(s->download_limit);
}

int
mbt_session_pcp_status(struct mbt_session *s, struct mbt_pcp_status *out)
{
	ASSERT_RETURN(s, -EINVAL);
	ASSERT_RETURN(out, -EINVAL);
	memset(out, 0, sizeof(*out));
	out->enabled = s->enable_pcp;
	out->error = s->pcp_err;
	out->result = s->pcp ? mbt_pcp_last_result(s->pcp) : -1;
	if (s->pcp && mbt_pcp_gateway(s->pcp, out->gateway, sizeof(out->gateway)) < 0)
		out->gateway[0] = '\0';
	snprintf(out->external_addr, sizeof(out->external_addr), "%s", s->external_addr);
	out->external_port = s->external_port;
	return 0;
}
