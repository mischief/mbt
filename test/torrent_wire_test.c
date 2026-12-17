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

#include "mbt/bitmap.h"
#include "mbt/conn.h"
#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/log.h"
#include "mbt/storage.h"
#include "mbt/torrent.h"

#define CHECK(c, ...) do { if (!(c)) { \
	fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); exit(1); } } while (0)

#define BT_CHOKE      0
#define BT_UNCHOKE    1
#define BT_INTERESTED 2
#define BT_NOT_INTERESTED 3
#define BT_REQUEST    6
#define BT_BITFIELD   5
#define BT_PIECE      7
#define BT_CANCEL     8
#define BT_PORT       9
#define BT_REJECT     16
#define BT_FAST       0x04    /* reserved byte 7: BEP 6 */
#define BT_EXTENDED   20
#define BT_EXT_BIT    0x10    /* reserved byte 5: BEP 10 */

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
static uint8_t rig_ext7;        /* reserved byte 7 of the peer */
static int rig_choke_ms;        /* 0: 10 s */
static uint8_t rig_ext5;        /* reserved byte 5 of the peer */
static int rig_timeout_ms;      /* request and snub timeouts; 0: the kind's */
static int rig_snub_ms;         /* the snub timeout alone; 0: as above */
static const char *rig_ih;      /* the infohash in hex; NULL: IH_HEX */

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

/* A socketpair with room for a few blocks each way: the test writes blocks
 * while the torrent does not read, and some systems have small buffers. */
static void
pair(int sv[2])
{
	int big = 256 << 10;

	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
	for (int i = 0; i < 2; i++) {
		(void)setsockopt(sv[i], SOL_SOCKET, SO_SNDBUF, &big, sizeof(big));
		(void)setsockopt(sv[i], SOL_SOCKET, SO_RCVBUF, &big, sizeof(big));
	}
}

/* A torrent and one peer. A magnet torrent has no metadata. A seed has all
 * the data. A leech has the metadata, no data, and 1 s request and snub
 * timeouts. */
