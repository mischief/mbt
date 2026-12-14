// SPDX-License-Identifier: ISC
/*
 * A v2-only magnet. The leecher checks the metadata with SHA-256, gets the
 * big file's piece layer with BEP 52 hash requests, checks it against the
 * file root, then downloads. 600 pieces: two requests of 512, one uncle each.
 */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sha2.h>

#include "mbt/be.h"
#include "mbt/event.h"
#include "mbt/hex.h"
#include "mbt/infohash.h"
#include "mbt/log.h"
#include "mbt/session.h"
#include "mbt/storage.h"
#include "mbt/torrent.h"
#include "test_util.h"

#define PLEN 32768
#define BLOCK 16384
#define BIG_PIECES 600
#define BIG_LEN (BIG_PIECES * PLEN - 1000)
#define SMALL_LEN 5000
#define SMALL_OFF ((size_t)BIG_PIECES * PLEN)
#define WIDTH 1024
#define WAIT_STEPS 3000         /* 30 seconds at 10 ms */

static struct mbt_ev *ev;
static uint8_t *big;
static uint8_t small[SMALL_LEN];
static uint8_t v2[32];
static int layer_logged;

static void
log_cb(enum mbt_log_level level, enum mbt_log_component comp, const char *fmt, va_list ap,
       void *arg)
{
	char msg[256];

	(void)level; (void)comp; (void)arg;
	vsnprintf(msg, sizeof(msg), fmt, ap);
	if (strncmp(msg, "piece layer of big", 18) == 0)
		layer_logged = 1;
}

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
	assert(mbt_be_dict_append_string(d, "pieces root", root, 32) == 0);
	assert(mbt_be_dict_new(&file) == 0);
	assert(mbt_be_dict_append_key(file, "", 0, d) == 0);
	mbt_be_unref(d);
	return file;
}

/* A v2-only torrent "m" with "big" and "small", and its piece layers. */
static void
make_torrent(unsigned char **out, size_t *out_len)
{
	static uint8_t tree_nodes[WIDTH * 32];
	struct mbt_be_value *root, *info, *tree, *f, *layers, *v;
	uint8_t layer[BIG_PIECES * 32], big_root[32], small_root[32], pad[32] = {0};
	unsigned char *enc;
	size_t enc_len;

	for (int p = 0; p < BIG_PIECES; p++) {
		uint8_t leaf[2][32] = {{0}};

		for (int b = 0; b < 2; b++) {
			size_t off = (size_t)p * PLEN + (size_t)b * BLOCK;

			if (off < BIG_LEN)
				sha256(big + off, BIG_LEN - off < BLOCK ? BIG_LEN - off : BLOCK,
				       NULL, 0, leaf[b]);
		}
		sha256(leaf[0], 32, leaf[1], 32, layer + p * 32);
	}
	/* The piece pad: the root of a piece of zero hashes. */
	sha256(pad, 32, pad, 32, pad);
	memcpy(tree_nodes, layer, sizeof(layer));
	for (int i = BIG_PIECES; i < WIDTH; i++)
		memcpy(tree_nodes + i * 32, pad, 32);
	for (int w = WIDTH; w > 1; w /= 2)
		for (int i = 0; i < w / 2; i++)
			sha256(tree_nodes + 2 * i * 32, 32, tree_nodes + (2 * i + 1) * 32, 32,
			       tree_nodes + i * 32);
	memcpy(big_root, tree_nodes, 32);
	sha256(small, SMALL_LEN, NULL, 0, small_root);

	assert(mbt_be_dict_new(&tree) == 0);
	f = leaf_dict(BIG_LEN, big_root);
	assert(mbt_be_dict_append(tree, "big", f) == 0);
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

	assert(mbt_be_dict_new(&layers) == 0);
	assert(mbt_be_string_new(&v, layer, sizeof(layer)) == 0);
	assert(mbt_be_dict_append_key(layers, big_root, 32, v) == 0);
	assert(mbt_be_dict_new(&root) == 0);
	assert(mbt_be_dict_append(root, "info", info) == 0);
	assert(mbt_be_dict_append(root, "piece layers", layers) == 0);
	assert(mbt_be_value_encode(root, out, out_len) == 0);
	mbt_be_unref(v);
	mbt_be_unref(layers);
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

int
main(void)
{
	struct mbt_storage_memory *sm, *lm;
	struct mbt_session *seed, *leech;
	struct mbt_torrent *st, *lt;
	unsigned char *enc;
	size_t enc_len;
	char hex[65], uri[128];

	assert((big = malloc(BIG_LEN)) != NULL);
	for (size_t i = 0; i < BIG_LEN; i++)
		big[i] = (uint8_t)(i * 7 + i / 4093);
	for (size_t i = 0; i < SMALL_LEN; i++)
		small[i] = (uint8_t)(i * 5 + 2);
	assert(mbt_ev_new_default(&ev) == 0);
	make_torrent(&enc, &enc_len);

	sm = mbt_storage_memory_new();
	lm = mbt_storage_memory_new();
	assert(mbt_storage_memory_put_file(sm, 0, big, BIG_LEN) == 0);
	assert(mbt_storage_memory_put_file(sm, SMALL_OFF, small, SMALL_LEN) == 0);
	seed = new_session(sm);
	leech = new_session(lm);
	assert(mbt_session_add_torrent_buf(seed, enc, enc_len, NULL, &st) == 0);
	test_wait_verified(ev, st);
	assert(mbt_torrent_complete(st));

	mbt_hex_encode(v2, 32, hex, sizeof(hex));
	snprintf(uri, sizeof(uri), "magnet:?xt=urn:btmh:1220%s", hex);
	assert(mbt_session_add_magnet(leech, uri, NULL, &lt) == 0);
	assert(memcmp(mbt_torrent_infohash(lt)->hash_sha1, v2, 20) == 0);
	assert(mbt_session_add_peer(leech, mbt_torrent_infohash(lt), "127.0.0.1",
	                            mbt_session_listen_port(seed), MBT_SOURCE_MANUAL, 0) == 0);
	/* No piece of the big file is asked for before its layer comes. */
	mbt_log_set(log_cb, NULL);
	for (int i = 0; i < WAIT_STEPS * 10 && !mbt_torrent_complete(lt); i++) {
		mbt_ev_step(ev, 1);
		for (uint32_t p = 0; !layer_logged && p < BIG_PIECES; p++)
			assert(!mbt_torrent_piece_active(lt, p));
	}
	mbt_log_set(NULL, NULL);
	assert(layer_logged);
	printf("v2_magnet: have %u of %u\n", mbt_torrent_have_count(lt), mbt_torrent_piece_count(lt));
	assert(mbt_torrent_complete(lt));
	assert(mbt_torrent_hash_failures(lt) == 0);
	assert(memcmp(mbt_storage_memory_data(lm), big, BIG_LEN) == 0);
	assert(memcmp(mbt_storage_memory_data(lm) + SMALL_OFF, small, SMALL_LEN) == 0);

	mbt_session_free(leech);
	mbt_session_free(seed);
	mbt_storage_memory_destroy(lm);
	mbt_storage_memory_destroy(sm);
	mbt_ev_destroy(ev);
	free(enc);
	free(big);
	puts("v2_magnet: ok");
	return 0;
}
