// SPDX-License-Identifier: ISC
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/udp.h>
#include <arpa/inet.h>

#include "udp_mux.h"
#include "net.h"
#include "mbt/log.h"
#include "mbt/ratelimit.h"
#include "banned.h"

/*
 * Many uTP peers are multiplexed onto one shared UDP socket, so datagrams pile
 * up while we service others. Reading one datagram per event-loop wakeup is
 * ~3x slower on a busy swarm than draining a batch each wakeup -- the dominant
 * cost is the event-loop iteration (epoll + timers + dispatch), not the recv
 * syscall, so we want to clear the backlog in as few wakeups as possible.
 *
 * UDP_RECV_BATCH is how many datagrams we drain per wakeup. This is NOT a
 * free knob: on a 2-seeder/5-leecher uTP swarm there is a sharp cliff around
 * 13-15 datagrams/wakeup -- below it throughput collapses to the
 * one-per-wakeup case (~61s to complete), at/above it we get the win (~19-22s).
 * 16 sits just past the cliff. Do not lower it.
 *
 * (We measured recvmmsg(2) here too; at the same per-wakeup count it was
 * identical to this recvfrom loop -- the win is the draining, not syscall
 * batching -- so we kept the loop: one buffer, no feature detection, portable.)
 */
#define UDP_RECV_BATCH 16

/* The tx queue holds datagrams while the mux is corked. */
#define UDP_TX_MAX  64
#define UDP_GSO_MAX 65000       /* bytes in one segmented send */

struct udp_tx {
	uint32_t off;
	uint16_t len;
	int fd;
	socklen_t dstlen;
	struct sockaddr_storage dst;
};

struct mbt_udp_mux {
	struct mbt_listener listener;
	mbt_udp_handler utp_h;
	void *utp_arg;
	mbt_udp_handler dht_h;
	void *dht_arg;
	mbt_udp_handler tracker_h;
	void *tracker_arg;
	struct mbt_ratelimit *trunc_rl;  /* throttles the oversized-datagram warning */
	int cork;
	int no_gso;                      /* the kernel refused UDP_SEGMENT */
	int tx_n;
	uint32_t tx_used;
	struct udp_tx tx[UDP_TX_MAX];
	uint8_t tx_buf[UDP_TX_MAX * UDP_RECV_MAX];
#ifdef HAVE_UDP_GRO
	int gro;                         /* the sockets take UDP_GRO */
	uint8_t rx_buf[65536];
#endif
};

/* uTP first byte == (type<<4)|version, version==1, type 0..4 (ST_DATA..ST_SYN). */
static int
looks_like_utp(uint8_t b)
{
	return (b & 0x0f) == 1 && (b >> 4) <= 4;
}

/* An oversized datagram was truncated into our buffer; log (rate-limited) and
 * drop it -- feeding a truncated packet to the uTP/DHT parsers would corrupt
 * the stream. uTP retransmits, DHT retries, so dropping is safe. */
static void
udp_mux_truncated(struct mbt_udp_mux *m, const struct sockaddr_storage *src)
{
	if (mbt_ratelimit_allow(m->trunc_rl, 10)) {  /* rate=1/s, cost 10 => 1/10s */
		char addr[INET6_ADDRSTRLEN + 8];  /* "[<ipv6>]:port" */
		mbt_log_debug(MBT_LOG_UTP,
		    "udp_mux: datagram from %s larger than %d bytes; truncated and dropped",
		    mbt_sockaddr_str(src, addr, sizeof(addr)), UDP_RECV_MAX);
	}
}

/* Demux one datagram on its first byte and hand it to the right consumer. */
static void
udp_mux_dispatch(struct mbt_udp_mux *m, const uint8_t *buf, size_t n,
                 struct sockaddr *src, socklen_t srclen)
{
	if (n == 0)
		return;
	if (looks_like_utp(buf[0])) {
		if (m->utp_h)
			m->utp_h(buf, n, src, srclen, m->utp_arg);
	} else if (buf[0] == 'd') {
		if (m->dht_h)
			m->dht_h(buf, n, src, srclen, m->dht_arg);
	} else if (buf[0] == 0) {
		if (m->tracker_h)
			m->tracker_h(buf, n, src, srclen, m->tracker_arg);
	}
	/* unrecognized: drop */
}

