// SPDX-License-Identifier: ISC
/*
 * Fuzz target: requests to the UDP and HTTP tracker servers on one store.
 * Records: flags, u16 BE length, bytes. Flag bits 0-1 pick the source, bit 2
 * sends HTTP, bit 3 copies the source's last connection id to bytes 0-7. */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <mbt/event.h>
#include <mbt/log.h>
#include <mbt/tracker_server.h>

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
#define MSG_MAX  2048
#define HTTP_MAX 5000

__AFL_FUZZ_INIT()

static struct mbt_ev *ev;
static const char *source_name[NSOURCES] = { "127.0.0.1", "127.0.0.2", "127.0.0.3", "::1" };
static struct sockaddr_storage source[NSOURCES];
static int udp_fd[NSOURCES];
static uint8_t cid[NSOURCES][8];
static uint16_t udp_port, http_port;

static void
quiet(enum mbt_log_level l, enum mbt_log_component c, const char *fmt, va_list ap,
      void *arg)
{
	(void)l; (void)c; (void)fmt; (void)ap; (void)arg;
}

static socklen_t
addr_len(const struct sockaddr_storage *ss)
{
	return ss->ss_family == AF_INET ? sizeof(struct sockaddr_in)
	                                : sizeof(struct sockaddr_in6);
}

static void
addr_set(struct sockaddr_storage *ss, const char *addr, uint16_t port)
{
	struct sockaddr_in *s4 = (struct sockaddr_in *)ss;
	struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)ss;

	memset(ss, 0, sizeof(*ss));
	if (inet_pton(AF_INET, addr, &s4->sin_addr) > 0) {
		s4->sin_family = AF_INET;
		s4->sin_port = htons(port);
	} else {
		inet_pton(AF_INET6, addr, &s6->sin6_addr);
		s6->sin6_family = AF_INET6;
		s6->sin6_port = htons(port);
	}
}

static void
steps(int n)
{
	for (int i = 0; i < n; i++)
		mbt_ev_step(ev, 0);
}

/* Read the replies to source s, and keep a connection id. */
static void
udp_drain(int s)
{
	uint8_t b[MSG_MAX];
	ssize_t n;

	while ((n = recv(udp_fd[s], b, sizeof(b), MSG_DONTWAIT)) >= 0)
		if (n == 16 && memcmp(b, "\0\0\0\0", 4) == 0)
			memcpy(cid[s], b + 8, 8);
}

static void
udp_send(int s, uint16_t port, const uint8_t *pkt, size_t n)
{
	struct sockaddr_storage dst;

	addr_set(&dst, source[s].ss_family == AF_INET ? "127.0.0.1" : "::1", port);
	if (sendto(udp_fd[s], pkt, n, 0, (struct sockaddr *)&dst, addr_len(&dst)) < 0)
		return;
	steps(2);
	udp_drain(s);
}

/* One request on its own connection. The server replies at a newline. */
static void
http_send(int s, uint16_t port, const uint8_t *req, size_t n)
{
	struct sockaddr_storage src = source[s], dst;
	uint8_t b[4096];
	int fd = socket(src.ss_family, SOCK_STREAM | SOCK_CLOEXEC, 0);

	if (fd < 0)
		return;
	addr_set(&dst, src.ss_family == AF_INET ? "127.0.0.1" : "::1", port);
	if (bind(fd, (struct sockaddr *)&src, addr_len(&src)) < 0 ||
	    connect(fd, (struct sockaddr *)&dst, addr_len(&dst)) < 0)
		goto out;
	steps(2);
	if (n > 0 && send(fd, req, n, MSG_NOSIGNAL) < 0)
		goto out;
	for (int i = 0; i < 8; i++) {
		ssize_t r;

		steps(1);
		while ((r = recv(fd, b, sizeof(b), MSG_DONTWAIT)) > 0)
			;
		if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK))
			break;
	}
