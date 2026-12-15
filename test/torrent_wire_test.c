// SPDX-License-Identifier: ISC
/*
 * Torrent and peer wire tests: a real torrent with one peer on a socketpair.
 * The test writes the peer's messages as raw bytes, and reads what the
 * torrent sends back.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>

#include "mbt/conn.h"
#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/log.h"
#include "mbt/torrent.h"

#define CHECK(c, ...) do { if (!(c)) { \
	fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); exit(1); } } while (0)

#define BT_UNCHOKE    1
#define BT_INTERESTED 2
#define BT_REQUEST    6
#define BT_PIECE      7

static const char IH_HEX[] = "0123456789abcdef0123456789abcdef01234567";

struct rig {
	struct mbt_ev *ev;
	struct mbt_infohash *ih;
	struct mbt_torrent *t;
	int fd;                 /* the peer's end */
	uint8_t out[65536];     /* what the torrent sent */
	size_t outlen;
};

static void
put32(uint8_t *p, uint32_t v)
{
	p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}

static void
xwrite(int fd, const void *buf, size_t len)
{
	CHECK(write(fd, buf, len) == (ssize_t)len, "write");
}

static void
send_msg(int fd, uint8_t id, const void *body, size_t blen)
{
	uint8_t hdr[5];

	put32(hdr, (uint32_t)(1 + blen));
	hdr[4] = id;
	xwrite(fd, hdr, 5);
	if (blen)
		xwrite(fd, body, blen);
}

static void
send_request(int fd, uint32_t piece, uint32_t off, uint32_t len)
{
	uint8_t b[12];

	put32(b, piece);
	put32(b + 4, off);
	put32(b + 8, len);
	send_msg(fd, BT_REQUEST, b, sizeof(b));
}

/* Step the loop, and keep what the torrent sends. */
static void
pump(struct rig *r, int steps)
{
	for (int i = 0; i < steps; i++) {
		ssize_t n;

		mbt_ev_step(r->ev, 10);
		while (r->outlen < sizeof(r->out) &&
		    (n = recv(r->fd, r->out + r->outlen, sizeof(r->out) - r->outlen,
		    MSG_DONTWAIT)) > 0)
			r->outlen += (size_t)n;
	}
}

/* Count the messages with this id after the handshake. */
static int
count_msgs(const struct rig *r, uint8_t id)
{
	int count = 0;

	for (size_t off = 68; off + 4 <= r->outlen; ) {
		const uint8_t *m = r->out + off;
		size_t ml = (size_t)m[0] << 24 | (size_t)m[1] << 16 | (size_t)m[2] << 8 | m[3];

		if (ml > 0 && off + 4 < r->outlen && m[4] == id)
			count++;
		off += 4 + ml;
	}
	return count;
}

/* A torrent with no metadata, as from a magnet, and one peer. */
static void
rig_open_magnet(struct rig *r)
{
	static const uint8_t our_id[21] = "-MB0000-ourpeeridxxx";
	static const uint8_t their_id[21] = "-XX0000-theirpeeridx";
	static const uint8_t ext[8] = { 0 };
	struct mbt_conn *conn = NULL;
	int sv[2];

	memset(r, 0, sizeof(*r));
	CHECK(mbt_ev_new_default(&r->ev) == 0, "ev");
	CHECK(mbt_infohash_new(&r->ih, MBT_INFOHASH_SHA1, IH_HEX) == 0, "ih");
	/* Session defaults: with 0, the choke timer runs at each step. */
	struct mbt_torrent_config cfg = { .ev = r->ev, .ih = r->ih, .peer_id = our_id,
		.timers = { .maintain_interval = 5, .choke_interval = 10, .pex_interval = 60,
			    .request_timeout = 15, .keepalive_interval = 120, .snub_timeout = 60 } };
	CHECK(mbt_torrent_new(&r->t, &cfg) == 0, "torrent_new");
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
	r->fd = sv[1];
	CHECK(mbt_conn_new(r->ev, &conn, sv[0], NULL, NULL, NULL) == 0, "conn");
	CHECK(mbt_torrent_add_peer_incoming(r->t, conn, ext, their_id) == 0, "add peer");
	pump(r, 3);
	CHECK(r->outlen >= 68, "no handshake from the torrent");
}

static void
rig_close(struct rig *r)
{
	mbt_torrent_free(r->t);
	mbt_infohash_unref(r->ih);
	close(r->fd);
	mbt_ev_destroy(r->ev);
}

/* A request before the metadata: the torrent has no pieces to check it
 * against. It must not crash, and must send no data. */
static void
test_request_before_metadata(void)
{
	struct rig r;

	printf("test_request_before_metadata\n"); fflush(stdout);
	rig_open_magnet(&r);
	CHECK(count_msgs(&r, BT_UNCHOKE) == 1, "peer not unchoked: the test needs it");
	send_msg(r.fd, BT_INTERESTED, NULL, 0);
	send_request(r.fd, 0, 0, 16384);
	send_request(r.fd, 7, 16384, 16384);
	pump(&r, 5);
	CHECK(count_msgs(&r, BT_PIECE) == 0, "sent data with no metadata");
	CHECK(mbt_torrent_peer_count(r.t) == 1, "peer dropped");
	rig_close(&r);
}

static const struct {
	const char *name;
	void (*fn)(void);
} tests[] = {
	{ "request_before_metadata", test_request_before_metadata },
};

/* With no argument run every case; with a name, only that one. */
int
main(int argc, char **argv)
{
	signal(SIGPIPE, SIG_IGN);
	if (getenv("TEST_LOG")) {
		mbt_log_set(mbt_log_stderr, NULL);
		mbt_log_set_debug(~0u);
	}
	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++)
		if (argc < 2 || strcmp(argv[1], tests[i].name) == 0)
			tests[i].fn();
	printf("all torrent wire tests passed\n");
	return 0;
}
