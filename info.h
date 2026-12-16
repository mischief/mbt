// SPDX-License-Identifier: ISC
/* The info dict of a torrent. Internal to the library. */
#ifndef MBT_INFO_H
#define MBT_INFO_H

#include <stddef.h>
#include <stdint.h>

struct mbt_file;

struct mbt_info {
	char *name;             /* NULL when absent or empty */
	uint32_t piece_length;
	uint32_t piece_count;
	uint64_t total_length;  /* sum of all files, padding too */
	size_t pieces_off;      /* offset of the piece hashes in the info bytes */
	int is_private;         /* BEP 27 */
	struct mbt_file *files; /* one entry for a single-file torrent */
	int file_count;
	int has_pad;            /* a BEP 47 pad file exists */
	int meta_version;       /* 2 for BEP 52, else 1 */
	int v2_only;            /* BEP 52 with no v1 pieces: pieces_off is 0 */
	uint8_t sha256[32];     /* BEP 52 infohash, when meta_version is 2 */
};

/* Parse and check an info dict. On failure nothing is kept. */
int info_parse(struct mbt_info *in, const void *buf, size_t len);
void info_clear(struct mbt_info *in);
/* One path part from a peer, made safe for a file name. NULL if out of memory. */
char *info_clean_name(const void *buf, size_t len);

#endif
