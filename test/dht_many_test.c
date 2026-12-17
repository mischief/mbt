// SPDX-License-Identifier: ISC
/* A session with more torrents than lookup slots announces all of them. */
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mbt/be.h"
#include "mbt/dht.h"
#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/metainfo.h"
#include "mbt/peerdb.h"
#include "mbt/session.h"
#include "mbt/storage.h"
#include "mbt/torrent.h"

#define NUM_TORRENTS 40          /* above MAX_LOOKUPS */
#define WAIT_SEC 15
#define PACE_RATE 20             /* queries per second, slow enough to fill the queue */
#define PRIORITY_WAIT_SEC 5
#define BUSY_TORRENTS 4
#define SHARE_TORRENTS 40
#define NODE_TIMEOUT_MS 200     /* a silent node holds a search this long */
#define HOG_STEPS 60             /* three searches, at 10 ms a step */
#define AFTER_STEPS 20           /* steps to wait for a packet that must not come */
/* Longer than the uptime: the first lookup and announce must not wait for it. */
#define LONG_MS INT_MAX

static char tmpdir[] = "/tmp/mbt_dhtmany_XXXXXX";
static struct mbt_ev *ev;
static long long stored = -1;

static void
sample_reply(struct mbt_be_value *reply, int err, void *arg)
{
	struct mbt_be_value *r = err == 0 ? mbt_be_find(reply, "r") : NULL;
	struct mbt_be_value *n = r ? mbt_be_find(r, "num") : NULL;

	(void)arg;
	if (n)
		stored = n->integer;
}

static void
ask_stored(struct mbt_dht *probe, uint16_t port)
{
	static const char id[21] = "aaaaaaaaaaaaaaaaaaaa";
	struct mbt_be_value *a;

	assert(mbt_be_dict_new(&a) == 0);
	assert(mbt_be_dict_append_string(a, "id", id, 20) == 0);
	assert(mbt_be_dict_append_string(a, "target", id, 20) == 0);
	assert(mbt_dht_query(probe, "127.0.0.1", port, "sample_infohashes", a,
	                     sample_reply, NULL) == 0);
	mbt_be_unref(a);
}

