// SPDX-License-Identifier: ISC
/*
 * Fuzz target: peer wire bytes to a live torrent, on a socketpair. Input: a
 * mode byte (see the M_ bits), then records: 2 length bytes (big endian) and
 * that many bytes from the peer, or length 0 and 1 byte of seconds for the
 * torrent clock to move on. FUZZ_PEER_SEEDS=dir writes seeds.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <sha1.h>
#include <sha2.h>

#include <mbt/conn.h>
#include <mbt/event.h>
#include <mbt/infohash.h>
#include <mbt/log.h>
#include <mbt/storage.h>
#include <mbt/torrent.h>
#include "hybrid.h"
#include "internal.h"

#ifndef __AFL_FUZZ_TESTCASE_LEN
  ssize_t fuzz_len;
  #define __AFL_FUZZ_TESTCASE_LEN fuzz_len
  unsigned char fuzz_buf[1024000];
  #define __AFL_FUZZ_TESTCASE_BUF fuzz_buf
  #define __AFL_FUZZ_INIT() void sync(void);
  #define __AFL_LOOP(x) ((fuzz_len = read(0, fuzz_buf, sizeof(fuzz_buf))) > 0 ? 1 : 0)
  #define __AFL_INIT() sync()
#endif

/* Mode bits. Without M_SMALL: a v2-only torrent of 600 and 3 pieces with its
 * piece layers, or with M_FETCH without them. M_SMALL: a hybrid torrent of
 * one piece in memory storage. */
#define M_FETCH   0x01
#define M_SMALL   0x02
#define M_EXT     0x04   /* the peer offers BEP 10 */
#define M_FAST    0x08   /* the peer offers BEP 6 */
#define M_DHT     0x10   /* the peer offers BEP 5 */
#define M_MAGNET  0x20   /* M_SMALL with no metadata yet */
#define M_V2ID    0x40   /* the magnet uses the v2 hash */
#define M_SEED    0x80   /* M_SMALL has all the data */

#define BIG_LEN   (600ULL * 256 * 1024)  /* 600 pieces: two 512-hash chunks */
#define MID_LEN   700000                 /* three pieces */
#define SMALL_LEN 40000                  /* one piece, three blocks */
#define INPUT_MAX 131072

#define BT_CHOKE        0
#define BT_UNCHOKE      1
#define BT_INTERESTED   2
#define BT_UNINTERESTED 3
#define BT_HAVE         4
#define BT_BITFIELD     5
#define BT_REQUEST      6
#define BT_PIECE        7
#define BT_CANCEL       8
#define BT_PORT         9
#define BT_SUGGEST      13
#define BT_HAVE_ALL     14
#define BT_HAVE_NONE    15
#define BT_REJECT       16
#define BT_ALLOWED_FAST 17
#define BT_EXTENDED     20
#define BT_HASH_REQUEST 21
#define BT_HASHES       22
#define BT_HASH_REJECT  23
#define OUR_UT_METADATA 3    /* the ids that mbt advertises */
#define OUR_UT_PEX      4
#define OUR_UT_HOLEPUNCH 5

__AFL_FUZZ_INIT()

static struct mbt_ev *ev;
static struct hybrid_out big, small;
static uint8_t big_root[32], mid_root[32];
static uint8_t small_data[SMALL_LEN];
static char small_v1[41], small_v2[41];
static uint8_t small_sha256[32];

static void
quiet(enum mbt_log_level l, enum mbt_log_component c, const char *fmt, va_list ap,
      void *arg)
{
	(void)l; (void)c; (void)fmt; (void)ap; (void)arg;
}

static void
die(const char *what)
{
	fprintf(stderr, "fuzz_peer: %s\n", what);
	exit(1);
}

static void
put_file(const char *path, const uint8_t *data, uint64_t len)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);

	if (fd < 0)
		die(path);
	if (!data) {
		if (ftruncate(fd, (off_t)len) < 0)
			die(path);
	} else if (write(fd, data, (size_t)len) != (ssize_t)len) {
		die(path);
	}
	close(fd);
}

static void
hex20(const uint8_t *h, char out[41])
{
	for (int i = 0; i < 20; i++)
		snprintf(out + i * 2, 3, "%02x", h[i]);
}

