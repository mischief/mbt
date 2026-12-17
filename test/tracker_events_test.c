// SPDX-License-Identifier: ISC
/*
 * Tracker events (BEP 3): a leecher that finishes from a peer or from a
 * web seed sends completed once, a seed that was complete at start sends no
 * completed, and stop sends stopped. A leecher with no peers announces
 * again early.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mbt/event.h"
#include "mbt/metainfo.h"
#include "mbt/session.h"
#include "mbt/storage.h"
#include "mbt/torrent.h"
#include "mbt/tracker.h"
#include "mbt/webseed.h"
#include "test_util.h"

#define LEN 40000
#define REPLY "d8:intervali900e5:peers0:e"
#define EARLY_SEC 8              /* the early announce comes after 5 s */

struct counts {
	int started, completed, stopped, other;
};

static struct mbt_ev *ev;
static uint8_t data[LEN];
static char tmpdir[] = "/tmp/mbt_events_XXXXXX";

static int
fake_http(struct mbt_http_request *req, mbt_http_done_fn done, void *done_arg, void *arg)
{
	struct mbt_http_response resp = {0};
	struct counts *c = arg;

	if (strstr(req->url, "event=started"))
		c->started++;
	else if (strstr(req->url, "event=completed"))
		c->completed++;
	else if (strstr(req->url, "event=stopped"))
		c->stopped++;
	else
		c->other++;
	resp.data = strdup(REPLY);
	resp.len = strlen(REPLY);
	done(&resp, done_arg);
	return 0;
}

/* A web seed that sends each range from data, one loop step later. */
struct range {
	mbt_http_data_fn data;
	mbt_http_range_done_fn done;
	void *arg;
	uint64_t off, len;
	struct mbt_ev_timer *timer;
};

static void
range_send(struct mbt_ev_timer *t, void *v)
{
	struct range *r = v;

	(void)t;
	mbt_ev_timer_free(r->timer);
	if (r->data(data + r->off, (size_t)r->len, r->arg) == 0)
		r->done(206, 0, NULL, r->arg);
	free(r);
}

static int
fake_range(const struct mbt_http_range_request *req, mbt_http_data_fn fdata,
           mbt_http_range_done_fn done, void *cb_arg, void *hook_arg,
           struct mbt_http_range **out)
{
	struct range *r = calloc(1, sizeof(*r));

	(void)hook_arg;
	assert(r && req->offset + req->length <= LEN);
	*r = (struct range){fdata, done, cb_arg, req->offset, req->length, NULL};
	assert(mbt_ev_timer_new(ev, &r->timer, 0, range_send, r) == 0);
	*out = (struct mbt_http_range *)r;
	return 0;
}

static void
fake_cancel(struct mbt_http_range *h, void *hook_arg)
{
	struct range *r = (struct range *)h;

	(void)hook_arg;
	mbt_ev_timer_free(r->timer);
	free(r);
}

static struct mbt_session *
start(struct mbt_storage_memory *m, struct counts *c)
{
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1, .http = fake_http,
	    .http_arg = c, .default_storage = mbt_storage_memory_storage(m),
	    .timers = {.maintain_interval_ms = 100}};
	struct mbt_session *s;

	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_dht(s);
	mbt_session_disable_lsd(s);
	return s;
}

static void
steps(int n)
{
	for (int i = 0; i < n; i++)
		mbt_ev_step(ev, 10);
}

