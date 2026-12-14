// SPDX-License-Identifier: ISC
/*
 * BEP 52 piece layers. A hybrid torrent checks each piece against its v2
 * hash too, and a .torrent file with a bad piece layer is refused.
 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sha1.h>
#include <sha2.h>

#include "mbt/be.h"
#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/session.h"
#include "mbt/storage.h"
#include "mbt/torrent.h"
#include "test_util.h"

#define PLEN 32768              /* two 16 KiB blocks per piece */
#define BLOCK 16384
#define LEN 100000              /* four pieces, the last one short */
#define PIECES 4
#define LEN3 70000              /* three pieces: the layer needs a pad */
#define LIE_PIECE 2
#define WAIT_STEPS 2000         /* 20 seconds at 10 ms */
#define STALL_STEPS 300         /* 3 seconds */

static struct mbt_ev *ev;
static struct mbt_storage_memory *sm;
static uint8_t data[LEN];
static size_t tlen = LEN;

static void
pair(const uint8_t a[32], const uint8_t b[32], uint8_t out[32])
{
	SHA2_CTX ctx;

	SHA256Init(&ctx);
	SHA256Update(&ctx, a, 32);
	SHA256Update(&ctx, b, 32);
	SHA256Final(out, &ctx);
}

/* A piece root: two block hashes, a zero hash for a missing block. */
static void
piece_root(const uint8_t *p, size_t len, uint8_t out[32])
{
	uint8_t leaf[2][32] = {{0}};

	for (size_t i = 0; i < 2 && i * BLOCK < len; i++) {
		SHA2_CTX ctx;
		size_t n = len - i * BLOCK < BLOCK ? len - i * BLOCK : BLOCK;

		SHA256Init(&ctx);
		SHA256Update(&ctx, p + i * BLOCK, n);
		SHA256Final(leaf[i], &ctx);
	}
	pair(leaf[0], leaf[1], out);
}

/*
 * A single-file hybrid torrent. v1 hashes come from data, v2 hashes from
 * v2data. bad_layer breaks the piece layer so it does not match the root.
 * no_layers leaves the piece layers out; the infohash stays the same.
 */
static int no_layers;

static void
make_torrent(const uint8_t *v2data, int bad_layer, unsigned char **out, size_t *out_len)
{
	struct mbt_be_value *root, *info, *tree, *file, *leaf, *layers;
	uint8_t pieces[PIECES * 20], layer[PIECES * 32], froot[32];
	uint8_t l1[2][32];

	int npieces = (int)((tlen + PLEN - 1) / PLEN);

	for (int i = 0; i < npieces; i++) {
		size_t off = (size_t)i * PLEN, n = tlen - off < PLEN ? tlen - off : PLEN;
		SHA1_CTX c1;

		SHA1Init(&c1);
		SHA1Update(&c1, data + off, n);
		SHA1Final(pieces + i * 20, &c1);
		piece_root(v2data + off, n, layer + i * 32);
	}
	/* The missing fourth piece root is the root of two zero hashes. */
	if (npieces == 3) {
		uint8_t zero[32] = {0};

		pair(zero, zero, layer + 96);
	}
	pair(layer, layer + 32, l1[0]);
	pair(layer + 64, layer + 96, l1[1]);
	pair(l1[0], l1[1], froot);
	if (bad_layer)
		layer[5] ^= 0xff;

	assert(mbt_be_dict_new(&leaf) == 0);
	assert(mbt_be_dict_append_number(leaf, "length", (int64_t)tlen) == 0);
	assert(mbt_be_dict_append_string(leaf, "pieces root", froot, 32) == 0);
	assert(mbt_be_dict_new(&file) == 0);
	assert(mbt_be_dict_append_key(file, "", 0, leaf) == 0);
	assert(mbt_be_dict_new(&tree) == 0);
	assert(mbt_be_dict_append(tree, "v", file) == 0);
	assert(mbt_be_dict_new(&info) == 0);
	assert(mbt_be_dict_append(info, "file tree", tree) == 0);
	assert(mbt_be_dict_append_number(info, "length", (int64_t)tlen) == 0);
	assert(mbt_be_dict_append_number(info, "meta version", 2) == 0);
	assert(mbt_be_dict_append_string(info, "name", "v", 1) == 0);
	assert(mbt_be_dict_append_number(info, "piece length", PLEN) == 0);
	assert(mbt_be_dict_append_string(info, "pieces", pieces, (size_t)npieces * 20) == 0);
	assert(mbt_be_dict_new(&layers) == 0);
	{
		struct mbt_be_value *v;

		assert(mbt_be_string_new(&v, layer, (size_t)npieces * 32) == 0);
		assert(mbt_be_dict_append_key(layers, froot, 32, v) == 0);
		mbt_be_unref(v);
	}
	assert(mbt_be_dict_new(&root) == 0);
	assert(mbt_be_dict_append(root, "info", info) == 0);
	if (!no_layers)
		assert(mbt_be_dict_append(root, "piece layers", layers) == 0);
	assert(mbt_be_value_encode(root, out, out_len) == 0);
	mbt_be_unref(leaf);
	mbt_be_unref(file);
	mbt_be_unref(tree);
	mbt_be_unref(info);
	mbt_be_unref(layers);
	mbt_be_unref(root);
}