/* Make the files in a temporary folder, and build both torrents. */
static void
build_meta(void)
{
	char dir[] = "/tmp/fuzz_peer.XXXXXX", sub[64], path[96];
	static uint8_t mid[MID_LEN];
	uint8_t h1[20];
	SHA1_CTX c1;
	SHA2_CTX c2;

	if (!mkdtemp(dir))
		die("mkdtemp");
	for (size_t i = 0; i < sizeof(mid); i++)
		mid[i] = (uint8_t)(i % 4096 * 7 + 1);
	for (size_t i = 0; i < sizeof(small_data); i++)
		small_data[i] = (uint8_t)(i * 13 + i / 251);
	snprintf(sub, sizeof(sub), "%s/v2", dir);
	if (mkdir(sub, 0700) < 0)
		die(sub);
	snprintf(path, sizeof(path), "%s/big", sub);
	put_file(path, NULL, BIG_LEN);
	snprintf(path, sizeof(path), "%s/mid", sub);
	put_file(path, mid, MID_LEN);
	if (hybrid_build(sub, 1, &big) < 0 || !big.layers)
		die("hybrid_build big");
	snprintf(path, sizeof(path), "%s/small", dir);
	put_file(path, small_data, SMALL_LEN);
	if (hybrid_build(path, 0, &small) < 0)
		die("hybrid_build small");
	unlink(path);
	snprintf(path, sizeof(path), "%s/big", sub);
	unlink(path);
	snprintf(path, sizeof(path), "%s/mid", sub);
	unlink(path);
	rmdir(sub);
	rmdir(dir);

	SHA1Init(&c1);
	SHA1Update(&c1, small.info, small.info_len);
	SHA1Final(h1, &c1);
	hex20(h1, small_v1);
	SHA256Init(&c2);
	SHA256Update(&c2, small.info, small.info_len);
	SHA256Final(small_sha256, &c2);
	hex20(small_sha256, small_v2);
}

/* Find the pieces root after "<name>d0:d6:lengthi<n>e11:pieces root32:". */
static void
find_root(const char *name, uint8_t out[32])
{
	char key[32];
	size_t kl = (size_t)snprintf(key, sizeof(key), "%zu:%s", strlen(name), name);
	const uint8_t *p = big.info, *end = big.info + big.info_len;

	for (; p + kl < end; p++) {
		if (memcmp(p, key, kl) != 0)
			continue;
		for (const uint8_t *q = p; q + 15 < end; q++)
			if (memcmp(q, "11:pieces root32:", 17) == 0) {
				memcpy(out, q + 17, 32);
				return;
			}
	}
	die("pieces root");
}

static void
drain(int fd, FILE *keep)
{
	uint8_t b[16384];
	ssize_t n;

	while ((n = recv(fd, b, sizeof(b), MSG_DONTWAIT)) > 0)
		if (keep)
			fwrite(b, 1, (size_t)n, keep);
}

/* Step the loop until the torrent has read all it was sent. */
static void
settle(int ours, int theirs, FILE *keep)
{
	int pending = 0;

	for (int i = 0; i < 64; i++) {
		mbt_ev_step(ev, 0);
		drain(theirs, keep);
		if (ioctl(ours, FIONREAD, &pending) < 0 || pending == 0)
			if (i >= 2)
				break;
	}
}

/* Make the torrent for this mode. */
static int
torrent_for(uint8_t mode, struct mbt_torrent **out, struct mbt_infohash **ih,
            struct mbt_storage_memory **mem)
{
	static const uint8_t peer_id[21] = "-FZ0001-fuzzfuzzfuzz";
	/* Session defaults. The timers run only at a tick record. */
	struct mbt_torrent_config cfg = { .ev = ev, .peer_id = peer_id,
		.timers = { .maintain_interval_ms = 5000, .choke_interval_ms = 10000, .pex_interval_ms = 60000,
			    .request_timeout_ms = 15000, .keepalive_interval_ms = 120000, .snub_timeout_ms = 60000 } };
	const char *hex = "abababababababababababababababababababab";
	struct mbt_torrent *t = NULL;

	if (mode & M_SMALL) {
		hex = mode & M_MAGNET && mode & M_V2ID ? small_v2 : small_v1;
		if ((*mem = mbt_storage_memory_new()) == NULL)
			return -ENOMEM;
		if (mode & M_SEED && !(mode & M_MAGNET))
			mbt_storage_memory_put_file(*mem, 0, small_data, SMALL_LEN);
		cfg.storage = mbt_storage_memory_storage(*mem);
		cfg.seed = mode & M_SEED && !(mode & M_MAGNET);
	}
	if (mbt_infohash_new(ih, MBT_INFOHASH_SHA1, hex) < 0)
		return -ENOMEM;
	cfg.ih = *ih;
	if (mbt_torrent_new(&t, &cfg) < 0)
		return -ENOMEM;
	*out = t;
	if (mode & M_SMALL) {
		if (mode & M_MAGNET)
			return mode & M_V2ID ? torrent_set_v2(t, small_sha256) : 0;
		return mbt_torrent_set_metadata(t, small.info, small.info_len);
	}
	if (mbt_torrent_set_metadata(t, big.info, big.info_len) < 0)
		return -EINVAL;
	if (mode & M_FETCH)
		return torrent_fetch_layers(t);
	return torrent_set_piece_layers(t, big.layers, big.layers_len);
}

