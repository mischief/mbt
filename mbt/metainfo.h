// SPDX-License-Identifier: ISC
#ifndef MBT_METAINFO_H
#define MBT_METAINFO_H

#include "export.h"

#include <stdint.h>
#include <stddef.h>

struct mbt_metainfo;
struct mbt_infohash;

/* --- Lifecycle --- */

/* Create empty metainfo (for building a new .torrent) */
MBT_API int mbt_metainfo_new(struct mbt_metainfo **out);

/* Parse from bencoded buffer (e.g. .torrent file contents) */
MBT_API int mbt_metainfo_parse(struct mbt_metainfo **out, const void *data, size_t len);

/* Free */
MBT_API void mbt_metainfo_free(struct mbt_metainfo *mi);

/* --- Builder (for creating .torrents) --- */

/* Set content from file or directory. Reads files, computes piece hashes. */
MBT_API int mbt_metainfo_set_content(struct mbt_metainfo *mi, const char *path, uint32_t piece_length);
/*
 * Make a BEP 52 hybrid torrent of a folder or a file by the pirateface
 * packing standard. The info dict, and so both infohashes, depend only on
 * the content. The private flag is cleared: the standard has no such key.
 */
MBT_API int mbt_metainfo_set_content_hybrid(struct mbt_metainfo *mi, const char *path);
/* The same, v2 only: no v1 file list, pieces or padding. */
MBT_API int mbt_metainfo_set_content_v2(struct mbt_metainfo *mi, const char *path);

/* Add a tracker URL */
MBT_API int mbt_metainfo_add_tracker(struct mbt_metainfo *mi, const char *url);

/* Add a BEP 19 web seed. Returns -EINVAL if it is not http or https. */
MBT_API int mbt_metainfo_add_webseed(struct mbt_metainfo *mi, const char *url);

/* Set comment */
MBT_API void mbt_metainfo_set_comment(struct mbt_metainfo *mi, const char *comment);

/* Set private flag (disables DHT/PEX/LSD) */
MBT_API void mbt_metainfo_set_private(struct mbt_metainfo *mi, int private);

/* --- Accessors --- */

MBT_API const char *mbt_metainfo_name(struct mbt_metainfo *mi);
MBT_API struct mbt_infohash *mbt_metainfo_infohash(struct mbt_metainfo *mi);
MBT_API uint32_t mbt_metainfo_piece_count(struct mbt_metainfo *mi);
MBT_API uint32_t mbt_metainfo_piece_length(struct mbt_metainfo *mi);
MBT_API uint64_t mbt_metainfo_total_length(struct mbt_metainfo *mi);
/* Bytes in real files: BEP 47 padding does not count. */
MBT_API uint64_t mbt_metainfo_data_length(struct mbt_metainfo *mi);
MBT_API int mbt_metainfo_file_count(struct mbt_metainfo *mi);
MBT_API const char *mbt_metainfo_file_path(struct mbt_metainfo *mi, int idx);
MBT_API uint64_t mbt_metainfo_file_length(struct mbt_metainfo *mi, int idx);
/* Nonzero for a BEP 47 padding file. */
MBT_API int mbt_metainfo_file_pad(struct mbt_metainfo *mi, int idx);
MBT_API int mbt_metainfo_tracker_count(struct mbt_metainfo *mi);
MBT_API const char *mbt_metainfo_tracker(struct mbt_metainfo *mi, int idx);
MBT_API int mbt_metainfo_webseed_count(struct mbt_metainfo *mi);
MBT_API const char *mbt_metainfo_webseed(struct mbt_metainfo *mi, int idx);
MBT_API int mbt_metainfo_is_private(struct mbt_metainfo *mi);
MBT_API const char *mbt_metainfo_comment(struct mbt_metainfo *mi);

/* DHT bootstrap nodes */
MBT_API int mbt_metainfo_add_node(struct mbt_metainfo *mi, const char *host, uint16_t port);
MBT_API int mbt_metainfo_node_count(struct mbt_metainfo *mi);
MBT_API const char *mbt_metainfo_node_host(struct mbt_metainfo *mi, int idx);
MBT_API uint16_t mbt_metainfo_node_port(struct mbt_metainfo *mi, int idx);

/* Raw info dict bytes (for infohash computation, BEP 9 serving) */
MBT_API const void *mbt_metainfo_raw_info(struct mbt_metainfo *mi, size_t *len);

/* Infohash as hex string */
MBT_API const char *mbt_metainfo_infohash_hex(struct mbt_metainfo *mi);
/* BEP 52. meta version: 1, or 2 for a hybrid torrent. The v2 calls give NULL for v1. */
MBT_API int mbt_metainfo_meta_version(struct mbt_metainfo *mi);
/* A v2-only torrent: the v1 infohash calls give the first 20 bytes of the v2 hash. */
MBT_API int mbt_metainfo_v2_only(struct mbt_metainfo *mi);
MBT_API struct mbt_infohash *mbt_metainfo_infohash_v2(struct mbt_metainfo *mi);
MBT_API const char *mbt_metainfo_infohash_v2_hex(struct mbt_metainfo *mi);
/* The encoded "piece layers" dict, or NULL. */
MBT_API const void *mbt_metainfo_piece_layers(struct mbt_metainfo *mi, size_t *len);
/* The 32-byte merkle root of a file, or NULL for padding, an empty file or v1. */
MBT_API const uint8_t *mbt_metainfo_file_pieces_root(struct mbt_metainfo *mi, int idx);

/* --- Serialization --- */

/* Encode to bencoded .torrent buffer (caller frees *out) */
MBT_API int mbt_metainfo_encode(struct mbt_metainfo *mi, unsigned char **out, size_t *len);

#endif
