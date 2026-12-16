// SPDX-License-Identifier: ISC
#ifndef MBT_TORRENT2_H
#define MBT_TORRENT2_H

#include "export.h"

#include <stdint.h>
#include <stddef.h>

struct mbt_torrent;
struct mbt_ev;
struct mbt_conn;
struct mbt_peer;
struct mbt_infohash;
struct mbt_bitmap;
struct mbt_peerdb;

#include "storage.h"
#include "picker.h"
#include "peer_source.h"
#include "timers.h"
#include "webseed.h"

/* Piece states */
enum mbt_piece_state {
	MBT_PIECE_PENDING,     /* not yet requested */
	MBT_PIECE_ACTIVE,      /* blocks being requested/received */
};

/* File entry in a torrent */
struct mbt_file {
	char *path;            /* relative path (single component or multi-component joined with /) */
	uint64_t offset;       /* byte offset within the torrent data */
	uint64_t length;
	int pad;               /* BEP 47 padding: reads as zeros, has no disk file */
	int has_root;          /* BEP 52: pieces_root is set */
	uint8_t pieces_root[32]; /* BEP 52: merkle root of the file's 16 KiB blocks */
};

/* Torrent configuration */
struct mbt_torrent_config {
	struct mbt_ev *ev;
	struct mbt_infohash *ih;
	const uint8_t *peer_id;            /* 20 bytes */
	struct mbt_storage *storage;       /* torrent takes a reference; NULL = no storage */
	const char *data_dir;              /* stored for mbt_torrent_data_dir(); may be NULL */
	mbt_picker_fn picker;
	void *picker_ctx;
	struct mbt_timers timers;
	struct mbt_webseed_policy webseed;
	int no_upload;                     /* send no pieces to peers */
	int seed;                          /* the data is whole; see mbt_add_torrent_cfg */
	const void *resume;                /* from mbt_torrent_resume_data; copied */
	size_t resume_len;
};

/* Torrent events reported to session */
struct mbt_torrent_callbacks {
	void (*on_complete)(struct mbt_torrent *t, void *arg);
	void (*on_piece_complete)(struct mbt_torrent *t, uint32_t piece, void *arg);
	/* Fatal storage or metadata error, once. Do not free t from this callback. */
	void (*on_error)(struct mbt_torrent *t, int err, void *arg);
	/* Called after each piece is verified during resume (have=1 if piece is good) */
	void (*on_verify_progress)(struct mbt_torrent *t, uint32_t piece, int have, void *arg);
	/* Called when resume verify finishes (whether or not torrent is complete) */
	void (*on_verify_complete)(struct mbt_torrent *t, void *arg);
	/* The torrent has its metadata. */
	void (*on_metadata)(struct mbt_torrent *t, void *arg);
};

/* Lifecycle */
MBT_API int mbt_torrent_new(struct mbt_torrent **out, struct mbt_torrent_config *cfg);
MBT_API void mbt_torrent_free(struct mbt_torrent *t);
MBT_API void mbt_torrent_set_callbacks(struct mbt_torrent *t, struct mbt_torrent_callbacks *cb, void *arg);

/* Provide metadata (info dict) — from .torrent file or completed BEP 9 fetch */
MBT_API int mbt_torrent_set_metadata(struct mbt_torrent *t, const void *info, size_t len);

/* Add a connected peer — torrent takes ownership of conn */
MBT_API int mbt_torrent_add_peer(struct mbt_torrent *t, struct mbt_conn *conn, enum mbt_peer_source source);
/* BEP 52: the SHA-256 infohash of a hybrid torrent, or NULL. */
MBT_API struct mbt_infohash *mbt_torrent_infohash_v2(struct mbt_torrent *t);
MBT_API int mbt_torrent_add_peer_incoming(struct mbt_torrent *t, struct mbt_conn *conn,
                                  const uint8_t ext[8], const uint8_t their_id[20]);
MBT_API struct mbt_peerdb *mbt_torrent_peerdb(struct mbt_torrent *t);

