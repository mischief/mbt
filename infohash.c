// SPDX-License-Identifier: ISC
#include <errno.h>
#include <stdlib.h>
#include <assert.h>
#include <string.h>

#include "mbt/infohash.h"
#include "mbt/hex.h"
#include "mbt/useful.h"
#include "banned.h"

int
mbt_infohash_new(struct mbt_infohash **ih, int type, const char *str)
{
	ASSERT_RETURN(ih, -EINVAL);
	ASSERT_RETURN(str, -EINVAL);
	int rv;
	struct mbt_infohash *infohash;

	infohash = calloc(1, sizeof(*infohash));
	if(!infohash)
		return -ENOMEM;

	infohash->ref = 1;

	infohash->type = type;

	if(type == MBT_INFOHASH_SHA256 && strlen(str) == MBT_INFOHASH_SHA256HEXLEN)
		rv = mbt_hex_decode(infohash->hash_sha256, sizeof(infohash->hash_sha256), str);
	else if(type == MBT_INFOHASH_SHA1)
		rv = mbt_hex_decode(infohash->hash_sha1, sizeof(infohash->hash_sha1), str);
	else
		rv = -EINVAL;
	if(rv < 0){
		free(infohash);
		return rv;
	}

	*ih = infohash;

	return 0;
}

struct mbt_infohash*
mbt_infohash_ref(struct mbt_infohash *ih)
{
	ih->ref++;
	return ih;
}

void
mbt_infohash_unref(struct mbt_infohash *ih)
{
	if(!ih)
		return;

	assert(ih->ref > 0);

	if(--ih->ref > 0)
		return;

	free(ih);
}

void
mbt_infohash_unrefp(struct mbt_infohash **ih)
{
	if(!*ih)
		return;

	mbt_infohash_unref(*ih);
}

int
mbt_infohash_string(struct mbt_infohash *ih, char *buf, size_t sz)
{
	size_t n;

	if(ih->type == MBT_INFOHASH_SHA1)
		n = sizeof(ih->hash_sha1);
	else if(ih->type == MBT_INFOHASH_SHA256)
		n = sizeof(ih->hash_sha256);
	else
		return -EINVAL;
	if(sz < n * 2 + 1)
		return -EINVAL;

	if(mbt_hex_encode(ih->hash_sha256, n, buf, sz) < 0)
		return -EINVAL;

	buf[n * 2] = 0;

	return 0;
}

int
mbt_infohash_cmp(struct mbt_infohash *a, struct mbt_infohash *b)
{
	if(a->type != b->type)
		return -1;

	switch(a->type){
	case MBT_INFOHASH_SHA1:
		return memcmp(a->hash_sha1, b->hash_sha1, sizeof(a->hash_sha1));
	case MBT_INFOHASH_SHA256:
		return memcmp(a->hash_sha256, b->hash_sha256, sizeof(a->hash_sha256));
	}

	abort();
	return 0;
}

