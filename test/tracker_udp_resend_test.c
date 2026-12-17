// SPDX-License-Identifier: ISC
/*
 * A UDP tracker announce sends a lost connect and a lost announce again, with
 * the same transaction ID, and ends with the reply to the second send.
 */
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "mbt/endian.h"
#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/tracker.h"

static struct mbt_ev *ev;
static int fd;
static int connects, announces;
static uint32_t first_tid[2]; /* connect, announce */
static int done, done_err, peers;

static void
put32(uint8_t *p, uint32_t v)
{
	v = htobe32(v);
	memcpy(p, &v, 4);
}

/* Drop the first connect and the first announce; answer the others. */
static void
on_packet(struct mbt_ev_io *io, int f, uint32_t events, void *arg)
{
	uint8_t buf[128], out[26];
	struct sockaddr_storage src;
	socklen_t srclen = sizeof(src);
	uint32_t action, tid;
	ssize_t n;

	(void)io;
	(void)events;
	(void)arg;
	n = recvfrom(f, buf, sizeof(buf), 0, (struct sockaddr *)&src, &srclen);
	assert(n >= 16);
	memcpy(&action, buf + 8, 4);
	memcpy(&tid, buf + 12, 4);
	action = be32toh(action);
	if (action == 0) {
		if (connects++ == 0) {
			first_tid[0] = tid;
			return;
		}
		assert(tid == first_tid[0]);
		memset(out, 0, 16);
		memcpy(out + 4, &tid, 4);
		memset(out + 8, 0x55, 8);
		n = 16;
	} else {
		assert(action == 1 && n == 98);
		if (announces++ == 0) {
			first_tid[1] = tid;
			return;
		}
		assert(tid == first_tid[1]);
		put32(out, 1);
		memcpy(out + 4, &tid, 4);
		put32(out + 8, 1800);
		put32(out + 12, 1);
		put32(out + 16, 0);
		memcpy(out + 20, "\x7f\x00\x00\x01\x1a\xe1", 6);
		n = 26;
	}
	assert(sendto(f, out, (size_t)n, 0, (struct sockaddr *)&src, srclen) == n);
}

static void
on_peer(struct mbt_infohash *ih, const char *addr, uint16_t port, void *arg)
{
	(void)ih;
	(void)arg;
	assert(strcmp(addr, "127.0.0.1") == 0 && port == 6881);
	peers++;
}

static void
on_done(struct mbt_infohash *ih, int err, int interval, void *arg)
{
	(void)ih;
	(void)interval;
	(void)arg;
	done = 1;
	done_err = err;
}

int
main(void)
{
	struct sockaddr_in sin = {.sin_family = AF_INET};
	socklen_t len = sizeof(sin);
	struct mbt_ev_io *io;
	struct mbt_infohash *ih;
	uint8_t peer_id[20] = {0};
	char url[64];

	assert(mbt_ev_new_default(&ev) == 0);
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	assert(fd >= 0);
	assert(bind(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0);
	assert(getsockname(fd, (struct sockaddr *)&sin, &len) == 0);
	assert(mbt_ev_io_new(ev, &io, fd, MBT_EV_READ, on_packet, NULL) == 0);
	snprintf(url, sizeof(url), "udp://127.0.0.1:%u/announce", ntohs(sin.sin_port));
	assert(mbt_infohash_new(&ih, MBT_INFOHASH_SHA1,
	    "0123456789abcdef0123456789abcdef01234567") == 0);

	struct mbt_tracker_request req = {.ev = ev, .ih = ih, .peer_id = peer_id,
	    .listen_port = 6881, .left = 1, .peer_cb = on_peer, .done_cb = on_done,
	    .resend_ms = -1};

	assert(mbt_tracker_udp_announce(url, &req) == -EINVAL);
	/* Each lost send waits resend_ms, not the default 5 s. */
	req.resend_ms = 200;
	time_t start = time(NULL);
	assert(mbt_tracker_udp_announce(url, &req) == 0);
	for (int i = 0; i < 2000 && !done; i++)
		mbt_ev_step(ev, 10);
	assert(time(NULL) - start <= 3);
	printf("connects %d, announces %d, done %d, err %d, peers %d\n",
	       connects, announces, done, done_err, peers);
	assert(done && done_err == 0 && peers == 1);
	assert(connects == 2 && announces == 2);

	mbt_ev_io_free(io);
	close(fd);
	mbt_infohash_unref(ih);
	mbt_ev_destroy(ev);
	puts("tracker_udp_resend: ok");
	return 0;
}
