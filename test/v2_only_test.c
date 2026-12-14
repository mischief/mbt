// SPDX-License-Identifier: ISC
/*
 * A BEP 52 v2-only torrent: no v1 pieces. Each file with data starts on a
 * piece edge, every piece is checked with its v2 hash, and the swarm uses the
 * first 20 bytes of the SHA-256 infohash.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sha2.h>

#include "mbt/be.h"
#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/metainfo.h"
#include "mbt/session.h"
#include "mbt/storage.h"
#include "mbt/torrent.h"
#include "test_util.h"

#define PLEN 32768
#define BLOCK 16384
#define BIG_LEN 70000           /* three pieces; the layer is padded to four */
#define SMALL_LEN 5000          /* one block: its root is the block hash */
#define SMALL_OFF (3 * PLEN)    /* after big, on the next piece edge */
#define TOTAL (SMALL_OFF + SMALL_LEN)
#define PIECES 4
#define WAIT_STEPS 2000         /* 20 seconds at 10 ms */

static struct mbt_ev *ev;
static uint8_t big[BIG_LEN], small[SMALL_LEN];
static uint8_t v2[32];

static void
sha256(const void *a, size_t alen, const void *b, size_t blen, uint8_t out[32])
{
	SHA2_CTX ctx;

	SHA256Init(&ctx);
	SHA256Update(&ctx, a, alen);
	if (b)
		SHA256Update(&ctx, b, blen);
	SHA256Final(out, &ctx);
}

static struct mbt_be_value *
leaf_dict(int64_t len, const uint8_t *root)
{
	struct mbt_be_value *file, *d;

	assert(mbt_be_dict_new(&d) == 0);
	assert(mbt_be_dict_append_number(d, "length", len) == 0);
	if (root)
		assert(mbt_be_dict_append_string(d, "pieces root", root, 32) == 0);
	assert(mbt_be_dict_new(&file) == 0);
	assert(mbt_be_dict_append_key(file, "", 0, d) == 0);
	mbt_be_unref(d);
	return file;
}