static void
rig_open(struct rig *r, enum rig_kind kind)
{
	char info[256];
	static const uint8_t our_id[21] = "-MB0000-ourpeeridxxx";
	static const uint8_t their_id[21] = "-XX0000-theirpeeridx";
	uint8_t ext[8] = { 0 };
	struct mbt_conn *conn = NULL;
	int sv[2];

	memset(r, 0, sizeof(*r));
	CHECK(mbt_ev_new_default(&r->ev) == 0, "ev");
	CHECK(mbt_infohash_new(&r->ih, MBT_INFOHASH_SHA1, rig_ih ? rig_ih : IH_HEX) == 0, "ih");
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
	if (rig_choke_ms)
		cfg.timers.choke_interval_ms = rig_choke_ms;
	if (rig_timeout_ms)
		cfg.timers.request_timeout_ms = cfg.timers.snub_timeout_ms = rig_timeout_ms;
	if (rig_snub_ms)
		cfg.timers.snub_timeout_ms = rig_snub_ms;
	CHECK(mbt_torrent_new(&r->t, &cfg) == 0, "torrent_new");
	if (kind != MAGNET) {
		size_t len = make_info(info, sizeof(info));

		if (kind == SEED)
			CHECK(mbt_storage_memory_put_file(r->mem, 0, data, sizeof(data)) == 0, "put");
		CHECK(mbt_torrent_set_metadata(r->t, info, len) == 0, "metadata");
	}
	ext[7] = rig_ext7;
	ext[5] = rig_ext5;
	pair(sv);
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

/* Send block off of piece 0, from data, or len bytes of it. */
static void
send_block(int fd, uint32_t piece, uint32_t off, uint32_t len)
{
	uint8_t b[8 + 16384];

	put32(b, piece);
	put32(b + 4, off);
	memcpy(b + 8, data + off, len);
	send_msg(fd, BT_PIECE, b, 8 + len);
}

/* A block past the end of piece 0. */
static void
send_oob(int fd)
{
	uint8_t b[8 + 16] = { 0 };

	put32(b + 4, DATA_LEN - 8);
	send_msg(fd, BT_PIECE, b, sizeof(b));
}

/* A leech with an unchoked peer that has the piece. */
static void
rig_downloading(struct rig *r, uint8_t ext7)
{
	uint8_t bf = 0x80;

	rig_ext7 = ext7;
	rig_open(r, LEECH);
	rig_ext7 = 0;
	send_msg(r->fd, BT_BITFIELD, &bf, 1);
	send_msg(r->fd, BT_UNCHOKE, NULL, 0);
	pump(r, 5);
	CHECK(count_msgs(r, BT_REQUEST) == 3, "requests: %d", count_msgs(r, BT_REQUEST));
}

/* A rejected block puts its piece back in the picker. */
static void
test_reject(void)
{
	uint8_t b[12], map[1];
	struct rig r;

	printf("test_reject\n"); fflush(stdout);
	rig_downloading(&r, BT_FAST);
	put32(b, 0);
	put32(b + 4, 0);
	put32(b + 8, 16384);
	send_msg(r.fd, BT_REJECT, b, sizeof(b));
	put32(b, 9);                    /* a piece the torrent does not have */
	send_msg(r.fd, BT_REJECT, b, sizeof(b));
	mbt_torrent_piece_map(r.t, map, 1);
	CHECK(map[0] == 1, "piece not active before the reject");
	pump(&r, 5);
	mbt_torrent_piece_map(r.t, map, 1);
	CHECK(map[0] == 0, "piece still active after the reject");
	CHECK(mbt_torrent_peer_count(r.t) == 1, "peer dropped");
	rig_close(&r);
}

/* Blocks out of range, repeated, or not asked for do not count; the right
 * ones complete the piece. The state and piece map follow. */
static void
test_piece_edges(void)
{
	uint8_t map[2] = { 9, 9 }, port[2] = { 0x1a, 0xe1 };
	struct rig r;

	printf("test_piece_edges\n"); fflush(stdout);
	rig_downloading(&r, 0);
	CHECK(mbt_torrent_state(r.t) == MBT_TORRENT_DOWNLOADING, "state %d",
	    mbt_torrent_state(r.t));
	mbt_torrent_piece_map(r.t, map, 2);
	CHECK(map[0] == 1 && map[1] == 9, "map %d %d", map[0], map[1]);
	send_msg(r.fd, BT_PORT, port, 2);       /* no session: no DHT to tell */
	send_block(r.fd, 5, 0, 16384);          /* no such piece */
	send_block(r.fd, 0, 0, 16384);
	send_block(r.fd, 0, 0, 16384);          /* the same block again */
	send_oob(r.fd);
	pump(&r, 5);
	CHECK(mbt_torrent_have_count(r.t) == 0, "piece done early");
	send_block(r.fd, 0, 16384, 16384);
	send_block(r.fd, 0, 32768, DATA_LEN - 32768);
	pump(&r, 5);
	CHECK(mbt_torrent_have_count(r.t) == 1, "piece not done");
	mbt_torrent_piece_map(r.t, map, 2);
	CHECK(map[0] == 2, "map %d", map[0]);
	CHECK(mbt_bitmap_isset(mbt_torrent_have_bitmap(r.t), 0) > 0, "have bitmap");
	CHECK(memcmp(mbt_storage_memory_data(r.mem), data, DATA_LEN) == 0, "data");
	send_block(r.fd, 0, 0, 16384);          /* a piece it has */
	pump(&r, 5);
	CHECK(mbt_torrent_have_count(r.t) == 1 && mbt_torrent_peer_count(r.t) == 1, "late block");
	rig_close(&r);
}

/* A peer that says it has the metadata, and then sends none: the torrent
 * asks again, and drops the peer after the snub timeout. */
static void
test_metadata_stall(void)
{
	static const char hs[] = "\0d1:md11:ut_metadatai3ee13:metadata_sizei20000ee";
	struct rig r;
	int asks;

	printf("test_metadata_stall\n"); fflush(stdout);
	rig_ext5 = BT_EXT_BIT;
	rig_timeout_ms = 300;
	rig_open(&r, MAGNET);
	rig_ext5 = 0;
	rig_timeout_ms = 0;
	send_msg(r.fd, BT_EXTENDED, hs, sizeof(hs) - 1);
	pump(&r, 10);
	asks = count_msgs(&r, BT_EXTENDED);
	CHECK(asks >= 2, "no metadata request: %d", asks);
	signal(SIGALRM, on_alarm);
	alarm(10);
	for (int i = 0; i < 300 && mbt_torrent_peer_count(r.t) > 0; i++)
		pump(&r, 1);
	alarm(0);
	CHECK(count_msgs(&r, BT_EXTENDED) > asks, "no request again");
	CHECK(mbt_torrent_peer_count(r.t) == 0, "stalled peer kept");
	rig_close(&r);
}

/* A peer that chokes us with our requests out: the piece goes back to the
 * picker at once, well before the 1 s request timeout. */
static void
test_choked_with_requests(void)
{
	uint8_t map[1];
	struct rig r;

	printf("test_choked_with_requests\n"); fflush(stdout);
	rig_downloading(&r, 0);
	send_msg(r.fd, BT_CHOKE, NULL, 0);
	signal(SIGALRM, on_alarm);
	alarm(10);
	map[0] = 1;
	for (int i = 0; i < 30 && map[0] == 1; i++) {
		pump(&r, 1);
		mbt_torrent_piece_map(r.t, map, 1);
	}
	alarm(0);
	CHECK(map[0] == 0, "piece still held by a choking peer");
	/* One piece is endgame: a block from any peer starts the piece again. */
	send_block(r.fd, 0, 0, 16384);
	pump(&r, 5);
	mbt_torrent_piece_map(r.t, map, 1);
	CHECK(map[0] == 1, "endgame block dropped");
	rig_close(&r);
}

/* Send a ut_holepunch message: our id for it is 5. */
static void
send_hp(int fd, uint8_t type, uint16_t port, uint32_t err)
{
	uint8_t b[1 + 12] = { 5, type, 0, 127, 0, 0, 1 };

	b[7] = (uint8_t)(port >> 8);
	b[8] = (uint8_t)port;
	put32(b + 9, err);
	send_msg(fd, BT_EXTENDED, b, sizeof(b));
}

/* The error codes of the ut_holepunch replies (their id 7), in order. */
static int
hp_errors(const struct rig *r, uint32_t *err, int max)
{
	int n = 0;

	for (size_t off = 68; off + 4 <= r->outlen && n < max; ) {
		const uint8_t *m = r->out + off;
		size_t ml = (size_t)m[0] << 24 | (size_t)m[1] << 16 | (size_t)m[2] << 8 | m[3];

		if (ml == 2 + 12 && off + 4 + ml <= r->outlen && m[4] == BT_EXTENDED &&
		    m[5] == 7 && m[6] == 2)
			err[n++] = (uint32_t)m[14] << 24 | (uint32_t)m[15] << 16 |
			           (uint32_t)m[16] << 8 | m[17];
		off += 4 + ml;
	}
	return n;
}

/* A relay with no session: a target with port 0 is no such peer, one it is
 * not connected to gets that error, and a connect or an error message from
 * the peer changes nothing. */
static void
test_holepunch_relay(void)
{
	static const char hs[] = "\0d1:md12:ut_holepunchi7eee";
	uint32_t err[4];
	struct rig r;

	printf("test_holepunch_relay\n"); fflush(stdout);
	rig_ext5 = BT_EXT_BIT;
	rig_open(&r, SEED);
	rig_ext5 = 0;
	send_msg(r.fd, BT_EXTENDED, hs, sizeof(hs) - 1);
	send_hp(r.fd, 0, 0, 0);                 /* rendezvous, port 0 */
	send_hp(r.fd, 0, 6881, 0);              /* rendezvous, no such peer here */
	send_hp(r.fd, 1, 6881, 0);              /* connect: no session to dial */
	send_hp(r.fd, 2, 6881, 2);              /* error from a relay */
	pump(&r, 10);
	CHECK(hp_errors(&r, err, 4) == 2, "errors: %d", hp_errors(&r, err, 4));
	CHECK(err[0] == 1 && err[1] == 2, "error codes %u %u", err[0], err[1]);
	CHECK(mbt_torrent_peer_count(r.t) == 1, "peer dropped");
	rig_close(&r);
}

/* Requests wait behind a 1 B/s upload limit. no_upload chokes the peer and
 * drops them: no block is sent. */
static void
test_no_upload(void)
{
	struct rig r;

	printf("test_no_upload\n"); fflush(stdout);
	rig_open(&r, SEED);
	send_msg(r.fd, BT_INTERESTED, NULL, 0);
	pump(&r, 3);
	CHECK(count_msgs(&r, BT_UNCHOKE) >= 1, "peer not unchoked: the test needs it");
	mbt_torrent_set_upload_rate(r.t, 1);
	send_request(r.fd, 0, 0, 16384);
	send_request(r.fd, 0, 16384, 16384);
	pump(&r, 5);
	CHECK(count_msgs(&r, BT_PIECE) <= 1, "the limit sent %d blocks", count_msgs(&r, BT_PIECE));
	int sent = count_msgs(&r, BT_PIECE);
	mbt_torrent_set_no_upload(r.t, 1);
	mbt_torrent_set_upload_rate(r.t, 0);
	pump(&r, 10);
	CHECK(count_msgs(&r, BT_CHOKE) >= 1, "peer not choked");
	CHECK(count_msgs(&r, BT_PIECE) == sent, "blocks sent after no_upload");
	rig_close(&r);
}

/* A download limit of one block a second: the first block is asked for at
 * once, the next ones after the limit lets them. */
static void
test_download_limit(void)
{
	uint8_t bf = 0x80;
	struct rig r;
	int first;

	printf("test_download_limit\n"); fflush(stdout);
	rig_open(&r, LEECH);
	mbt_torrent_set_download_rate(r.t, 16384);
	send_msg(r.fd, BT_BITFIELD, &bf, 1);
	send_msg(r.fd, BT_UNCHOKE, NULL, 0);
	pump(&r, 5);
	first = count_msgs(&r, BT_REQUEST);
	CHECK(first >= 1 && first < 3, "requests at once: %d", first);
	send_block(r.fd, 0, 0, 16384);
	for (int i = 0; i < 300 && count_msgs(&r, BT_REQUEST) == first; i++)
		pump(&r, 1);
	CHECK(count_msgs(&r, BT_REQUEST) > first, "no request after the wait");
	rig_close(&r);
}

/* Rate limits: set, change, and clear. */
static void
test_rates(void)
{
	struct rig r;

	printf("test_rates\n"); fflush(stdout);
	rig_open(&r, SEED);
	CHECK(mbt_torrent_upload_rate(r.t) == 0 && mbt_torrent_download_rate(r.t) == 0,
	    "rates before");
	mbt_torrent_set_upload_rate(r.t, 1000);
	mbt_torrent_set_download_rate(r.t, 2000);
	CHECK(mbt_torrent_upload_rate(r.t) == 1000 && mbt_torrent_download_rate(r.t) == 2000,
	    "rates set");
	mbt_torrent_set_upload_rate(r.t, 3000);
	mbt_torrent_set_download_rate(r.t, 0);
	CHECK(mbt_torrent_upload_rate(r.t) == 3000 && mbt_torrent_download_rate(r.t) == 0,
	    "rates changed");
	rig_close(&r);
}

/* More peers on one torrent, each with its own socket and output. */
struct xpeer {
	int fd;
	uint8_t out[32768];             /* what is not read yet */
	size_t outlen;
	int handshake;                  /* bytes of it still to skip */
	int choked;                     /* the last CHOKE or UNCHOKE; -1 for none */
};

static uint8_t xpeer_ext5;       /* reserved byte 5 of new xpeers */

static void
xpeer_add(struct rig *r, struct xpeer *x, int idx)
{
	uint8_t ext[8] = { 0 }, id[20];
	struct mbt_conn *conn = NULL;
	int sv[2];

	ext[5] = xpeer_ext5;
	memset(x, 0, sizeof(*x));
	x->handshake = 68;
	x->choked = -1;
	memcpy(id, "-XX0000-xpeer0000000", 20);
	id[19] = (uint8_t)('a' + idx);
	pair(sv);
	x->fd = sv[1];
	CHECK(mbt_conn_new(r->ev, &conn, sv[0], NULL, NULL, NULL) == 0, "conn");
	CHECK(mbt_torrent_add_peer_incoming(r->t, conn, ext, id) == 0, "add peer");
}

/* Read what came, note each choke state, and drop what is read. */
static void
xread(struct xpeer *x)
{
	ssize_t k;

	while ((k = recv(x->fd, x->out + x->outlen, sizeof(x->out) - x->outlen,
	    MSG_DONTWAIT)) > 0) {
		size_t off = 0;

		x->outlen += (size_t)k;
		if (x->handshake) {
			off = x->outlen < (size_t)x->handshake ? x->outlen : (size_t)x->handshake;
			x->handshake -= (int)off;
		}
		while (off + 4 <= x->outlen) {
			const uint8_t *m = x->out + off;
			size_t ml = (size_t)m[0] << 24 | (size_t)m[1] << 16 |
			            (size_t)m[2] << 8 | m[3];

			if (off + 4 + ml > x->outlen)
				break;
			if (ml == 1 && (m[4] == BT_CHOKE || m[4] == BT_UNCHOKE))
				x->choked = m[4] == BT_CHOKE;
			off += 4 + ml;
		}
		memmove(x->out, x->out + off, x->outlen - off);
		x->outlen -= off;
	}
}

static void
xpump(struct rig *r, struct xpeer *x, int n, int steps)
{
	for (int s = 0; s < steps; s++) {
		pump(r, 1);
		for (int i = 0; i < n; i++)
			xread(&x[i]);
	}
}

static int
xchoked(const struct xpeer *x)
{
	return x->choked;
}

#define NX 6

/* A seed with more interested peers than unchoke slots: the two that take
 * data rank first, and at most the slots plus one optimistic peer stay
 * unchoked. The two are last in the peer list: the optimistic slot lets
 * them in, and only the rank keeps them unchoked. A peer that loses
 * interest is choked. */
static void
test_choke_rank(void)
{
	static struct xpeer x[NX];
	struct rig r;
	int open = 0;

	printf("test_choke_rank\n"); fflush(stdout);
	rig_choke_ms = 100;
	rig_open(&r, SEED);
	rig_choke_ms = 0;
	for (int i = 0; i < NX; i++)
		xpeer_add(&r, &x[i], i);
	xpump(&r, x, NX, 3);
	for (int i = 0; i < NX; i++)
		send_msg(x[i].fd, BT_INTERESTED, NULL, 0);
	/* The last two take data whenever they are unchoked. */
	for (time_t end = time(NULL) + 5; time(NULL) < end; ) {
		for (int i = NX - 2; i < NX; i++)
			if (xchoked(&x[i]) == 0)
				send_request(x[i].fd, 0, 0, 16384);
		xpump(&r, x, NX, 1);
	}
	CHECK(xchoked(&x[NX - 2]) == 0 && xchoked(&x[NX - 1]) == 0,
	    "downloaders choked: %d %d", xchoked(&x[NX - 2]), xchoked(&x[NX - 1]));
	for (int i = 0; i < NX; i++)
		open += xchoked(&x[i]) == 0;
	CHECK(open >= 4 && open <= 5, "unchoked: %d", open);
	send_msg(x[NX - 1].fd, BT_NOT_INTERESTED, NULL, 0);
	xpump(&r, x, NX, 15);
	CHECK(xchoked(&x[NX - 1]) == 1, "peer with no interest still unchoked");
	for (int i = 0; i < NX; i++)
		close(x[i].fd);
	rig_close(&r);
}

/* A seed keeps a few peers that want nothing, and drops the rest. */
static void
test_keep_seeds(void)
{
	static struct xpeer x[NX];
	struct rig r;

	printf("test_keep_seeds\n"); fflush(stdout);
	rig_choke_ms = 100;
	rig_open(&r, SEED);
	rig_choke_ms = 0;
	for (int i = 0; i < NX; i++)
		xpeer_add(&r, &x[i], i);
	xpump(&r, x, NX, 30);
	/* KEEP_SEEDS is 2. */
	CHECK(mbt_torrent_peer_count(r.t) == 2, "peers: %d", mbt_torrent_peer_count(r.t));
	for (int i = 0; i < NX; i++)
		close(x[i].fd);
	rig_close(&r);
}

/* Count the requests for offset off of piece 0. */
static int
requests_at(const struct rig *r, uint32_t off)
{
	int count = 0;

	for (size_t o = 68; o + 4 <= r->outlen; ) {
		const uint8_t *m = r->out + o;
		size_t ml = (size_t)m[0] << 24 | (size_t)m[1] << 16 | (size_t)m[2] << 8 | m[3];

		if (ml == 13 && o + 17 <= r->outlen && m[4] == BT_REQUEST &&
		    (uint32_t)(m[9] << 24 | m[10] << 16 | m[11] << 8 | m[12]) == off)
			count++;
		o += 4 + ml;
	}
	return count;
}

/* A peer that sends one block and then nothing, with the snub timeout far
 * off: after the request timeout the piece goes back to the picker, and the
 * torrent asks for the block it had again. One piece is endgame, so a
 * request for a block it lacks proves nothing.
 */
static void
test_stale_piece(void)
{
	struct rig r;

	printf("test_stale_piece\n"); fflush(stdout);
	rig_timeout_ms = 300;
	rig_snub_ms = 60000;
	rig_downloading(&r, 0);
	rig_timeout_ms = rig_snub_ms = 0;
	send_block(r.fd, 0, 0, 16384);
	pump(&r, 5);
	CHECK(requests_at(&r, 0) == 1, "block 0 asked %d times", requests_at(&r, 0));
	signal(SIGALRM, on_alarm);
	alarm(10);
	for (int i = 0; i < 200 && requests_at(&r, 0) == 1; i++)
		pump(&r, 1);
	alarm(0);
	CHECK(requests_at(&r, 0) == 2, "block 0 not asked again");
	CHECK(mbt_torrent_peer_count(r.t) == 1, "peer dropped");
	rig_close(&r);
}

/* A peer with no pieces that sends nothing: after the snub timeout the
 * torrent drops it. */
static void
test_idle_peer(void)
{
	struct rig r;

	printf("test_idle_peer\n"); fflush(stdout);
	rig_timeout_ms = 300;
	rig_open(&r, LEECH);
	rig_timeout_ms = 0;
	signal(SIGALRM, on_alarm);
	alarm(10);
	for (int i = 0; i < 300 && mbt_torrent_peer_count(r.t) > 0; i++)
		pump(&r, 1);
	alarm(0);
	CHECK(mbt_torrent_peer_count(r.t) == 0, "idle peer kept");
	rig_close(&r);
}

/* Send ut_metadata piece idx of meta, total bytes long. */
static void
send_meta(int fd, int idx, const char *meta, size_t total)
{
	static uint8_t b[1 + 64 + 16384];
	size_t off = (size_t)idx * 16384, len = total - off < 16384 ? total - off : 16384;
	int n;

	b[0] = 3;                       /* the torrent's ut_metadata id */
	n = snprintf((char *)b + 1, 64, "d8:msg_typei1e5:piecei%de10:total_sizei%zuee",
	    idx, total);
	memcpy(b + 1 + n, meta + off, len);
	send_msg(fd, BT_EXTENDED, b, 1 + (size_t)n + len);
}

/* A magnet rig for the info dict meta, with a peer that has it. */
static void
rig_meta(struct rig *r, const char *meta, size_t len)
{
	char hs[96], hex[41];
	uint8_t h[20];
	SHA1_CTX c;
	int n;

	SHA1Init(&c);
	SHA1Update(&c, (const uint8_t *)meta, len);
	SHA1Final(h, &c);
	for (int i = 0; i < 20; i++)
		snprintf(hex + 2 * i, 3, "%02x", h[i]);
	rig_ih = hex;
	rig_ext5 = BT_EXT_BIT;
	rig_open(r, MAGNET);
	rig_ih = NULL;
	rig_ext5 = 0;
	n = snprintf(hs, sizeof(hs), "%cd1:md11:ut_metadatai3ee13:metadata_sizei%zuee", 0, len);
	send_msg(r->fd, BT_EXTENDED, hs, (size_t)n);
	pump(r, 5);
}

/* Metadata in two blocks. A copy with a bad byte fails the hash and is
 * dropped; the good copy then sets the metadata. */
static void
test_metadata_fetch(void)
{
	static char meta[256 + 20000], bad[sizeof(meta)];
	struct rig r;
	size_t len;

	printf("test_metadata_fetch\n"); fflush(stdout);
	len = make_info(meta, sizeof(meta)) - 1;        /* without the last 'e' */
	len += (size_t)snprintf(meta + len, sizeof(meta) - len, "4:zpad20000:");
	memset(meta + len, 'z', 20000);
	len += 20000;
	meta[len++] = 'e';
	memcpy(bad, meta, len);
	bad[len - 2] = 'y';
	rig_meta(&r, meta, len);
	send_meta(r.fd, 0, bad, len);
	send_meta(r.fd, 1, bad, len);
	pump(&r, 5);
	CHECK(mbt_torrent_state(r.t) == MBT_TORRENT_INIT, "bad metadata taken");
	send_meta(r.fd, 0, meta, len);
	pump(&r, 5);
	CHECK(mbt_torrent_state(r.t) == MBT_TORRENT_INIT, "half the metadata taken");
	send_meta(r.fd, 1, meta, len);
	pump(&r, 5);
	CHECK(mbt_torrent_state(r.t) != MBT_TORRENT_INIT, "good metadata not taken");
	rig_close(&r);

	/* The hash is right, but the info dict is not a torrent. */
	rig_meta(&r, "d4:name1:ae", 11);
	send_meta(r.fd, 0, "d4:name1:ae", 11);
	pump(&r, 5);
	CHECK(mbt_torrent_state(r.t) == MBT_TORRENT_ERROR, "state %d", mbt_torrent_state(r.t));
	rig_close(&r);
}

/* One xpeer on port port takes blocks bytes of piece 0 from a seed, then
 * leaves. */
static void
xpeer_take(struct rig *r, int idx, uint16_t port, int blocks)
{
	struct xpeer x;
	char hs[32];
	int n;

	xpeer_ext5 = BT_EXT_BIT;
	xpeer_add(r, &x, idx);
	xpeer_ext5 = 0;
	n = snprintf(hs, sizeof(hs), "%cd1:pi%uee", 0, port);
	send_msg(x.fd, BT_EXTENDED, hs, (size_t)n);
	send_msg(x.fd, BT_INTERESTED, NULL, 0);
	for (int i = 0; i < 100 && xchoked(&x) != 0; i++)
		xpump(r, &x, 1, 1);
	CHECK(xchoked(&x) == 0, "peer %d not unchoked", idx);
	for (int b = 0; b < blocks; b++)
		send_request(x.fd, 0, (uint32_t)b * 16384, 16384);
	xpump(r, &x, 1, 3);
	close(x.fd);
	for (int i = 0; i < 100 && mbt_torrent_peer_count(r->t) > 0; i++)
		pump(r, 1);
	CHECK(mbt_torrent_peer_count(r->t) == 0, "peer %d kept", idx);
}

/* Totals of peers that left: a peer that comes back adds to its entry, and
 * a full list drops the entry with the fewest bytes, but only for a peer
 * with more. */
static void
test_gone_totals(void)
{
	static struct mbt_peer_total tot[MBT_PEER_TOTALS];
	struct rig r;
	int n, found = 0;

	printf("test_gone_totals\n"); fflush(stdout);
	rig_open(&r, SEED);
	close(r.fd);
	r.fd = -1;
	pump(&r, 5);
	for (int i = 0; i < MBT_PEER_TOTALS; i++)
		xpeer_take(&r, i, (uint16_t)(1000 + i), 1);
	xpeer_take(&r, 40, 1000, 1);                   /* back again */
	xpeer_take(&r, 41, 3000, 2);                   /* more bytes: takes a place */
	xpeer_take(&r, 42, 2000, 1);                   /* no more bytes: no place */
	n = mbt_torrent_peer_totals(r.t, tot, MBT_PEER_TOTALS);
	CHECK(n == MBT_PEER_TOTALS, "totals: %d", n);
	for (int i = 0; i < n; i++) {
		CHECK(tot[i].port != 2000, "port 2000 has a place");
		if (tot[i].port == 1000)
			CHECK(tot[i].uploaded == 2 * 16384, "port 1000 sent %llu",
			    (unsigned long long)tot[i].uploaded);
		found += tot[i].port == 1000 || tot[i].port == 3000;
	}
	CHECK(found == 2, "ports 1000 and 3000: %d", found);
	rig_close(&r);
}

static const struct {
	const char *name;
	void (*fn)(void);
} tests[] = {
	{ "request_before_metadata", test_request_before_metadata },
	{ "request_bounds", test_request_bounds },
	{ "snub_short_piece", test_snub_short_piece },
	{ "reject", test_reject },
	{ "piece_edges", test_piece_edges },
	{ "rates", test_rates },
	{ "metadata_stall", test_metadata_stall },
	{ "choked_with_requests", test_choked_with_requests },
	{ "holepunch_relay", test_holepunch_relay },
	{ "no_upload", test_no_upload },
	{ "download_limit", test_download_limit },
	{ "choke_rank", test_choke_rank },
	{ "keep_seeds", test_keep_seeds },
	{ "stale_piece", test_stale_piece },
	{ "idle_peer", test_idle_peer },
	{ "metadata_fetch", test_metadata_fetch },
	{ "gone_totals", test_gone_totals },
};

/* With no argument run every case; with a name, only that one. */
int
main(int argc, char **argv)
{
	int ran = 0;

	signal(SIGPIPE, SIG_IGN);
	if (getenv("TEST_LOG")) {
		mbt_log_set(mbt_log_stderr, NULL);
		mbt_log_set_debug(~0u);
	}
	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++)
		if (argc < 2 || strcmp(argv[1], tests[i].name) == 0) {
			tests[i].fn();
			ran++;
		}
	CHECK(ran > 0, "no case %s", argv[1]);
	printf("all torrent wire tests passed\n");
	return 0;
}
