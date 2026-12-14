// SPDX-License-Identifier: ISC
/* BEP 52 merkle roots against a tree built in full, pad leaves and all. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sha2.h>

#include "merkle.h"

static void
pair(const uint8_t *a, const uint8_t *b, uint8_t *out)
{
	SHA2_CTX ctx;

	SHA256Init(&ctx);
	SHA256Update(&ctx, a, 32);
	SHA256Update(&ctx, b, 32);
	SHA256Final(out, &ctx);
}

/* Fill to width with pad, then hash pairs to the top. */
static void
naive(const uint8_t *hashes, size_t n, size_t width, const uint8_t pad[32], uint8_t out[32])
{
	static uint8_t tree[128][32];

	assert(width <= 128);
	for (size_t i = 0; i < width; i++)
		memcpy(tree[i], i < n ? hashes + i * 32 : pad, 32);
	for (; width > 1; width /= 2)
		for (size_t i = 0; i < width / 2; i++)
			pair(tree[2 * i], tree[2 * i + 1], tree[i]);
	memcpy(out, tree[0], 32);
}

int
main(void)
{
	uint8_t hashes[64 * 32], pad[32], want[32], got[32], zero[32] = {0};

	for (size_t i = 0; i < sizeof(hashes); i++)
		hashes[i] = (uint8_t)(i * 29 + 3);
	assert(merkle_width(0) == 1 && merkle_width(1) == 1 && merkle_width(5) == 8);

	/* A piece pad is the root of zero hashes. */
	merkle_pad(4, pad);
	naive(zero, 0, 4, zero, want);
	assert(memcmp(pad, want, 32) == 0);

	for (size_t n = 1; n <= 33; n++) {
		size_t w = merkle_width(n);

		naive(hashes, n, w, pad, want);
		assert(merkle_root(hashes, n, w, pad, got) == 0);
		assert(memcmp(got, want, 32) == 0);
		/* A wider tree, as for a short last piece. */
		naive(hashes, n, w * 2, zero, want);
		assert(merkle_root(hashes, n, w * 2, zero, got) == 0);
		assert(memcmp(got, want, 32) == 0);
	}
	assert(merkle_root(hashes, 3, 2, pad, got) < 0);
	puts("merkle: ok");
	return 0;
}