static int
same_dst(const struct udp_tx *a, const struct udp_tx *b)
{
	return a->fd == b->fd && a->dstlen == b->dstlen &&
	       memcmp(&a->dst, &b->dst, a->dstlen) == 0;
}

#ifdef HAVE_UDP_GSO
/* The length of the run at i that one UDP_SEGMENT send can carry: one
 * destination, and all datagrams of one size but the last. */
static int
gso_run(const struct mbt_udp_mux *m, int i)
{
	const struct udp_tx *a = &m->tx[i];
	uint32_t bytes = a->len;
	int j = i + 1;

	while (j < m->tx_n && same_dst(a, &m->tx[j]) && m->tx[j].len <= a->len &&
	       bytes + m->tx[j].len <= UDP_GSO_MAX) {
		bytes += m->tx[j].len;
		if (m->tx[j++].len < a->len)
			break;
	}
	return j - i;
}

/* Send n datagrams as one buffer that the kernel cuts into segments.
 * Return 0 when the kernel refuses UDP_SEGMENT. */
static int
gso_send(struct mbt_udp_mux *m, int i, int n)
{
	struct udp_tx *a = &m->tx[i];
	struct udp_tx *z = &m->tx[i + n - 1];
	union {
		char buf[CMSG_SPACE(sizeof(uint16_t))];
		struct cmsghdr align;
	} u;
	struct iovec iov = {m->tx_buf + a->off, z->off + z->len - a->off};
	struct msghdr msg = {.msg_name = &a->dst, .msg_namelen = a->dstlen,
	    .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf,
	    .msg_controllen = sizeof(u.buf)};
	struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
	uint16_t seg = a->len;

	memset(&u, 0, sizeof(u));
	c->cmsg_level = SOL_UDP;
	c->cmsg_type = UDP_SEGMENT;
	c->cmsg_len = CMSG_LEN(sizeof(seg));
	memcpy(CMSG_DATA(c), &seg, sizeof(seg));
	if (sendmsg(a->fd, &msg, 0) >= 0)
		return 1;
	/* EIO: the device cannot do the checksum. */
	if (errno == EINVAL || errno == ENOPROTOOPT || errno == EIO ||
	    errno == EOPNOTSUPP) {
		mbt_log_debug(MBT_LOG_UTP, "udp_mux: no UDP_SEGMENT: %s", strerror(errno));
		m->no_gso = 1;
		return 0;
	}
	return 1;	/* another error drops the datagrams, as sendto would */
}
#endif

/* Send datagrams i to i+n-1, which share one socket. */
static void
plain_send(struct mbt_udp_mux *m, int i, int n)
{
#ifdef HAVE_SENDMMSG
	struct mmsghdr v[UDP_TX_MAX];
	struct iovec iov[UDP_TX_MAX];

	memset(v, 0, sizeof(*v) * (size_t)n);
	for (int k = 0; k < n; k++) {
		struct udp_tx *t = &m->tx[i + k];
		iov[k].iov_base = m->tx_buf + t->off;
		iov[k].iov_len = t->len;
		v[k].msg_hdr.msg_name = &t->dst;
		v[k].msg_hdr.msg_namelen = t->dstlen;
		v[k].msg_hdr.msg_iov = &iov[k];
		v[k].msg_hdr.msg_iovlen = 1;
	}
	for (int k = 0; k < n;) {
		int r = sendmmsg(m->tx[i].fd, v + k, (unsigned)(n - k), 0);
		/* An error drops the first datagram left, as sendto would. */
		k += r > 0 ? r : 1;
	}
#else
	for (int k = i; k < i + n; k++) {
		struct udp_tx *t = &m->tx[k];
		(void)sendto(t->fd, m->tx_buf + t->off, t->len, 0,
		             (struct sockaddr *)&t->dst, t->dstlen);
	}
#endif
}

