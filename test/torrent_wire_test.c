// SPDX-License-Identifier: ISC
/*
 * Torrent and peer wire tests: a real torrent with one peer on a socketpair.
 * The test writes the peer's messages as raw bytes, and reads what the
 * torrent sends back.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sha1.h>

#include "mbt/conn.h"
#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/log.h"
#include "mbt/storage.h"
#include "mbt/torrent.h"

#define CHECK(c, ...) do { if (!(c)) { \
	fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); exit(1); } } while (0)

#define BT_UNCHOKE    1
#define BT_INTERESTED 2
#define BT_REQUEST    6
#define BT_BITFIELD   5
#define BT_PIECE      7
#define BT_CANCEL     8
#define BT_REJECT     16

#define DATA_LEN      40000   /* one piece of 262144 */

static const char IH_HEX[] = "0123456789abcdef0123456789abcdef01234567";

struct rig {
	struct mbt_ev *ev;
	struct mbt_infohash *ih;
	struct mbt_torrent *t;
	struct mbt_storage_memory *mem;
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

static uint8_t data[DATA_LEN];

/* A single file torrent of data, in one piece. */
static size_t
make_info(char *buf, size_t cap)
{
	uint8_t h[20];
	SHA1_CTX c;
	int n;

	for (size_t i = 0; i < sizeof(data); i++)
		data[i] = (uint8_t)(i * 13 + i / 251);
	SHA1Init(&c);
	SHA1Update(&c, data, sizeof(data));
	SHA1Final(h, &c);
	n = snprintf(buf, cap, "d6:lengthi%de4:name1:a12:piece lengthi262144e6:pieces20:",
	    DATA_LEN);
	memcpy(buf + n, h, 20);
	buf[n + 20] = 'e';
	return (size_t)n + 21;
}

enum rig_kind { MAGNET, SEED, LEECH };

/* A torrent and one peer. A magnet torrent has no metadata. A seed has all
 * the data. A leech has the metadata, no data, and 1 s request and snub
 * timeouts. */
static void
rig_open(struct rig *r, enum rig_kind kind)
{
	char info[256];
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
		.timers = { .maintain_interval_ms = 5000, .choke_interval_ms = 10000, .pex_interval_ms = 60000,
			    .request_timeout_ms = 15000, .keepalive_interval_ms = 120000, .snub_timeout_ms = 60000 } };
	if (kind != MAGNET) {
		CHECK((r->mem = mbt_storage_memory_new()) != NULL, "storage");
		cfg.storage = mbt_storage_memory_storage(r->mem);
		cfg.seed = kind == SEED;
	}
	if (kind == LEECH)
		cfg.timers.request_timeout_ms = cfg.timers.snub_timeout_ms = 1000;
	CHECK(mbt_torrent_new(&r->t, &cfg) == 0, "torrent_new");
	if (kind != MAGNET) {
		size_t len = make_info(info, sizeof(info));

		if (kind == SEED)
			CHECK(mbt_storage_memory_put_file(r->mem, 0, data, sizeof(data)) == 0, "put");
		CHECK(mbt_torrent_set_metadata(r->t, info, len) == 0, "metadata");
	}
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
	mbt_storage_memory_destroy(r->mem);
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
	rig_open(&r, MAGNET);
	CHECK(count_msgs(&r, BT_UNCHOKE) == 1, "peer not unchoked: the test needs it");
	send_msg(r.fd, BT_INTERESTED, NULL, 0);
	send_request(r.fd, 0, 0, 16384);
	send_request(r.fd, 7, 16384, 16384);
	pump(&r, 5);
	CHECK(count_msgs(&r, BT_PIECE) == 0, "sent data with no metadata");
	CHECK(mbt_torrent_peer_count(r.t) == 1, "peer dropped");
	rig_close(&r);
}