/* A UDP port with no one behind it. */
static uint16_t
silent_port(void)
{
	struct sockaddr_in sin = {.sin_family = AF_INET};
	socklen_t len = sizeof(sin);
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	uint16_t port;

	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert(fd >= 0 && bind(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0);
	assert(getsockname(fd, (struct sockaddr *)&sin, &len) == 0);
	port = ntohs(sin.sin_port);
	close(fd);
	return port;
}

static void
add_torrent(struct mbt_session *s, int i)
{
	struct mbt_metainfo *mi;
	unsigned char *enc;
	char path[300];
	size_t len;
	FILE *fp;

	snprintf(path, sizeof(path), "%s/f%d", tmpdir, i);
	fp = fopen(path, "wb");
	assert(fp);
	fprintf(fp, "file %d", i);
	fclose(fp);
	assert(mbt_metainfo_new(&mi) == 0);
	assert(mbt_metainfo_set_content(mi, path, 16384) == 0);
	assert(mbt_metainfo_encode(mi, &enc, &len) == 0);
	mbt_metainfo_free(mi);
	assert(mbt_session_add_torrent_buf(s, enc, len, NULL, NULL) == 0);
	free(enc);
}

static void
flag_done(void *arg)
{
	*(int *)arg = 1;
}

static void
probe_announce(struct mbt_dht *probe, uint16_t port, struct mbt_infohash *ih)
{
	int done = 0;

	assert(mbt_dht_bootstrap(probe, "127.0.0.1", port) == 0);
	for (int i = 0; i < 500 && mbt_dht_node_count(probe) == 0; i++)
		mbt_ev_step(ev, 10);
	assert(mbt_dht_get_peers(probe, ih, NULL, flag_done, &done) == 0);
	for (int i = 0; i < 500 && !done; i++)
		mbt_ev_step(ev, 10);
	assert(done);
	assert(mbt_dht_announce(probe, ih, 7777) > 0);
	for (int i = 0; i < 10; i++)
		mbt_ev_step(ev, 10);
}

struct hog {
	int busy;
};

static void
hog_done(int err, int n, void *arg)
{
	struct hog *h = arg;

	(void)err; (void)n;
	h->busy = 0;
}

/* A torrent of one small file, as the probe announces it, then in s. */
static struct mbt_torrent *
busy_torrent(struct mbt_session *s, struct mbt_dht *probe, uint16_t port, int i)
{
	struct mbt_metainfo *mi;
	struct mbt_torrent *t;
	unsigned char *enc;
	char path[300];
	size_t len;
	FILE *fp;

	snprintf(path, sizeof(path), "%s/busy%d", tmpdir, i);
	fp = fopen(path, "wb");
	assert(fp);
	fprintf(fp, "busy %d", i);
	fclose(fp);
	assert(mbt_metainfo_new(&mi) == 0);
	assert(mbt_metainfo_set_content(mi, path, 16384) == 0);
	assert(mbt_metainfo_encode(mi, &enc, &len) == 0);
	probe_announce(probe, port, mbt_metainfo_infohash(mi));
	mbt_metainfo_free(mi);
	assert(mbt_session_add_torrent_buf(s, enc, len, NULL, &t) == 0);
	free(enc);
	return t;
}

static int
peers_known(struct mbt_torrent *t)
{
	struct mbt_peerdb *db = mbt_torrent_peerdb(t);

	return mbt_peerdb_count(db, MBT_PEERDB_KNOWN) + mbt_peerdb_count(db, MBT_PEERDB_CONNECTING) +
	       mbt_peerdb_count(db, MBT_PEERDB_FAILED) > 0;
}

/*
 * Searches from the user fill the lookup slots while the torrents queue. Once
 * they stop, the queue must go on: they end with no word to the session, and
 * here no maintain pass comes to start it again.
 */
static void
test_busy_slots(uint16_t silent, struct mbt_storage *st)
{
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1, .dht_no_bootstrap = 1,
	    .default_storage = st, .dht = {.node_timeout_ms = NODE_TIMEOUT_MS, .send_rate = 1000, .max_lookups = 2},
	    .timers = {.maintain_interval_ms = 3600000}};
	struct mbt_dht *probe, *node;
	struct mbt_dht_config ncfg = {.ev = ev, .send_rate = 1000,
	    .node_timeout_ms = NODE_TIMEOUT_MS};
	struct mbt_torrent *t[BUSY_TORRENTS];
	struct mbt_session *s;
	struct hog hogs[2] = {{0}, {0}};
	uint8_t key[32] = {1};
	time_t end;
	int found = 0;

	assert(mbt_dht_new(&node, &ncfg) == 0);
	assert(mbt_dht_new(&probe, &ncfg) == 0);
	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_lsd(s);
	assert(mbt_session_enable_dht_local(s) == 0);
	assert(mbt_session_dht_bootstrap(s, "127.0.0.1", mbt_dht_port(node)) == 0);
	/* A silent node keeps each search open for NODE_TIMEOUT_MS. */
	assert(mbt_session_dht_bootstrap(s, "127.0.0.1", silent) == 0);
	for (int i = 0; i < 50; i++)
		mbt_ev_step(ev, 10);
	for (int i = 0; i < 2; i++)
		if (mbt_dht_search_mutable(mbt_session_dht(s), key, NULL, 0, NULL, hog_done,
		                           &hogs[i]) == 0)
			hogs[i].busy = 1;
	for (int i = 0; i < BUSY_TORRENTS; i++)
		t[i] = busy_torrent(s, probe, mbt_dht_port(node), i);

	for (int step = 0; step < HOG_STEPS; step++) {
		for (int i = 0; i < 2; i++)
			if (!hogs[i].busy &&
			    mbt_dht_search_mutable(mbt_session_dht(s), key, NULL, 0, NULL,
			                           hog_done, &hogs[i]) == 0)
				hogs[i].busy = 1;
		mbt_ev_step(ev, 10);
	}
	end = time(NULL) + WAIT_SEC;
	while (found < BUSY_TORRENTS && time(NULL) < end) {
		mbt_ev_step(ev, 10);
		found = 0;
		for (int i = 0; i < BUSY_TORRENTS; i++)
			found += peers_known(t[i]);
	}
	assert(found == BUSY_TORRENTS);
	mbt_session_free(s);
	mbt_dht_free(probe);
	mbt_dht_free(node);
}

