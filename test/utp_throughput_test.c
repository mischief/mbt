// SPDX-License-Identifier: ISC
/*
 * uTP counter-wrap test: push data one-way over loopback UDP through one uTP
 * connection. The 32-bit byte counters start 16 MiB before the 2^32 wrap, so
 * the transfer crosses the wrap. A wrap-unsafe compare wedges the stream.
 *
 * The server only counts bytes. MBT_UTP_MB sets the size in MiB (default 64).
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "mbt/event.h"
#include "mbt/utp.h"
#include "mbt/conn.h"
#include "mbt/log.h"

static struct mbt_ev *g_ev;

#define MiB (1024ULL * 1024)
#define CHUNK 16384

static uint64_t g_target;          /* bytes to transfer */
static uint64_t g_recv;            /* bytes received by server */
static struct mbt_conn *g_server_conn;

static void
server_readcb(struct mbt_conn *c, void *arg)
{
	(void)arg;
	uint8_t tmp[CHUNK];
	ssize_t n;
	while ((n = mbt_conn_read(c, tmp, sizeof(tmp))) > 0) {
		g_recv += (uint64_t)n;
	}
	if (g_recv >= g_target)
		mbt_ev_stop(g_ev);
}

static void
server_accept(struct mbt_utp_ctx *ctx, struct mbt_conn *conn,
              const struct sockaddr *addr, socklen_t addrlen, void *arg)
{
	(void)ctx; (void)addr; (void)addrlen; (void)arg;
	g_server_conn = conn;
	mbt_conn_set_callbacks(conn, server_readcb, NULL, NULL);
	mbt_conn_set_watermark(conn, 1);
}

struct client { uint8_t buf[CHUNK]; uint64_t sent; };

static void client_writecb(struct mbt_conn *c, void *arg);

static void
client_pump(struct mbt_conn *c, struct client *st)
{
	while (st->sent < g_target) {
		size_t chunk = sizeof(st->buf);
		if ((uint64_t)chunk > g_target - st->sent)
			chunk = (size_t)(g_target - st->sent);
		ssize_t n = mbt_conn_write(c, st->buf, chunk);
		if (n == -ENOBUFS) {
			mbt_conn_set_writecb(c, client_writecb, st);
			return;
		}
		if (n < 0)
			return;
		st->sent += (uint64_t)n;
	}
}

static void
client_writecb(struct mbt_conn *c, void *arg)
{
	client_pump(c, arg);
}

static void
client_eventcb(struct mbt_conn *c, int err, void *arg)
{
	struct client *st = arg;
	if (err < 0) { mbt_ev_stop(g_ev); return; }
	client_pump(c, st);
}

static void
make_loopback_addr(struct sockaddr_in *a, uint16_t port)
{
	memset(a, 0, sizeof(*a));
	a->sin_family = AF_INET;
	a->sin_port   = htons(port);
	a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
}

static void
timeout_cb(struct mbt_ev_timer *t, void *arg)
{
	(void)t; (void)arg;
	fprintf(stderr, "throughput test timed out at recv=%llu MB (target %llu MB)\n",
	        (unsigned long long)(g_recv / (1024 * 1024)),
	        (unsigned long long)(g_target / (1024 * 1024)));
	mbt_ev_stop(g_ev);
}

int
main(void)
{
	if (getenv("MBT_UTP_TRACE")) {
		mbt_log_set(mbt_log_stderr, NULL);
		mbt_log_set_debug(MBT_LOG_UTP);
		mbt_log_set_trace(MBT_LOG_UTP);
	}

	unsigned mb = 64;
	const char *env = getenv("MBT_UTP_MB");
	if (env) { unsigned v = (unsigned)atoi(env); if (v) mb = v; }
	g_target      = (uint64_t)mb * MiB;
	g_recv        = 0;
	g_server_conn = NULL;

	printf("utp throughput: pushing %u MiB one-way\n", mb);
	fflush(stdout);

	int rv = mbt_ev_new_default(&g_ev);
	assert(rv == 0);

	struct mbt_utp_ctx *server_ctx = NULL, *client_ctx = NULL;
	rv = mbt_utp_ctx_new(&server_ctx, &(struct mbt_utp_config){.ev = g_ev, .accept_cb = server_accept});
	assert(rv == 0);
	rv = mbt_utp_ctx_new(&client_ctx, &(struct mbt_utp_config){.ev = g_ev});
	assert(rv == 0);

	uint16_t sp = mbt_utp_ctx_port(server_ctx);

	struct client *st = calloc(1, sizeof(*st));
	assert(st);
	for (size_t i = 0; i < sizeof(st->buf); i++)
		st->buf[i] = (uint8_t)(i * 31 + 7);

	struct sockaddr_in dst;
	make_loopback_addr(&dst, sp);

	struct mbt_conn *client_conn = NULL;
	rv = mbt_utp_connect(client_ctx, &client_conn,
	                     (struct sockaddr *)&dst, sizeof(dst),
	                     NULL, client_eventcb, st);
	assert(rv == 0);

	/* A wedged stream sits idle until this fires. */
	struct mbt_ev_timer *to = NULL;
	mbt_ev_timer_new(g_ev, &to, 60ULL * 1000000ULL, timeout_cb, NULL);

	mbt_ev_run(g_ev);
	mbt_ev_timer_free(to);

	printf("final: recv %llu MB of %llu MB\n",
	       (unsigned long long)(g_recv / (1024 * 1024)),
	       (unsigned long long)(g_target / (1024 * 1024)));

	int ok = (g_recv >= g_target);

	mbt_conn_free(client_conn);
	if (g_server_conn) mbt_conn_free(g_server_conn);
	mbt_utp_ctx_free(client_ctx);
	mbt_utp_ctx_free(server_ctx);
	mbt_ev_destroy(g_ev);
	free(st);

	if (!ok) {
		fprintf(stderr, "FAIL: transfer wedged before completion\n");
		return 1;
	}
	printf("PASS utp throughput (crossed the 2^32 counter wrap)\n");
	return 0;
}