int
main(void)
{
	struct mbt_storage_memory *sm, *lm;
	struct counts sc = {0}, lc = {0};
	struct mbt_session *seed, *leech;
	struct mbt_torrent *st, *lt;
	struct mbt_metainfo *mi;
	unsigned char *enc;
	size_t enc_len;
	char path[256];
	FILE *fp;

	for (size_t i = 0; i < LEN; i++)
		data[i] = (uint8_t)(i * 7 + i / 300);
	assert(mkdtemp(tmpdir));
	snprintf(path, sizeof(path), "%s/f", tmpdir);
	assert((fp = fopen(path, "wb")) && fwrite(data, 1, LEN, fp) == LEN);
	fclose(fp);
	assert(mbt_metainfo_new(&mi) == 0);
	assert(mbt_metainfo_set_content(mi, path, 16384) == 0);
	assert(mbt_metainfo_add_tracker(mi, "http://a.invalid/announce") == 0);
	assert(mbt_metainfo_encode(mi, &enc, &enc_len) == 0);
	mbt_metainfo_free(mi);
	remove(path);
	assert(remove(tmpdir) == 0);
	assert(mbt_ev_new_default(&ev) == 0);

	/* A seed from the start: started, and no completed. */
	sm = mbt_storage_memory_new();
	assert(mbt_storage_memory_put_file(sm, 0, data, LEN) == 0);
	seed = start(sm, &sc);
	assert(mbt_session_add_torrent_buf(seed, enc, enc_len, NULL, &st) == 0);
	test_wait_verified(ev, st);
	assert(mbt_torrent_complete(st));
	steps(50);
	printf("tracker_events: seed started %d completed %d\n", sc.started, sc.completed);
	assert(sc.started == 1);
	assert(sc.completed == 0);

	/* A leecher that finishes: completed once. */
	lm = mbt_storage_memory_new();
	leech = start(lm, &lc);
	assert(mbt_session_add_torrent_buf(leech, enc, enc_len, NULL, &lt) == 0);
	test_wait_verified(ev, lt);
	assert(mbt_session_add_peer(leech, mbt_torrent_infohash(lt), "127.0.0.1",
	                            mbt_session_listen_port(seed), MBT_SOURCE_MANUAL, 0) == 0);
	for (int i = 0; i < 500 && !mbt_torrent_complete(lt); i++)
		mbt_ev_step(ev, 10);
	assert(mbt_torrent_complete(lt));
	steps(50);
	printf("tracker_events: leech started %d completed %d\n", lc.started, lc.completed);
	assert(lc.started == 1 && lc.completed == 1);

	/* Stop: stopped once, and the announce timer goes. The fake tracker
	 * answers at once, so none is pending. */
	assert(mbt_session_stop_announce(leech) == 0);
	assert(lc.stopped == 1);
	steps(20);
	assert(lc.stopped == 1 && lc.completed == 1);

	mbt_session_free(leech);
	mbt_storage_memory_destroy(lm);

	/* A leecher that finishes from a web seed only: completed once. */
	{
		struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1,
		    .http = fake_http, .http_arg = &lc, .http_range = fake_range,
		    .http_range_cancel = fake_cancel,
		    .webseed = {.mode = MBT_WEBSEED_ALWAYS},
		    .timers = {.maintain_interval_ms = 100}};

		memset(&lc, 0, sizeof(lc));
		lm = mbt_storage_memory_new();
		cfg.default_storage = mbt_storage_memory_storage(lm);
		assert(mbt_session_new(&leech, &cfg) == 0);
		mbt_session_disable_dht(leech);
		mbt_session_disable_lsd(leech);
		assert(mbt_session_add_torrent_buf(leech, enc, enc_len, NULL, &lt) == 0);
		test_wait_verified(ev, lt);
		assert(mbt_torrent_add_webseed(lt, "http://w.invalid/f") == 0);
		for (int i = 0; i < 500 && !mbt_torrent_complete(lt); i++)
			mbt_ev_step(ev, 10);
		assert(mbt_torrent_complete(lt));
		assert(mbt_torrent_bytes_downloaded(lt) == 0 && mbt_torrent_webseed_bytes(lt) == LEN);
		steps(50);
		printf("tracker_events: web seed completed %d\n", lc.completed);
		assert(lc.completed == 1);
		mbt_session_free(leech);
		mbt_storage_memory_destroy(lm);
	}


	/* No peers: one announce soon, not at the 900 s interval. */
	{
		time_t end = time(NULL) + EARLY_SEC;

		memset(&lc, 0, sizeof(lc));
		lm = mbt_storage_memory_new();
		leech = start(lm, &lc);
		assert(mbt_session_add_torrent_buf(leech, enc, enc_len, NULL, &lt) == 0);
		while (lc.other == 0 && time(NULL) < end)
			mbt_ev_step(ev, 10);
		steps(50);
		printf("tracker_events: no peers started %d other %d\n", lc.started, lc.other);
		assert(lc.started == 1 && lc.other == 1);
		mbt_session_free(leech);
		mbt_storage_memory_destroy(lm);
	}

	mbt_session_free(seed);
	mbt_storage_memory_destroy(sm);
	free(enc);
	mbt_ev_destroy(ev);
	puts("tracker_events: ok");
	return 0;
}