/* A torrent from a new file, with no data or with its file as data. */
static struct mbt_torrent *
boot_torrent(struct mbt_session *s, const char *name, int priv, int dht,
    struct mbt_storage_memory *m)
{
	struct mbt_add_torrent_cfg ac = {.storage = m ? mbt_storage_memory_storage(m) : NULL, .dht = dht};
	struct mbt_metainfo *mi;
	struct mbt_torrent *t;
	unsigned char *enc;
	char path[300];
	size_t len;
	FILE *fp;

	snprintf(path, sizeof(path), "%s/%s", tmpdir, name);
	fp = fopen(path, "wb");
	assert(fp);
	fputs(name, fp);
	fclose(fp);
	assert(mbt_metainfo_new(&mi) == 0);
	assert(mbt_metainfo_set_content(mi, path, 16384) == 0);
	mbt_metainfo_set_private(mi, priv);
	assert(mbt_metainfo_encode(mi, &enc, &len) == 0);
	mbt_metainfo_free(mi);
	assert(mbt_session_add_torrent_buf(s, enc, len, &ac, &t) == 0);
	free(enc);
	return t;
}

/* A bootstrap looks up downloads only: not seeds, and never a private torrent. */
static void
test_bootstrap_lookups(struct mbt_storage *st)
{
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1, .dht_no_bootstrap = 1,
	    .default_storage = st, .dht = {.node_timeout_ms = NODE_TIMEOUT_MS, .send_rate = 1000},
	    .timers = {.maintain_interval_ms = 3600000}};
	struct mbt_storage_memory *m1 = mbt_storage_memory_new(), *m2 = mbt_storage_memory_new();
	struct sockaddr_in sin = {.sin_family = AF_INET};
	socklen_t slen = sizeof(sin);
	struct mbt_torrent *want, *priv, *seed;
	struct mbt_session *s;
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	int saw_want = 0, saw_priv = 0, saw_seed = 0;
	uint8_t buf[2048];

	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert(fd >= 0 && bind(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0);
	assert(getsockname(fd, (struct sockaddr *)&sin, &slen) == 0);
	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_lsd(s);
	assert(mbt_session_enable_dht_local(s) == 0);
	want = boot_torrent(s, "boot-want", 0, 0, m1);
	priv = boot_torrent(s, "boot-priv", 1, 0, m2);
	seed = boot_torrent(s, "boot-seed", 0, 0, NULL);
	for (int i = 0; i < 100 && !mbt_torrent_complete(seed); i++)
		mbt_ev_step(ev, 10);
	assert(mbt_torrent_complete(seed) && !mbt_torrent_complete(want));
	assert(mbt_session_dht_bootstrap(s, "127.0.0.1", ntohs(sin.sin_port)) == 0);
	for (int i = 0, after = 0; i < 300 && after < AFTER_STEPS; i++, after += saw_want) {
		ssize_t n;

		mbt_ev_step(ev, 10);
		while ((n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT)) > 0) {
			saw_want |= memmem(buf, n, mbt_torrent_infohash(want)->hash_sha1, 20) != NULL;
			saw_priv |= memmem(buf, n, mbt_torrent_infohash(priv)->hash_sha1, 20) != NULL;
			saw_seed |= memmem(buf, n, mbt_torrent_infohash(seed)->hash_sha1, 20) != NULL;
		}
	}
	assert(saw_want);
	assert(!saw_priv);
	assert(!saw_seed);
	mbt_session_free(s);
	mbt_storage_memory_destroy(m1);
	mbt_storage_memory_destroy(m2);
	close(fd);
}

