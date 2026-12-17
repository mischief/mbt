// SPDX-License-Identifier: ISC
/*
 * A failed announce retries with backoff, a good tracker sets the pace, and
 * the log names the tracker that failed. A magnet announces as a leech.
 * A reply with a buffer and length 0 fails, and the library frees the buffer.
 */
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/log.h"
#include "mbt/metainfo.h"
#include "mbt/session.h"
#include "mbt/storage.h"
#include "mbt/tracker.h"

#define REPLY_900 "d8:intervali900e5:peers0:e"
#define REPLY_1 "d8:intervali1e5:peers0:e"

static struct mbt_ev *ev;
static struct mbt_storage_memory *mem;
static char tmpdir[] = "/tmp/mbt_retry_XXXXXX";

/* The reply to each call to tracker a, then to all later calls. */
static const char *script[8];
static int calls_a, calls_b, started_a;
static const char *trackers[2];
static char last_url[1024]; /* of tracker a */

static int
fake_http(struct mbt_http_request *req, mbt_http_done_fn done, void *done_arg, void *arg)
{
	struct mbt_http_response resp = {0};
	const char *reply = REPLY_900;

	(void)arg;
	if (strstr(req->url, "//a.invalid/")) {
		int i = calls_a < 7 ? calls_a : 7;

		reply = script[i];
		calls_a++;
		started_a += strstr(req->url, "event=started") != NULL;
		snprintf(last_url, sizeof(last_url), "%s", req->url);
	} else {
		calls_b++;
	}
	if (reply) {
		resp.data = strdup(reply);
		resp.len = strlen(reply);
	}
	done(&resp, done_arg);
	return 0;
}

static void
encode(const char *name, unsigned char **enc, size_t *len)
{
	struct mbt_metainfo *mi;
	char path[256];
	FILE *fp;

	snprintf(path, sizeof(path), "%s/%s", tmpdir, name);
	fp = fopen(path, "wb");
	assert(fp);
	fputs(name, fp);
	fclose(fp);
	assert(mbt_metainfo_new(&mi) == 0);
	assert(mbt_metainfo_set_content(mi, path, 16384) == 0);
	for (int i = 0; i < 2 && trackers[i]; i++)
		assert(mbt_metainfo_add_tracker(mi, trackers[i]) == 0);
	assert(mbt_metainfo_encode(mi, enc, len) == 0);
	mbt_metainfo_free(mi);
}

static struct mbt_session *
start(const char *name, const char *second)
{
	struct mbt_session *s;
	unsigned char *enc;
	size_t len;

	mem = mbt_storage_memory_new();
	assert(mem);

	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1, .http = fake_http,
	    .default_storage = mbt_storage_memory_storage(mem),
	    .timers = {.announce_retry_ms = 200, .tracker_min_interval_ms = 1000}};

	calls_a = calls_b = started_a = 0;
	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_dht(s);
	mbt_session_disable_lsd(s);
	trackers[0] = "http://a.invalid/announce";
	trackers[1] = second;
	encode(name, &enc, &len);
	assert(mbt_session_add_torrent_buf(s, enc, len, NULL, NULL) == 0);
	free(enc);
	return s;
}

static uint64_t
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* Run for ms, or until tracker a has seen want calls. */
static void
run(int ms, int want)
{
	uint64_t end = now_ms() + (uint64_t)ms;

	while (now_ms() < end && (want == 0 || calls_a < want))
		mbt_ev_step(ev, 10);
}

/* Fail twice, then succeed. A retry repeats event=started. */
static void
test_first_announce(void)
{
	struct mbt_session *s;

	memset(script, 0, sizeof(script));
	script[2] = script[3] = REPLY_900;
	s = start("first", NULL);
	run(10000, 3);
	assert(calls_a == 3);
	assert(started_a == 3);
	/* A success ends the retries. */
	run(1000, 0);
	assert(calls_a == 3);
	mbt_session_free(s);
	mbt_storage_memory_destroy(mem);
}

/* An announce that fails after a success must not end the announces. */
static void
test_later_failure(void)
{
	struct mbt_session *s;

	memset(script, 0, sizeof(script));
	script[0] = REPLY_1;
	script[2] = script[3] = REPLY_900;
	s = start("later", NULL);
	/* tracker_min_interval 1 lets the reply of 1 s set the pace. */
	run(4000, 3);
	assert(calls_a == 3);
	assert(started_a == 1);
	mbt_session_free(s);
	mbt_storage_memory_destroy(mem);
}

