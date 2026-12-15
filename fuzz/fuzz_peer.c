// SPDX-License-Identifier: ISC
/*
 * Fuzz target: BEP 52 hash messages to a live v2-only torrent. Input: a mode
 * byte, then peer wire bytes. Mode 0: the torrent has its piece layers and
 * answers. Mode 1: it takes hashes. FUZZ_PEER_SEEDS=dir writes seeds.
 */
#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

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

#define BIG_LEN   (600ULL * 256 * 1024)  /* 600 pieces: two 512-hash chunks */
#define MID_LEN   700000                 /* three pieces */
#define INPUT_MAX 65536
#define BT_HASH_REQUEST 21
#define BT_HASHES       22
#define BT_HASH_REJECT  23

__AFL_FUZZ_INIT()

static struct mbt_ev *ev;
static struct hybrid_out meta;
static uint8_t big_root[32], mid_root[32];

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

/* Make the two files in a temporary folder, and build the torrent. */
static void
build_meta(void)
{
	char dir[] = "/tmp/fuzz_peer.XXXXXX", path[64];
	uint8_t blk[4096];
	int fd;

	if (!mkdtemp(dir))
		die("mkdtemp");
	snprintf(path, sizeof(path), "%s/big", dir);
	if ((fd = open(path, O_WRONLY | O_CREAT, 0600)) < 0 ||
	    ftruncate(fd, (off_t)BIG_LEN) < 0)
		die("big");
	close(fd);
	snprintf(path, sizeof(path), "%s/mid", dir);
	if ((fd = open(path, O_WRONLY | O_CREAT, 0600)) < 0)
		die("mid");
	for (size_t i = 0; i < sizeof(blk); i++)
		blk[i] = (uint8_t)(i * 7 + 1);
	for (size_t off = 0; off < MID_LEN; off += sizeof(blk))
		if (write(fd, blk, MID_LEN - off < sizeof(blk) ? MID_LEN - off : sizeof(blk)) < 0)
			die("write");
	close(fd);
	if (hybrid_build(dir, 1, &meta) < 0 || !meta.layers)
		die("hybrid_build");
	unlink(path);
	snprintf(path, sizeof(path), "%s/big", dir);
	unlink(path);
	rmdir(dir);
}

