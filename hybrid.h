// SPDX-License-Identifier: ISC
/* Build a BEP 52 hybrid torrent by the pirateface packing standard. Internal. */
#ifndef MBT_HYBRID_H
#define MBT_HYBRID_H

#include <stddef.h>
#include <stdint.h>

struct hybrid_out {
	unsigned char *info;    /* the encoded info dict */
	size_t info_len;
	unsigned char *layers;  /* the encoded piece layers dict, or NULL */
	size_t layers_len;
};

uint32_t hybrid_piece_length(uint64_t total);
/*
 * path is a folder, or one file. The caller frees out->info and out->layers.
 * v2_only leaves out the v1 file list, the pieces and the padding.
 */
int hybrid_build(const char *path, int v2_only, struct hybrid_out *out);

#endif