/* Find the first PIECE message, and return its block, or NULL. */
static const uint8_t *
first_piece(const struct rig *r, uint32_t *off, size_t *len)
{
	for (size_t o = 68; o + 4 <= r->outlen; ) {
		const uint8_t *m = r->out + o;
		size_t ml = (size_t)m[0] << 24 | (size_t)m[1] << 16 | (size_t)m[2] << 8 | m[3];

		if (ml > 9 && o + 4 + ml <= r->outlen && m[4] == BT_PIECE) {
			*off = (uint32_t)m[9] << 24 | (uint32_t)m[10] << 16 |
			       (uint32_t)m[11] << 8 | m[12];
			*len = ml - 9;
			return m + 13;
		}
		o += 4 + ml;
	}
	return NULL;
}

/* Requests past the end of the piece, with offset and length that wrap
 * when added, of no bytes, or too long: no data for any of them. Then a
 * good request gets the right block. */
static void
test_request_bounds(void)
{
	static const uint32_t bad[][2] = {
		{ 65535, 0xffff4000 },      /* the sum wraps to 16127 */
		{ 0xffffc000, 0x8000 },     /* the sum wraps to 16384 */
		{ 0xffffffff, 1 },
		{ 0, 0 },
		{ 0, 200000 },
		{ DATA_LEN - 1, 2 },
		{ DATA_LEN, 1 },
	};
	const uint8_t *blk;
	uint32_t off;
	size_t len;
	struct rig r;

	printf("test_request_bounds\n"); fflush(stdout);
	rig_open(&r, SEED);
	send_msg(r.fd, BT_INTERESTED, NULL, 0);
	pump(&r, 3);
	CHECK(count_msgs(&r, BT_UNCHOKE) >= 1, "peer not unchoked: the test needs it");
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
		send_request(r.fd, 0, bad[i][0], bad[i][1]);
	pump(&r, 5);
	CHECK(count_msgs(&r, BT_PIECE) == 0, "sent data for a bad request");
	CHECK(mbt_torrent_peer_count(r.t) == 1, "peer dropped");
	send_request(r.fd, 0, 16384, 16384);
	pump(&r, 5);
	CHECK(count_msgs(&r, BT_PIECE) == 1, "no data for a good request");
	blk = first_piece(&r, &off, &len);
	CHECK(blk && off == 16384 && len == 16384 && memcmp(blk, data + 16384, len) == 0,
	    "wrong block");
	rig_close(&r);
}

static void
on_alarm(int sig)
{
	(void)sig;
	(void)!write(2, "FAIL: the torrent hangs\n", 24);
	_exit(1);
}

/* A peer that has the piece, unchokes us, takes our requests, and then
 * sends nothing. The piece is 40000 bytes, so its last block is short.
 * After the snub timeout the torrent cancels each request once. */
static void
test_snub_short_piece(void)
{
	uint8_t bf = 0x80;
	struct rig r;
	time_t end;

	printf("test_snub_short_piece\n"); fflush(stdout);
	rig_open(&r, LEECH);
	send_msg(r.fd, BT_BITFIELD, &bf, 1);
	send_msg(r.fd, BT_UNCHOKE, NULL, 0);
	pump(&r, 5);
	CHECK(count_msgs(&r, BT_REQUEST) == 3, "requests: %d", count_msgs(&r, BT_REQUEST));
	signal(SIGALRM, on_alarm);
	alarm(10);
	for (end = time(NULL) + 4; time(NULL) < end && count_msgs(&r, BT_CANCEL) < 3; )
		pump(&r, 1);
	alarm(0);
	CHECK(count_msgs(&r, BT_CANCEL) == 3, "cancels: %d", count_msgs(&r, BT_CANCEL));
	rig_close(&r);
}

static const struct {
	const char *name;
	void (*fn)(void);
} tests[] = {
	{ "request_before_metadata", test_request_before_metadata },
	{ "request_bounds", test_request_bounds },
	{ "snub_short_piece", test_snub_short_piece },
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