/* Run one input. The peer's output goes to keep, when it is not NULL. */
static void
run(const uint8_t *in, size_t len, FILE *keep)
{
	static const uint8_t peer_id[21] = "-FZ0002-fuzzfuzzfuzz";
	uint8_t ext[8] = { 0, 0, 0, 0, 0, 0, 0, 0x10 };
	struct mbt_storage_memory *mem = NULL;
	struct mbt_infohash *ih = NULL;
	struct mbt_torrent *t = NULL;
	struct mbt_conn *conn = NULL;
	int sv[2] = { -1, -1 }, ours;

	if (len < 1)
		return;
	if (in[0] & M_EXT)
		ext[5] |= 0x10;
	if (in[0] & M_FAST)
		ext[7] |= 0x04;
	if (in[0] & M_DHT)
		ext[7] |= 0x01;
	if (torrent_for(in[0], &t, &ih, &mem) < 0)
		goto out;
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
		goto out;
	fcntl(sv[1], F_SETFL, O_NONBLOCK);
	if (mbt_conn_new(ev, &conn, sv[0], NULL, NULL, NULL) < 0)
		goto out;
	ours = sv[0];
	sv[0] = -1;
	if (mbt_torrent_add_peer_incoming(t, conn, ext, peer_id) < 0)
		goto out;
	settle(ours, sv[1], keep);
	for (size_t off = 1; off + 2 <= len; ) {
		size_t n = (size_t)in[off] << 8 | in[off + 1];

		off += 2;
		if (n == 0) {
			if (off < len) {
#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
				torrent_fuzz_tick(t, in[off]);
#endif
				off++;
			}
			settle(ours, sv[1], keep);
			continue;
		}
		if (n > len - off)
			n = len - off;
		for (size_t done = 0; done < n; ) {
			ssize_t w = send(sv[1], in + off + done, n - done, MSG_DONTWAIT | MSG_NOSIGNAL);

			if (w <= 0)
				break;
			done += (size_t)w;
			settle(ours, sv[1], keep);
		}
		off += n;
	}
	settle(ours, sv[1], keep);
out:
	if (t)
		mbt_torrent_free(t);
	for (int i = 0; i < 8; i++)
		mbt_ev_step(ev, 0);
	if (sv[0] >= 0)
		close(sv[0]);
	if (sv[1] >= 0)
		close(sv[1]);
	mbt_storage_memory_destroy(mem);
	mbt_infohash_unref(ih);
}

/* --- seeds --- */

/* The seed: a mode byte and a raw stream, with ticks at stream offsets. */
static uint8_t sb[INPUT_MAX];
static size_t sn;
static size_t tick_at[8];
static uint8_t tick_sec[8];
static int nticks;

static void
tick(uint8_t sec)
{
	tick_at[nticks] = sn;
	tick_sec[nticks++] = sec;
}

/* Put sb into records, in wb. */
static size_t
wrap(uint8_t *wb, size_t cap)
{
	size_t n = 0, pos = 1;

	wb[n++] = sb[0];
	for (int k = 0; k <= nticks; k++) {
		size_t end = k < nticks ? tick_at[k] : sn;

		while (pos < end) {
			size_t c = end - pos < 65535 ? end - pos : 65535;

			if (n + 2 + c > cap)
				die("seed too big");
			wb[n++] = (uint8_t)(c >> 8);
			wb[n++] = (uint8_t)c;
			memcpy(wb + n, sb + pos, c);
			n += c;
			pos += c;
		}
		if (k < nticks) {
			wb[n++] = 0;
			wb[n++] = 0;
			wb[n++] = tick_sec[k];
		}
	}
	return n;
}

static void
put32(uint32_t v)
{
	sb[sn++] = v >> 24; sb[sn++] = v >> 16; sb[sn++] = v >> 8; sb[sn++] = v;
}

static void
msg(uint8_t id, const void *body, size_t len)
{
	put32((uint32_t)(1 + len));
	sb[sn++] = id;
	if (len)
		memcpy(sb + sn, body, len);
	sn += len;
}

static void
msg3(uint8_t id, uint32_t a, uint32_t b, uint32_t c, int n)
{
	put32((uint32_t)(1 + 4 * n));
	sb[sn++] = id;
	if (n > 0) put32(a);
	if (n > 1) put32(b);
	if (n > 2) put32(c);
}