/* Send the tx queue in order. */
static void
udp_mux_flush(struct mbt_udp_mux *m)
{
	int i = 0;

	while (i < m->tx_n) {
		int n = 1;
#ifdef HAVE_UDP_GSO
		if (!m->no_gso) {
			n = gso_run(m, i);
			if (n > 1 && gso_send(m, i, n)) {
				i += n;
				continue;
			}
			n = 1;
			if (!m->no_gso) {
				plain_send(m, i, 1);
				i++;
				continue;
			}
		}
#endif
		while (i + n < m->tx_n && m->tx[i + n].fd == m->tx[i].fd)
			n++;
		plain_send(m, i, n);
		i += n;
	}
	m->tx_n = 0;
	m->tx_used = 0;
}

#ifdef HAVE_UDP_GRO
/* The segment size of a coalesced read, or 0 for one datagram. */
static int
gro_size(struct msghdr *msg)
{
	for (struct cmsghdr *c = CMSG_FIRSTHDR(msg); c; c = CMSG_NXTHDR(msg, c)) {
		int v;
		if (c->cmsg_level != SOL_UDP || c->cmsg_type != UDP_GRO)
			continue;
		memcpy(&v, CMSG_DATA(c), sizeof(v));
		return v;
	}
	return 0;
}

/* One read can hold many datagrams of one sender, each seg bytes but the last. */
static void
gro_recv(struct mbt_udp_mux *m, int fd)
{
	for (int i = 0; i < UDP_RECV_BATCH; i++) {
		struct sockaddr_storage src;
		union {
			char buf[CMSG_SPACE(sizeof(int))];
			struct cmsghdr align;
		} u;
		struct iovec iov = {m->rx_buf, sizeof(m->rx_buf)};
		struct msghdr msg = {.msg_name = &src, .msg_namelen = sizeof(src),
		    .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf,
		    .msg_controllen = sizeof(u.buf)};
		ssize_t n = recvmsg(fd, &msg, MSG_DONTWAIT | MSG_TRUNC);
		size_t seg;

		if (n <= 0)
			return;
		seg = (size_t)gro_size(&msg);
		if (seg == 0)
			seg = (size_t)n;
		if ((msg.msg_flags & MSG_TRUNC) || seg > UDP_RECV_MAX) {
			udp_mux_truncated(m, &src);
			continue;
		}
		for (size_t off = 0; off < (size_t)n; off += seg) {
			size_t len = (size_t)n - off < seg ? (size_t)n - off : seg;
			udp_mux_dispatch(m, m->rx_buf + off, len,
			                 (struct sockaddr *)&src, msg.msg_namelen);
		}
	}
}
#endif

static void
udp_mux_recv(struct mbt_ev_io *io, int fd, uint32_t events, void *arg)
{
	(void)io; (void)events;
	struct mbt_udp_mux *m = arg;

	/* Drain up to UDP_RECV_BATCH datagrams per wakeup. The buffer has one
	 * spare byte: a read that fills it was a datagram too large, which is
	 * dropped. Some systems give the cut length even with MSG_TRUNC. Any
	 * remainder fires the event again, so a flood can't starve the loop. */
	uint8_t buf[UDP_RECV_MAX + 1];
	mbt_udp_mux_cork(m);
#ifdef HAVE_UDP_GRO
	if (m->gro) {
		gro_recv(m, fd);
		mbt_udp_mux_uncork(m);
		return;
	}
#endif
	for (int i = 0; i < UDP_RECV_BATCH; i++) {
		struct sockaddr_storage src;
		socklen_t srclen = sizeof(src);
		ssize_t n = recvfrom(fd, buf, sizeof(buf), MSG_DONTWAIT | MSG_TRUNC,
		                     (struct sockaddr *)&src, &srclen);
		if (n <= 0)
			break;
		if ((size_t)n > UDP_RECV_MAX) {
			udp_mux_truncated(m, &src);
			continue;
		}
		udp_mux_dispatch(m, buf, (size_t)n, (struct sockaddr *)&src, srclen);
	}
	mbt_udp_mux_uncork(m);
}