static struct mbt_session *
new_session(struct mbt_storage_memory *m)
{
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1,
	    .default_storage = mbt_storage_memory_storage(m)};
	struct mbt_session *s;

	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_lsd(s);
	return s;
}

/* A seed with data and a leecher. Returns whether the leecher finished. */
static unsigned char *seed_enc;
static size_t seed_enc_len;

static int
run(const unsigned char *enc, size_t enc_len, struct mbt_storage_memory **lm_out,
    struct mbt_torrent **lt_out, struct mbt_session **sessions, int steps)
{
	struct mbt_storage_memory *lm = mbt_storage_memory_new();
	struct mbt_session *seed, *leech;

	sm = mbt_storage_memory_new();
	seed = new_session(sm);
	leech = new_session(lm);
	struct mbt_torrent *st, *lt;

	assert(mbt_storage_memory_put_file(sm, 0, data, tlen) == 0);
	/* The seed takes seed_enc when set: the same torrent, other layers. */
	if (seed_enc)
		assert(mbt_session_add_torrent_buf(seed, seed_enc, seed_enc_len, NULL, &st) == 0);
	else
		assert(mbt_session_add_torrent_buf(seed, enc, enc_len, NULL, &st) == 0);
	test_wait_verified(ev, st);
	assert(mbt_torrent_complete(st));
	assert(mbt_session_add_torrent_buf(leech, enc, enc_len, NULL, &lt) == 0);
	test_wait_verified(ev, lt);
	assert(mbt_session_add_peer(leech, mbt_torrent_infohash(lt), "127.0.0.1",
	                            mbt_session_listen_port(seed), MBT_SOURCE_MANUAL, 0) == 0);
	for (int i = 0; i < steps && !mbt_torrent_complete(lt); i++)
		mbt_ev_step(ev, 10);
	*lm_out = lm;
	*lt_out = lt;
	sessions[0] = seed;
	sessions[1] = leech;
	return mbt_torrent_complete(lt);
}

int
main(void)
{
	static uint8_t lie[LEN];
	struct mbt_session *sessions[2], *s;
	struct mbt_storage_memory *lm;
	struct mbt_torrent *lt;
	unsigned char *enc;
	size_t enc_len;

	for (size_t i = 0; i < sizeof(data); i++)
		data[i] = (uint8_t)(i * 13 + i / 777);
	assert(mbt_ev_new_default(&ev) == 0);

	/* v1 and v2 agree: the download finishes. */
	make_torrent(data, 0, &enc, &enc_len);
	assert(run(enc, enc_len, &lm, &lt, sessions, WAIT_STEPS));
	assert(memcmp(mbt_storage_memory_data(lm), data, LEN) == 0);
	mbt_session_free(sessions[1]);
	mbt_session_free(sessions[0]);
	mbt_storage_memory_destroy(lm);
	mbt_storage_memory_destroy(sm);
	free(enc);

	/*
	 * The v2 hash of one piece is for other data: that piece never passes.
	 * The seed has no piece layers, so it checks only v1 and serves it.
	 */
	memcpy(lie, data, LEN);
	lie[LIE_PIECE * PLEN + 7] ^= 0xff;
	no_layers = 1;
	make_torrent(lie, 0, &seed_enc, &seed_enc_len);
	no_layers = 0;
	make_torrent(lie, 0, &enc, &enc_len);
	assert(!run(enc, enc_len, &lm, &lt, sessions, STALL_STEPS));
	free(seed_enc);
	seed_enc = NULL;
	printf("v2_verify: lie: have %u of %u\n", mbt_torrent_have_count(lt), PIECES);
	assert(mbt_torrent_have_count(lt) == PIECES - 1);
	assert(!mbt_torrent_has_piece(lt, LIE_PIECE));
	mbt_session_free(sessions[1]);
	mbt_session_free(sessions[0]);
	mbt_storage_memory_destroy(lm);
	mbt_storage_memory_destroy(sm);
	free(enc);

	/* Three pieces: the layer is padded to four. */
	tlen = LEN3;
	make_torrent(data, 0, &enc, &enc_len);
	assert(run(enc, enc_len, &lm, &lt, sessions, WAIT_STEPS));
	assert(memcmp(mbt_storage_memory_data(lm), data, LEN3) == 0);
	mbt_session_free(sessions[1]);
	mbt_session_free(sessions[0]);
	mbt_storage_memory_destroy(lm);
	mbt_storage_memory_destroy(sm);
	free(enc);
	tlen = LEN;

	/* A piece layer that does not hash to the file root is refused. */
	make_torrent(data, 1, &enc, &enc_len);
	lm = mbt_storage_memory_new();
	s = new_session(lm);
	assert(mbt_session_add_torrent_buf(s, enc, enc_len, NULL, &lt) == -EINVAL);
	mbt_session_free(s);
	mbt_storage_memory_destroy(lm);
	free(enc);

	mbt_ev_destroy(ev);
	puts("v2_verify: ok");
	return 0;
}