/* An extended message: the id, then a bencoded dict, then raw data. */
static void
ext_msg(uint8_t id, const char *dict, const void *data, size_t dlen)
{
	size_t dl = strlen(dict);

	put32((uint32_t)(2 + dl + dlen));
	sb[sn++] = BT_EXTENDED;
	sb[sn++] = id;
	memcpy(sb + sn, dict, dl);
	sn += dl;
	if (dlen)
		memcpy(sb + sn, data, dlen);
	sn += dlen;
}

/* An extended message of len bytes, put together by the caller. */
static void
ext_raw(uint8_t id, const void *body, size_t len)
{
	put32((uint32_t)(2 + len));
	sb[sn++] = BT_EXTENDED;
	sb[sn++] = id;
	memcpy(sb + sn, body, len);
	sn += len;
}

static void
ext_handshake(size_t metadata_size)
{
	static const uint8_t ip[4] = { 127, 0, 0, 1 };
	char d[256];
	int n = snprintf(d, sizeof(d), "d1:md11:ut_metadatai7e6:ut_pexi8e12:ut_holepunchi9ee");

	if (metadata_size)
		n += snprintf(d + n, sizeof(d) - (size_t)n, "13:metadata_sizei%zue", metadata_size);
	n += snprintf(d + n, sizeof(d) - (size_t)n, "4:reqqi50e1:v4:fuzz6:yourip4:");
	memcpy(d + n, ip, 4);
	n += 4;
	d[n++] = 'e';
	ext_raw(0, d, (size_t)n);
}

static void
hash_msg(uint8_t id, const uint8_t root[32], uint32_t base, uint32_t index,
         uint32_t length, uint32_t proof)
{
	put32(1 + 48);
	sb[sn++] = id;
	memcpy(sb + sn, root, 32);
	sn += 32;
	put32(base);
	put32(index);
	put32(length);
	put32(proof);
}

static void
begin(uint8_t mode)
{
	sn = 0;
	nticks = 0;
	sb[sn++] = mode;
}

static void
write_seed(const char *dir, const char *name)
{
	static uint8_t wb[INPUT_MAX];
	size_t n = wrap(wb, sizeof(wb));
	char path[512];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	if (!(f = fopen(path, "wb")) || fwrite(wb, 1, n, f) != n || fclose(f) != 0)
		die(path);
}

/* Run the seed in sb, and keep the torrent's HASHES replies after mode M_FETCH. */
static void
answers(void)
{
	static uint8_t r[INPUT_MAX], wb[INPUT_MAX];
	size_t wn = wrap(wb, sizeof(wb));
	char *buf = NULL;
	size_t blen = 0, n = 0;
	FILE *f = open_memstream(&buf, &blen);

	if (!f)
		die("open_memstream");
	run(wb, wn, f);
	fclose(f);
	r[n++] = M_FETCH;
	for (size_t off = 68; off + 4 <= blen; ) {
		const uint8_t *m = (const uint8_t *)buf + off;
		size_t ml = (size_t)m[0] << 24 | (size_t)m[1] << 16 | (size_t)m[2] << 8 | m[3];

		if (off + 4 + ml > blen)
			break;
		if (ml > 0 && m[4] == BT_HASHES && n + 4 + ml <= sizeof(r)) {
			memcpy(r + n, m, 4 + ml);
			n += 4 + ml;
		}
		off += 4 + ml;
	}
	free(buf);
	if (n < 2)
		die("no hashes");
	memcpy(sb, r, n);
	sn = n;
	nticks = 0;
}

