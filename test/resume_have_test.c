// SPDX-License-Identifier: ISC
/*
 * The have bits in the resume data skip the verify at the next start, while
 * the files have the same size and mtime. Any change means a full verify.
 */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sha1.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mbt/be.h"
#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/session.h"
#include "mbt/state.h"
#include "mbt/storage.h"
#include "mbt/torrent.h"
#include "test_util.h"

#define PIECE_LEN 16384
#define NPIECES   4
#define TOTAL     (PIECE_LEN * 3 + 1000)
#define NAME      "f.bin"

static struct mbt_ev *ev;
static char dir[] = "/tmp/mbt_resume_XXXXXX";
static char data_path[300];
static unsigned char *info;
static size_t info_len;
static unsigned char *torrent;
static size_t torrent_len;
static int reads;

/* --- A file storage that counts piece reads --- */

struct counted {
	struct mbt_storage *inner;
};

struct counted_h {
	struct mbt_storage_handle *h;
	const struct mbt_storage_ops *ops;
};

static int
c_open(void *ctx, struct mbt_torrent *t, struct mbt_storage_handle **out)
{
	struct counted *c = ctx;
	struct counted_h *ch = calloc(1, sizeof(*ch));
	int rv;

	assert(ch);
	ch->ops = c->inner->ops;
	if ((rv = ch->ops->open(c->inner->ctx, t, &ch->h)) < 0) {
		free(ch);
		return rv;
	}
	*out = (struct mbt_storage_handle *)ch;
	return 0;
}

static int
c_write(struct mbt_storage_handle *h, uint32_t i, const void *buf, size_t len)
{
	struct counted_h *ch = (struct counted_h *)h;

	return ch->ops->write_piece(ch->h, i, buf, len);
}

static int
c_read(struct mbt_storage_handle *h, uint32_t i, void *buf, size_t len)
{
	struct counted_h *ch = (struct counted_h *)h;

	reads++;
	return ch->ops->read_piece(ch->h, i, buf, len);
}

static int
c_stamp(struct mbt_storage_handle *h, int idx, struct mbt_file_stamp *out)
{
	struct counted_h *ch = (struct counted_h *)h;

	return ch->ops->stamp(ch->h, idx, out);
}

static void
c_close(struct mbt_storage_handle *h)
{
	struct counted_h *ch = (struct counted_h *)h;

	ch->ops->close(ch->h);
	free(ch);
}

static void
c_destroy(void *ctx)
{
	struct counted *c = ctx;

	mbt_storage_unref(c->inner);
	free(c);
}

static const struct mbt_storage_ops counted_ops = {
	.open = c_open, .write_piece = c_write, .read_piece = c_read,
	.stamp = c_stamp, .close = c_close, .destroy = c_destroy,
};

static struct mbt_storage *
counted_new(void)
{
	struct counted *c = calloc(1, sizeof(*c));

	assert(c && (c->inner = mbt_storage_file_new(dir)));
	return mbt_storage_new(&counted_ops, c);
}

/* --- Data and metadata --- */

static void
fill(uint8_t *buf)
{
	for (int i = 0; i < TOTAL; i++)
		buf[i] = (uint8_t)(i * 7 + i / PIECE_LEN);
}

static void
make_torrent(void)
{
	static uint8_t data[TOTAL];
	uint8_t hashes[NPIECES * 20];
	struct mbt_be_value *top, *d;
	int fd;

	fill(data);
	for (int i = 0; i < NPIECES; i++) {
		SHA1_CTX ctx;
		size_t len = i == NPIECES - 1 ? TOTAL - i * PIECE_LEN : PIECE_LEN;

		SHA1Init(&ctx);
		SHA1Update(&ctx, data + i * PIECE_LEN, len);
		SHA1Final(hashes + i * 20, &ctx);
	}
	assert(mbt_be_dict_new(&d) == 0);
	assert(mbt_be_dict_append_number(d, "length", TOTAL) == 0);
	assert(mbt_be_dict_append_string(d, "name", NAME, strlen(NAME)) == 0);
	assert(mbt_be_dict_append_number(d, "piece length", PIECE_LEN) == 0);
	assert(mbt_be_dict_append_string(d, "pieces", hashes, sizeof(hashes)) == 0);
	assert(mbt_be_value_encode(d, &info, &info_len) == 0);
	assert(mbt_be_dict_new(&top) == 0);
	assert(mbt_be_dict_append(top, "info", d) == 0);
	assert(mbt_be_value_encode(top, &torrent, &torrent_len) == 0);
	mbt_be_unref(d);
	mbt_be_unref(top);

	snprintf(data_path, sizeof(data_path), "%s/%s", dir, NAME);
	assert((fd = open(data_path, O_WRONLY | O_CREAT | O_TRUNC, 0644)) >= 0);
	assert(write(fd, data, TOTAL) == TOTAL);
	close(fd);
}