/* One dead tracker: the good one sets the time of the next round. */
static void
test_dead_tracker(void)
{
	struct mbt_session *s;

	memset(script, 0, sizeof(script));
	s = start("dead", "http://b.invalid/announce");
	run(1000, 0);
	assert(calls_a == 1);
	assert(calls_b == 1);
	mbt_session_free(s);
	mbt_storage_memory_destroy(mem);
}

/* A magnet has no size yet: left=0 would make the tracker take us for a seed. */
static void
test_magnet_left(void)
{
	struct mbt_session *s;

	memset(script, 0, sizeof(script));
	script[0] = REPLY_900;
	mem = mbt_storage_memory_new();
	assert(mem);

	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1, .http = fake_http,
	    .default_storage = mbt_storage_memory_storage(mem)};

	calls_a = 0;
	last_url[0] = '\0';
	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_dht(s);
	mbt_session_disable_lsd(s);
	assert(mbt_session_add_magnet(s, "magnet:?xt=urn:btih:"
	    "0123456789abcdef0123456789abcdef01234567&tr=http%3A%2F%2Fa.invalid%2Fannounce",
	    NULL, NULL) == 0);
	run(3000, 1);
	assert(calls_a == 1);
	assert(strstr(last_url, "&left=") && !strstr(last_url, "&left=0&"));
	mbt_session_free(s);
	mbt_storage_memory_destroy(mem);
}

static char logged[8192];

static void
log_cb(enum mbt_log_level level, enum mbt_log_component comp, const char *fmt,
       va_list ap, void *arg)
{
	size_t n = strlen(logged);

	(void)level;
	(void)comp;
	(void)arg;
	if (n + 2 < sizeof(logged)) {
		vsnprintf(logged + n, sizeof(logged) - n - 1, fmt, ap);
		n = strlen(logged);
		logged[n] = '\n';
		logged[n + 1] = '\0';
	}
}

/* The log names each tracker that failed, and a bad host as such. */
static void
test_log(void)
{
	struct mbt_session *s;

	memset(script, 0, sizeof(script));
	logged[0] = '\0';
	mbt_log_set(log_cb, NULL);
	s = start("log", "udp://nohost.invalid:6969/announce");
	for (time_t end = time(NULL) + 10; time(NULL) < end && !strstr(logged, "udp:");)
		mbt_ev_step(ev, 10);
	mbt_session_free(s);
	mbt_storage_memory_destroy(mem);
	mbt_log_set(NULL, NULL);
	fputs(logged, stdout);
	assert(strstr(logged, "tracker announce failed: http://a.invalid/announce: "));
	assert(strstr(logged, "tracker announce failed: udp://nohost.invalid:6969/announce: "
	    "host not found\n"));
}

static int empty_err;

static int
empty_http(struct mbt_http_request *req, mbt_http_done_fn done, void *done_arg, void *arg)
{
	struct mbt_http_response resp = {.data = malloc(1), .len = 0};

	(void)req;
	(void)arg;
	assert(resp.data);
	done(&resp, done_arg);
	return 0;
}

static void
empty_done(struct mbt_infohash *ih, int err, int interval, void *arg)
{
	(void)ih;
	(void)interval;
	(void)arg;
	empty_err = err;
}

/* The buffer is freed by the library. LeakSanitizer reports it if not. */
static void
test_empty_reply(void)
{
	uint8_t pid[20] = {0};
	struct mbt_infohash *ih;
	struct mbt_tracker_request req = {
		.ev = ev, .peer_id = pid, .listen_port = 7000, .done_cb = empty_done,
	};

	assert(mbt_infohash_new(&ih, MBT_INFOHASH_SHA1,
	                        "0123456789abcdef0123456789abcdef01234567") == 0);
	req.ih = ih;
	assert(mbt_tracker_http_announce("http://t.invalid/announce", &req, empty_http, NULL) == 0);
	assert(empty_err == -EIO);
	mbt_infohash_unref(ih);
}

int
main(void)
{
	char cmd[300];

	assert(mkdtemp(tmpdir));
	assert(mbt_ev_new_default(&ev) == 0);
	test_first_announce();
	test_later_failure();
	test_dead_tracker();
	test_log();
	test_magnet_left();
	test_empty_reply();
	mbt_ev_destroy(ev);
	snprintf(cmd, sizeof(cmd), "rm -rf %s", tmpdir);
	assert(system(cmd) == 0);
	puts("tracker_retry: ok");
	return 0;
}
