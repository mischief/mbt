// SPDX-License-Identifier: ISC
/*
 * Fuzz target: uTP datagrams to a live context. Input: a mode byte, then
 * datagrams: 1 source byte, 2 length bytes (big endian), the packet. Mode
 * bit 0 dials source 0 first. Connections echo. Our ids are 0x1000.
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <mbt/conn.h>
#include <mbt/event.h>
#include <mbt/log.h>
#include <mbt/utp.h>
#include "internal.h"
#include "udp_mux.h"

#ifndef __AFL_FUZZ_TESTCASE_LEN
  ssize_t fuzz_len;
  #define __AFL_FUZZ_TESTCASE_LEN fuzz_len
  unsigned char fuzz_buf[1024000];
  #define __AFL_FUZZ_TESTCASE_BUF fuzz_buf
  #define __AFL_FUZZ_INIT() void sync(void);
  #define __AFL_LOOP(x) ((fuzz_len = read(0, fuzz_buf, sizeof(fuzz_buf))) > 0 ? 1 : 0)
  #define __AFL_INIT() sync()
#endif

#define NSOURCES 4
#define NCONNS   16
#define MSG_MAX  1500

__AFL_FUZZ_INIT()

static struct mbt_ev *ev;
static struct mbt_udp_mux *mux;
static struct sockaddr_storage sources[NSOURCES];
static struct mbt_conn *conns[NCONNS];
static int dead[NCONNS];
static int dialing[NCONNS];

static void
set_source(struct sockaddr_storage *ss, const char *addr, uint16_t port)
{
	struct sockaddr_in *s4 = (struct sockaddr_in *)ss;
	struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)ss;

	if (inet_pton(AF_INET, addr, &s4->sin_addr) > 0) {
		s4->sin_family = AF_INET;
		s4->sin_port = htons(port);
	} else {
		inet_pton(AF_INET6, addr, &s6->sin6_addr);
		s6->sin6_family = AF_INET6;
		s6->sin6_port = htons(port);
	}
}

static socklen_t
source_len(const struct sockaddr_storage *ss)
{
	return ss->ss_family == AF_INET ? sizeof(struct sockaddr_in)
	                                : sizeof(struct sockaddr_in6);
}

static void
quiet(enum mbt_log_level l, enum mbt_log_component c, const char *fmt, va_list ap,
      void *arg)
{
	(void)l; (void)c; (void)fmt; (void)ap; (void)arg;
}

/* Send nothing: every datagram is lost on the wire. */
static int
drop_tx(struct mbt_utp_ctx *ctx, const void *buf, size_t len,
        const struct sockaddr *dst, socklen_t dstlen, void *arg)
{
	(void)ctx; (void)buf; (void)len; (void)dst; (void)dstlen; (void)arg;
	return 0;
}

static void
on_read(struct mbt_conn *c, void *arg)
{
	uint8_t b[4096];
	ssize_t n;

	(void)arg;
	while ((n = mbt_conn_read(c, b, sizeof(b))) > 0)
		if (mbt_conn_write(c, b, (size_t)n) < 0)
			break;
}

/* A dial reports 0 when it connects. Otherwise free the connection after
 * the loop step, as a peer does. */
static void
on_event(struct mbt_conn *c, int err, void *arg)
{
	int i = (int)(intptr_t)arg - 1;

	(void)c;
	if (dialing[i] && err == 0)
		dialing[i] = 0;
	else
		dead[i] = 1;
}

static int
track(struct mbt_conn *c)
{
	for (int i = 0; i < NCONNS; i++)
		if (!conns[i]) {
			conns[i] = c;
			dead[i] = 0;
			dialing[i] = 0;
			return i;
		}
	return -1;
}

static void
on_accept(struct mbt_utp_ctx *ctx, struct mbt_conn *c, const struct sockaddr *addr,
          socklen_t addrlen, void *arg)
{
	int i = track(c);

	(void)ctx; (void)addr; (void)addrlen; (void)arg;
	if (i < 0) {
		mbt_conn_free(c);
		return;
	}
	mbt_conn_set_callbacks(c, on_read, on_event, (void *)(intptr_t)(i + 1));
}

static void
reap(void)
{
	for (int i = 0; i < NCONNS; i++)
		if (conns[i] && dead[i]) {
			mbt_conn_free(conns[i]);
			conns[i] = NULL;
		}
}

static void
run(const uint8_t *in, size_t len)
{
	struct mbt_utp_ctx *ctx = NULL;
	size_t off = 1;

	if (len < 1 || mbt_utp_ctx_new_mux(&ctx, &(struct mbt_utp_config){.ev = ev, .accept_cb = on_accept}, mux) < 0)
		return;
	mbt_utp_ctx_set_tx_hook(ctx, drop_tx, NULL);
	if (in[0] & 1) {
		struct mbt_conn *c = NULL;
		int i = track(NULL);

		dialing[i] = 1;
		if (mbt_utp_connect(ctx, &c, (struct sockaddr *)&sources[0],
		    source_len(&sources[0]), on_read, on_event,
		    (void *)(intptr_t)(i + 1)) == 0)
			conns[i] = c;
	}
	while (off + 3 <= len) {
		const struct sockaddr_storage *src = &sources[in[off] % NSOURCES];
		size_t n = (size_t)in[off + 1] << 8 | in[off + 2];

		off += 3;
		if (n > len - off)
			n = len - off;
		if (n > MSG_MAX)
			n = MSG_MAX;
		mbt_utp_recv(ctx, in + off, n, (const struct sockaddr *)src, source_len(src));
		off += n;
		/* Run the zero-delay timers that the packet started. */
		for (int i = 0; i < 8; i++)
			mbt_ev_step(ev, 0);
		reap();
	}
	for (int i = 0; i < NCONNS; i++)
		if (conns[i]) {
			mbt_conn_free(conns[i]);
			conns[i] = NULL;
		}
	mbt_utp_ctx_free(ctx);
}

int
main(void)
{
	if (getenv("FUZZ_UTP_LOG")) {
		mbt_log_set(mbt_log_stderr, NULL);
		mbt_log_set_debug(~0u);
		mbt_log_set_trace(~0u);
	} else {
		mbt_log_set(quiet, NULL);
	}
	set_source(&sources[0], "127.0.0.1", 9);
	set_source(&sources[1], "192.0.2.7", 6881);
	set_source(&sources[2], "::1", 9);
	set_source(&sources[3], "2001:db8::7", 6881);

#ifdef __AFL_HAVE_MANUAL_CONTROL
	__AFL_INIT();
#endif
	/* After the fork. The poll backend runs timers in a fixed order. */
	if (mbt_ev_new_pollable(&ev) < 0)
		return 1;
	/* One socket for all runs: each bind could get a different result. */
	if (mbt_udp_mux_new(&mux, ev, 0) < 0)
		return 1;
	unsigned char *buf = __AFL_FUZZ_TESTCASE_BUF;

	while (__AFL_LOOP(10000)) {
		size_t len = (size_t)__AFL_FUZZ_TESTCASE_LEN;

		run(buf, len);
	}
	mbt_udp_mux_free(mux);
	mbt_ev_destroy(ev);
	return 0;
}