static void
set_mtime(time_t sec)
{
	struct timespec ts[2] = {{sec, 0}, {sec, 0}};

	assert(utimensat(AT_FDCWD, data_path, ts, 0) == 0);
}

/* --- One start of the torrent --- */

static int verified;

static void
on_verified(struct mbt_torrent *t, void *arg)
{
	(void)t; (void)arg;
	verified = 1;
}

/*
 * Start a torrent with blob as its resume data, and wait for the verify.
 * Returns the have count, and the resume data after it in *out.
 */
static uint32_t
start(const void *blob, size_t blob_len, void **out, size_t *out_len, uint32_t *at_attach)
{
	static const uint8_t peer_id[20];
	struct mbt_torrent_callbacks cb = { .on_verify_complete = on_verified };
	struct mbt_storage *st = counted_new();
	struct mbt_infohash *ih;
	struct mbt_torrent *t;
	uint32_t have;
	void *tmp;
	size_t tmp_len;

	assert(mbt_infohash_new(&ih, MBT_INFOHASH_SHA1,
	    "ABABABABABABABABABABABABABABABABABABABAB") == 0);
	struct mbt_torrent_config cfg = {
		.ev = ev, .ih = ih, .peer_id = peer_id, .storage = st,
		.resume = blob, .resume_len = blob_len,
	};
	reads = 0;
	verified = 0;
	assert(mbt_torrent_new(&t, &cfg) == 0);
	mbt_torrent_set_callbacks(t, &cb, NULL);
	assert(mbt_torrent_set_metadata(t, info, info_len) == 0);
	*at_attach = mbt_torrent_have_count(t);
	/* A verify that has not ended gives no resume data. */
	if (!blob)
		assert(mbt_torrent_resume_data(t, &tmp, &tmp_len) == -EAGAIN);
	while (!verified)
		test_ev_step(ev, 10);
	have = mbt_torrent_have_count(t);
	if (out)
		assert(mbt_torrent_resume_data(t, out, out_len) == 0);
	mbt_torrent_free(t);
	mbt_storage_unref(st);
	mbt_infohash_unref(ih);
	return have;
}

static void
test_torrent(void)
{
	void *b1, *b2, *b3;
	size_t l1, l2, l3;
	uint32_t at;
	int fd;

	/* A first start reads every piece. */
	set_mtime(1000);
	assert(start(NULL, 0, &b1, &l1, &at) == NPIECES);
	assert(reads == NPIECES && at == 0);

	/* With the resume data: no reads, and the bits are there at once. */
	assert(start(b1, l1, &b3, &l3, &at) == NPIECES);
	assert(reads == 0 && at == NPIECES);
	assert(l3 == l1 && memcmp(b3, b1, l1) == 0);
	free(b3);

	/* Data changed: verify again, and piece 2 is gone. */
	assert((fd = open(data_path, O_WRONLY)) >= 0);
	assert(pwrite(fd, "x", 1, 2 * PIECE_LEN + 5) == 1);
	close(fd);
	set_mtime(2000);
	assert(start(b1, l1, &b2, &l2, &at) == NPIECES - 1);
	assert(reads == NPIECES && at == 0);

	/* The new resume data has 3 pieces. */
	assert(start(b2, l2, NULL, NULL, &at) == NPIECES - 1);
	assert(reads == 0 && at == NPIECES - 1);

	/* Same mtime, other size: verify. */
	assert(truncate(data_path, TOTAL + 1) == 0);
	set_mtime(2000);
	assert(start(b2, l2, NULL, NULL, &at) == NPIECES - 1);
	assert(reads == NPIECES);
	assert(truncate(data_path, TOTAL) == 0);
	set_mtime(2000);

	/* Bad resume data: verify. */
	assert(start("garbage", 7, NULL, NULL, &at) == NPIECES - 1);
	assert(reads == NPIECES);
	assert(start("d5:filesle6:pieces1:\xff" "e", 22, NULL, NULL, &at) == NPIECES - 1);
	assert(reads == NPIECES);
	free(b1);
	free(b2);
}

/* Storage with no stamp op: no resume data. */
static void
test_no_stamp(void)
{
	static const uint8_t peer_id[20];
	struct mbt_storage_memory *mem = mbt_storage_memory_new();
	struct mbt_infohash *ih;
	struct mbt_torrent *t;
	void *b;
	size_t l;

	assert(mbt_infohash_new(&ih, MBT_INFOHASH_SHA1,
	    "CDCDCDCDCDCDCDCDCDCDCDCDCDCDCDCDCDCDCDCD") == 0);
	struct mbt_torrent_config cfg = {
		.ev = ev, .ih = ih, .peer_id = peer_id,
		.storage = mbt_storage_memory_storage(mem),
	};
	assert(mbt_torrent_new(&t, &cfg) == 0);
	assert(mbt_torrent_set_metadata(t, info, info_len) == 0);
	test_wait_verified(ev, t);
	assert(mbt_torrent_resume_data(t, &b, &l) == -ENOTSUP);
	mbt_torrent_free(t);
	mbt_infohash_unref(ih);
	mbt_storage_memory_destroy(mem);
}

