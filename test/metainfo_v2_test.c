// SPDX-License-Identifier: ISC
/*
 * BEP 52 hybrid metainfo. The golden torrent and its hashes come from the
 * pirateface packing spec: a/b is 16385 bytes of 'x', a.txt is "hello",
 * the name is "golden", and the info dict is 442 bytes.
 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include <sha1.h>
#include <sha2.h>

#include "mbt/be.h"
#include "mbt/hex.h"
#include "mbt/infohash.h"
#include "mbt/metainfo.h"

#define PLEN (256 * 1024)
#define BLOCK 16384
#define B_LEN 16385
#define GOLD_V1 "d43217e5af66216a8e48ce8c10d05fd9d2aa1909"
#define GOLD_V2 "d32a8c1e6387e894af6f1edea849b007500cd690e549a847f52abc1355b2df98"

static uint8_t b_data[B_LEN];
static const char txt_data[] = "hello";
static uint8_t stream[2 * PLEN];
static uint8_t root_b[32], root_txt[32];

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

/* BEP 52 merkle root of a file with no more than one piece. */
static void
file_root(const uint8_t *data, size_t len, uint8_t root[32])
{
	uint8_t layer[16][32];
	size_t n = 0, w = 1;

	for (size_t off = 0; off < len; off += BLOCK, n++)
		sha256(data + off, len - off < BLOCK ? len - off : BLOCK, NULL, 0, layer[n]);
	while (w < n)
		w *= 2;
	memset(layer[n], 0, (w - n) * 32);
	for (; w > 1; w /= 2)
		for (size_t i = 0; i < w / 2; i++)
			sha256(layer[2 * i], 32, layer[2 * i + 1], 32, layer[i]);
	memcpy(root, layer[0], 32);
}

static struct mbt_be_value *
str(const void *buf, size_t len)
{
	struct mbt_be_value *v;

	assert(mbt_be_string_new(&v, buf, len) == 0);
	return v;
}

static void
v1_file(struct mbt_be_value *files, const char *p1, const char *p2, int64_t len, int pad)
{
	struct mbt_be_value *f, *path, *c;

	assert(mbt_be_dict_new(&f) == 0);
	assert(mbt_be_list_new(&path) == 0);
	mbt_be_list_append(path, c = str(p1, strlen(p1)));
	mbt_be_unref(c);
	if (p2) {
		mbt_be_list_append(path, c = str(p2, strlen(p2)));
		mbt_be_unref(c);
	}
	if (pad)
		assert(mbt_be_dict_append_string(f, "attr", "p", 1) == 0);
	assert(mbt_be_dict_append_number(f, "length", len) == 0);
	assert(mbt_be_dict_append(f, "path", path) == 0);
	mbt_be_list_append(files, f);
	mbt_be_unref(path);
	mbt_be_unref(f);
}

static struct mbt_be_value *
leaf(int64_t len, const uint8_t *root)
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

/*
 * Encode the golden info dict. b_len changes the file tree length of a/b,
 * and plen the piece length, to make bad torrents.
 */
static void
golden_info(int64_t b_len, int64_t plen, int meta, unsigned char **out, size_t *out_len)
{
	struct mbt_be_value *info, *files, *tree, *dir, *f;
	uint8_t pieces[40];
	SHA1_CTX ctx;

	assert(mbt_be_list_new(&files) == 0);
	v1_file(files, "a", "b", B_LEN, 0);
	v1_file(files, ".pad", "1-245759", PLEN - B_LEN, 1);
	v1_file(files, "a.txt", NULL, 5, 0);
	v1_file(files, ".pad", "2-262139", PLEN - 5, 1);
	for (int i = 0; i < 2; i++) {
		SHA1Init(&ctx);
		SHA1Update(&ctx, stream + i * PLEN, PLEN);
		SHA1Final(pieces + i * 20, &ctx);
	}

	assert(mbt_be_dict_new(&tree) == 0);
	assert(mbt_be_dict_new(&dir) == 0);
	f = leaf(b_len, root_b);
	assert(mbt_be_dict_append(dir, "b", f) == 0);
	mbt_be_unref(f);
	assert(mbt_be_dict_append(tree, "a", dir) == 0);
	mbt_be_unref(dir);
	f = leaf(5, root_txt);
	assert(mbt_be_dict_append(tree, "a.txt", f) == 0);
	mbt_be_unref(f);

	assert(mbt_be_dict_new(&info) == 0);
	assert(mbt_be_dict_append(info, "file tree", tree) == 0);
	assert(mbt_be_dict_append(info, "files", files) == 0);
	if (meta)
		assert(mbt_be_dict_append_number(info, "meta version", 2) == 0);
	assert(mbt_be_dict_append_string(info, "name", "golden", 6) == 0);
	assert(mbt_be_dict_append_number(info, "piece length", plen) == 0);
	assert(mbt_be_dict_append_string(info, "pieces", pieces, sizeof(pieces)) == 0);
	assert(mbt_be_value_encode(info, out, out_len) == 0);
	mbt_be_unref(tree);
	mbt_be_unref(files);
	mbt_be_unref(info);
}

/* d4:info<info>e, with piece layers when asked. */
static unsigned char *
wrap(const unsigned char *info, size_t len, int layers, size_t *out_len)
{
	static const char pl[] = "12:piece layersde";
	unsigned char *t = malloc(len + 32);
	size_t n = 0;

	assert(t);
	memcpy(t, "d4:info", 7);
	n = 7;
	memcpy(t + n, info, len);
	n += len;
	if (layers) {
		memcpy(t + n, pl, sizeof(pl) - 1);
		n += sizeof(pl) - 1;
	}
	t[n++] = 'e';
	*out_len = n;
	return t;
}

