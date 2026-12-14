// SPDX-License-Identifier: ISC
#pragma once

#include "export.h"
#include <sys/queue.h>

enum {
	MBT_INFOHASH_SHA1 = 1,
	MBT_INFOHASH_SHA256 = 2,      /* BEP 52 v2 */
	MBT_MBT_INFOHASH_SHA1HEXLEN = 40,
	MBT_INFOHASH_SHA256HEXLEN = 64,
};

struct mbt_infohash;

STAILQ_HEAD(mbt_infohash_head, mbt_infohash);

struct mbt_infohash
{
	int ref;

	STAILQ_ENTRY(mbt_infohash) next;

	int type;

	/*
	 * A v2 swarm uses the first 20 bytes of the SHA-256 hash on the wire, in
	 * the DHT and at trackers, so hash_sha1 holds them for both types.
	 */
	union {
		unsigned char hash_sha1[20];
		unsigned char hash_sha256[32];
	};
};

MBT_API int mbt_infohash_new(struct mbt_infohash **ih, int type, const char *str);
MBT_API struct mbt_infohash* mbt_infohash_ref(struct mbt_infohash *ih);
MBT_API void mbt_infohash_unref(struct mbt_infohash *ih);
MBT_API void mbt_infohash_unrefp(struct mbt_infohash **ih);
MBT_API int mbt_infohash_string(struct mbt_infohash *ih, char *buf, size_t sz);
MBT_API int mbt_infohash_cmp(struct mbt_infohash *a, struct mbt_infohash *b);