/* Query */
MBT_API struct mbt_infohash *mbt_torrent_infohash(struct mbt_torrent *t);
MBT_API mbt_picker_fn mbt_torrent_picker(const struct mbt_torrent *t);
MBT_API const char *mbt_torrent_name(struct mbt_torrent *t);
MBT_API const char *mbt_torrent_data_dir(struct mbt_torrent *t);
MBT_API const void *mbt_torrent_metadata(struct mbt_torrent *t, size_t *len_out);
MBT_API float mbt_torrent_progress(struct mbt_torrent *t);
MBT_API int mbt_torrent_complete(struct mbt_torrent *t);
MBT_API int mbt_torrent_is_private(struct mbt_torrent *t);
MBT_API int mbt_torrent_has_metadata(struct mbt_torrent *t);

enum mbt_torrent_state {
	MBT_TORRENT_INIT,        /* no metadata yet */
	MBT_TORRENT_VERIFYING,   /* SHA1-verifying existing pieces on disk */
	MBT_TORRENT_DOWNLOADING, /* actively receiving pieces */
	MBT_TORRENT_STALLED,     /* incomplete but no progress possible */
	MBT_TORRENT_SEEDING,     /* complete, serving to others */
	MBT_TORRENT_ERROR,       /* stopped; see mbt_torrent_error */
	MBT_TORRENT_NO_STORAGE,  /* has metadata, waits for mbt_torrent_set_storage */
};

MBT_API enum mbt_torrent_state mbt_torrent_state(struct mbt_torrent *t);

/*
 * Attach storage to a torrent that has none. data_dir may be NULL. A torrent
 * with no storage fetches metadata and then holds. -EBUSY if it has storage.
 */
MBT_API int mbt_torrent_set_storage(struct mbt_torrent *t, struct mbt_storage *st,
                                    const char *data_dir);

/* err is 0, or -errno with all data still on the old storage. */
typedef void (*mbt_torrent_move_cb)(struct mbt_torrent *t, int err, void *arg);

/*
 * Move a running torrent to dst, verify each piece, then delete the old data.
 * After a failure the old storage stays in use and data on dst is deleted.
 * cb runs once, unless this call fails. Do not free t from cb. Removing the
 * torrent ends the move with -ECANCELED. See mbt_torrent(3) for the errors.
 */
MBT_API int mbt_torrent_move_storage(struct mbt_torrent *t, struct mbt_storage *dst,
                                     const char *data_dir, mbt_torrent_move_cb cb, void *arg);

/* First fatal error as -errno, or 0. The torrent then requests no more data. */
MBT_API int mbt_torrent_error(struct mbt_torrent *t);

MBT_API uint32_t mbt_torrent_piece_count(struct mbt_torrent *t);
MBT_API uint32_t mbt_torrent_piece_length(struct mbt_torrent *t);
MBT_API uint32_t mbt_torrent_have_count(struct mbt_torrent *t);
/*
 * The have bits and a stamp of each file, to skip the verify at the next
 * start. *out is malloc'd. -EAGAIN while a verify or move runs, -ENOTSUP if
 * the storage has no stamp op.
 */
MBT_API int mbt_torrent_resume_data(struct mbt_torrent *t, void **out, size_t *len);
/* Send no pieces to peers. The torrent stays in the swarm and can download. */
MBT_API void mbt_torrent_set_no_upload(struct mbt_torrent *t, int on);

/* Totals for this run, from peers. They include peers that have left. */
MBT_API uint64_t mbt_torrent_bytes_downloaded(struct mbt_torrent *t);
MBT_API uint64_t mbt_torrent_bytes_uploaded(struct mbt_torrent *t);
/* Fill out[MBT_SOURCE_COUNT], indexed by enum mbt_peer_source. */
MBT_API void mbt_torrent_bytes_by_source(struct mbt_torrent *t, struct mbt_source_bytes *out);
MBT_API uint64_t mbt_torrent_hash_failures(struct mbt_torrent *t); /* with web seeds */

/*
 * Add a BEP 19 web seed for a single-file torrent. It runs when the session
 * has a range hook. Repeating a URL does nothing. See mbt_webseed(3).
 */
