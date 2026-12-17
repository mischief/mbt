// SPDX-License-Identifier: ISC
/*
 * The udp_mux tx queue and receive path over loopback: queue order, batch
 * splits, the UDP_SEGMENT and sendmmsg sends, the GRO split on receive, and
 * the drop of a datagram that is too large.
 */
#include <assert.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <unistd.h>

#include "mbt/event.h"
#include "../udp_mux.c"

#define TAG 0x01                /* first byte: a uTP data packet */

static struct mbt_ev *ev;

/* The largest buffer the system takes: no datagram of a burst drops. */
static void
big_rcvbuf(int fd)
{
	int big = 4 << 20;

	while (big >= (256 << 10) &&
	       setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &big, sizeof(big)) < 0)
		big /= 2;
	assert(big >= (256 << 10));
}

static int
udp_sock(int family, struct sockaddr_storage *ss, socklen_t *len)
{
	int fd = socket(family, SOCK_DGRAM, 0);

	assert(fd >= 0);
	memset(ss, 0, sizeof(*ss));
	ss->ss_family = (sa_family_t)family;
	if (family == AF_INET) {
		struct sockaddr_in *s4 = (struct sockaddr_in *)ss;
		s4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		*len = sizeof(*s4);
	} else {
		struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)ss;
		s6->sin6_addr = in6addr_loopback;
		*len = sizeof(*s6);
	}
	big_rcvbuf(fd);
	assert(bind(fd, (struct sockaddr *)ss, *len) == 0);
	assert(getsockname(fd, (struct sockaddr *)ss, len) == 0);
	assert(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
	return fd;
}

/* Some systems deliver loopback datagrams later: wait up to ms for one. */
static ssize_t
recv_wait(int fd, void *b, size_t len, int ms)
{
	struct pollfd p = {.fd = fd, .events = POLLIN};

	if (poll(&p, 1, ms) <= 0) {
		errno = EAGAIN;
		return -1;
	}
	return recv(fd, b, len, 0);
}

/* Datagram k: TAG, k, then a pattern of k. */
static void
fill(uint8_t *b, size_t len, unsigned k)
{
	b[0] = TAG;
	b[1] = (uint8_t)k;
	for (size_t i = 2; i < len; i++)
		b[i] = (uint8_t)(k * 13 + i);
}

static void
check(const uint8_t *b, size_t n, size_t len, unsigned k)
{
	uint8_t want[UDP_RECV_MAX];

	if (n != len)
		fprintf(stderr, "datagram %u: got %zu bytes, want %zu\n", k, n, len);
	assert(n == len);
	fill(want, len, k);
	assert(memcmp(b, want, len) == 0);
}

struct plan { int dst; size_t len; };

/* Queue the plan while corked, then check each socket gets its part in order. */
static void
run_queue(struct mbt_udp_mux *m, int no_gso)
{
	struct sockaddr_storage ss[3];
	socklen_t sl[3];
	int fd[3];
	struct plan p[200];
	int np = 0;
	uint8_t b[2048];

	fd[0] = udp_sock(AF_INET, &ss[0], &sl[0]);
	fd[1] = udp_sock(AF_INET, &ss[1], &sl[1]);
	fd[2] = m->listener.fd6 >= 0 ? udp_sock(AF_INET6, &ss[2], &sl[2]) : -1;
	m->no_gso = no_gso;

	for (int i = 0; i < 5; i++) p[np++] = (struct plan){0, 1420};
	p[np++] = (struct plan){0, 300};        /* a short last segment */
	for (int i = 0; i < 3; i++) p[np++] = (struct plan){0, 1420};
	p[np++] = (struct plan){0, 1500};       /* larger than the run */
	for (int i = 0; i < 2; i++) p[np++] = (struct plan){1, 20};
	if (fd[2] >= 0)
		p[np++] = (struct plan){2, 100};
	for (int i = 0; i < 70; i++) p[np++] = (struct plan){0, 1000};  /* > UDP_TX_MAX */
	for (int i = 0; i < 50; i++) p[np++] = (struct plan){0, 1460};  /* > UDP_GSO_MAX */
	p[np++] = (struct plan){0, 1};

	mbt_udp_mux_cork(m);
	mbt_udp_mux_cork(m);
	for (int k = 0; k < np; k++) {
		fill(b, p[k].len, (unsigned)k);
		assert(mbt_udp_mux_queue(m, b, p[k].len, (struct sockaddr *)&ss[p[k].dst],
		                         sl[p[k].dst]) == 0);
	}
	mbt_udp_mux_uncork(m);
	assert(m->tx_n > 0);            /* still corked */
	mbt_udp_mux_uncork(m);

	for (int d = 0; d < 3; d++) {
		if (fd[d] < 0)
			continue;
		for (int k = 0; k < np; k++) {
			if (p[k].dst != d)
				continue;
			ssize_t n = recv_wait(fd[d], b, sizeof(b), 1000);
			if (n < 0)
				fprintf(stderr, "datagram %d: %s\n", k, strerror(errno));
			assert(n >= 0);
			check(b, (size_t)n, p[k].len, (unsigned)k);
		}
		assert(recv_wait(fd[d], b, sizeof(b), 50) < 0);
		close(fd[d]);
	}

	/* A plain send while corked goes after the datagrams in the queue. */
	fd[0] = udp_sock(AF_INET, &ss[0], &sl[0]);
	mbt_udp_mux_cork(m);
	fill(b, 50, 1);
	assert(mbt_udp_mux_queue(m, b, 50, (struct sockaddr *)&ss[0], sl[0]) == 0);
	assert(recv_wait(fd[0], b, sizeof(b), 50) < 0);
	fill(b, 60, 2);
	assert(mbt_udp_mux_sendto(m, b, 60, (struct sockaddr *)&ss[0], sl[0]) == 0);
	mbt_udp_mux_uncork(m);
	check(b, (size_t)recv_wait(fd[0], b, sizeof(b), 1000), 50, 1);
	check(b, (size_t)recv_wait(fd[0], b, sizeof(b), 1000), 60, 2);
	close(fd[0]);
	printf("udp_mux: queue ok (no_gso %d)\n", no_gso);
}

