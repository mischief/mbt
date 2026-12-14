// SPDX-License-Identifier: ISC
/*
 * mbt_metainfo_set_content_hybrid follows the pirateface packing standard:
 * its golden folder gives the info dict and infohashes of the standard, and
 * a made torrent seeds with both hash checks.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mbt/event.h"
#include "mbt/metainfo.h"
#include "mbt/session.h"
#include "mbt/storage.h"
#include "mbt/torrent.h"
#include "test_util.h"

#define GOLD_V1 "d43217e5af66216a8e48ce8c10d05fd9d2aa1909"
#define GOLD_V2 "d32a8c1e6387e894af6f1edea849b007500cd690e549a847f52abc1355b2df98"
#define BIG_LEN (600 * 1024 + 123)  /* three pieces of 256 KiB */

static char tmpdir[] = "/tmp/mbt_hyb_XXXXXX";

static void
put(const char *rel, const void *data, size_t len)
{
	char p[512];
	FILE *fp;

	snprintf(p, sizeof(p), "%s/%s", tmpdir, rel);
	fp = fopen(p, "wb");
	assert(fp);
	assert(fwrite(data, 1, len, fp) == len);
	fclose(fp);
}

static void
dir(const char *rel)
{
	char p[512];

	snprintf(p, sizeof(p), "%s/%s", tmpdir, rel);
	assert(mkdir(p, 0755) == 0);
}

static struct mbt_metainfo *
make(const char *rel)
{
	struct mbt_metainfo *mi;
	char p[512];

	snprintf(p, sizeof(p), "%s/%s", tmpdir, rel);
	assert(mbt_metainfo_new(&mi) == 0);
	assert(mbt_metainfo_set_content_hybrid(mi, p) == 0);
	return mi;
}

static void
test_golden(void)
{
	static uint8_t x[16385];
	struct mbt_metainfo *mi;
	size_t len;

	memset(x, 'x', sizeof(x));
	dir("golden");
	dir("golden/a");
	put("golden/a/b", x, sizeof(x));
	put("golden/a.txt", "hello", 5);
	dir("golden/.pad");
	put("golden/.pad/stale", "zz", 2);   /* a top-level .pad is left out */

	mi = make("golden");
	assert(mbt_metainfo_raw_info(mi, &len) && len == 442);
	assert(strcasecmp(mbt_metainfo_infohash_hex(mi), GOLD_V1) == 0);
	assert(strcasecmp(mbt_metainfo_infohash_v2_hex(mi), GOLD_V2) == 0);
	assert(strcmp(mbt_metainfo_name(mi), "golden") == 0);
	/* a/b sorts before a.txt: by path part, not by the joined string */
	assert(strcmp(mbt_metainfo_file_path(mi, 0), "a/b") == 0);
	assert(strcmp(mbt_metainfo_file_path(mi, 1), ".pad/1-245759") == 0);
	assert(strcmp(mbt_metainfo_file_path(mi, 2), "a.txt") == 0);
	assert(strcmp(mbt_metainfo_file_path(mi, 3), ".pad/2-262139") == 0);
	mbt_metainfo_free(mi);

	/* A trailing slash names the same folder. */
	mi = make("golden/");
	assert(strcasecmp(mbt_metainfo_infohash_v2_hex(mi), GOLD_V2) == 0);
	mbt_metainfo_free(mi);
}

/* Dotfiles below the top are in; one file has no padding. */
static void
test_layout(void)
{
	struct mbt_metainfo *mi;

	dir("one");
	put("one/.hidden", "h", 1);
	mi = make("one");
	assert(mbt_metainfo_file_count(mi) == 1);
	assert(strcmp(mbt_metainfo_file_path(mi, 0), ".hidden") == 0);
	assert(mbt_metainfo_meta_version(mi) == 2 && !mbt_metainfo_v2_only(mi));
	mbt_metainfo_free(mi);

	/* A file is a torrent of one file, named for the file. */
	put("solo.bin", "solo", 4);
	mi = make("solo.bin");
	assert(strcmp(mbt_metainfo_name(mi), "solo.bin") == 0);
	assert(mbt_metainfo_file_count(mi) == 1);
	assert(strcmp(mbt_metainfo_file_path(mi, 0), "solo.bin") == 0);
	mbt_metainfo_free(mi);
}

/* A torrent with a piece layer seeds: v1 and v2 hashes, and the layer, agree. */
static void
test_seed(void)
{
	struct mbt_metainfo *mi;
	struct mbt_session *s;
	struct mbt_torrent *t;
	struct mbt_ev *ev;
	unsigned char *enc;
	uint8_t *big = malloc(BIG_LEN);
	size_t enc_len, len;

	assert(big);
	for (size_t i = 0; i < BIG_LEN; i++)
		big[i] = (uint8_t)(i * 17 + i / 1001);
	dir("seed");
	put("seed/big", big, BIG_LEN);
	put("seed/small", "small", 5);
	mi = make("seed");
	assert(mbt_metainfo_piece_length(mi) == 256 * 1024);
	assert(mbt_metainfo_piece_layers(mi, &len) != NULL && len > 3 * 32);
	assert(mbt_metainfo_encode(mi, &enc, &enc_len) == 0);
	mbt_metainfo_free(mi);

	assert(mbt_ev_new_default(&ev) == 0);
	struct mbt_storage *st = mbt_storage_file_new(tmpdir);
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1, .default_storage = st};

	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_storage_unref(st);
	mbt_session_disable_lsd(s);
	assert(mbt_session_add_torrent_buf(s, enc, enc_len, NULL, &t) == 0);
	test_wait_verified(ev, t);
	assert(mbt_torrent_complete(t));
	mbt_session_free(s);
	mbt_ev_destroy(ev);
	free(enc);
	free(big);
}

int
main(void)
{
	char cmd[300];

	assert(mkdtemp(tmpdir));
	test_golden();
	test_layout();
	test_seed();
	snprintf(cmd, sizeof(cmd), "rm -rf %s", tmpdir);
	assert(system(cmd) == 0);
	puts("hybrid_create: ok");
	return 0;
}