/* The dht_retry timer: a download with few peers looks up again that often. */
static void
test_dht_retry(void)
{
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1, .dht_no_bootstrap = 1,
	    .dht = {.node_timeout_ms = NODE_TIMEOUT_MS, .send_rate = 1000},
	    .timers = {.maintain_interval_ms = 100, .dht_retry_ms = 200}};
	struct mbt_storage_memory *m = mbt_storage_memory_new();
	struct sockaddr_in sin = {.sin_family = AF_INET};
	socklen_t slen = sizeof(sin);
	struct mbt_torrent *t;
	struct mbt_session *s;
	int fd = socket(AF_INET, SOCK_DGRAM, 0), lookups = 0;
	time_t end;
	uint8_t buf[2048];

	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert(fd >= 0 && bind(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0);
	assert(getsockname(fd, (struct sockaddr *)&sin, &slen) == 0);
	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_lsd(s);
	assert(mbt_session_enable_dht_local(s) == 0);
	assert(mbt_session_dht_bootstrap(s, "127.0.0.1", ntohs(sin.sin_port)) == 0);
	t = boot_torrent(s, "retry", 0, 0, m);
	/* Each lookup sends one get_peers to the only node. The default 10 s gives one. */
	end = time(NULL) + 4;
	while (lookups < 3 && time(NULL) < end) {
		ssize_t n;

		mbt_ev_step(ev, 10);
		while ((n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT)) > 0)
			lookups += memmem(buf, n, mbt_torrent_infohash(t)->hash_sha1, 20) != NULL;
	}
	assert(lookups >= 3);
	mbt_session_free(s);
	mbt_storage_memory_destroy(m);
	close(fd);
}

/*
 * The add dht field and the session dht_no_torrents field select the torrents
 * the session looks up. The bootstrap and the add both start lookups.
 */
static void
test_no_dht(int no_torrents)
{
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1, .dht_no_bootstrap = 1,
	    .dht_no_torrents = no_torrents,
	    .dht = {.node_timeout_ms = NODE_TIMEOUT_MS, .send_rate = 1000},
	    .timers = {.maintain_interval_ms = 3600000}};
	struct mbt_storage_memory *m1 = mbt_storage_memory_new(), *m2 = mbt_storage_memory_new();
	struct mbt_storage_memory *m3 = mbt_storage_memory_new();
	struct sockaddr_in sin = {.sin_family = AF_INET};
	socklen_t slen = sizeof(sin);
	struct mbt_torrent *def, *on, *off;
	struct mbt_session *s;
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	int saw_def = 0, saw_on = 0, saw_off = 0;
	uint8_t buf[2048];

	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert(fd >= 0 && bind(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0);
	assert(getsockname(fd, (struct sockaddr *)&sin, &slen) == 0);
	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_lsd(s);
	assert(mbt_session_enable_dht_local(s) == 0);
	assert(mbt_session_dht_bootstrap(s, "127.0.0.1", ntohs(sin.sin_port)) == 0);
	def = boot_torrent(s, no_torrents ? "nodht-def1" : "nodht-def0", 0, 0, m1);
	on = boot_torrent(s, no_torrents ? "nodht-on1" : "nodht-on0", 0, 1, m2);
	off = boot_torrent(s, no_torrents ? "nodht-off1" : "nodht-off0", 0, -1, m3);
	assert(mbt_session_dht_bootstrap(s, "127.0.0.1", ntohs(sin.sin_port)) == 0);
	for (int i = 0, after = 0; i < 300 && after < AFTER_STEPS; i++, after += saw_on) {
		ssize_t n;

		mbt_ev_step(ev, 10);
		while ((n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT)) > 0) {
			saw_def |= memmem(buf, n, mbt_torrent_infohash(def)->hash_sha1, 20) != NULL;
			saw_on |= memmem(buf, n, mbt_torrent_infohash(on)->hash_sha1, 20) != NULL;
			saw_off |= memmem(buf, n, mbt_torrent_infohash(off)->hash_sha1, 20) != NULL;
		}
	}
	assert(saw_def == !no_torrents);
	assert(saw_on);
	assert(!saw_off);
	mbt_session_free(s);
	mbt_storage_memory_destroy(m1);
	mbt_storage_memory_destroy(m2);
	mbt_storage_memory_destroy(m3);
	close(fd);
}