/* Find the pieces root after "<name>d0:d6:lengthi<n>e11:pieces root32:". */
static void
find_root(const char *name, uint8_t out[32])
{
	char key[32];
	size_t kl = (size_t)snprintf(key, sizeof(key), "%zu:%s", strlen(name), name);
	const uint8_t *p = meta.info, *end = meta.info + meta.info_len;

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

/* Run one input. The peer's output goes to keep, when it is not NULL. */
static void
run(const uint8_t *in, size_t len, FILE *keep)
{
	static const uint8_t peer_id[21] = "-FZ0001-fuzzfuzzfuzz";
	static const uint8_t ext[8] = { 0, 0, 0, 0, 0, 0, 0, 0x10 };
	struct mbt_infohash *ih = NULL;
	struct mbt_torrent *t = NULL;
	struct mbt_conn *conn = NULL;
	int sv[2] = { -1, -1 }, ours;

	if (len < 1)
		return;
	if (mbt_infohash_new(&ih, MBT_INFOHASH_SHA1,
	    "ABABABABABABABABABABABABABABABABABABABAB") < 0)
		return;
	struct mbt_torrent_config cfg = { .ev = ev, .ih = ih, .peer_id = peer_id };
	if (mbt_torrent_new(&t, &cfg) < 0)
		goto out;
	if (mbt_torrent_set_metadata(t, meta.info, meta.info_len) < 0)
		goto out;
	if (in[0] & 1) {
		if (torrent_fetch_layers(t) < 0)
			goto out;
	} else if (torrent_set_piece_layers(t, meta.layers, meta.layers_len) < 0) {
		goto out;
	}
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
		goto out;
	fcntl(sv[1], F_SETFL, O_NONBLOCK);
	if (mbt_conn_new(ev, &conn, sv[0], NULL, NULL, NULL) < 0)
		goto out;
	ours = sv[0];
	sv[0] = -1;
	if (mbt_torrent_add_peer_incoming(t, conn, ext, peer_id) < 0)
		goto out;
	settle(-1, sv[1], keep);
	for (size_t off = 1; off < len; ) {
		ssize_t n = send(sv[1], in + off, len - off, MSG_DONTWAIT);

		if (n <= 0)
			break;
		off += (size_t)n;
		settle(ours, sv[1], keep);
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
	mbt_infohash_unref(ih);
}

static size_t
put_msg(uint8_t *b, uint8_t id, const uint8_t root[32], uint32_t base,
        uint32_t index, uint32_t length, uint32_t proof)
{
	uint32_t v[4] = { base, index, length, proof };
	uint32_t n = 1 + 48;

	b[0] = n >> 24; b[1] = n >> 16; b[2] = n >> 8; b[3] = n;
	b[4] = id;
	memcpy(b + 5, root, 32);
	for (int i = 0; i < 4; i++) {
		b[37 + i * 4] = v[i] >> 24;
		b[38 + i * 4] = v[i] >> 16;
		b[39 + i * 4] = v[i] >> 8;
		b[40 + i * 4] = v[i];
	}
	return 4 + n;
}

static void
write_seed(const char *dir, const char *name, const uint8_t *b, size_t len)
{
	char path[512];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	if (!(f = fopen(path, "wb")) || fwrite(b, 1, len, f) != len || fclose(f) != 0)
		die(path);
}

/* Ask the torrent with mode 0, and keep its HASHES replies after mode byte 1. */
static size_t
answers(const uint8_t *req, size_t rlen, uint8_t *out, size_t cap)
{
	char *buf = NULL;
	size_t blen = 0, n = 0;
	FILE *f = open_memstream(&buf, &blen);

	if (!f)
		die("open_memstream");
	run(req, rlen, f);
	fclose(f);
	out[n++] = 1;
	for (size_t off = 68; off + 4 <= blen; ) {
		const uint8_t *m = (const uint8_t *)buf + off;
		size_t ml = (size_t)m[0] << 24 | (size_t)m[1] << 16 | (size_t)m[2] << 8 | m[3];

		if (off + 4 + ml > blen)
			break;
		if (ml > 0 && m[4] == BT_HASHES && n + 4 + ml <= cap) {
			memcpy(out + n, m, 4 + ml);
			n += 4 + ml;
		}
		off += 4 + ml;
	}
	free(buf);
	return n;
}

static void
write_seeds(const char *dir)
{
	static uint8_t b[INPUT_MAX], r[INPUT_MAX];
	size_t n = 0, rn;

	/* Requests the torrent answers, and some it rejects. */
	b[n++] = 0;
	n += put_msg(b + n, BT_HASH_REQUEST, big_root, 4, 0, 512, 9);
	n += put_msg(b + n, BT_HASH_REQUEST, big_root, 4, 512, 512, 9);
	n += put_msg(b + n, BT_HASH_REQUEST, mid_root, 4, 0, 4, 1);
	write_seed(dir, "request", b, n);
	rn = answers(b, n, r, sizeof(r));
	if (rn < 2)
		die("no hashes");
	write_seed(dir, "hashes", r, rn);
	n = 0;
	b[n++] = 0;
	n += put_msg(b + n, BT_HASH_REQUEST, big_root, 4, 3, 2, 0);
	n += put_msg(b + n, BT_HASH_REQUEST, mid_root, 0, 0, 2, 7);
	n += put_msg(b + n, BT_HASH_REJECT, big_root, 4, 0, 512, 9);
	write_seed(dir, "reject", b, n);
}

int
main(void)
{
	static uint8_t in[INPUT_MAX];
	const char *seeds = getenv("FUZZ_PEER_SEEDS");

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
	free(meta.info);
	free(meta.layers);
	mbt_ev_destroy(ev);
	return 0;
}
