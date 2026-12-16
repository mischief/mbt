// SPDX-License-Identifier: ISC
/*
 * Fuzz target: tracker replies. Mode bit 0 clear: HTTP body. Set: UDP, bits
 * 1-2 announces less one, bit 3 ::1. Datagrams: flags, u16 BE length, packet.
 * Flag bit 0 copies our transaction id (bits 4-5 pick) to bytes 4-7. */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <mbt/event.h>
#include <mbt/infohash.h>
#include <mbt/log.h>
#include <mbt/tracker.h>

#ifndef __AFL_FUZZ_TESTCASE_LEN
  ssize_t fuzz_len;
  #define __AFL_FUZZ_TESTCASE_LEN fuzz_len
  unsigned char fuzz_buf[1024000];
  #define __AFL_FUZZ_TESTCASE_BUF fuzz_buf
  #define __AFL_FUZZ_INIT() void sync(void);
  #define __AFL_LOOP(x) ((fuzz_len = read(0, fuzz_buf, sizeof(fuzz_buf))) > 0 ? 1 : 0)
  #define __AFL_INIT() sync()
#endif

#define MSG_MAX 1500
#define NTIDS   4
#define NANN    4

__AFL_FUZZ_INIT()

static struct mbt_ev *ev;
static struct mbt_infohash *ihs[NANN];
static const char peer_id[] = "-MB0000-fuzzfuzzfuzz";

/* Per family: the tracker socket, the wrong source, the tracker address. */
static int tracker_fd[2] = { -1, -1 }, wrong_fd[2] = { -1, -1 };
static struct sockaddr_storage tracker_addr[2];

/* What the tracker saw: recent transaction ids, and our source address. */
static uint32_t tids[NTIDS];
static unsigned ntids;
static struct sockaddr_storage client;
static socklen_t clientlen;
static int calls;

static void
quiet(enum mbt_log_level l, enum mbt_log_component c, const char *fmt, va_list ap,
      void *arg)
{
	(void)l; (void)c; (void)fmt; (void)ap; (void)arg;
}

static void
on_peer(struct mbt_infohash *ih, const char *addr, uint16_t port, void *arg)
{
	(void)ih; (void)addr; (void)port; (void)arg;
	calls++;
}

static void
on_done(struct mbt_infohash *ih, int err, int interval, void *arg)
{
	(void)ih; (void)err; (void)interval; (void)arg;
	calls++;
}

static void
request_init(struct mbt_tracker_request *r, struct mbt_infohash *ih)
{
	memset(r, 0, sizeof(*r));
	r->ev = ev;
	r->ih = ih;
	r->peer_id = (const uint8_t *)peer_id;
	r->listen_port = 6881;
	r->left = 1000;
	r->event = MBT_TRACKER_EVENT_STARTED;
	r->peer_cb = on_peer;
	r->done_cb = on_done;
}

/* The HTTP hook answers at once with the input. */
static int
http_reply(struct mbt_http_request *req, mbt_http_done_fn done, void *done_arg, void *arg)
{
	const uint8_t *body = ((const uint8_t **)arg)[0];
	size_t len = (size_t)(uintptr_t)((const uint8_t **)arg)[1];
	struct mbt_http_response resp = { NULL, len };

	(void)req;
	if (len > 0) {
		if (!(resp.data = malloc(len)))
			return -1;
		memcpy(resp.data, body, len);
	}
	done(&resp, done_arg);
	return 0;
}

static void
run_http(const uint8_t *in, size_t len)
{
	struct mbt_tracker_request r;
	const void *arg[2] = { in, (const void *)(uintptr_t)len };

	request_init(&r, ihs[0]);
	mbt_tracker_http_announce("http://127.0.0.1:9/announce", &r, http_reply, arg);
}

/* Read what the client sent the tracker. */
static void
drain(int f)
{
	uint8_t b[MSG_MAX];
	struct sockaddr_storage from;
	socklen_t fromlen;
	ssize_t n;

	for (;;) {
		fromlen = sizeof(from);
		n = recvfrom(tracker_fd[f], b, sizeof(b), MSG_DONTWAIT,
		             (struct sockaddr *)&from, &fromlen);
		if (n < 0)
			return;
		if (n < 16)
			continue;
		memcpy(&tids[ntids++ % NTIDS], b + 12, 4);
		client = from;
		clientlen = fromlen;
	}
}

static void
flush(int fd)
{
	uint8_t b[MSG_MAX];

	while (recv(fd, b, sizeof(b), MSG_DONTWAIT) >= 0)
		;
}

