// SPDX-License-Identifier: ISC
/*
 * Fuzz target: PCP replies from the gateway. Byte 0 bit 0 picks UDP or TCP for
 * the map. Then datagrams: flags, u16 BE length, packet. Flag bit 0 copies
 * the nonce of our request to bytes 24-35. */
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
#include <mbt/log.h>
#include <mbt/pcp.h>

#ifndef __AFL_FUZZ_TESTCASE_LEN
  ssize_t fuzz_len;
  #define __AFL_FUZZ_TESTCASE_LEN fuzz_len
  unsigned char fuzz_buf[1024000];
  #define __AFL_FUZZ_TESTCASE_BUF fuzz_buf
  #define __AFL_FUZZ_INIT() void sync(void);
  #define __AFL_LOOP(x) ((fuzz_len = read(0, fuzz_buf, sizeof(fuzz_buf))) > 0 ? 1 : 0)
  #define __AFL_INIT() sync()
#endif

#define PCP_PORT  5351
#define MSG_MAX   512
#define NONCE_OFF 24
#define NONCE_LEN 12

__AFL_FUZZ_INIT()

static struct mbt_ev *ev;
static int gw_fd = -1;
static uint8_t nonce[NONCE_LEN];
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
on_map(const char *addr, uint16_t port, uint32_t lifetime, void *arg)
{
	(void)port; (void)lifetime; (void)arg;
	calls += (int)strlen(addr);
}

/* Read what the client sent the gateway. Keep its address and nonce. */
static void
drain(void)
{
	uint8_t b[MSG_MAX];
	struct sockaddr_storage from;
	socklen_t fromlen;
	ssize_t n;

	for (;;) {
		fromlen = sizeof(from);
		n = recvfrom(gw_fd, b, sizeof(b), MSG_DONTWAIT, (struct sockaddr *)&from, &fromlen);
		if (n < 0)
			return;
		if (n < NONCE_OFF + NONCE_LEN)
			continue;
		memcpy(nonce, b + NONCE_OFF, NONCE_LEN);
		client = from;
		clientlen = fromlen;
	}
}

static void
run(struct mbt_pcp *p, const uint8_t *in, size_t len)
{
	uint8_t pkt[MSG_MAX];
	size_t i = 1;

	clientlen = 0;
	mbt_pcp_map(p, (in[0] & 1) ? 17 : 6, 6881, 300, on_map, NULL);
	for (int k = 0; k < 2; k++)
		mbt_ev_step(ev, 0);
	drain();
	while (clientlen > 0 && i + 3 <= len) {
		uint8_t flags = in[i];
		size_t n = (size_t)in[i + 1] << 8 | in[i + 2];

		i += 3;
		if (n > len - i)
			n = len - i;
		if (n > sizeof(pkt))
			n = sizeof(pkt);
		memcpy(pkt, in + i, n);
		i += n;
		if ((flags & 1) && n >= NONCE_OFF + NONCE_LEN)
			memcpy(pkt + NONCE_OFF, nonce, NONCE_LEN);
		if (sendto(gw_fd, pkt, n, 0, (struct sockaddr *)&client, clientlen) < 0)
			continue;
		for (int k = 0; k < 4; k++)
			mbt_ev_step(ev, 0);
		drain();
	}
	if (mbt_pcp_external_addr(p))
		calls += mbt_pcp_external_port(p);
	calls += mbt_pcp_last_result(p);
}

int
main(void)
{
	struct sockaddr_in sin = { .sin_family = AF_INET, .sin_port = htons(PCP_PORT) };
	unsigned pid = (unsigned)getpid();
	char gw[INET_ADDRSTRLEN];

	mbt_log_set(getenv("FUZZ_PCP_LOG") ? mbt_log_stderr : quiet, NULL);
	/* The PCP port is fixed. An address from the pid lets fuzzers run side by side. */
	snprintf(gw, sizeof(gw), "127.%u.%u.%u", 1 + (pid >> 14) % 250, 1 + ((pid >> 7) & 0x7f),
	         1 + (pid & 0x7f));
	inet_pton(AF_INET, gw, &sin.sin_addr);
	gw_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (gw_fd < 0 || bind(gw_fd, (struct sockaddr *)&sin, sizeof(sin)) < 0)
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
		struct mbt_pcp *p = NULL;

		if (len < 1 || mbt_pcp_new(&p, ev, gw) < 0)
			continue;
		run(p, buf, len);
		mbt_pcp_free(p);
		drain();
	}
	mbt_ev_destroy(ev);
	return 0;
}