/* node_timeout_ms sets how long a silent node holds a search. */
static void
test_node_timeout(uint16_t silent)
{
	struct mbt_dht_config cfg = {.ev = ev, .node_timeout_ms = -1};
	struct mbt_dht *d;
	struct hog h = {.busy = 1};
	uint8_t key[32] = {3};
	int steps = 0;

	assert(mbt_dht_new(&d, &cfg) == -EINVAL);
	cfg.node_timeout_ms = NODE_TIMEOUT_MS;
	assert(mbt_dht_new(&d, &cfg) == 0);
	assert(mbt_dht_bootstrap(d, "127.0.0.1", silent) == 0);
	assert(mbt_dht_lookup_count(d) == 0);
	assert(mbt_dht_search_mutable(d, key, NULL, 0, NULL, hog_done, &h) == 0);
	assert(mbt_dht_lookup_count(d) == 1);
	while (h.busy && steps < 500) {
		mbt_ev_step(ev, 10);
		steps++;
	}
	/* The default of 2 s takes 200 steps or more. */
	assert(!h.busy && steps < 100);
	assert(mbt_dht_lookup_count(d) == 0);
	mbt_dht_free(d);
}

/* The session's queue must leave slots free for searches from the user. */
static void
test_user_share(uint16_t silent, struct mbt_storage *st)
{
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1, .dht_no_bootstrap = 1,
	    .default_storage = st, .dht = {.node_timeout_ms = NODE_TIMEOUT_MS, .send_rate = 1000, .max_lookups = 4},
	    .timers = {.maintain_interval_ms = 200, .dht_refresh_ms = LONG_MS}};
	struct mbt_dht *node;
	struct mbt_dht_config ncfg = {.ev = ev, .send_rate = 1000,
	    .node_timeout_ms = NODE_TIMEOUT_MS};
	struct mbt_session *s;
	struct hog user = {0};
	uint8_t key[32] = {2};
	int busy = 0, runs = 0, idle = 0;
	time_t end;

	assert(mbt_dht_new(&node, &ncfg) == 0);
	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_lsd(s);
	assert(mbt_session_enable_dht_local(s) == 0);
	assert(mbt_dht_max_lookups(mbt_session_dht(s)) == 4);
	assert(mbt_session_dht_bootstrap(s, "127.0.0.1", mbt_dht_port(node)) == 0);
	assert(mbt_session_dht_bootstrap(s, "127.0.0.1", silent) == 0);
	for (int i = 0; i < 50; i++)
		mbt_ev_step(ev, 10);
	for (int i = 0; i < SHARE_TORRENTS; i++)
		add_torrent(s, 100 + i);

	end = time(NULL) + 6;
	while (runs < 3 && time(NULL) < end) {
		/* The pump must get the free slot first, as it does between user calls. */
		if (!user.busy && ++idle > 20) {
			idle = 0;
			int rv = mbt_dht_search_mutable(mbt_session_dht(s), key, NULL, 0, NULL,
			                                hog_done, &user);

			if (rv == 0) {
				user.busy = 1;
				runs++;
			} else {
				busy++;
			}
		}
		mbt_ev_step(ev, 10);
	}
	assert(busy == 0);
	assert(runs > 1);
	mbt_session_free(s);
	mbt_dht_free(node);
}