static void
run_udp(const uint8_t *in, size_t len)
{
	struct mbt_tracker_group *g = NULL;
	struct mbt_tracker_request r;
	int f = (in[0] >> 3) & 1;
	int nann = ((in[0] >> 1) & 3) + 1;
	char url[80], host[INET6_ADDRSTRLEN];
	uint16_t port;
	size_t off = 1;

	if (tracker_fd[f] < 0 || mbt_tracker_group_new(&g) < 0)
		return;
	flush(tracker_fd[f]);
	ntids = 0;
	clientlen = 0;
	if (f) {
		struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&tracker_addr[1];

		inet_ntop(AF_INET6, &s6->sin6_addr, host, sizeof(host));
		port = ntohs(s6->sin6_port);
		snprintf(url, sizeof(url), "udp://[%s]:%u/announce", host, port);
	} else {
		struct sockaddr_in *s4 = (struct sockaddr_in *)&tracker_addr[0];

		inet_ntop(AF_INET, &s4->sin_addr, host, sizeof(host));
		port = ntohs(s4->sin_port);
		snprintf(url, sizeof(url), "udp://%s:%u/announce", host, port);
	}
	for (int i = 0; i < nann; i++) {
		request_init(&r, ihs[i]);
		r.group = g;
		mbt_tracker_udp_announce(url, &r);
	}
	for (int i = 0; i < 4; i++)
		mbt_ev_step(ev, 0);
	drain(f);

	while (off + 3 <= len && clientlen > 0) {
		uint8_t flags = in[off], pkt[MSG_MAX];
		size_t n = (size_t)in[off + 1] << 8 | in[off + 2];
		int fd = (flags & 2) ? wrong_fd[f] : tracker_fd[f];

		off += 3;
		if (n > len - off)
			n = len - off;
		if (n > MSG_MAX)
			n = MSG_MAX;
		memcpy(pkt, in + off, n);
		off += n;
		if ((flags & 1) && n >= 8 && ntids > 0) {
			unsigned k = (flags >> 4) & 3;

			k = k < ntids && k < NTIDS ? k : 0;
			memcpy(pkt + 4, &tids[(ntids - 1 - k) % NTIDS], 4);
		}
		if (sendto(fd, pkt, n, 0, (struct sockaddr *)&client, clientlen) < 0)
			continue;
		for (int i = 0; i < 4; i++)
			mbt_ev_step(ev, 0);
		drain(f);
	}
	mbt_tracker_group_free(g);
	flush(wrong_fd[f]);
}

static int
udp_open(int family, const char *addr, struct sockaddr_storage *out)
{
	struct sockaddr_storage ss;
	socklen_t sl;
	int fd = socket(family, SOCK_DGRAM | SOCK_CLOEXEC, 0);

	if (fd < 0)
		return -1;
	memset(&ss, 0, sizeof(ss));
	if (family == AF_INET) {
		struct sockaddr_in *s4 = (struct sockaddr_in *)&ss;

		s4->sin_family = AF_INET;
		inet_pton(AF_INET, addr, &s4->sin_addr);
		sl = sizeof(*s4);
	} else {
		struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&ss;

		s6->sin6_family = AF_INET6;
		inet_pton(AF_INET6, addr, &s6->sin6_addr);
		sl = sizeof(*s6);
	}
	if (bind(fd, (struct sockaddr *)&ss, sl) < 0 ||
	    getsockname(fd, (struct sockaddr *)&ss, &sl) < 0) {
		close(fd);
		return -1;
	}
	if (out)
		*out = ss;
	return fd;
}

int
main(void)
{
	static const char *hash[NANN] = {
		"ABABABABABABABABABABABABABABABABABABABAB",
		"CDCDCDCDCDCDCDCDCDCDCDCDCDCDCDCDCDCDCDCD",
		"EFEFEFEFEFEFEFEFEFEFEFEFEFEFEFEFEFEFEFEF",
		"0101010101010101010101010101010101010101",
	};

	if (getenv("FUZZ_TRACKER_LOG")) {
		mbt_log_set(mbt_log_stderr, NULL);
		mbt_log_set_debug(~0u);
	} else {
		mbt_log_set(quiet, NULL);
	}
	for (int i = 0; i < NANN; i++)
		if (mbt_infohash_new(&ihs[i], MBT_INFOHASH_SHA1, hash[i]) < 0)
			return 1;
	tracker_fd[0] = udp_open(AF_INET, "127.0.0.1", &tracker_addr[0]);
	wrong_fd[0] = udp_open(AF_INET, "127.0.0.1", NULL);
	tracker_fd[1] = udp_open(AF_INET6, "::1", &tracker_addr[1]);
	wrong_fd[1] = udp_open(AF_INET6, "::1", NULL);
	if (tracker_fd[0] < 0 || wrong_fd[0] < 0)
		return 1;

#ifdef __AFL_HAVE_MANUAL_CONTROL
	__AFL_INIT();
#endif
	/* After the fork. The poll backend runs timers in a fixed order. */
	if (mbt_ev_new_pollable(&ev) < 0)
		return 1;
	unsigned char *buf = __AFL_FUZZ_TESTCASE_BUF;

	while (__AFL_LOOP(10000)) {
		size_t len = (size_t)__AFL_FUZZ_TESTCASE_LEN;

		if (len < 1)
			continue;
		if (buf[0] & 1)
			run_udp(buf, len);
		else
			run_http(buf + 1, len - 1);
	}
	mbt_ev_destroy(ev);
	for (int i = 0; i < NANN; i++)
		mbt_infohash_unref(ihs[i]);
	return 0;
}