MBT_API int mbt_torrent_add_webseed(struct mbt_torrent *t, const char *url);
MBT_API uint64_t mbt_torrent_webseed_bytes(struct mbt_torrent *t); /* bytes from web seeds */
MBT_API int mbt_torrent_webseed_requests(struct mbt_torrent *t); /* web seed requests now */
/* 1 while the torrent waits for a web seed request slot of the session */
MBT_API int mbt_torrent_webseed_waiting(struct mbt_torrent *t);
MBT_API int mbt_torrent_webseed_count(struct mbt_torrent *t);
MBT_API const char *mbt_torrent_webseed(struct mbt_torrent *t, int idx);
/* Failures in a row of web seed idx, and the text of its last failure or drop. */
MBT_API unsigned mbt_torrent_webseed_failures(struct mbt_torrent *t, int idx);
MBT_API const char *mbt_torrent_webseed_error(struct mbt_torrent *t, int idx); /* or NULL */
MBT_API int mbt_torrent_peer_count(struct mbt_torrent *t);
MBT_API struct mbt_peer *mbt_torrent_peer_at(struct mbt_torrent *t, int idx);
MBT_API int mbt_torrent_has_piece(struct mbt_torrent *t, uint32_t piece);
/* Bytes in a piece, or 0 for a piece out of range. */
MBT_API size_t mbt_torrent_piece_size(struct mbt_torrent *t, uint32_t piece);
/* Bytes in real files, of the torrent or of one piece: BEP 47 padding does not count. */
MBT_API uint64_t mbt_torrent_data_length(struct mbt_torrent *t);
MBT_API size_t mbt_torrent_piece_data_length(struct mbt_torrent *t, uint32_t piece);
/* Read a verified piece from storage. Blocks on the storage. */
MBT_API int mbt_torrent_read_piece(struct mbt_torrent *t, uint32_t piece, void *buf, size_t len);
MBT_API struct mbt_bitmap *mbt_torrent_have_bitmap(struct mbt_torrent *t);
MBT_API int mbt_torrent_piece_active(struct mbt_torrent *t, uint32_t piece);
MBT_API int mbt_torrent_piece_fully_requested(struct mbt_torrent *t, uint32_t piece);
MBT_API int mbt_torrent_piece_avail(struct mbt_torrent *t, uint32_t piece);

/* Bulk piece state query: 0=pending, 1=active(requested), 2=have */
MBT_API void mbt_torrent_piece_map(struct mbt_torrent *t, uint8_t *out, uint32_t count);
MBT_API int mbt_torrent_file_count(struct mbt_torrent *t);
MBT_API const struct mbt_file *mbt_torrent_file(struct mbt_torrent *t, int index);

/* Rate limiting — 0 = unlimited, adjustable at runtime */
MBT_API void mbt_torrent_set_upload_rate(struct mbt_torrent *t, uint64_t bytes_per_sec);
MBT_API void mbt_torrent_set_download_rate(struct mbt_torrent *t, uint64_t bytes_per_sec);
MBT_API uint64_t mbt_torrent_upload_rate(struct mbt_torrent *t);
MBT_API uint64_t mbt_torrent_download_rate(struct mbt_torrent *t);

/* Per-peer stats snapshot */
struct mbt_peer_stats {
	const char *addr;
	const char *client_version; /* BEP 10 "v", NULL if unknown (points into peer) */
	uint16_t port;       /* listen port from BEP 10 "p", 0 if unknown */
	uint16_t conn_port;  /* remote port of the connection, always set */
	uint16_t dial_port;  /* port to dial this peer again, 0 if unknown */
	int choked;       /* we are choked by them */
	int interested;   /* we are interested */
	int snubbed;
	int utp;          /* nonzero if this peer is over uTP */
	int v2;           /* the peer is in the BEP 52 v2 swarm */
	unsigned encryption; /* MBT_MSE_RC4, MBT_MSE_PLAINTEXT, or 0 with no MSE */
	int outstanding;  /* in-flight requests */
	int done_pct;     /* % of pieces this peer has (0-100) */
	int hash_failures;
	int score;            /* peer penalty score (lower = better, 0 = clean) */
	enum mbt_peer_source source;   /* mbt_peer_source */
	uint64_t downloaded;  /* bytes received from peer */
	uint64_t uploaded;    /* bytes sent to peer */
};

MBT_API int mbt_torrent_peer_stats(struct mbt_torrent *t, int idx, struct mbt_peer_stats *out);

/* Bytes by peer address, for connected peers and the last ones that left. */
#define MBT_PEER_TOTALS 32
struct mbt_peer_total {
	char addr[46];
	uint16_t port;        /* dial_port, 0 if unknown */
	uint64_t downloaded;
	uint64_t uploaded;
};

MBT_API int mbt_torrent_peer_totals(struct mbt_torrent *t, struct mbt_peer_total *out, int max);

#endif
