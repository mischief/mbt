// SPDX-License-Identifier: ISC
/* BEP 52 merkle trees over 16 KiB blocks. Internal to the library. */
#ifndef MBT_MERKLE_H
#define MBT_MERKLE_H

#include <stddef.h>
#include <stdint.h>

#define MERKLE_BLOCK 16384

/* The smallest power of two that is n or more, and 1 for 0. */
size_t merkle_width(size_t n);
/* The root of a tree of zero leaves, width leaves wide. */
void merkle_pad(size_t width, uint8_t out[32]);
/*
 * The root of n hashes of 32 bytes, with pad hashes to fill the tree to width
 * leaves. width is a power of two, n or more. Returns 0 or -ENOMEM.
 */
int merkle_root(const uint8_t *hashes, size_t n, size_t width, const uint8_t pad[32],
                uint8_t out[32]);
/* The root of the blocks of buf, with zero leaves to fill width. */
int merkle_data(const void *buf, size_t len, size_t width, uint8_t out[32]);

#endif