/* The session saves the bits after a verify, and a restart uses them. */
static void
test_session(void)
{
	char state_dir[320];
	struct mbt_session *s;
	struct mbt_state *state;
	struct mbt_torrent *t;

	snprintf(state_dir, sizeof(state_dir), "%s/state", dir);
	for (int round = 0; round < 2; round++) {
		assert(mbt_state_open(&state, state_dir) == 0);
		struct mbt_session_config cfg = {
			.ev = ev, .state_ops = mbt_state_file_ops(), .state_ctx = state,
		};
		assert(mbt_session_new(&s, &cfg) == 0);
		if (round == 0) {
			struct mbt_storage *fs = mbt_storage_file_new(dir);
			struct mbt_add_torrent_cfg acfg = { .storage = fs, .data_dir = dir };

			assert(mbt_session_add_torrent_buf(s, torrent, torrent_len, &acfg, &t) == 0);
			mbt_storage_unref(fs);
			assert(mbt_torrent_have_count(t) == 0);
		} else {
			/* Restored, with the bits taken before any verify step. */
			assert((t = mbt_session_torrent_first(s)) != NULL);
			assert(mbt_torrent_have_count(t) == NPIECES - 1);
		}
		test_wait_verified(ev, t);
		assert(mbt_torrent_have_count(t) == NPIECES - 1);
		mbt_session_free(s);
	}
}

/*
 * Pieces from a peer: the session saves at most once a second, so the last
 * pieces are saved when the session closes.
 */
static void
test_close_save(void)
{
	char ldir[320], state_dir[340];
	struct mbt_session *seed, *leech;
	struct mbt_state *state;
	struct mbt_storage *fs;
	struct mbt_torrent *t;

	/* The seed has pieces 0, 1 and 3: piece 2 was changed. */
	struct mbt_session_config scfg = { .ev = ev };
	fs = mbt_storage_file_new(dir);
	struct mbt_add_torrent_cfg sacfg = { .storage = fs, .data_dir = dir };
	assert(mbt_session_new(&seed, &scfg) == 0);
	assert(mbt_session_add_torrent_buf(seed, torrent, torrent_len, &sacfg, &t) == 0);
	mbt_storage_unref(fs);
	test_wait_verified(ev, t);
	assert(mbt_torrent_have_count(t) == NPIECES - 1);

	snprintf(ldir, sizeof(ldir), "%s/leech", dir);
	snprintf(state_dir, sizeof(state_dir), "%s/state", ldir);
	assert(mkdir(ldir, 0755) == 0);
	for (int round = 0; round < 2; round++) {
		assert(mbt_state_open(&state, state_dir) == 0);
		struct mbt_session_config lcfg = {
			.ev = ev, .state_ops = mbt_state_file_ops(), .state_ctx = state,
		};
		assert(mbt_session_new(&leech, &lcfg) == 0);
		if (round == 1) {
			assert((t = mbt_session_torrent_first(leech)) != NULL);
			assert(mbt_torrent_have_count(t) == NPIECES - 1);
			mbt_session_free(leech);
			break;
		}
		fs = mbt_storage_file_new(ldir);
		struct mbt_add_torrent_cfg lacfg = { .storage = fs, .data_dir = ldir };
		assert(mbt_session_add_torrent_buf(leech, torrent, torrent_len, &lacfg, &t) == 0);
		mbt_storage_unref(fs);
		test_wait_verified(ev, t);
		assert(mbt_session_add_peer(leech, mbt_torrent_infohash(t), "127.0.0.1",
		       mbt_session_listen_port(seed), MBT_SOURCE_MANUAL, 0) == 0);
		for (int i = 0; i < 500 && mbt_torrent_have_count(t) < NPIECES - 1; i++)
			test_ev_step(ev, 10);
		assert(mbt_torrent_have_count(t) == NPIECES - 1);
		mbt_session_free(leech);
	}
	mbt_session_free(seed);
}

int
main(void)
{
	char cmd[400];

	assert(mkdtemp(dir));
	assert(mbt_ev_new_default(&ev) == 0);
	make_torrent();
	test_torrent();
	test_no_stamp();
	test_session();
	test_close_save();
	mbt_ev_destroy(ev);
	free(info);
	free(torrent);
	snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
	assert(system(cmd) == 0);
	fprintf(stderr, "resume_have_test: PASS\n");
	return 0;
}
