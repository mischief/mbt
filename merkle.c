// SPDX-License-Identifier: ISC
/* BEP 52 merkle trees: SHA-256 of 16 KiB blocks, then of pairs. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sha2.h>

#include "merkle.h"
#include "banned.h"

static void
hash_pair(const uint8_t a[32], const uint8_t b[32], uint8_t out[32])
{
	SHA2_CTX ctx;

	SHA256Init(&ctx);
	SHA256Update(&ctx, a, 32);
	SHA256Update(&ctx, b, 32);
	SHA256Final(out, &ctx);
}

size_t
merkle_width(size_t n)
{
	size_t w = 1;

	while (w < n)
		w *= 2;
	return w;
}

void
merkle_pad(size_t width, uint8_t out[32])
{
	memset(out, 0, 32);
	for (; width > 1; width /= 2)
		hash_pair(out, out, out);
}

int
merkle_root(const uint8_t *hashes, size_t n, size_t width, const uint8_t pad[32],
            uint8_t out[32])
{
	uint8_t level_pad[32], *layer;
	size_t have = n;

	if (n == 0 || width < n)
		return -EINVAL;
	if (width == 1) {
		memcpy(out, hashes, 32);
		return 0;
	}
	if ((layer = malloc(n * 32)) == NULL)
		return -ENOMEM;
	memcpy(layer, hashes, n * 32);
	memcpy(level_pad, pad, 32);
	/* Each level halves; a pad pair stands in for the missing right half. */
	for (; width > 1; width /= 2) {
		size_t next = (have + 1) / 2;

		for (size_t i = 0; i < next; i++)
			hash_pair(layer + 2 * i * 32,
			          2 * i + 1 < have ? layer + (2 * i + 1) * 32 : level_pad,
			          layer + i * 32);
		hash_pair(level_pad, level_pad, level_pad);
		have = next;
	}
	memcpy(out, layer, 32);
	free(layer);
	return 0;
}

int
merkle_data(const void *buf, size_t len, size_t width, uint8_t out[32])
{
	static const uint8_t zero[32];
	size_t n = len ? (len + MERKLE_BLOCK - 1) / MERKLE_BLOCK : 1;
	uint8_t *leaves;
	int rv;

	if ((leaves = malloc(n * 32)) == NULL)
		return -ENOMEM;
	for (size_t i = 0; i < n; i++) {
		size_t off = i * MERKLE_BLOCK;
		size_t blen = len - off < MERKLE_BLOCK ? len - off : MERKLE_BLOCK;
		SHA2_CTX ctx;

		SHA256Init(&ctx);
		SHA256Update(&ctx, (const uint8_t *)buf + off, blen);
		SHA256Final(leaves + i * 32, &ctx);
	}
	rv = merkle_root(leaves, n, width, zero, out);
	free(leaves);
	return rv;
}