out:
	/* Reset: no socket stays on the server port to block the next bind. */
	setsockopt(fd, SOL_SOCKET, SO_LINGER, &(struct linger){ 1, 0 }, sizeof(struct linger));
	close(fd);
}

/* A bind to port 0 can fail in the other family. Use the same ports in each run. */
static int
pick_ports(void)
{
	struct mbt_tracker_server *ts = NULL;
	struct mbt_tracker_http *th = NULL;
	int rv = -1;

	for (int i = 0; i < 100 && rv < 0; i++) {
		if (mbt_tracker_server_new(&ts, ev, 0, NULL) < 0)
			continue;
		if (mbt_tracker_http_new(&th, ev, 0, NULL) == 0) {
			udp_port = mbt_tracker_server_port(ts);
			http_port = mbt_tracker_http_port(th);
			mbt_tracker_http_free(th);
			rv = 0;
		}
		mbt_tracker_server_free(ts);
	}
	return rv;
}

static void
run(const uint8_t *in, size_t len)
{
	struct mbt_tracker_store *store = NULL;
	struct mbt_tracker_server *ts = NULL;
	struct mbt_tracker_http *th = NULL;
	size_t off = 0;

	if (mbt_tracker_store_new(&store) < 0)
		return;
	if (mbt_tracker_server_new(&ts, ev, udp_port, store) < 0 ||
	    mbt_tracker_http_new(&th, ev, http_port, store) < 0)
		goto out;
	memset(cid, 0, sizeof(cid));
	while (off + 3 <= len) {
		uint8_t flags = in[off], pkt[HTTP_MAX];
		size_t n = (size_t)in[off + 1] << 8 | in[off + 2];
		int s = flags & 3;

		off += 3;
		if (n > len - off)
			n = len - off;
		if (n > ((flags & 4) ? HTTP_MAX : MSG_MAX))
			n = (flags & 4) ? HTTP_MAX : MSG_MAX;
		memcpy(pkt, in + off, n);
		off += n;
		if (udp_fd[s] < 0)
			continue;
		if ((flags & 8) && n >= 8)
			memcpy(pkt, cid[s], 8);
		if (flags & 4)
			http_send(s, http_port, pkt, n);
		else
			udp_send(s, udp_port, pkt, n);
	}
out:
	if (th)
		mbt_tracker_http_free(th);
	if (ts)
		mbt_tracker_server_free(ts);
	mbt_tracker_store_free(store);
	steps(2);
}

int
main(void)
{
	if (getenv("FUZZ_TRACKERD_LOG")) {
		mbt_log_set(mbt_log_stderr, NULL);
		mbt_log_set_debug(~0u);
	} else {
		mbt_log_set(quiet, NULL);
	}
	for (int s = 0; s < NSOURCES; s++) {
		socklen_t sl = sizeof(source[s]);

		addr_set(&source[s], source_name[s], 0);
		udp_fd[s] = socket(source[s].ss_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		if (udp_fd[s] >= 0 &&
		    (bind(udp_fd[s], (struct sockaddr *)&source[s], addr_len(&source[s])) < 0 ||
		     getsockname(udp_fd[s], (struct sockaddr *)&source[s], &sl) < 0)) {
			close(udp_fd[s]);
			udp_fd[s] = -1;
		}
		/* HTTP binds the address with a new port. */
		if (source[s].ss_family == AF_INET)
			((struct sockaddr_in *)&source[s])->sin_port = 0;
		else
			((struct sockaddr_in6 *)&source[s])->sin6_port = 0;
	}
	if (udp_fd[0] < 0)
		return 1;

#ifdef __AFL_HAVE_MANUAL_CONTROL
	__AFL_INIT();
#endif
	if (mbt_ev_new_pollable(&ev) < 0 || pick_ports() < 0)
		return 1;
	unsigned char *buf = __AFL_FUZZ_TESTCASE_BUF;

	while (__AFL_LOOP(10000)) {
		size_t len = (size_t)__AFL_FUZZ_TESTCASE_LEN;

		run(buf, len);
	}
	mbt_ev_destroy(ev);
	return 0;
}