int
mbt_udp_mux_new(struct mbt_udp_mux **out, struct mbt_ev *ev, uint16_t port)
{
	struct mbt_udp_mux *m = calloc(1, sizeof(*m));
	if (!m)
		return -ENOMEM;

	/* 1 token/s, burst 10; each warning costs 10 tokens (see udp_mux_truncated)
	 * => at most 1 warning / 10s. burst >= cost so tokens can accumulate. */
	if (mbt_ratelimit_new(&m->trunc_rl, 1, 10) < 0) {
		free(m);
		return -ENOMEM;
	}

	int rv = mbt_listen_udp(&m->listener, ev, port, udp_mux_recv, m);
	if (rv < 0) {
		mbt_ratelimit_free(m->trunc_rl);
		free(m);
		return rv;
	}
#ifdef HAVE_UDP_GRO
	{
		int one = 1;
		m->gro = 1;
		if (m->listener.fd4 >= 0 &&
		    setsockopt(m->listener.fd4, SOL_UDP, UDP_GRO, &one, sizeof(one)) < 0)
			m->gro = 0;
		if (m->listener.fd6 >= 0 &&
		    setsockopt(m->listener.fd6, SOL_UDP, UDP_GRO, &one, sizeof(one)) < 0)
			m->gro = 0;
	}
#endif
	*out = m;
	return 0;
}

void
mbt_udp_mux_set_utp(struct mbt_udp_mux *m, mbt_udp_handler h, void *arg)
{
	m->utp_h = h;
	m->utp_arg = arg;
}

void
mbt_udp_mux_set_dht(struct mbt_udp_mux *m, mbt_udp_handler h, void *arg)
{
	m->dht_h = h;
	m->dht_arg = arg;
}

void
mbt_udp_mux_set_tracker(struct mbt_udp_mux *m, mbt_udp_handler h, void *arg)
{
	m->tracker_h = h;
	m->tracker_arg = arg;
}

static int
udp_mux_fd(struct mbt_udp_mux *m, const struct sockaddr *dst)
{
	return dst->sa_family == AF_INET6 ? m->listener.fd6 : m->listener.fd4;
}

int
mbt_udp_mux_sendto(struct mbt_udp_mux *m, const void *buf, size_t len,
                   const struct sockaddr *dst, socklen_t dstlen)
{
	int fd = udp_mux_fd(m, dst);
	if (fd < 0)
		return -EAFNOSUPPORT;
	udp_mux_flush(m);
	ssize_t n = sendto(fd, buf, len, 0, dst, dstlen);
	return n < 0 ? -errno : 0;
}

int
mbt_udp_mux_queue(struct mbt_udp_mux *m, const void *buf, size_t len,
                  const struct sockaddr *dst, socklen_t dstlen)
{
	int fd = udp_mux_fd(m, dst);
	struct udp_tx *t;

	if (fd < 0)
		return -EAFNOSUPPORT;
	if (m->cork == 0 || len > UDP_RECV_MAX || dstlen > sizeof(t->dst))
		return mbt_udp_mux_sendto(m, buf, len, dst, dstlen);
	if (m->tx_n == UDP_TX_MAX)
		udp_mux_flush(m);
	t = &m->tx[m->tx_n++];
	t->off = m->tx_used;
	t->len = (uint16_t)len;
	t->fd = fd;
	t->dstlen = dstlen;
	memcpy(&t->dst, dst, dstlen);
	memcpy(m->tx_buf + t->off, buf, len);
	m->tx_used += (uint32_t)len;
	return 0;
}

void
mbt_udp_mux_cork(struct mbt_udp_mux *m)
{
	m->cork++;
}

void
mbt_udp_mux_uncork(struct mbt_udp_mux *m)
{
	if (--m->cork == 0)
		udp_mux_flush(m);
}

int
mbt_udp_mux_has_ipv4(const struct mbt_udp_mux *m)
{
	return m->listener.fd4 >= 0;
}

uint16_t
mbt_udp_mux_port(struct mbt_udp_mux *m)
{
	return m->listener.port;
}

void
mbt_udp_mux_free(struct mbt_udp_mux *m)
{
	if (!m)
		return;
	mbt_listener_close(&m->listener);
	mbt_ratelimit_free(m->trunc_rl);
	free(m);
}
