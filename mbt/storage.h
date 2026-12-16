// SPDX-License-Identifier: ISC
#ifndef MBT_STORAGE_H
#define MBT_STORAGE_H

#include "export.h"

#include <stddef.h>
#include <stdint.h>

struct mbt_torrent;

/* One torrent open on a storage. Each backend defines its own. */
struct mbt_storage_handle;

/*
 * open sets *out to a handle that is not NULL. The torrent passes this
 * handle to the other calls, and calls close before it drops its reference
 * to the storage. destroy is optional. It runs when the last reference goes.
 *
 * remove, exists, sync, mark and read_only are optional. See mbt_storage(3).
 * mbt_torrent_move_storage needs remove.
 */
/* Size and change time of a file, to tell if it changed while it was closed. */
struct mbt_file_stamp {
	uint64_t size;
	int64_t mtime_sec;
	int64_t mtime_nsec;
};

struct mbt_storage_ops {
	int (*open)(void *ctx, struct mbt_torrent *t, struct mbt_storage_handle **out);
	int (*write_piece)(struct mbt_storage_handle *h, uint32_t index,
	                   const void *data, size_t len);
	int (*read_piece)(struct mbt_storage_handle *h, uint32_t index,
	                  void *buf, size_t len);
	int (*have_piece)(struct mbt_storage_handle *h, uint32_t index);  /* 1=have, 0=missing, <0=error */
	void (*close)(struct mbt_storage_handle *h);
	void (*destroy)(void *ctx);
	int (*remove)(struct mbt_storage_handle *h);    /* delete data; h stays valid */
	int (*exists)(void *ctx, struct mbt_torrent *t); /* 1 if data blocks a move */
	int (*sync)(struct mbt_storage_handle *h);      /* make writes durable */
	int (*mark)(void *ctx, struct mbt_torrent *t, int on); /* move in progress */
	int (*read_only)(struct mbt_storage_handle *h); /* 1: never request pieces */
	/* Stamp of file idx of the torrent. Optional: without it no have bitmap
	 * is saved, and each start hashes all pieces. */
	int (*stamp)(struct mbt_storage_handle *h, int idx, struct mbt_file_stamp *out);
};

/* A storage holds any number of torrents, if the backend allows it. */
struct mbt_storage {
	int ref;
	const struct mbt_storage_ops *ops;
	void *ctx;
};

/* Returns a storage with one reference, or NULL. */
MBT_API struct mbt_storage *mbt_storage_new(const struct mbt_storage_ops *ops, void *ctx);
MBT_API struct mbt_storage *mbt_storage_ref(struct mbt_storage *s);
MBT_API void mbt_storage_unref(struct mbt_storage *s);

/* --- File storage (single + multi-file torrents) --- */

/*
 * Holds any number of torrents under data_dir. open fails with -EEXIST if a
 * file path is in use by a torrent that is open on this storage.
 */
MBT_API struct mbt_storage *mbt_storage_file_new(const char *data_dir);

/* --- Descriptor storage (one single-file torrent, no path calls) --- */

#define MBT_STORAGE_FD_READONLY 0x1  /* seed only: the torrent requests no pieces */

/*
 * fd must be a regular file without O_APPEND, open for read and write, or for
 * read with MBT_STORAGE_FD_READONLY. On success the storage owns fd. On NULL
 * the caller keeps it. open fails for a bad fd, a multi-file torrent, a file
 * above the torrent size, or a read-only file of another size.
 */
MBT_API struct mbt_storage *mbt_storage_fd_new(int fd, int flags);

/* --- Memory storage (testing, small torrents) --- */

/* Holds one torrent at a time: a second open fails with -EBUSY. */
struct mbt_storage_memory;
MBT_API struct mbt_storage_memory *mbt_storage_memory_new(void);

/* Drops the reference from mbt_storage_memory_new. */
MBT_API void mbt_storage_memory_destroy(struct mbt_storage_memory *m);

/* Returns the storage without a new reference. */
MBT_API struct mbt_storage *mbt_storage_memory_storage(struct mbt_storage_memory *m);

/* File-level access for test setup and verification */
MBT_API int mbt_storage_memory_put_file(struct mbt_storage_memory *m, uint64_t offset,
                                const void *data, size_t len);
MBT_API int mbt_storage_memory_get_file(struct mbt_storage_memory *m, uint64_t offset,
                                void *buf, size_t len);
MBT_API uint8_t *mbt_storage_memory_data(struct mbt_storage_memory *m);
MBT_API uint64_t mbt_storage_memory_length(struct mbt_storage_memory *m);

#endif