/* Seeds at a low query rate must not hold back a download. */
static void
test_download_first(struct mbt_dht *probe, uint16_t port, struct mbt_storage *st)
{
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1, .dht_no_bootstrap = 1,
	    .default_storage = st, .dht = {.node_timeout_ms = NODE_TIMEOUT_MS, .send_rate = PACE_RATE},
	    .timers = {.dht_refresh_ms = LONG_MS, .dht_retry_ms = LONG_MS}};
	struct mbt_storage_memory *m = mbt_storage_memory_new();
	struct mbt_add_torrent_cfg ac = {.storage = mbt_storage_memory_storage(m)};
	struct mbt_session *s;
	struct mbt_metainfo *mi;
	struct mbt_torrent *t;
	unsigned char *enc;
	char path[300];
	size_t len;
	FILE *fp;
	time_t end;
	int found = 0;

	snprintf(path, sizeof(path), "%s/wanted", tmpdir);
	fp = fopen(path, "wb");
	assert(fp);
	fputs("wanted", fp);
	fclose(fp);
	assert(mbt_metainfo_new(&mi) == 0);
	assert(mbt_metainfo_set_content(mi, path, 16384) == 0);
	assert(mbt_metainfo_encode(mi, &enc, &len) == 0);
	probe_announce(probe, port, mbt_metainfo_infohash(mi));
	mbt_metainfo_free(mi);

	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_lsd(s);
	assert(mbt_session_enable_dht_local(s) == 0);
	assert(mbt_session_dht_bootstrap(s, "127.0.0.1", port) == 0);
	for (int i = 0; i < 50; i++)
		mbt_ev_step(ev, 10);
	for (int i = 0; i < NUM_TORRENTS; i++)
		add_torrent(s, i);
	for (int i = 0; i < 20; i++)
		mbt_ev_step(ev, 10);
	assert(mbt_session_add_torrent_buf(s, enc, len, &ac, &t) == 0);
	free(enc);

	end = time(NULL) + PRIORITY_WAIT_SEC;
	while (!found && time(NULL) < end) {
		struct mbt_peerdb *db = mbt_torrent_peerdb(t);

		mbt_ev_step(ev, 10);
		found = mbt_peerdb_count(db, MBT_PEERDB_KNOWN) +
		        mbt_peerdb_count(db, MBT_PEERDB_CONNECTING) +
		        mbt_peerdb_count(db, MBT_PEERDB_FAILED) > 0;
	}
	assert(found);
	mbt_session_free(s);
	mbt_storage_memory_destroy(m);
}

int
main(void)
{
	struct mbt_dht *node, *probe;
	struct mbt_session *s;
	struct mbt_storage *st;
	char cmd[300];
	time_t end;

	assert(mkdtemp(tmpdir));
	assert(mbt_ev_new_default(&ev) == 0);
	struct mbt_dht_config ncfg = {.ev = ev, .send_rate = 1000,
	    .node_timeout_ms = NODE_TIMEOUT_MS};

	assert(mbt_dht_new(&node, &ncfg) == 0);
	assert(mbt_dht_new(&probe, &ncfg) == 0);
	st = mbt_storage_file_new(tmpdir);
	assert(st);

	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1, .dht_no_bootstrap = 1,
	    .default_storage = st, .dht = {.node_timeout_ms = NODE_TIMEOUT_MS, .send_rate = 1000},
	    .timers = {.maintain_interval_ms = 200, .dht_refresh_ms = LONG_MS}};

	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_lsd(s);
	assert(mbt_session_enable_dht_local(s) == 0);
	assert(mbt_session_dht_bootstrap(s, "127.0.0.1", mbt_dht_port(node)) == 0);
	for (int i = 0; i < 50; i++)
		mbt_ev_step(ev, 10);
	for (int i = 0; i < NUM_TORRENTS; i++)
		add_torrent(s, i);

	end = time(NULL) + WAIT_SEC;
	while (stored < NUM_TORRENTS && time(NULL) < end) {
		ask_stored(probe, mbt_dht_port(node));
		for (int i = 0; i < 20; i++)
			mbt_ev_step(ev, 10);
	}
	assert(stored == NUM_TORRENTS);

	mbt_session_free(s);
	test_download_first(probe, mbt_dht_port(node), st);
	test_busy_slots(silent_port(), st);
	test_user_share(silent_port(), st);
	test_bootstrap_lookups(st);
	test_no_dht(0);
	test_no_dht(1);
	test_node_timeout(silent_port());
	test_dht_retry();
	mbt_storage_unref(st);
	mbt_dht_free(probe);
	mbt_dht_free(node);
	mbt_ev_destroy(ev);
	snprintf(cmd, sizeof(cmd), "rm -rf %s", tmpdir);
	assert(system(cmd) == 0);
	puts("dht_many: ok");
	return 0;
}
