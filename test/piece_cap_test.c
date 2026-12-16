// SPDX-License-Identifier: ISC
/* A torrent with more than 4M pieces is refused. A v2-only one is small. */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

#include "mbt/be.h"
#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/metainfo.h"
#include "mbt/torrent.h"

#define PIECE_LEN  16384
#define PIECES_MAX (1u << 22)

/* A v2-only info dict with one file of len bytes. */
static unsigned char *
info_v2(uint64_t len, size_t *out_len)
{
	static const uint8_t root[32] = {1};
	struct mbt_be_value *info, *tree, *dir, *file;
	unsigned char *enc;

	assert(mbt_be_dict_new(&info) == 0);
	assert(mbt_be_dict_new(&tree) == 0);
	assert(mbt_be_dict_new(&dir) == 0);
	assert(mbt_be_dict_new(&file) == 0);
	assert(mbt_be_dict_append_number(file, "length", (int64_t)len) == 0);
	assert(mbt_be_dict_append_string(file, "pieces root", root, 32) == 0);
	assert(mbt_be_dict_append(dir, "", file) == 0);
	assert(mbt_be_dict_append(tree, "big", dir) == 0);
	assert(mbt_be_dict_append(info, "file tree", tree) == 0);
	assert(mbt_be_dict_append_number(info, "meta version", 2) == 0);
	assert(mbt_be_dict_append_string(info, "name", "big", 3) == 0);
	assert(mbt_be_dict_append_number(info, "piece length", PIECE_LEN) == 0);
	assert(mbt_be_value_encode(info, &enc, out_len) == 0);
	mbt_be_unref(file);
	mbt_be_unref(dir);
	mbt_be_unref(tree);
	mbt_be_unref(info);
	return enc;
}

static int
parse(uint64_t len)
{
	struct mbt_metainfo *mi = NULL;
	size_t ilen;
	unsigned char *info = info_v2(len, &ilen);
	char *t = malloc(ilen + 8);
	int rv;

	assert(t);
	memcpy(t, "d4:info", 7);
	memcpy(t + 7, info, ilen);
	t[7 + ilen] = 'e';
	rv = mbt_metainfo_parse(&mi, t, ilen + 8);
	if (rv == 0) {
		assert(mbt_metainfo_piece_count(mi) == (len - 1) / PIECE_LEN + 1);
		mbt_metainfo_free(mi);
	}
	free(info);
	free(t);
	return rv;
}

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* Metadata from a peer, with no storage. Returns 0 or the error. */
static int
set_metadata(struct mbt_ev *ev, uint64_t len, double *secs)
{
	static const uint8_t peer_id[20];
	struct mbt_infohash *ih;
	struct mbt_torrent *t;
	size_t ilen;
	unsigned char *info = info_v2(len, &ilen);
	double t0;
	int rv;

	assert(mbt_infohash_new(&ih, MBT_INFOHASH_SHA1,
	    "ABABABABABABABABABABABABABABABABABABABAB") == 0);
	struct mbt_torrent_config cfg = { .ev = ev, .ih = ih, .peer_id = peer_id };
	assert(mbt_torrent_new(&t, &cfg) == 0);
	t0 = now();
	rv = mbt_torrent_set_metadata(t, info, ilen);
	*secs = now() - t0;
	assert(rv == 0 || !mbt_torrent_has_metadata(t));
	mbt_torrent_free(t);
	mbt_infohash_unref(ih);
	free(info);
	return rv;
}

int
main(void)
{
	uint64_t at_cap = (uint64_t)PIECES_MAX * PIECE_LEN;
	struct rusage ru0, ru1;
	struct mbt_ev *ev;
	double secs;

	assert(parse(at_cap) == 0);
	assert(parse(at_cap + 1) == -EINVAL);
	assert(parse(333333333333333ULL) == -EINVAL);

	assert(mbt_ev_new_default(&ev) == 0);
	assert(set_metadata(ev, 333333333333333ULL, &secs) == -EINVAL);
	assert(secs < 1.0);
	getrusage(RUSAGE_SELF, &ru0);
	assert(set_metadata(ev, at_cap, &secs) == 0);
	getrusage(RUSAGE_SELF, &ru1);
	fprintf(stderr, "piece_cap_test: %u pieces: %.3f s, max RSS %ld -> %ld KiB\n",
	        PIECES_MAX, secs, ru0.ru_maxrss, ru1.ru_maxrss);
	mbt_ev_destroy(ev);
	fprintf(stderr, "piece_cap_test: PASS\n");
	return 0;
}