static unsigned got;
static size_t got_len[200];

static int
on_utp(const void *buf, size_t len, const struct sockaddr *src, socklen_t srclen,
       void *arg)
{
	(void)src; (void)srclen; (void)arg;
	assert(got < 200);
	check(buf, len, got_len[got], got);
	got++;
	return 1;
}

/* A burst from one mux to another: the receiver splits each coalesced read. */
static void
run_recv(struct mbt_udp_mux *tx, struct mbt_udp_mux *rx)
{
	struct sockaddr_in dst = {.sin_family = AF_INET,
	    .sin_port = htons(mbt_udp_mux_port(rx)),
	    .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
	struct sockaddr_storage ss;
	socklen_t sl;
	uint8_t b[2048];
	unsigned np = 0;
	int fd = udp_sock(AF_INET, &ss, &sl);

	mbt_udp_mux_set_utp(rx, on_utp, NULL);
	got = 0;
	tx->no_gso = 0;
	mbt_udp_mux_cork(tx);
	for (int i = 0; i < 40; i++) got_len[np++] = 1420;
	got_len[np++] = 700;
	for (int i = 0; i < 10; i++) got_len[np++] = 1200;
	for (unsigned k = 0; k < np; k++) {
		fill(b, got_len[k], k);
		assert(mbt_udp_mux_queue(tx, b, got_len[k], (struct sockaddr *)&dst,
		                         sizeof(dst)) == 0);
	}
	mbt_udp_mux_uncork(tx);
	/* Too large for the mux: dropped, and the next one still arrives. */
	memset(b, TAG, sizeof(b));
	assert(sendto(fd, b, 2000, 0, (struct sockaddr *)&dst, sizeof(dst)) == 2000);
	got_len[np] = 10;
	fill(b, 10, np++);
	assert(sendto(fd, b, 10, 0, (struct sockaddr *)&dst, sizeof(dst)) == 10);

	for (int i = 0; i < 100 && got < np; i++)
		mbt_ev_step(ev, 10);
	if (got != np)
		fprintf(stderr, "received %u of %u\n", got, np);
	assert(got == np);
	close(fd);
	printf("udp_mux: recv ok (gro %d)\n",
#ifdef HAVE_UDP_GRO
	       rx->gro
#else
	       0
#endif
	);
}

int
main(void)
{
	struct mbt_udp_mux *a, *b;

	setvbuf(stdout, NULL, _IONBF, 0);
	assert(mbt_ev_new_default(&ev) == 0);
	assert(mbt_udp_mux_new(&a, ev, 0) == 0);
	assert(mbt_udp_mux_new(&b, ev, 0) == 0);
	big_rcvbuf(b->listener.fd4);
	run_queue(a, 0);
#ifdef HAVE_UDP_GSO
	assert(!a->no_gso);             /* the kernel took every UDP_SEGMENT send */
#endif
	run_queue(a, 1);
	run_recv(a, b);
#ifdef HAVE_UDP_GRO
	{
		int zero = 0;
		b->gro = 0;
		(void)setsockopt(b->listener.fd4, SOL_UDP, UDP_GRO, &zero, sizeof(zero));
		run_recv(a, b);
	}
#endif
	mbt_udp_mux_free(a);
	mbt_udp_mux_free(b);
	mbt_ev_destroy(ev);
	puts("udp_mux: ok");
	return 0;
}