static void
write_seeds(const char *dir)
{
	static const uint8_t pex[6] = { 192, 0, 2, 7, 0x1a, 0xe1 };
	static const uint8_t hp[12] = { 1, 0, 192, 0, 2, 7, 0x1a, 0xe1, 0, 0, 0, 0 };
	uint8_t bf = 0x80;
	char d[96];

	/* Hash requests that the torrent answers, and the answers. */
	begin(0);
	hash_msg(BT_HASH_REQUEST, big_root, 4, 0, 512, 9);
	hash_msg(BT_HASH_REQUEST, big_root, 4, 512, 512, 9);
	hash_msg(BT_HASH_REQUEST, mid_root, 4, 0, 4, 1);
	write_seed(dir, "request");
	answers();
	write_seed(dir, "hashes");

	/* Requests that it rejects, and a reject from the peer. */
	begin(0);
	hash_msg(BT_HASH_REQUEST, big_root, 4, 3, 2, 0);
	hash_msg(BT_HASH_REQUEST, mid_root, 0, 0, 2, 7);
	hash_msg(BT_HASH_REJECT, big_root, 4, 0, 512, 9);
	write_seed(dir, "reject");

	/* A seed: the peer asks for data and uses each extension. */
	begin(M_SMALL | M_EXT | M_FAST | M_DHT | M_SEED);
	ext_handshake(0);
	msg(BT_INTERESTED, NULL, 0);
	tick(10);
	msg3(BT_REQUEST, 0, 0, 16384, 3);
	msg3(BT_CANCEL, 0, 0, 16384, 3);
	ext_msg(OUR_UT_METADATA, "d8:msg_typei0e5:piecei0ee", NULL, 0);
	memcpy(d, "d5:added6:", 10);
	memcpy(d + 10, pex, sizeof(pex));
	d[16] = 'e';
	ext_raw(OUR_UT_PEX, d, 17);
	ext_raw(OUR_UT_HOLEPUNCH, hp, sizeof(hp));
	msg(BT_PORT, "\x1a\xe1", 2);
	msg3(BT_SUGGEST, 0, 0, 0, 1);
	msg3(BT_ALLOWED_FAST, 0, 0, 0, 1);
	msg(BT_HAVE_NONE, NULL, 0);
	put32(0);
	msg(BT_UNINTERESTED, NULL, 0);
	msg(99, "junk", 4);
	tick(60);
	write_seed(dir, "wire");

	/* A leech: the peer has the piece and sends it. */
	begin(M_SMALL | M_EXT | M_FAST);
	ext_handshake(0);
	msg(BT_HAVE_ALL, NULL, 0);
	msg(BT_UNCHOKE, NULL, 0);
	tick(20);
	for (uint32_t off = 0; off < SMALL_LEN; off += 16384) {
		uint32_t n = SMALL_LEN - off < 16384 ? SMALL_LEN - off : 16384;

		put32(1 + 8 + n);
		sb[sn++] = BT_PIECE;
		put32(0);
		put32(off);
		memcpy(sb + sn, small_data + off, n);
		sn += n;
	}
	msg3(BT_REJECT, 0, 0, 16384, 3);
	msg(BT_CHOKE, NULL, 0);
	write_seed(dir, "leech");

	/* The same without the fast extension, with a bitfield. */
	begin(M_SMALL | M_SEED);
	msg(BT_BITFIELD, &bf, 1);
	msg3(BT_HAVE, 0, 0, 0, 1);
	msg3(BT_HAVE, 5, 0, 0, 1);
	msg(BT_INTERESTED, NULL, 0);
	msg3(BT_REQUEST, 0, 16384, 16384, 3);
	write_seed(dir, "bitfield");

	/* Magnets: the peer sends the info dict over ut_metadata. */
	for (int v2 = 0; v2 < 2; v2++) {
		begin(M_SMALL | M_EXT | M_MAGNET | (v2 ? M_V2ID : 0));
		ext_handshake(small.info_len);
		tick(15);
		snprintf(d, sizeof(d), "d8:msg_typei1e5:piecei0e10:total_sizei%zuee",
		    small.info_len);
		ext_msg(OUR_UT_METADATA, d, small.info, small.info_len);
		msg(BT_HAVE_ALL, NULL, 0);
		write_seed(dir, v2 ? "magnet2" : "magnet");
	}
}

int
main(void)
{
	static uint8_t in[INPUT_MAX];
	const char *seeds = getenv("FUZZ_PEER_SEEDS");

	signal(SIGPIPE, SIG_IGN);   /* the torrent may close the socket first */

	if (getenv("FUZZ_PEER_LOG")) {
		mbt_log_set(mbt_log_stderr, NULL);
		mbt_log_set_debug(~0u);
	} else {
		mbt_log_set(quiet, NULL);
	}
	build_meta();
	find_root("big", big_root);
	find_root("mid", mid_root);

#ifdef __AFL_HAVE_MANUAL_CONTROL
	__AFL_INIT();
#endif
	/* After the fork: sd-event does not work in a child of its creator. */
	if (mbt_ev_new_default(&ev) < 0)
		return 1;
	if (seeds) {
		write_seeds(seeds);
		return 0;
	}
	unsigned char *buf = __AFL_FUZZ_TESTCASE_BUF;

	while (__AFL_LOOP(1000)) {
		size_t len = (size_t)__AFL_FUZZ_TESTCASE_LEN;

		if (len > sizeof(in))
			len = sizeof(in);
		memcpy(in, buf, len);
		run(in, len, NULL);
	}
	free(big.info);
	free(big.layers);
	free(small.info);
	free(small.layers);
	mbt_ev_destroy(ev);
	return 0;
}