/* Files "big", "empty" and "small" in a v2-only torrent "m". */
static void
make_torrent(int layers_too, unsigned char **out, size_t *out_len)
{
	struct mbt_be_value *root, *info, *tree, *f, *layers, *v;
	uint8_t layer[4 * 32], leaf[2][32], l1[2][32], big_root[32], small_root[32];
	uint8_t zero[32] = {0};
	unsigned char *enc;
	size_t enc_len;

	for (int p = 0; p < 3; p++) {
		for (int b = 0; b < 2; b++) {
			size_t off = (size_t)p * PLEN + (size_t)b * BLOCK;

			if (off >= BIG_LEN)
				memset(leaf[b], 0, 32);
			else
				sha256(big + off, BIG_LEN - off < BLOCK ? BIG_LEN - off : BLOCK,
				       NULL, 0, leaf[b]);
		}
		sha256(leaf[0], 32, leaf[1], 32, layer + p * 32);
	}
	sha256(zero, 32, zero, 32, layer + 96);       /* the pad piece */
	sha256(layer, 32, layer + 32, 32, l1[0]);
	sha256(layer + 64, 32, layer + 96, 32, l1[1]);
	sha256(l1[0], 32, l1[1], 32, big_root);
	sha256(small, SMALL_LEN, NULL, 0, small_root);

	assert(mbt_be_dict_new(&tree) == 0);
	f = leaf_dict(BIG_LEN, big_root);
	assert(mbt_be_dict_append(tree, "big", f) == 0);
	mbt_be_unref(f);
	f = leaf_dict(0, NULL);
	assert(mbt_be_dict_append(tree, "empty", f) == 0);
	mbt_be_unref(f);
	f = leaf_dict(SMALL_LEN, small_root);
	assert(mbt_be_dict_append(tree, "small", f) == 0);
	mbt_be_unref(f);

	assert(mbt_be_dict_new(&info) == 0);
	assert(mbt_be_dict_append(info, "file tree", tree) == 0);
	assert(mbt_be_dict_append_number(info, "meta version", 2) == 0);
	assert(mbt_be_dict_append_string(info, "name", "m", 1) == 0);
	assert(mbt_be_dict_append_number(info, "piece length", PLEN) == 0);
	assert(mbt_be_value_encode(info, &enc, &enc_len) == 0);
	sha256(enc, enc_len, NULL, 0, v2);
	free(enc);

	assert(mbt_be_dict_new(&root) == 0);
	assert(mbt_be_dict_append(root, "info", info) == 0);
	if (layers_too) {
		assert(mbt_be_dict_new(&layers) == 0);
		assert(mbt_be_string_new(&v, layer, 3 * 32) == 0);
		assert(mbt_be_dict_append_key(layers, big_root, 32, v) == 0);
		assert(mbt_be_dict_append(root, "piece layers", layers) == 0);
		mbt_be_unref(v);
		mbt_be_unref(layers);
	}
	assert(mbt_be_value_encode(root, out, out_len) == 0);
	mbt_be_unref(tree);
	mbt_be_unref(info);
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

static void
test_metainfo(const unsigned char *enc, size_t len)
{
	struct mbt_metainfo *mi;
	char hex[65];

	assert(mbt_metainfo_parse(&mi, enc, len) == 0);
	assert(mbt_metainfo_v2_only(mi) && mbt_metainfo_meta_version(mi) == 2);
	assert(mbt_metainfo_piece_count(mi) == PIECES);
	assert(mbt_metainfo_total_length(mi) == TOTAL);
	/* big, empty, a pad, small */
	assert(mbt_metainfo_file_count(mi) == 4);
	assert(strcmp(mbt_metainfo_file_path(mi, 1), "empty") == 0);
	assert(mbt_metainfo_file_pad(mi, 2));
	assert(mbt_metainfo_file_length(mi, 2) == SMALL_OFF - BIG_LEN);
	assert(strcmp(mbt_metainfo_file_path(mi, 3), "small") == 0);
	/* The v1 calls give the swarm hash: the first 20 bytes of the v2 hash. */
	assert(mbt_infohash_string(mbt_metainfo_infohash_v2(mi), hex, sizeof(hex)) == 0);
	assert(strncmp(mbt_metainfo_infohash_hex(mi), hex, 40) == 0);
	assert(memcmp(mbt_metainfo_infohash(mi)->hash_sha1, v2, 20) == 0);
	mbt_metainfo_free(mi);
}

int
main(void)
{
	struct mbt_storage_memory *sm, *lm;
	struct mbt_session *seed, *leech;
	struct mbt_torrent *st, *lt;
	unsigned char *enc;
	size_t enc_len;

	for (size_t i = 0; i < sizeof(big); i++)
		big[i] = (uint8_t)(i * 11 + i / 513);
	for (size_t i = 0; i < sizeof(small); i++)
		small[i] = (uint8_t)(i * 3 + 1);
	assert(mbt_ev_new_default(&ev) == 0);
	make_torrent(1, &enc, &enc_len);
	test_metainfo(enc, enc_len);

	sm = mbt_storage_memory_new();
	lm = mbt_storage_memory_new();
	assert(mbt_storage_memory_put_file(sm, 0, big, BIG_LEN) == 0);
	assert(mbt_storage_memory_put_file(sm, SMALL_OFF, small, SMALL_LEN) == 0);
	seed = new_session(sm);
	leech = new_session(lm);
	assert(mbt_session_add_torrent_buf(seed, enc, enc_len, NULL, &st) == 0);
	test_wait_verified(ev, st);
	assert(mbt_torrent_complete(st));
	assert(memcmp(mbt_torrent_infohash(st)->hash_sha1, v2, 20) == 0);
	assert(memcmp(mbt_torrent_infohash_v2(st)->hash_sha256, v2, 32) == 0);

	assert(mbt_session_add_torrent_buf(leech, enc, enc_len, NULL, &lt) == 0);
	test_wait_verified(ev, lt);
	assert(mbt_session_add_peer(leech, mbt_torrent_infohash(lt), "127.0.0.1",
	                            mbt_session_listen_port(seed), MBT_SOURCE_MANUAL, 0) == 0);
	for (int i = 0; i < WAIT_STEPS && !mbt_torrent_complete(lt); i++)
		mbt_ev_step(ev, 10);
	assert(mbt_torrent_complete(lt));
	assert(memcmp(mbt_storage_memory_data(lm), big, BIG_LEN) == 0);
	assert(memcmp(mbt_storage_memory_data(lm) + SMALL_OFF, small, SMALL_LEN) == 0);
	mbt_session_free(leech);
	mbt_session_free(seed);
	mbt_storage_memory_destroy(lm);
	free(enc);

	/*
	 * With no piece layers, only the small file's piece has a hash to match.
	 * A leecher with such a file asks a seed that has the layers for them.
	 */
	{
		unsigned char *full;
		size_t full_len;

		make_torrent(1, &full, &full_len);
		make_torrent(0, &enc, &enc_len);
		seed = new_session(sm);
		assert(mbt_session_add_torrent_buf(seed, enc, enc_len, NULL, &st) == 0);
		test_wait_verified(ev, st);
		printf("v2_only: no layers: have %u of %u\n", mbt_torrent_have_count(st), PIECES);
		assert(mbt_torrent_have_count(st) == 1 && mbt_torrent_has_piece(st, PIECES - 1));
		mbt_session_free(seed);

		lm = mbt_storage_memory_new();
		seed = new_session(sm);
		leech = new_session(lm);
		assert(mbt_session_add_torrent_buf(seed, full, full_len, NULL, &st) == 0);
		test_wait_verified(ev, st);
		assert(mbt_session_add_torrent_buf(leech, enc, enc_len, NULL, &lt) == 0);
		test_wait_verified(ev, lt);
		assert(mbt_session_add_peer(leech, mbt_torrent_infohash(lt), "127.0.0.1",
		                            mbt_session_listen_port(seed), MBT_SOURCE_MANUAL, 0) == 0);
		for (int i = 0; i < WAIT_STEPS && !mbt_torrent_complete(lt); i++)
			mbt_ev_step(ev, 10);
		assert(mbt_torrent_complete(lt));
		assert(memcmp(mbt_storage_memory_data(lm), big, BIG_LEN) == 0);
		mbt_session_free(leech);
		mbt_session_free(seed);
		mbt_storage_memory_destroy(lm);

		/*
		 * The data is there, but not the layers: once a peer sends the
		 * layers, the pieces are read again, not fetched.
		 */
		lm = mbt_storage_memory_new();
		assert(mbt_storage_memory_put_file(lm, 0, big, BIG_LEN) == 0);
		assert(mbt_storage_memory_put_file(lm, SMALL_OFF, small, SMALL_LEN) == 0);
		seed = new_session(sm);
		leech = new_session(lm);
		assert(mbt_session_add_torrent_buf(seed, full, full_len, NULL, &st) == 0);
		test_wait_verified(ev, st);
		assert(mbt_session_add_torrent_buf(leech, enc, enc_len, NULL, &lt) == 0);
		test_wait_verified(ev, lt);
		assert(mbt_torrent_have_count(lt) == 1);
		assert(mbt_session_add_peer(leech, mbt_torrent_infohash(lt), "127.0.0.1",
		                            mbt_session_listen_port(seed), MBT_SOURCE_MANUAL, 0) == 0);
		for (int i = 0; i < WAIT_STEPS && !mbt_torrent_complete(lt); i++)
			mbt_ev_step(ev, 10);
		printf("v2_only: recheck: have %u of %u, downloaded %llu\n",
		       mbt_torrent_have_count(lt), PIECES,
		       (unsigned long long)mbt_torrent_bytes_downloaded(lt));
		assert(mbt_torrent_complete(lt));
		assert(mbt_torrent_bytes_downloaded(lt) == 0);
		mbt_session_free(leech);
		mbt_session_free(seed);
		mbt_storage_memory_destroy(lm);
		free(full);
	}
	mbt_storage_memory_destroy(sm);
	free(enc);

	mbt_ev_destroy(ev);
	puts("v2_only: ok");
	return 0;
}