static void
test_golden(void)
{
	unsigned char *info, *t, *enc;
	size_t len, tlen, enc_len;
	struct mbt_metainfo *mi, *mi2;
	char hex[65];

	golden_info(B_LEN, PLEN, 1, &info, &len);
	assert(len == 442);
	t = wrap(info, len, 1, &tlen);
	assert(mbt_metainfo_parse(&mi, t, tlen) == 0);
	assert(strcasecmp(mbt_metainfo_infohash_hex(mi), GOLD_V1) == 0);
	assert(mbt_metainfo_meta_version(mi) == 2);
	assert(strcasecmp(mbt_metainfo_infohash_v2_hex(mi), GOLD_V2) == 0);
	assert(mbt_infohash_string(mbt_metainfo_infohash_v2(mi), hex, sizeof(hex)) == 0);
	assert(strcasecmp(hex, GOLD_V2) == 0);
	assert(mbt_metainfo_infohash_v2(mi)->type == MBT_INFOHASH_SHA256);

	assert(mbt_metainfo_file_count(mi) == 4);
	assert(memcmp(mbt_metainfo_file_pieces_root(mi, 0), root_b, 32) == 0);
	assert(mbt_metainfo_file_pieces_root(mi, 1) == NULL);
	assert(memcmp(mbt_metainfo_file_pieces_root(mi, 2), root_txt, 32) == 0);
	assert(mbt_metainfo_file_pad(mi, 3));

	/* Encode keeps the info bytes and the piece layers. */
	assert(mbt_metainfo_add_tracker(mi, "udp://t:1") == 0);
	assert(mbt_metainfo_encode(mi, &enc, &enc_len) == 0);
	assert(memmem(enc, enc_len, "12:piece layersde", 17) != NULL);
	assert(mbt_metainfo_parse(&mi2, enc, enc_len) == 0);
	assert(strcasecmp(mbt_metainfo_infohash_v2_hex(mi2), GOLD_V2) == 0);
	free(enc);
	mbt_metainfo_free(mi2);
	mbt_metainfo_free(mi);
	free(t);
	free(info);

	/* Without meta version it is a v1 torrent; the file tree is ignored. */
	golden_info(B_LEN, PLEN, 0, &info, &len);
	t = wrap(info, len, 0, &tlen);
	assert(mbt_metainfo_parse(&mi, t, tlen) == 0);
	assert(mbt_metainfo_meta_version(mi) == 1);
	assert(mbt_metainfo_infohash_v2(mi) == NULL);
	assert(mbt_metainfo_infohash_v2_hex(mi) == NULL);
	assert(mbt_metainfo_file_pieces_root(mi, 0) == NULL);
	mbt_metainfo_free(mi);
	free(t);
	free(info);
}

static void
test_reject(void)
{
	static const char v2only[] =
	    "d4:infod9:file treed1:td0:d6:lengthi5e11:pieces root32:"
	    "0123456789abcdef0123456789abcdefeee12:meta versioni2e4:name1:t"
	    "12:piece lengthi16384eee";
	unsigned char *info, *t;
	size_t len, tlen;
	struct mbt_metainfo *mi;

	/* The file tree and the v1 list disagree on a length. */
	golden_info(B_LEN + 1, PLEN, 1, &info, &len);
	t = wrap(info, len, 0, &tlen);
	assert(mbt_metainfo_parse(&mi, t, tlen) == -EINVAL);
	free(t);
	free(info);

	/* A v2 piece length must be a power of two. */
	golden_info(B_LEN, PLEN - 1, 1, &info, &len);
	t = wrap(info, len, 0, &tlen);
	assert(mbt_metainfo_parse(&mi, t, tlen) == -EINVAL);
	free(t);
	free(info);

	/* v2-only parses; a v2 piece length must still be a power of two. */
	assert(mbt_metainfo_parse(&mi, v2only, sizeof(v2only) - 1) == 0);
	assert(mbt_metainfo_v2_only(mi));
	mbt_metainfo_free(mi);
}

static void
test_infohash(void)
{
	struct mbt_infohash *a, *b;
	char hex[65];

	assert(mbt_infohash_new(&a, MBT_INFOHASH_SHA256, GOLD_V2) == 0);
	assert(mbt_infohash_new(&b, MBT_INFOHASH_SHA256, GOLD_V2) == 0);
	assert(mbt_infohash_cmp(a, b) == 0);
	assert(mbt_infohash_string(a, hex, sizeof(hex)) == 0);
	assert(strcasecmp(hex, GOLD_V2) == 0);
	assert(mbt_infohash_string(a, hex, 41) == -EINVAL);
	/* The wire form is the first 20 bytes. */
	assert(a->hash_sha1[0] == 0xd3 && a->hash_sha1[19] == 0x90);
	mbt_infohash_unref(a);
	mbt_infohash_unref(b);
	assert(mbt_infohash_new(&a, MBT_INFOHASH_SHA256, GOLD_V1) == -EINVAL);
}

int
main(void)
{
	memset(b_data, 'x', sizeof(b_data));
	memcpy(stream, b_data, B_LEN);
	memcpy(stream + PLEN, txt_data, 5);
	file_root(b_data, B_LEN, root_b);
	file_root((const uint8_t *)txt_data, 5, root_txt);

	test_golden();
	test_reject();
	test_infohash();
	puts("metainfo_v2: ok");
	return 0;
}
