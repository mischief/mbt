// SPDX-License-Identifier: ISC
#include "mbt/compat.h"
#include <strings.h>
#include <sys/queue.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <netinet/in.h>
#include <sys/types.h>
#include <sha1.h>
#include <sha2.h>
#include <stdint.h>

#include "mbt/log.h"
#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/peer.h"
#include "mbt/torrent.h"
#include "mbt/session.h"
#include "mbt/ratelimit.h"
#include "mbt/bitmap.h"
#include "mbt/peerdb.h"
#include "mbt/be.h"
#include "mbt/hex.h"
#include "mbt/holepunch.h"
#include "net.h"
#include "internal.h"
#include "merkle.h"
#include "mbt/picker.h"
#include "mbt/peer_source.h"
#include "mbt/storage.h"
#include "mbt/timers.h"
#include "mbt/useful.h"
#include "info.h"
#include "banned.h"

struct mbt_bitmap;
struct mbt_conn;
struct mbt_ev_timer;
struct mbt_peer;
struct mbt_session;

enum {
	BLOCK_SIZE = 16384,
	REQUEST_MAX = 128 * 1024,       /* the longest block a peer can ask for */
	METADATA_BLOCK_SIZE = 16384,
	METADATA_MAX = 64 * 1024 * 1024,
	MOVE_BATCH_BYTES = 4 * 1024 * 1024,  /* copied per loop iteration */
	MAX_PEERS = 50,
	PIPELINE_DEPTH = 512,  /* default max per-peer pipeline */
	PIPELINE_INIT = 4,     /* slow-start initial window */
};

/* When we are a complete seed, keep at most this many seed-to-seed peers
 * connected: they cost ~nothing (no piece data, just PEX/keepalive) and keep
 * peer-discovery gossip flowing across the seed subgraph. */
#define KEEP_SEEDS 2

/* A snubbed peer is retried after this cooldown (if it is still unchoked):
 * un-snub on piece arrival is the fast path, but a snubbed peer is not
 * requested from, so without a timed retry a transient stall (e.g. a uTP pipe
 * hiccup) would strand an otherwise-good peer -- fatal when it is the only
 * seed on a LAN. Re-arming requests lets the stall self-heal. */
#define SNUB_RETRY_COOLDOWN 30  /* seconds */

#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
/* Fuzz builds use a clock that only torrent_fuzz_tick moves. */
static uint64_t fuzz_now = 1000000000000ULL;
#endif
static uint64_t now_usec(void);
static time_t now_sec(void);

/* Per-piece tracking (only allocated for active pieces) */
struct piece_info {
	uint32_t piece;
	uint8_t *data;
	size_t received;       /* bytes received so far */
	size_t requested;      /* bytes requested so far (>= received) */
	struct mbt_bitmap *blocks; /* received block bitmap */
	struct torrent_peer *owner; /* peer downloading this piece */
	uint64_t last_activity; /* monotonic time of last block received (usec) */
	SLIST_ENTRY(piece_info) owner_entry; /* linkage in owner->active_pieces */
	SLIST_ENTRY(piece_info) table_entry; /* linkage in torrent->piece_table */
};

enum { PIECE_TABLE_BUCKETS = 128 };

/* BEP 52: a file's piece layer, fetched from peers in chunks. */
struct layer_fetch {
	uint8_t *buf;                  /* count hashes, in t->layers */
	uint32_t count;                /* pieces in the file */
	uint32_t width;                /* count, rounded up to a power of two */
	uint32_t chunk;                /* hashes per request */
	uint32_t nchunks, ngot;
	uint8_t *got;                  /* [nchunks] */
	struct torrent_peer *peer;     /* asked, and not answered yet */
};

#define LAYER_CHUNK_MAX 512        /* BEP 52: a request should ask for no more */

struct recheck_range {
	uint32_t next, end;
};

struct piece_entry {
	uint16_t avail;
	uint8_t in_bucket;
	LIST_ENTRY(piece_entry) bucket_entry;
};

/* Per-peer entry in the torrent's peer list */
struct pending_req {
	TAILQ_ENTRY(pending_req) entry;
	uint32_t piece, offset, length;
};

struct torrent_peer {
	TAILQ_ENTRY(torrent_peer) entry;
	/* On the gone list. entry stays as it was: a loop over peers that
	 * removes this one goes on to the next. */
	TAILQ_ENTRY(torrent_peer) gone_entry;
	SLIST_HEAD(, piece_info) active_pieces; /* pieces currently assigned to this peer */
	int active_count;      /* length of active_pieces */
	struct mbt_peer *peer;
	struct mbt_torrent *torrent;           /* owning torrent (for writecb) */
	TAILQ_HEAD(, pending_req) pending_sends; /* deferred piece sends */
	int outstanding;       /* in-flight requests */
	int reqq_window;       /* dynamic pipeline target, grows on delivery */
	int hash_failures;     /* consecutive hash failures from this peer */
	int failures;          /* peer penalty score (decays over time) */
	int snubbed;           /* peer not sending data, skip in drive_peer */
	time_t snubbed_at;     /* when we snubbed it, for recovery cooldown */
	uint64_t bytes_from;   /* bytes received from peer in current interval */
	uint64_t bytes_to;     /* bytes sent to peer in current interval */
	uint64_t total_down;   /* lifetime bytes received */
	uint64_t total_up;     /* lifetime bytes sent */
	enum mbt_peer_source source;
	int peer_interested;   /* peer wants data from us */
	int am_choking;        /* we are choking this peer */
	time_t last_recv;      /* last time we received piece data */
	time_t last_sent;      /* last time we sent piece data */
};

struct mbt_torrent {
	struct mbt_ev *ev;
	struct mbt_infohash *ih;
	struct mbt_infohash *ih_v2;   /* BEP 52 SHA-256, or NULL */
	struct mbt_infohash *swarm_v2; /* the first 20 bytes of ih_v2, as a SHA-1 type */
	int v2_only;                   /* BEP 52 with no v1 piece hashes */
	uint8_t *layers;               /* BEP 52 piece layers of all files */
	const uint8_t **file_layer;    /* [file_count]: a file's piece hashes, or NULL */
	struct layer_fetch **fetch;    /* [file_count]: a layer that peers send, or NULL */
	int fetch_left;                /* layers still to fetch */
	struct mbt_bitmap *parked;     /* pieces held off the picker until their layer comes */
	struct recheck_range *recheck; /* pieces to read again once their layer comes */
	int recheck_n, recheck_cap;
	struct mbt_ev_timer *recheck_timer;
	uint8_t *recheck_buf;
	struct mbt_session *session; /* owning session (NULL if standalone) */
	uint8_t peer_id[20];

	struct mbt_storage *storage;
	struct mbt_storage_handle *storage_h; /* NULL until storage opens */
	struct torrent_move *move;            /* NULL unless a move runs */
	char *data_dir;
	mbt_picker_fn picker;
	void *picker_ctx;

	struct mbt_torrent_callbacks cb;
	void *cb_arg;

	/* Metadata (info dict) — immutable after mbt_torrent_set_metadata returns */
	uint8_t *metadata;
	size_t metadata_len;
	const uint8_t *pieces_hash;     /* pointer into metadata; NULL until metadata parsed */
	size_t pieces_hash_len;         /* == piece_count * 20 */
	size_t metadata_have;  /* bytes received */
	int metadata_pieces;   /* total metadata pieces expected */
	struct mbt_bitmap *metadata_recv; /* which pieces have been received */
	uint64_t metadata_last_progress; /* usec of last metadata_have increase */

	/* Active piece hash table (separate chaining, PIECE_TABLE_BUCKETS buckets) */
	SLIST_HEAD(piece_bucket, piece_info) piece_table[PIECE_TABLE_BUCKETS];
	uint32_t piece_count;
	uint32_t piece_length;
	uint64_t total_length;
	char *name;

	/* File table */
	struct mbt_file *files;
	int file_count;
	int has_pad;            /* a BEP 47 pad file exists */

	/* Have bitmap */
	struct mbt_bitmap *have;
	uint32_t have_count;

	/* Bucket queue for O(1) piece picking (allocated after metadata parsed, freed on completion) */
	struct piece_entry *piece_entries;   /* [piece_count], avail + list linkage */
	LIST_HEAD(avail_bucket, piece_entry) *avail_buckets; /* [peer_count_max+2] */
	int avail_buckets_n;                 /* allocated bucket count */


	/* Peers */
	TAILQ_HEAD(peer_tailq, torrent_peer) peers;
	/* Removed peers, freed at the next loop step or by mbt_torrent_free. */
	struct peer_tailq gone;
	struct mbt_ev_timer *gone_timer;
	int peer_count;
	int peers_with_avail; /* peers that have sent a bitfield or HAVE_ALL */

	/* Peer database (owned by torrent) */
	struct mbt_peerdb peerdb;

	/* Request timeout */
	struct mbt_ev_timer *timeout_timer;
	struct mbt_ev_timer *choke_timer;
	struct mbt_ev_timer *pex_timer;
	int choke_round;  /* increments every 10s, optimistic every 3rd round (30s) */
	struct mbt_timers timers;

	/* Endgame mode */
	int endgame;
	int verifying; /* 1 while initial SHA1 verify is running */
	int no_download; /* read-only storage: request no pieces */
	int no_upload;   /* send no pieces */
	int seed_mode;   /* the data is whole: no verify at start */
	void *resume;    /* from mbt_torrent_resume_data, used at the first attach */
	size_t resume_len;
	struct mbt_bitmap *checked; /* seed mode: pieces hashed since the start */
	uint64_t down_gone;      /* bytes from peers that left */
	uint64_t up_gone;        /* bytes to peers that left */
	struct mbt_source_bytes gone_by_source[MBT_SOURCE_COUNT];
	struct mbt_peer_total gone_peers[MBT_PEER_TOTALS]; /* by address, for peers that left */
	int gone_peer_count;
	uint64_t hash_failures;
	void *source;            /* the .torrent, until the state saves it */
	size_t source_len;
	struct mbt_webseed_set *webseeds;
	struct mbt_webseed_policy webseed_policy;
	int error;     /* first fatal -errno; 0 = none */
	int is_private; /* BEP 27: no DHT/PEX/LSD for this torrent */
	int max_pieces_per_peer;

	/* Async verify state */
	uint32_t verify_cursor;
	uint8_t *verify_buf;
	struct mbt_ev_timer *verify_timer;

	/* Rate limiting */
	struct mbt_ratelimit *upload_limit;
	struct mbt_ratelimit *download_limit;
	struct mbt_ev_timer *ratelimit_timer;
};

enum {
	MAX_HASH_FAILURES = 5,   /* ban after this many consecutive failures */
	ENDGAME_THRESHOLD = 10,  /* enter endgame with this many pieces remaining */
};

/* --- Forward declarations --- */
static const uint8_t *piece_hash(struct mbt_torrent *t, uint32_t i) {
	size_t off = (size_t)i * 20;
	if (!t->pieces_hash || off + 20 > t->pieces_hash_len)
		return NULL;
	return t->pieces_hash + off;
}

/* We reached a dialed peer on conn_port. An incoming one may say its port. */
static uint16_t
peer_dial_port(struct mbt_peer *p)
{
	return mbt_peer_source(p) != MBT_SOURCE_INCOMING ? mbt_peer_conn_port(p) : mbt_peer_port(p);
}

/*
 * Add bytes to the entry for addr and port in list. A new address takes a
 * free entry, or with evict set the entry with the fewest bytes.
 */
static void
totals_add(struct mbt_peer_total *list, int *n, int max, int evict, const char *addr,
           uint16_t port, uint64_t down, uint64_t up)
{
	struct mbt_peer_total *e = NULL;
	int fresh = 1;

	for (int i = 0; i < *n && !e; i++)
		if (list[i].port == port && strcmp(list[i].addr, addr) == 0) {
			e = &list[i];
			fresh = 0;
		}
	if (!e && *n < max) {
		e = &list[(*n)++];
	} else if (!e && evict) {
		e = &list[0];
		for (int i = 1; i < *n; i++)
			if (list[i].downloaded + list[i].uploaded < e->downloaded + e->uploaded)
				e = &list[i];
		if (e->downloaded + e->uploaded >= down + up)
			return;
	}
	if (!e)
		return;
	if (fresh) {
		memset(e, 0, sizeof(*e));
		snprintf(e->addr, sizeof(e->addr), "%s", addr);
		e->port = port;
	}
	e->downloaded += down;
	e->uploaded += up;
}

static void torrent_drive_peer(struct mbt_torrent *t, struct torrent_peer *tp);

enum { PIECE_STORED = 0, PIECE_BAD_HASH = 1 };
static void torrent_peer_writecb(struct mbt_conn *c, void *arg);
static void torrent_drive_all_peers(struct mbt_torrent *t);
static struct torrent_peer *find_torrent_peer(struct mbt_torrent *t, struct mbt_peer *p);
static void torrent_ratelimit_retry(struct mbt_ev_timer *timer, void *arg);
static void torrent_request_metadata(struct mbt_torrent *t, struct torrent_peer *tp);

/* Stop requesting data, and report the first fatal error once. */
struct torrent_move {
	struct mbt_storage *dst;
	struct mbt_storage_handle *h;
	struct mbt_ev_timer *timer;
	uint32_t cursor;            /* pieces below this are on dst */
	uint8_t *buf;
	char *data_dir;
	mbt_torrent_move_cb cb;
	void *arg;
};

static void move_finish(struct mbt_torrent *t, int err);

static void
torrent_fail(struct mbt_torrent *t, int err)
{
	if (t->error)
		return;
	t->error = err;
	mbt_log_warn(MBT_LOG_TORRENT, "torrent failed: %s", strerror(-err));
	webseed_set_stop(t->webseeds);
	if (t->move)
		move_finish(t, err);
	if (t->cb.on_error)
		t->cb.on_error(t, err, t->cb_arg);
}
static void bucket_reinsert(struct mbt_torrent *t, uint32_t piece);

static size_t
piece_length_for(struct mbt_torrent *t, uint32_t piece)
{
	if (piece == t->piece_count - 1) {
		uint64_t rem = t->total_length % t->piece_length;
		return rem ? (size_t)rem : (size_t)t->piece_length;
	}
	return (size_t)t->piece_length;
}

/* The file whose data starts piece, or NULL. Files with data start on piece edges. */
static int
piece_file(struct mbt_torrent *t, uint32_t piece)
{
	uint64_t start = (uint64_t)piece * t->piece_length;
	int lo = 0, hi = t->file_count;

	while (hi - lo > 1) {
		int mid = lo + (hi - lo) / 2;

		if (t->files[mid].offset <= start)
			lo = mid;
		else
			hi = mid;
	}
	while (lo > 0 && t->files[lo].length == 0 && t->files[lo].offset == start)
		lo--;
	for (; lo < t->file_count && t->files[lo].offset <= start; lo++) {
		const struct mbt_file *f = &t->files[lo];

		if (!f->pad && f->has_root && start < f->offset + f->length)
			return lo;
	}
	return -1;
}

/*
 * BEP 52: check a piece against its v2 hash. Returns 1 if it matches, 0 if
 * not, or -1 with nothing to check against.
 */
static int
piece_v2_check(struct mbt_torrent *t, uint32_t piece, const uint8_t *buf, size_t len)
{
	uint64_t start = (uint64_t)piece * t->piece_length;
	size_t per_piece = t->piece_length / MERKLE_BLOCK, n;
	const struct mbt_file *f;
	const uint8_t *want;
	uint8_t got[32];
	int i;

	if (!t->ih_v2 || (i = piece_file(t, piece)) < 0)
		return -1;
	f = &t->files[i];
	n = f->offset + f->length - start < len ? (size_t)(f->offset + f->length - start) : len;
	if (f->length <= t->piece_length) {
		want = f->pieces_root;
		if (merkle_data(buf, n, merkle_width((n + MERKLE_BLOCK - 1) / MERKLE_BLOCK), got) < 0)
			return -1;
	} else {
		if (!t->file_layer || !t->file_layer[i])
			return -1;
		want = t->file_layer[i] + (start - f->offset) / t->piece_length * 32;
		if (merkle_data(buf, n, per_piece, got) < 0)
			return -1;
	}
	return memcmp(got, want, 32) == 0;
}

/*
 * Check a piece against every hash the torrent has: v1, v2, or both. digest
 * gets the SHA-1 of the piece, for logs. A v2-only piece with no hash to check
 * against fails.
 */
static int
piece_hash_ok(struct mbt_torrent *t, uint32_t piece, const uint8_t *buf, size_t len,
              uint8_t digest[20])
{
	SHA1_CTX ctx;
	int v2;

	SHA1Init(&ctx);
	SHA1Update(&ctx, buf, len);
	SHA1Final(digest, &ctx);
	if (!t->v2_only && memcmp(digest, piece_hash(t, piece), 20) != 0)
		return 0;
	v2 = piece_v2_check(t, piece, buf, len);
	return v2 > 0 || (v2 < 0 && !t->v2_only);
}

/*
 * Take the BEP 52 piece layers of a .torrent file: a dict from a file's pieces
 * root to its piece hashes. A layer must hash to its root.
 */
int
torrent_set_piece_layers(struct mbt_torrent *t, const void *buf, size_t len)
{
	_cleanup_be_ struct mbt_be_value *be = NULL;
	size_t per_piece = t->piece_length / MERKLE_BLOCK, total = 0;
	uint8_t pad[32], got[32];
	struct mbt_be_value *e;
	uint8_t *p;

	if (!t->ih_v2 || t->file_count == 0)
		return -EINVAL;
	if (mbt_be_value_parse(buf, len, &be) <= 0 || be->type != BE_DICTIONARY)
		return -EINVAL;
	/* Files with the same data share a root, so size the copy by file. */
	for (int i = 0; i < t->file_count; i++)
		if (!t->files[i].pad && t->files[i].has_root && t->files[i].length > t->piece_length)
			total += (t->files[i].length + t->piece_length - 1) / t->piece_length * 32;
	free(t->layers);
	free(t->file_layer);
	t->layers = malloc(total ? total : 1);
	t->file_layer = calloc((size_t)t->file_count, sizeof(*t->file_layer));
	if (!t->layers || !t->file_layer)
		return -ENOMEM;
	merkle_pad(per_piece, pad);
	p = t->layers;
	for (int i = 0; i < t->file_count; i++) {
		const struct mbt_file *f = &t->files[i];
		uint64_t count = (f->length + t->piece_length - 1) / t->piece_length;

		if (f->pad || !f->has_root || f->length <= t->piece_length)
			continue;
		TAILQ_FOREACH(e, &be->listhead, next) {
			if (e->key_len != 32 || memcmp(e->key, f->pieces_root, 32) != 0)
				continue;
			if (e->type != BE_STRING || e->string.len != count * 32 ||
			    merkle_root(e->string.buf, count, merkle_width(count), pad, got) < 0 ||
			    memcmp(got, f->pieces_root, 32) != 0) {
				mbt_log_warn(MBT_LOG_TORRENT, "bad piece layer for %s", f->path);
				return -EINVAL;
			}
			memcpy(p, e->string.buf, e->string.len);
			t->file_layer[i] = p;
			p += e->string.len;
			break;
		}
	}
	return 0;
}

/*
 * Bytes of a piece to get from peers. A BEP 47 pad run at the end of the
 * piece reads as zeros, so the blocks that hold only pad are not requested.
 */
static size_t
piece_fetch_len(struct mbt_torrent *t, uint32_t piece)
{
	size_t plen = piece_length_for(t, piece);
	uint64_t start = (uint64_t)piece * t->piece_length, cut = start + plen;
	int lo = 0, hi = t->file_count;

	if (!t->has_pad)
		return plen;
	/* Find the last file that starts before the end of the piece. */
	while (hi - lo > 1) {
		int mid = lo + (hi - lo) / 2;

		if (t->files[mid].offset < cut)
			lo = mid;
		else
			hi = mid;
	}
	for (int i = lo; i >= 0 && cut > start; i--) {
		if (t->files[i].length == 0)
			continue;
		if (!t->files[i].pad)
			break;
		cut = t->files[i].offset;
	}
	if (cut <= start)
		return plen;
	cut = start + (cut - start + BLOCK_SIZE - 1) / BLOCK_SIZE * BLOCK_SIZE;
	return cut - start < plen ? (size_t)(cut - start) : plen;
}

static struct piece_info *
piece_info_find(struct mbt_torrent *t, uint32_t piece)
{
	struct piece_info *pi;
	SLIST_FOREACH(pi, &t->piece_table[piece % PIECE_TABLE_BUCKETS], table_entry)
		if (pi->piece == piece)
			return pi;
	return NULL;
}

static struct piece_info *
piece_info_alloc(struct mbt_torrent *t, uint32_t piece)
{
	struct piece_info *pi = calloc(1, sizeof(*pi));
	if (!pi) return NULL;
	pi->piece = piece;
	SLIST_INSERT_HEAD(&t->piece_table[piece % PIECE_TABLE_BUCKETS], pi, table_entry);
	return pi;
}

static void
piece_assign(struct piece_info *pi, struct torrent_peer *tp)
{
	pi->owner = tp;
	pi->last_activity = now_usec();
	SLIST_INSERT_HEAD(&tp->active_pieces, pi, owner_entry);
	tp->active_count++;
}

static void
piece_release(struct piece_info *pi)
{
	struct torrent_peer *tp = pi->owner;
	if (!tp) return;
	SLIST_REMOVE(&tp->active_pieces, pi, piece_info, owner_entry);
	tp->active_count--;
	pi->owner = NULL;
}

/* Release and free an active piece_info (removes from table and owner). */
static void
piece_info_free_one(struct mbt_torrent *t, struct piece_info *pi)
{
	uint32_t piece = pi->piece;
	if (pi->owner)
		piece_release(pi);
	SLIST_REMOVE(&t->piece_table[pi->piece % PIECE_TABLE_BUCKETS],
	             pi, piece_info, table_entry);
	free(pi->data);
	if (pi->blocks) mbt_bitmap_unref(pi->blocks);
	free(pi);

	/* A piece leaves the active table either because we verified it (the
	 * caller sets t->have then removes it from the bucket) or because its
	 * requests were abandoned (choke/timeout/hash-fail) and it must become
	 * pickable again. bucket_reinsert no-ops when we already have the piece
	 * or it is still in a bucket, so this is correct for both cases and stops
	 * a needed piece from falling out of BOTH the picker bucket and the table
	 * -- which deadlocked completion in endgame. */
	bucket_reinsert(t, piece);
}

/* --- Bucket queue helpers --- */

static void
bucket_init(struct mbt_torrent *t)
{
	int n = MAX_PEERS + 2;
	t->avail_buckets = calloc(n, sizeof(*t->avail_buckets));
	t->avail_buckets_n = n;
	if (!t->avail_buckets) return;
	for (int i = 0; i < n; i++)
		LIST_INIT(&t->avail_buckets[i]);
	for (uint32_t i = 0; i < t->piece_count; i++) {
		LIST_INSERT_HEAD(&t->avail_buckets[0], &t->piece_entries[i], bucket_entry);
		t->piece_entries[i].in_bucket = 1;
	}
}

static void
bucket_free(struct mbt_torrent *t)
{
	free(t->avail_buckets);
	t->avail_buckets = NULL;
	free(t->piece_entries);
	t->piece_entries = NULL;
}

static void
bucket_piece_inc(struct mbt_torrent *t, uint32_t piece)
{
	if (!t->avail_buckets || piece >= t->piece_count) return;
	struct piece_entry *e = &t->piece_entries[piece];
	if (e->in_bucket) LIST_REMOVE(e, bucket_entry);
	e->avail++;
	int bkt = e->avail < (uint16_t)(t->avail_buckets_n - 1) ? e->avail : t->avail_buckets_n - 1;
	if (e->in_bucket)
		LIST_INSERT_HEAD(&t->avail_buckets[bkt], e, bucket_entry);
}

static void
bucket_piece_dec(struct mbt_torrent *t, uint32_t piece)
{
	if (!t->avail_buckets || piece >= t->piece_count) return;
	struct piece_entry *e = &t->piece_entries[piece];
	if (e->avail == 0) return;
	if (e->in_bucket) LIST_REMOVE(e, bucket_entry);
	e->avail--;
	int bkt = e->avail < (uint16_t)(t->avail_buckets_n - 1) ? e->avail : t->avail_buckets_n - 1;
	if (e->in_bucket)
		LIST_INSERT_HEAD(&t->avail_buckets[bkt], e, bucket_entry);
}

static void
bucket_reinsert(struct mbt_torrent *t, uint32_t piece)
{
	if (!t->avail_buckets || piece >= t->piece_count) return;
	struct piece_entry *e = &t->piece_entries[piece];
	if (e->in_bucket) return;
	if (mbt_bitmap_isset(t->have, piece) > 0) return;
	int bkt = e->avail < (uint16_t)(t->avail_buckets_n - 1) ? e->avail : t->avail_buckets_n - 1;
	LIST_INSERT_HEAD(&t->avail_buckets[bkt], e, bucket_entry);
	e->in_bucket = 1;
}

static void
bucket_piece_complete(struct mbt_torrent *t, uint32_t piece)
{
	if (!t->avail_buckets || piece >= t->piece_count) return;
	struct piece_entry *e = &t->piece_entries[piece];
	if (!e->in_bucket) return;
	LIST_REMOVE(e, bucket_entry);
	e->in_bucket = 0;
}

static void verify_tick(struct mbt_ev_timer *timer, void *arg);
static int piece_announce(struct mbt_torrent *t, uint32_t piece);
static int seed_check(struct mbt_torrent *t, uint32_t piece, const uint8_t *buf, size_t len);
static void torrent_drive_all_peers(struct mbt_torrent *t);

/* --- BEP 52 piece layers from peers --- */

/* Known by the v2 hash: the infohash is the first 20 bytes of it. */
static int
torrent_id_is_v2(struct mbt_torrent *t)
{
	return t->ih_v2 && memcmp(t->ih->hash_sha1, t->ih_v2->hash_sha256, 20) == 0;
}

static unsigned
log2u(uint64_t v)
{
	unsigned n = 0;

	while (v > 1) {
		v >>= 1;
		n++;
	}
	return n;
}

/* A piece can be checked: v1, a file root, or a piece layer. */
static int
piece_verifiable(struct mbt_torrent *t, uint32_t piece)
{
	int i;

	if (!t->v2_only)
		return 1;
	if ((i = piece_file(t, piece)) < 0)
		return 0;
	return t->files[i].length <= t->piece_length || (t->file_layer && t->file_layer[i]);
}

static void
piece_park(struct mbt_torrent *t, uint32_t piece)
{
	if (!t->parked && mbt_bitmap_new_bits(&t->parked, t->piece_count) < 0)
		return;
	mbt_bitmap_set(t->parked, piece);
	bucket_piece_complete(t, piece);
}

static void
layers_fetch_free(struct mbt_torrent *t)
{
	for (int i = 0; t->fetch && i < t->file_count; i++) {
		if (t->fetch[i])
			free(t->fetch[i]->got);
		free(t->fetch[i]);
	}
	free(t->fetch);
	t->fetch = NULL;
	t->fetch_left = 0;
	mbt_bitmap_unrefp(&t->parked);
	t->parked = NULL;
	if (t->recheck_timer)
		mbt_ev_timer_free(t->recheck_timer);
	t->recheck_timer = NULL;
	free(t->recheck);
	free(t->recheck_buf);
	t->recheck = NULL;
	t->recheck_buf = NULL;
	t->recheck_n = t->recheck_cap = 0;
}

/* A v2-only torrent from a magnet: ask peers for each layer it lacks. */
static int
layers_fetch_start(struct mbt_torrent *t)
{
	size_t total = 0, off = 0;

	for (int i = 0; i < t->file_count; i++)
		if (t->files[i].has_root && t->files[i].length > t->piece_length &&
		    !(t->file_layer && t->file_layer[i]))
			total += (t->files[i].length + t->piece_length - 1) / t->piece_length * 32;
	if (total == 0)
		return 0;
	if (t->file_layer && t->layers)
		return 0;   /* some layers came with the .torrent file */
	free(t->layers);
	free(t->file_layer);
	t->layers = malloc(total);
	t->file_layer = calloc((size_t)t->file_count, sizeof(*t->file_layer));
	t->fetch = calloc((size_t)t->file_count, sizeof(*t->fetch));
	if (!t->layers || !t->file_layer || !t->fetch)
		return -ENOMEM;
	for (int i = 0; i < t->file_count; i++) {
		const struct mbt_file *f = &t->files[i];
		struct layer_fetch *lf;

		if (!f->has_root || f->length <= t->piece_length)
			continue;
		if ((lf = calloc(1, sizeof(*lf))) == NULL)
			return -ENOMEM;
		t->fetch[i] = lf;
		lf->count = (uint32_t)((f->length + t->piece_length - 1) / t->piece_length);
		lf->width = (uint32_t)merkle_width(lf->count);
		lf->chunk = lf->width < LAYER_CHUNK_MAX ? lf->width : LAYER_CHUNK_MAX;
		lf->nchunks = lf->width / lf->chunk;
		lf->buf = t->layers + off;
		off += (size_t)lf->count * 32;
		if ((lf->got = calloc(lf->nchunks, 1)) == NULL)
			return -ENOMEM;
		t->fetch_left++;
	}
	mbt_log_info(MBT_LOG_TORRENT, "fetching %d piece layers from peers", t->fetch_left);
	return 0;
}

int
torrent_fetch_layers(struct mbt_torrent *t)
{
	return t->v2_only ? layers_fetch_start(t) : 0;
}

/* Send the missing chunks of each unasked layer to tp. */
static void
layers_request(struct mbt_torrent *t, struct torrent_peer *tp)
{
	uint32_t base = log2u(t->piece_length / MERKLE_BLOCK);

	for (int i = 0; i < t->file_count; i++) {
		struct layer_fetch *lf = t->fetch ? t->fetch[i] : NULL;

		if (!lf || lf->peer || lf->ngot == lf->nchunks)
			continue;
		for (uint32_t c = 0; c < lf->nchunks; c++) {
			struct mbt_hash_req req = {
				.base = base,
				.index = c * lf->chunk,
				.length = lf->chunk,
				.proof = log2u(lf->width) - 1,
			};

			if (lf->got[c])
				continue;
			memcpy(req.root, t->files[i].pieces_root, 32);
			if (mbt_peer_send_hash_request(tp->peer, &req) < 0)
				return;
			lf->peer = tp;
		}
	}
}

static void
layers_peer_gone(struct mbt_torrent *t, struct torrent_peer *tp)
{
	for (int i = 0; t->fetch && i < t->file_count; i++)
		if (t->fetch[i] && t->fetch[i]->peer == tp)
			t->fetch[i]->peer = NULL;
}

static int
layer_file(struct mbt_torrent *t, const uint8_t root[32])
{
	for (int i = 0; i < t->file_count; i++)
		if (t->files[i].has_root && memcmp(t->files[i].pieces_root, root, 32) == 0)
			return i;
	return -1;
}

/* The node at level k (0 is the piece layer) and index idx of a file's tree. */
static int
layer_node(struct mbt_torrent *t, const uint8_t *layer, uint32_t count, unsigned k,
           uint64_t idx, const uint8_t pad[32], uint8_t out[32])
{
	uint64_t start = idx << k;

	if (start >= count) {
		memcpy(out, pad, 32);
		for (unsigned i = 0; i < k; i++) {
			SHA2_CTX c;

			SHA256Init(&c);
			SHA256Update(&c, out, 32);
			SHA256Update(&c, out, 32);
			SHA256Final(out, &c);
		}
		return 0;
	}
	(void)t;
	return merkle_root(layer + start * 32, count - start < (1ULL << k) ? count - start : (1ULL << k),
	                   (size_t)1 << k, pad, out);
}

/* BEP 52: answer from a piece layer we hold; reject anything else. */
static void
on_hash_request(struct mbt_peer *p, const struct mbt_hash_req *req, void *arg)
{
	struct mbt_torrent *t = arg;
	uint32_t per_piece = t->piece_length / MERKLE_BLOCK, count, width;
	unsigned h, levels, nu;
	uint8_t pad[32], *out;
	int i = layer_file(t, req->root);

	if (i < 0 || !t->file_layer || !t->file_layer[i] || req->base != log2u(per_piece) ||
	    req->length < 2 || req->length > LAYER_CHUNK_MAX ||
	    (req->length & (req->length - 1)) != 0 || req->index % req->length != 0)
		goto reject;
	count = (uint32_t)((t->files[i].length + t->piece_length - 1) / t->piece_length);
	width = (uint32_t)merkle_width(count);
	if (req->length > width || req->index >= width)
		goto reject;
	h = log2u(req->length);
	levels = log2u(width);
	nu = req->proof + 1 > h ? req->proof + 1 - h : 0;
	if (nu > levels - h)
		nu = levels - h;
	if ((out = malloc(((size_t)req->length + nu) * 32)) == NULL)
		goto reject;
	merkle_pad(per_piece, pad);
	for (uint32_t j = 0; j < req->length; j++) {
		uint64_t n = (uint64_t)req->index + j;

		memcpy(out + (size_t)j * 32, n < count ? t->file_layer[i] + n * 32 : pad, 32);
	}
	for (unsigned k = 0; k < nu; k++) {
		uint64_t sib = ((uint64_t)req->index >> (h + k)) ^ 1;

		if (layer_node(t, t->file_layer[i], count, h + k, sib, pad,
		               out + ((size_t)req->length + k) * 32) < 0) {
			free(out);
			goto reject;
		}
	}
	mbt_peer_send_hashes(p, req, out, req->length + nu);
	free(out);
	return;
reject:
	mbt_peer_send_hash_reject(p, req);
}

/*
 * Read the queued pieces in 10 ms slices. A piece that matches its hash is
 * had; any other goes back to the picker.
 */
static void
recheck_tick(struct mbt_ev_timer *timer, void *arg)
{
	struct mbt_torrent *t = arg;
	struct timespec t0, now;

	(void)timer;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	while (t->recheck_n > 0) {
		struct recheck_range *r = &t->recheck[0];
		uint32_t p = r->next++;
		size_t plen = piece_length_for(t, p);
		uint8_t digest[20];

		if (r->next >= r->end)
			memmove(t->recheck, t->recheck + 1, --t->recheck_n * sizeof(*t->recheck));
		if (mbt_bitmap_isset(t->have, p) > 0 || piece_info_find(t, p))
			continue;
		if (t->storage->ops->read_piece(t->storage_h, p, t->recheck_buf, plen) >= 0 &&
		    piece_hash_ok(t, p, t->recheck_buf, plen, digest)) {
			mbt_bitmap_set(t->have, p);
			t->have_count++;
			bucket_piece_complete(t, p);
			if (piece_announce(t, p))
				return;
		} else {
			bucket_reinsert(t, p);
		}
		clock_gettime(CLOCK_MONOTONIC, &now);
		if ((now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000 >= 10)
			break;
	}
	if (t->recheck_n > 0)
		mbt_ev_timer_mod(t->recheck_timer, 1000);
	else
		torrent_drive_all_peers(t);
}

/* Queue pieces [first, end) for recheck_tick. Returns <0 if it cannot. */
static int
recheck_add(struct mbt_torrent *t, uint32_t first, uint32_t end)
{
	if (!t->storage_h || !t->storage->ops->read_piece)
		return -ENOTSUP;
	if (!t->recheck_buf && (t->recheck_buf = malloc(t->piece_length)) == NULL)
		return -ENOMEM;
	if (t->recheck_n == t->recheck_cap) {
		int cap = t->recheck_cap ? t->recheck_cap * 2 : 4;
		struct recheck_range *nr = realloc(t->recheck, (size_t)cap * sizeof(*nr));

		if (!nr)
			return -ENOMEM;
		t->recheck = nr;
		t->recheck_cap = cap;
	}
	t->recheck[t->recheck_n++] = (struct recheck_range){first, end};
	if (!t->recheck_timer)
		return mbt_ev_timer_new(t->ev, &t->recheck_timer, 0, recheck_tick, t);
	mbt_ev_timer_mod(t->recheck_timer, 0);
	return 0;
}

static void
layers_done(struct mbt_torrent *t, int i)
{
	struct layer_fetch *lf = t->fetch[i];
	uint64_t first = t->files[i].offset / t->piece_length;

	t->file_layer[i] = lf->buf;
	lf->peer = NULL;
	t->fetch_left--;
	mbt_log_info(MBT_LOG_TORRENT, "piece layer of %s: %u hashes", t->files[i].path, lf->count);
	/* The data can be on disk already: read it again before asking peers. */
	if (recheck_add(t, (uint32_t)first, (uint32_t)(first + lf->count)) < 0) {
		for (uint32_t j = 0; j < lf->count; j++)
			if (t->parked && mbt_bitmap_isset(t->parked, first + j) > 0)
				bucket_reinsert(t, (uint32_t)(first + j));
	}
	torrent_webseed_drive(t);
}

/* Check a chunk of a layer against the file root, with the uncle hashes. */
static void
on_hashes(struct mbt_peer *p, const struct mbt_hash_req *req, const uint8_t *hashes,
          size_t n, void *arg)
{
	struct mbt_torrent *t = arg;
	struct torrent_peer *tp = find_torrent_peer(t, p);
	int i = layer_file(t, req->root);
	struct layer_fetch *lf = i >= 0 && t->fetch ? t->fetch[i] : NULL;
	uint8_t node[32];
	uint64_t pos;
	uint32_t c;

	if (!lf || lf->ngot == lf->nchunks || req->length != lf->chunk ||
	    req->index % lf->chunk != 0 || (c = req->index / lf->chunk) >= lf->nchunks ||
	    lf->got[c])
		return;
	if (n != lf->chunk + log2u(lf->width) - log2u(lf->chunk) ||
	    merkle_root(hashes, lf->chunk, lf->chunk, hashes, node) < 0)
		goto bad;
	pos = req->index / lf->chunk;
	for (size_t u = lf->chunk; u < n; u++, pos >>= 1) {
		SHA2_CTX ctx;

		SHA256Init(&ctx);
		SHA256Update(&ctx, pos & 1 ? hashes + u * 32 : node, 32);
		SHA256Update(&ctx, pos & 1 ? node : hashes + u * 32, 32);
		SHA256Final(node, &ctx);
	}
	if (memcmp(node, t->files[i].pieces_root, 32) != 0)
		goto bad;
	memcpy(lf->buf + (size_t)req->index * 32, hashes,
	       (size_t)(req->index + lf->chunk <= lf->count ? lf->chunk : lf->count - req->index) * 32);
	lf->got[c] = 1;
	if (++lf->ngot == lf->nchunks) {
		layers_done(t, i);
		torrent_drive_all_peers(t);
	}
	return;
bad:
	mbt_log_debug(MBT_LOG_TORRENT, "%s:%hu: bad hashes for %s", mbt_peer_addr(p),
	              mbt_peer_conn_port(p), t->files[i].path);
	if (tp)
		tp->failures += 3;
	lf->peer = NULL;
}

static void
on_hash_reject(struct mbt_peer *p, const struct mbt_hash_req *req, void *arg)
{
	struct mbt_torrent *t = arg;
	int i = layer_file(t, req->root);

	(void)p;
	if (i >= 0 && t->fetch && t->fetch[i])
		t->fetch[i]->peer = NULL;
}

static void
verify_complete(struct mbt_torrent *t)
{
	mbt_ev_timer_free(t->verify_timer);
	t->verify_timer = NULL;
	free(t->verify_buf);
	t->verify_buf = NULL;
	t->verifying = 0;

	if (t->cb.on_verify_complete)
		t->cb.on_verify_complete(t, t->cb_arg);

	webseed_set_kick(t->webseeds);
	if (t->no_download && t->have_count < t->piece_count)
		mbt_log_warn(MBT_LOG_TORRENT, "read-only storage: %u of %u pieces failed verify",
		             t->piece_count - t->have_count, t->piece_count);
	if (t->have_count > 0) {
		mbt_log_info(MBT_LOG_TORRENT, "resumed %u/%u pieces",
		             t->have_count, t->piece_count);
		struct torrent_peer *tp;
		TAILQ_FOREACH(tp, &t->peers, entry) {
			if (tp->failures >= 10 || !tp->peer) continue;
			for (uint32_t i = 0; i < t->piece_count; i++)
				if (mbt_bitmap_isset(t->have, i) > 0)
					mbt_peer_send_have(tp->peer, i);
		}
	}
	if (t->have_count == t->piece_count) {
		mbt_log_info(MBT_LOG_TORRENT, "all pieces verified, nothing to download");
		struct torrent_peer *np;
		TAILQ_FOREACH(np, &t->peers, entry)
			if (np->peer && np->failures < 10)
				mbt_peer_send_interested(np->peer, 0);
		bucket_free(t);
		if (t->cb.on_complete)
			t->cb.on_complete(t, t->cb_arg);
	} else {
		/* Drive connected peers now that we know what we have */
		struct torrent_peer *tp;
		TAILQ_FOREACH(tp, &t->peers, entry)
			if (!mbt_peer_choked(tp->peer))
				torrent_drive_peer(t, tp);
	}
}

static void
verify_tick(struct mbt_ev_timer *timer, void *arg)
{
	struct mbt_torrent *t = arg;
	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);

	while (t->verify_cursor < t->piece_count) {
		uint32_t i = t->verify_cursor++;
		size_t plen = piece_length_for(t, i);

		int rv = t->storage->ops->read_piece(t->storage_h, i, t->verify_buf, plen);
		if (rv >= 0) {
			uint8_t digest[20];
			int have = piece_hash_ok(t, i, t->verify_buf, plen, digest);
			if (have && mbt_bitmap_isset(t->have, i) <= 0) {
				mbt_bitmap_set(t->have, i);
				t->have_count++;
				bucket_piece_complete(t, i);
			}
			if (t->cb.on_verify_progress)
				t->cb.on_verify_progress(t, i, have, t->cb_arg);
		}

		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		long elapsed_ms = (now.tv_sec - t0.tv_sec) * 1000 +
		                  (now.tv_nsec - t0.tv_nsec) / 1000000;
		if (elapsed_ms >= 10)
			break;
	}

	if (t->verify_cursor < t->piece_count)
		mbt_ev_timer_mod(t->verify_timer, 1000);
	else
		verify_complete(t);
}

static void
torrent_gone_free(struct mbt_torrent *t)
{
	struct torrent_peer *tp;

	while ((tp = TAILQ_FIRST(&t->gone)) != NULL) {
		TAILQ_REMOVE(&t->gone, tp, gone_entry);
		if (tp->peer)
			mbt_peer_free(tp->peer);
		while (!TAILQ_EMPTY(&tp->pending_sends)) {
			struct pending_req *pr = TAILQ_FIRST(&tp->pending_sends);
			TAILQ_REMOVE(&tp->pending_sends, pr, entry);
			free(pr);
		}
		free(tp);
	}
}

static void
torrent_deferred_peer_free(struct mbt_ev_timer *timer, void *v)
{
	struct mbt_torrent *t = v;

	mbt_ev_timer_free(timer);
	t->gone_timer = NULL;
	torrent_gone_free(t);
}

static uint64_t
now_usec(void)
{
#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
	return fuzz_now;
#else
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
#endif
}

static time_t
now_sec(void)
{
	return (time_t)(now_usec() / 1000000);
}

/* --- Request timeout --- */

static void
torrent_timeout_cb(struct mbt_ev_timer *timer, void *v)
{
	struct mbt_torrent *t = v;
	uint64_t now = now_usec();
	uint64_t deadline = (uint64_t)t->timers.request_timeout_ms * 1000;
	int reset_count = 0;

	if (t->piece_count == 0) {
		/* Metadata phase (MBT_TORRENT_INIT): we don't have the info dict yet.
		 * Re-request the still-missing ut_metadata pieces (windowed) from a
		 * metadata-capable peer; peers cap outstanding requests so this
		 * periodic re-drive is what completes the fetch.
		 *
		 * If metadata has made no progress for snub_timeout, the source is
		 * wedged: drop metadata-capable peers (penalize so they aren't
		 * immediately re-dialed) so the maintainer can try a different source. */
		if (t->metadata_len > 0 && t->metadata_have < t->metadata_len) {
			uint64_t stall = (uint64_t)t->timers.snub_timeout_ms * 1000;
			int stalled = t->metadata_last_progress &&
			              now - t->metadata_last_progress >= stall;
			struct mbt_peer *drop[16]; int ndrop = 0;
			struct torrent_peer *mtp;
			int driven = 0;
			TAILQ_FOREACH(mtp, &t->peers, entry) {
				if (!mtp->peer || mtp->failures >= 10) continue;
				if (mbt_peer_metadata_size(mtp->peer) == 0) continue;
				if (stalled && ndrop < 16) {
					mbt_log_debug(MBT_LOG_TORRENT,
					    "%s:%hu: dropping metadata peer (no progress for %d ms)",
					    mbt_peer_addr(mtp->peer), mbt_peer_conn_port(mtp->peer),
					    t->timers.snub_timeout_ms);
					mtp->failures += 5;
					drop[ndrop++] = mtp->peer;
				} else if (!driven) {
					torrent_request_metadata(t, mtp);
					driven = 1;
				}
			}
			for (int i = 0; i < ndrop; i++)
				mbt_peer_disconnect(drop[i]);
			/* reset the progress clock so a freshly-dialed source gets a full
			 * window before we judge it */
			if (stalled)
				t->metadata_last_progress = now;
		}
		goto reschedule;
	}

	for (int _b = 0; _b < PIECE_TABLE_BUCKETS; _b++) {
		struct piece_info *pi, *_npi;
		SLIST_FOREACH_SAFE(pi, &t->piece_table[_b], table_entry, _npi) {

		/* Reset if: owner is gone/penalized/choked, or timed out */
		int stale = 0;
		if (!pi->owner || !pi->owner->peer || pi->owner->failures >= 10)
			stale = 1;
		else if (mbt_peer_choked(pi->owner->peer))
			stale = 1;
		else if (pi->last_activity && now - pi->last_activity >= deadline)
			stale = 1;

		if (!stale)
			continue;

		/* Timed out — just reset the piece, don't blame the peer.
		 * Timeouts happen naturally during choke/unchoke rotation.
		 * Only hash mismatches should lead to banning. */
		piece_info_free_one(t, pi);
		reset_count++;
		} /* SLIST_FOREACH_SAFE */
	} /* bucket loop */

	/* Drive all unchoked peers if we freed up pieces */
	if (reset_count > 0) {
		struct torrent_peer *tp;
		TAILQ_FOREACH(tp, &t->peers, entry) {
			if (tp->failures < 10 && !mbt_peer_choked(tp->peer))
				torrent_drive_peer(t, tp);
		}
	}

	/* Anti-snubbing: mark peers with no data received for snub_timeout */
	{
		time_t now_t = now_sec();
		struct torrent_peer *tp;

		/* Recovery: un-snub peers past the retry cooldown that are currently
		 * unchoked, and re-drive them so requests flow again. Without this a
		 * snubbed peer is never requested from, so the on-arrival un-snub can
		 * never fire and the peer stays dead -- catastrophic when it is the
		 * only seed. */
		TAILQ_FOREACH(tp, &t->peers, entry) {
			if (tp->snubbed && tp->peer && tp->failures < 10 &&
			    !mbt_peer_choked(tp->peer) &&
			    now_t - tp->snubbed_at >= SNUB_RETRY_COOLDOWN) {
				tp->snubbed = 0;
				mbt_log_debug(MBT_LOG_TORRENT, "%s:%hu: snub retry (cooldown elapsed)",
				              mbt_peer_addr(tp->peer), mbt_peer_conn_port(tp->peer));
				if (tp->outstanding == 0)
					torrent_drive_peer(t, tp);
			}
		}

		/* First pass: identify idle 0% peers to drop (disconnect after loop
		 * to avoid SLIST corruption from synchronous on_error removal) */
		struct mbt_peer *idle_drop[16];
		int idle_drop_n = 0;
		TAILQ_FOREACH(tp, &t->peers, entry) {
			if (tp->failures >= 10 || tp->snubbed || !tp->peer)
				continue;
			struct mbt_bitmap *idle_bf = mbt_peer_bitfield(tp->peer);
			time_t last_exchange = tp->last_sent > tp->last_recv ? tp->last_sent : tp->last_recv;
			if (tp->outstanding == 0 &&
			    (!idle_bf || mbt_bitmap_count(idle_bf) == 0) &&
			    (int64_t)(now_t - last_exchange) * 1000 >= t->timers.snub_timeout_ms &&
			    idle_drop_n < 16) {
				mbt_log_debug(MBT_LOG_TORRENT, "%s:%hu: disconnecting idle 0%% peer",
				              mbt_peer_addr(tp->peer), mbt_peer_conn_port(tp->peer));
				idle_drop[idle_drop_n++] = tp->peer;
			}
		}
		for (int i = 0; i < idle_drop_n; i++)
			mbt_peer_disconnect(idle_drop[i]);

		TAILQ_FOREACH(tp, &t->peers, entry) {
			if (tp->failures >= 10 || tp->snubbed || !tp->peer)
				continue;
			/* Snub = a peer that has unchoked us and has our requests
			 * outstanding but has gone quiet. A peer that is *choking* us is
			 * not snubbing -- it's just not our turn -- so don't snub on
			 * choke alone (that used to mark a briefly-choking peer dead with
			 * no way back, since un-snub only happens on piece arrival but
			 * snubbed peers are never re-requested). */
			if (tp->outstanding > 0 && !mbt_peer_choked(tp->peer) &&
			    (int64_t)(now_t - tp->last_recv) * 1000 >= t->timers.snub_timeout_ms) {
				tp->snubbed = 1;
				tp->snubbed_at = now_t;
				mbt_log_debug(MBT_LOG_TORRENT, "%s:%hu: snubbed (no response, no data for %d ms)",
				              mbt_peer_addr(tp->peer), mbt_peer_conn_port(tp->peer),
				              t->timers.snub_timeout_ms);
				/* Cancel outstanding requests and release owned pieces */
				{
					struct piece_info *spi, *snpi;
					SLIST_FOREACH_SAFE(spi, &tp->active_pieces, owner_entry, snpi) {
						size_t plen = piece_length_for(t, spi->piece);
						size_t end = MIN(spi->requested, plen);

						for (size_t off = spi->received; off < end; off += BLOCK_SIZE)
							mbt_peer_send_cancel(tp->peer, spi->piece, off,
							                     MIN(BLOCK_SIZE, end - off));
						if (spi->requested >= piece_fetch_len(t, spi->piece) &&
						    !mbt_torrent_has_piece(t, spi->piece))
							bucket_reinsert(t, spi->piece);
						spi->requested = spi->received;
						piece_release(spi);
					}
				}
				tp->outstanding = 0;
				tp->reqq_window = PIPELINE_INIT;
				/* Drive only idle peers to pick up released pieces.
				 * Driving peers with outstanding requests causes picker -1
				 * with outstanding==0 mid-loop, falsely triggering endgame. */
				struct torrent_peer *rtp;
				TAILQ_FOREACH(rtp, &t->peers, entry) {
					if (rtp != tp && rtp->peer && rtp->failures < 10 &&
					    !mbt_peer_choked(rtp->peer) && !rtp->snubbed &&
					    rtp->outstanding == 0)
						torrent_drive_peer(t, rtp);
				}
			}
		}
	}

	/* In endgame, re-drive idle unchoked peers every tick so duplicate
	 * requests keep going out even when no piece completions trigger it. */
	if (t->endgame && t->have_count < t->piece_count) {
		struct torrent_peer *tp;
		TAILQ_FOREACH(tp, &t->peers, entry) {
			if (tp->failures < 10 && tp->peer &&
			    !mbt_peer_choked(tp->peer) && !tp->snubbed &&
			    tp->outstanding == 0)
				torrent_drive_peer(t, tp);
		}
	}

reschedule:
	mbt_ev_timer_mod(timer, t->timers.request_timeout_ms > 0
	    ? (uint64_t)t->timers.request_timeout_ms * 1000ULL
	    : 5 * 1000000ULL);
}

/* --- Peer callbacks --- */

static struct torrent_peer *
find_torrent_peer(struct mbt_torrent *t, struct mbt_peer *p)
{
	(void)t;
	return mbt_peer_user(p);
}

/* --- PEX send (BEP 11) — broadcast connected peers every 60s --- */

static void
torrent_pex_cb(struct mbt_ev_timer *timer, void *v)
{
	struct mbt_torrent *t = v;

	if (t->is_private) goto done; /* BEP 27: no PEX for private torrents */

	/* Build compact IPv4 "added" list from all connected peers */
	uint8_t added[50 * 6]; /* max 50 peers per BEP 11 */
	uint8_t added_f[50];   /* BEP 11 per-peer flags, parallel to added */
	int count = 0;
	struct torrent_peer *tp;
	for (tp = TAILQ_FIRST(&t->peers); tp && count < 50; tp = TAILQ_NEXT(tp, entry)) {
		if (!tp->peer) continue;
		const char *addr = mbt_peer_addr(tp->peer);
		uint16_t port = mbt_peer_port(tp->peer);
		struct in_addr in;
		if (port == 0) continue; /* listen port unknown: not dialable */
		if (inet_pton(AF_INET, addr, &in) <= 0) continue;
		memcpy(added + count * 6, &in, 4);
		uint16_t nport = htons(port);
		memcpy(added + count * 6 + 4, &nport, 2);
		uint8_t f = 0;
		if (strcmp(mbt_peer_transport_name(tp->peer), "utp") == 0)
			f |= MBT_PEX_UTP;
		if (mbt_peer_supports_holepunch(tp->peer))
			f |= MBT_PEX_HOLEPUNCH;
		added_f[count] = f;
		count++;
	}

	if (count == 0) goto done;

	/* Build bencoded PEX message: d5:added<compact>7:added.f<flags>e */
	struct mbt_be_value *msg = NULL;
	mbt_be_dict_new(&msg);
	mbt_be_dict_append_string(msg, "added", added, count * 6);
	mbt_be_dict_append_string(msg, "added.f", added_f, count);

	unsigned char *enc; size_t enc_len;
	if (mbt_be_value_encode(msg, &enc, &enc_len) < 0) {
		mbt_be_unref(msg);
		goto done;
	}
	mbt_be_unref(msg);

	/* Send to all peers that support ut_pex (ext id 4 = our local id) */
	unsigned char *pex_msg = malloc(2 + enc_len);
	if (!pex_msg) { free(enc); goto done; }
	pex_msg[0] = 20;
	pex_msg[1] = 4; /* remote's ut_pex id — but we need THEIR id, not ours */

	/* Actually: we need each peer's ut_pex_id. Use mbt_peer_send_msg with the
	 * extension header. For simplicity, build per-peer: */
	free(pex_msg);

	TAILQ_FOREACH(tp, &t->peers, entry) {
		if (!tp->peer) continue;
		uint8_t remote_pex_id = mbt_peer_ut_pex_id(tp->peer);
		if (!remote_pex_id) continue;
		unsigned char hdr[2] = { BT_EXTENSION, remote_pex_id };
		size_t total = 2 + enc_len;
		unsigned char *buf = malloc(total);
		if (!buf) continue;
		memcpy(buf, hdr, 2);
		memcpy(buf + 2, enc, enc_len);
		mbt_peer_send_msg(tp->peer, buf, total);
		free(buf);
	}
	free(enc);

done:
	mbt_ev_timer_mod(timer, (uint64_t)t->timers.pex_interval_ms * 1000ULL);
}

/* --- Choking algorithm (BEP 3) --- */

#define UNCHOKE_SLOTS 4

static void
torrent_choke_cb(struct mbt_ev_timer *timer, void *v)
{
	struct mbt_torrent *t = v;
	t->choke_round++;

	/* Count interested peers */
	struct torrent_peer *tp;
	struct torrent_peer *ranked[128];
	int n = 0;
	for (tp = TAILQ_FIRST(&t->peers); tp && n < 128 && !t->no_upload; tp = TAILQ_NEXT(tp, entry))
		if (tp->peer && tp->peer_interested)
			ranked[n++] = tp;

	/*
	 * Rank unchoke candidates. bep 3: while downloading, reward peers that
	 * upload to us (bytes_from); once we have the complete file we have no
	 * download rate, so rank by how much we upload to them (bytes_to)
	 * instead. without this a seed sees bytes_from==0 for everyone, the sort
	 * is a no-op, and it chokes needy leechers arbitrarily -- starving the
	 * stragglers that still need its pieces.
	 */
	int complete = (t->have_count == t->piece_count);
	for (int i = 0; i < n - 1; i++)
		for (int j = i + 1; j < n; j++) {
			uint64_t kj = complete ? ranked[j]->bytes_to : ranked[j]->bytes_from;
			uint64_t ki = complete ? ranked[i]->bytes_to : ranked[i]->bytes_from;
			if (kj > ki) {
				struct torrent_peer *tmp = ranked[i];
				ranked[i] = ranked[j]; ranked[j] = tmp;
			}
		}

	/* Optimistic unchoke (bep 3): one peer unchoked regardless of rank,
	 * rotating every 3rd round (~30s). It MUST be chosen at random among the
	 * interested peers outside the top slots -- a fixed rank position would
	 * permanently starve every lower-ranked peer (the bug this replaces). */
	int opt_idx = -1;
	if (n > UNCHOKE_SLOTS && (t->choke_round % 3 == 0))
		opt_idx = UNCHOKE_SLOTS + (int)arc4random_uniform((uint32_t)(n - UNCHOKE_SLOTS));

	/* Unchoke top UNCHOKE_SLOTS plus the optimistic pick */
	for (int i = 0; i < n; i++) {
		int should_unchoke = (i < UNCHOKE_SLOTS) || (i == opt_idx);

		if (should_unchoke && ranked[i]->am_choking) {
			mbt_peer_send_choke(ranked[i]->peer, 0);
			ranked[i]->am_choking = 0;
		} else if (!should_unchoke && !ranked[i]->am_choking) {
			mbt_peer_send_choke(ranked[i]->peer, 1);
			ranked[i]->am_choking = 1;
		}
	}

	/* Reset counters for next interval */
	int kept_seeds = 0;
	TAILQ_FOREACH(tp, &t->peers, entry) {
		tp->bytes_from = 0;
		tp->bytes_to = 0;
		/* Decay failures every 3rd round (30s) */
		if (t->choke_round % 3 == 0 && tp->failures > 0)
			tp->failures--;
		/* Choke peers not interested in us */
		if (tp->peer && tp->failures < 10 && !tp->peer_interested && !tp->am_choking) {
			mbt_peer_send_choke(tp->peer, 1);
			tp->am_choking = 1;
		}
		/* Seed-to-seed: we are a complete seed and they want nothing from us
		 * (a peer that is itself a seed never becomes interested). Such links
		 * carry no piece data -- only PEX/keepalive -- so keeping a few is
		 * nearly free and helps peer-discovery gossip stay connected across
		 * the seed subgraph. Keep up to KEEP_SEEDS of them and shed the rest
		 * so we don't hold connections without bound.
		 *
		 * Guard piece_count>0: with no metadata yet both counts are 0, and
		 * 0==0 would wrongly flag us as a seed and drop peers that are merely
		 * still handshaking (or from whom we still need metadata). */
		if (tp->peer && tp->failures < 10 && !tp->peer_interested &&
		    t->piece_count > 0 && t->have_count == t->piece_count) {
			if (kept_seeds < KEEP_SEEDS) {
				kept_seeds++;
			} else {
				mbt_peer_disconnect(tp->peer);
				tp->failures += 5;
			}
		}
	}

	mbt_ev_timer_mod(timer, (uint64_t)t->timers.choke_interval_ms * 1000ULL);
}

#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
void
torrent_fuzz_tick(struct mbt_torrent *t, unsigned sec)
{
	fuzz_now += (uint64_t)sec * 1000000;
	torrent_timeout_cb(t->timeout_timer, t);
	torrent_choke_cb(t->choke_timer, t);
	torrent_pex_cb(t->pex_timer, t);
}
#endif

/*
 * Duplicate connections to one peer id. These are normal with BEP 55, where
 * both sides dial at once and each may end up with an outgoing and an
 * incoming connection. Both ends must keep the same one, or each drops a
 * different one and no connection survives, so the rule is symmetric: keep
 * the connection initiated by the peer with the lower peer id. Two
 * connections with the same initiator are a plain duplicate; keep the old.
 *
 * Returns 1 to keep the new connection (the old one, if any, has been
 * disconnected), 0 to drop the new one. `self` is the new connection's peer
 * if it is already in the list, else NULL.
 */
int
mbt_torrent_resolve_duplicate(struct mbt_torrent *t, struct mbt_peer *self,
                              const uint8_t their_id[20], int new_outgoing)
{
	const uint8_t *our_id = t->peer_id;
	struct torrent_peer *tp;

	TAILQ_FOREACH(tp, &t->peers, entry) {
		struct mbt_peer *ep = tp->peer;
		if (!ep || ep == self)
			continue;
		enum mbt_peer_state st = mbt_peer_state(ep);
		if (st == MBT_PEER_CONNECTING || st == MBT_PEER_HANDSHAKE ||
		    st == MBT_PEER_CLOSED)
			continue; /* peer id not known yet, or gone */
		if (!mbt_peer_id_eq(mbt_peer_id(ep), their_id))
			continue;

		int old_outgoing = mbt_peer_source(ep) != MBT_SOURCE_INCOMING;
		if (old_outgoing == new_outgoing)
			return 0;
		/* The outgoing connection was initiated by us, the incoming
		 * one by them; keep the one whose initiator id is lower. */
		int we_lower = memcmp(our_id, their_id, 20) < 0;
		int keep_new = new_outgoing ? we_lower : !we_lower;
		mbt_log_debug(MBT_LOG_TORRENT, "%s: duplicate connection, keeping the %s one",
		              mbt_peer_addr(ep), keep_new == new_outgoing ? "outgoing" : "incoming");
		if (!keep_new)
			return 0;
		mbt_peer_disconnect(ep);
		return 1;
	}
	return 1;
}

static void
on_active(struct mbt_peer *p, void *arg)
{
	struct mbt_torrent *t = arg;
	struct torrent_peer *tp = find_torrent_peer(t, p);
	if (!tp) return;

	/* BEP 10 "yourip": the peer tells us our address as it sees it. */
	if (t->session && mbt_peer_yourip(p))
		mbt_session_note_yourip(t->session, mbt_peer_yourip(p), mbt_peer_addr(p));

	/* Outgoing connections learn the peer id only now. */
	if (!mbt_torrent_resolve_duplicate(t, p, mbt_peer_id(p),
	        mbt_peer_source(p) != MBT_SOURCE_INCOMING)) {
		mbt_peer_disconnect(p);
		return;
	}

	mbt_log_debug(MBT_LOG_TORRENT, "%s:%hu: active (fast=%d ext=%d piece_count=%u)",
	              mbt_peer_addr(p), mbt_peer_conn_port(p),
	              !!(mbt_peer_flags(p) & MBT_PEER_FLAG_FAST),
	              !!(mbt_peer_flags(p) & MBT_PEER_FLAG_EXTENSION),
	              t->piece_count);

	/* Send bitfield if we have pieces */
	if (t->have && mbt_bitmap_count(t->have) > 0)
		mbt_peer_send_bitfield(p, t->have);

	/* Start unchoked — the choke timer will regulate later */
	struct torrent_peer *tp2 = find_torrent_peer(t, p);
	if (!t->no_upload) {
		if (tp2) tp2->am_choking = 0;
		mbt_peer_send_choke(p, 0);
	}

	/* Express interest only if we need pieces (skip if no metadata yet) */
	if (t->piece_count > 0)
		mbt_peer_send_interested(p, !t->no_download && t->have_count < t->piece_count);

	/* BEP 5: advertise our DHT port if DHT is active */
	if (t->session && (mbt_peer_flags(p) & MBT_PEER_FLAG_DHT)) {
		uint16_t dht_port = mbt_session_dht_port(t->session);
		if (dht_port)
			mbt_peer_send_port(p, dht_port);
	}

	/* If we need metadata, request it */
	if (mbt_peer_metadata_size(p) > 0 && mbt_peer_metadata_size(p) <= METADATA_MAX &&
	    t->piece_count == 0) {
		if (!t->metadata) {
			t->metadata = calloc(1, mbt_peer_metadata_size(p));
			if (!t->metadata)
				return;
			t->metadata_len = mbt_peer_metadata_size(p);
			t->metadata_pieces = (t->metadata_len + METADATA_BLOCK_SIZE - 1) / METADATA_BLOCK_SIZE;
			mbt_bitmap_new_bits(&t->metadata_recv, t->metadata_pieces);
			t->metadata_last_progress = now_usec(); /* start the stall clock */
		}
		torrent_request_metadata(t, tp);
	}
}

static void
on_choke(struct mbt_peer *p, int choked, void *arg)
{
	struct mbt_torrent *t = arg;
	struct torrent_peer *tp = find_torrent_peer(t, p);
	if (!tp) return;
	struct torrent_peer *op;

	struct mbt_bitmap *pb = mbt_peer_bitfield(p);
	mbt_log_debug(MBT_LOG_TORRENT, "%s:%hu: %s (peer has %zu/%u pieces)",
	              mbt_peer_addr(p), mbt_peer_conn_port(p),
	              choked ? "choked us" : "unchoked us",
	              pb ? mbt_bitmap_count(pb) : 0, t->piece_count);

	if (!choked && t->piece_count > 0)
		torrent_drive_peer(t, tp);

	/* When choked, release pieces owned by this peer so others can take them */
	if (choked && t->piece_count > 0) {
		struct piece_info *cpi, *cnpi;
		SLIST_FOREACH_SAFE(cpi, &tp->active_pieces, owner_entry, cnpi)
			piece_info_free_one(t, cpi);
		tp->outstanding = 0;
		/* Drive other unchoked peers to pick up freed pieces */
		TAILQ_FOREACH(op, &t->peers, entry)
			if (op != tp && !mbt_peer_choked(op->peer))
				torrent_drive_peer(t, op);
	}
}

static void
on_have(struct mbt_peer *p, uint32_t piece, void *arg)
{
	struct mbt_torrent *t = arg;
	struct torrent_peer *tp = find_torrent_peer(t, p);
	if (!tp) return;

	bucket_piece_inc(t, piece);

	/* Become interested if peer has a piece we need */
	if (t->have && mbt_bitmap_isset(t->have, piece) <= 0 &&
	    !t->no_download && !mbt_peer_interested(p))
		mbt_peer_send_interested(p, 1);

	/* If we're unchoked and need this piece, maybe request it */
	if (!mbt_peer_choked(p) && t->piece_count > 0 &&
	    t->have_count < t->piece_count)
		torrent_drive_peer(t, tp);
}

static void
on_bitfield(struct mbt_peer *p, struct mbt_bitmap *bits, void *arg)
{
	struct mbt_torrent *t = arg;
	struct torrent_peer *tp = find_torrent_peer(t, p);
	if (!tp) return;

	mbt_log_debug(MBT_LOG_TORRENT, "%s:%hu: bitfield %zu/%u pieces",
	              mbt_peer_addr(p), mbt_peer_conn_port(p),
	              mbt_bitmap_count(bits), t->piece_count);

	for (uint32_t i = 0; i < t->piece_count; i++)
		if (mbt_bitmap_isset(bits, i) > 0)
			bucket_piece_inc(t, i);

	/* Only count this peer's avail contribution if we had metadata to process it */
	if (t->piece_count > 0) {
		t->peers_with_avail++;
		int min_peers = mbt_session_min_peers_before_download(t->session);
		if (min_peers > 0 && t->peers_with_avail == min_peers) {
			torrent_drive_all_peers(t);
			return;
		}
	}
	if (!mbt_peer_choked(p) && t->piece_count > 0)
		torrent_drive_peer(t, tp);
}

/*
 * Hash buf and store it as a piece. Returns PIECE_STORED, PIECE_BAD_HASH with
 * the state unchanged, or a negative errno after the torrent failed.
 */
static int
piece_store(struct mbt_torrent *t, uint32_t piece, const void *buf, size_t len,
            uint8_t digest[20])
{
	struct piece_info *pi;

	if (!piece_hash_ok(t, piece, buf, len, digest))
		return PIECE_BAD_HASH;

	pi = piece_info_find(t, piece);
	/* A piece counts only once it is written. */
	if (t->storage_h && t->storage->ops->write_piece) {
		int wrv = t->storage->ops->write_piece(t->storage_h, piece, buf, len);

		if (wrv < 0) {
			if (pi)
				piece_info_free_one(t, pi);
			torrent_fail(t, wrv);
			return wrv;
		}
	}
	/* The move has passed this piece, so it must see the write. */
	if (t->move && piece < t->move->cursor) {
		int mrv = t->move->dst->ops->write_piece(t->move->h, piece, buf, len);

		if (mrv < 0)
			move_finish(t, mrv);
	}
	mbt_bitmap_set(t->have, piece);
	t->have_count++;
	if (pi)
		piece_info_free_one(t, pi);
	bucket_piece_complete(t, piece);
	return PIECE_STORED;
}

/* Tell peers and the caller about a stored piece. Returns 1 if the torrent is complete. */
static int
piece_announce(struct mbt_torrent *t, uint32_t piece)
{
	struct torrent_peer *hp;

	TAILQ_FOREACH(hp, &t->peers, entry)
		mbt_peer_send_have(hp->peer, piece);
	if (t->cb.on_piece_complete)
		t->cb.on_piece_complete(t, piece, t->cb_arg);
	if (t->have_count != t->piece_count)
		return 0;

	/* Tell all peers we're no longer interested */
	TAILQ_FOREACH(hp, &t->peers, entry) {
		if (hp->peer && hp->failures < 10)
			mbt_peer_send_interested(hp->peer, 0);
	}
	webseed_set_stop(t->webseeds);
	bucket_free(t);
	if (t->cb.on_complete)
		t->cb.on_complete(t, t->cb_arg);
	return 1;
}

static void
on_piece(struct mbt_peer *p, uint32_t piece, uint32_t offset,
         const void *data, size_t len, void *arg)
{
	struct mbt_torrent *t = arg;
	struct torrent_peer *tp = find_torrent_peer(t, p);
	if (!tp) return;

	/* Download tokens consumed at request time (drive_peer) */

	tp->last_recv = now_sec();
	if (tp->snubbed) {
		tp->snubbed = 0;
		mbt_log_debug(MBT_LOG_TORRENT, "%s:%hu: un-snubbed",
		              mbt_peer_addr(p), mbt_peer_conn_port(p));
	}

	if (piece >= t->piece_count)
		return;

	/* Already have this piece — ignore late/unsolicited data */
	if (mbt_bitmap_isset(t->have, piece) > 0) {
		struct torrent_peer *tp2 = find_torrent_peer(t, p);
		if (tp2) if (tp2->outstanding > 0) tp2->outstanding--;
		return;
	}

	struct piece_info *pi = piece_info_find(t, piece);
	size_t plen = piece_length_for(t, piece);

	if (offset > plen || len > plen - offset)
		return; /* out of bounds; the sum can wrap with a 32-bit size_t */

	/* In endgame we duplicate-request the tail across peers, so a needed
	 * piece may have no active piece_info here (its owner was choked/timed
	 * out and it was freed). Re-create it so the arriving block is accepted
	 * rather than dropped, which would livelock that piece. */
	if (!pi && t->endgame && mbt_bitmap_isset(t->have, piece) <= 0) {
		pi = piece_info_alloc(t, piece);
		if (pi) {
			piece_assign(pi, tp);
			bucket_piece_complete(t, piece); /* now active, off the picker */
		}
	}

	/* Allocate piece buffer on first block */
	if (!pi || !pi->data) {
		/* In endgame, accept data from any peer; otherwise only the owner
		 * can trigger buffer allocation to avoid spurious piece assignments. */
		if (!pi || (!t->endgame && pi->owner != tp)) {
			if (tp->outstanding > 0) tp->outstanding--;
			return;
		}
		if (!pi->data) {
			pi->data = calloc(1, plen);
			if (!pi->data) return;
		}
	}

	/* Track block by index, ignore true duplicates */
	uint32_t block_idx = offset / (16 * 1024);
	if (pi->blocks && mbt_bitmap_isset(pi->blocks, block_idx) > 0)
		{ if (tp->outstanding > 0) tp->outstanding--; return; } /* duplicate block */

	memcpy(pi->data + offset, data, len);
	if (!pi->blocks) {
		uint32_t nblocks = (plen + 16*1024 - 1) / (16*1024);
		mbt_bitmap_new_bits(&pi->blocks, nblocks);
	}
	mbt_bitmap_set(pi->blocks, block_idx);
	pi->received += len;
	tp->bytes_from += len;
	tp->total_down += len;
	pi->last_activity = now_usec();

	/*
	 * Nudge this peer one slot toward the head if it has now out-delivered
	 * its predecessor this interval. The multi-peer re-drive passes iterate
	 * t->peers in order and the first peer gets first pick of new pieces, so
	 * keeping better-delivering peers near the head biases new assignments
	 * toward proven peers without a full sort (O(1) per block). bytes_from is
	 * the recent (per-choke-interval) rate; the order persists across the
	 * uniform reset since only the counters are zeroed, not the list.
	 */
	{
		struct torrent_peer *prev = TAILQ_PREV(tp, peer_tailq, entry);
		if (prev && tp->bytes_from > prev->bytes_from) {
			mbt_log_trace(MBT_LOG_TORRENT,
			    "peer reorder: %s:%hu (%llu) ahead of %s:%hu (%llu)",
			    mbt_peer_addr(tp->peer), mbt_peer_conn_port(tp->peer),
			    (unsigned long long)tp->bytes_from,
			    mbt_peer_addr(prev->peer), mbt_peer_conn_port(prev->peer),
			    (unsigned long long)prev->bytes_from);
			TAILQ_REMOVE(&t->peers, tp, entry);
			TAILQ_INSERT_BEFORE(prev, tp, entry);
		}
	}

	/* Endgame: this block was duplicate-requested across peers. Cancel it
	 * from everyone else now that it has arrived (bep 3 End Game), so they
	 * don't waste upload re-sending it. */
	if (t->endgame) {
		struct torrent_peer *ctp;
		TAILQ_FOREACH(ctp, &t->peers, entry) {
			if (ctp == tp || !ctp->peer || ctp->failures >= 10)
				continue;
			mbt_peer_send_cancel(ctp->peer, piece, offset, (uint32_t)len);
		}
	}

	if (tp->outstanding > 0) tp->outstanding--;
	if (tp->reqq_window < PIPELINE_DEPTH)
		tp->reqq_window++;

	/* Piece complete? */
	if (pi->received >= piece_fetch_len(t, piece)) {
		uint8_t digest[20];
		int store = piece_store(t, piece, pi->data, plen, digest);

		if (store < 0)
			return;
		if (store == PIECE_BAD_HASH) {
			/* Hash mismatch — reset piece, blame peer */
			char got[41], want[41];
			mbt_hex_encode(digest, 20, got, sizeof(got));
			if (piece_hash(t, piece))
				mbt_hex_encode((unsigned char *)piece_hash(t, piece), 20, want, sizeof(want));
			else
				snprintf(want, sizeof(want), "v2");
			mbt_log_debug(MBT_LOG_TORRENT, "piece %u: hash mismatch from %s:%hu",
			             piece, mbt_peer_addr(p), mbt_peer_conn_port(p));
			mbt_log_debug(MBT_LOG_TORRENT, "  got=%s want=%s len=%zu received=%zu blocks=0x%x",
			              got, want, plen, pi->received, pi->blocks ? mbt_bitmap_count(pi->blocks) : 0);
			piece_info_free_one(t, pi);

			/* Penalize peer for hash failure */
			tp->hash_failures++;
			t->hash_failures++;
			tp->failures += 3;
			if (tp->hash_failures >= MAX_HASH_FAILURES) {
				mbt_log_debug(MBT_LOG_TORRENT, "penalizing %s:%hu after %d hash failures",
				             mbt_peer_addr(p), mbt_peer_conn_port(p), tp->hash_failures);
				tp->failures += 5;
				mbt_peer_disconnect(p); /* triggers deferred on_error → cleanup */
			}
			/* Piece is now PENDING again — drive all peers to pick it up */
			struct torrent_peer *rtp;
			TAILQ_FOREACH(rtp, &t->peers, entry) {
				if (rtp->peer && rtp->failures < 10 && !mbt_peer_choked(rtp->peer))
					torrent_drive_peer(t, rtp);
			}
			return;
		} else {
			if (tp->failures > 0) tp->failures--;
			tp->hash_failures = 0;

			mbt_log_debug(MBT_LOG_TORRENT, "piece %u verified from %s:%hu outstanding=%d reqq_window=%d",
			             piece, mbt_peer_addr(p), mbt_peer_conn_port(p),
			             tp->outstanding, tp->reqq_window);

			if (piece_announce(t, piece))
				return;

			/* Drive peers to pick up new pieces */
			if (t->download_limit || mbt_session_get_download_limit(t->session)) {
				/* Rate-limited: only drive this peer; retry timer handles others */
				torrent_drive_peer(t, tp);
			} else {
				struct torrent_peer *otp;
				TAILQ_FOREACH(otp, &t->peers, entry) {
					if (otp->peer && otp->failures < 10 && !mbt_peer_choked(otp->peer))
						torrent_drive_peer(t, otp);
				}
			}
			return;
		}
	}

	/* Refill the request pipeline after every block. drive_peer prefers
	 * continuing pieces this peer already owns (a cheap SLIST walk) and only
	 * calls the picker when crossing into a new piece, so this does not incur
	 * a picker call per block. Refilling only on piece completion (every bpp
	 * blocks) let `outstanding` drain to ~0 between completions on high
	 * bandwidth-delay links, starving the sender (observed as REQ~0 on the
	 * seeder and throttled throughput). */
	torrent_drive_peer(t, tp);
}

/* --- Web seeds --- */

int
torrent_set_source(struct mbt_torrent *t, const void *data, size_t len)
{
	void *copy = malloc(len);

	if (!copy)
		return -ENOMEM;
	memcpy(copy, data, len);
	free(t->source);
	t->source = copy;
	t->source_len = len;
	return 0;
}

const void *
torrent_source(struct mbt_torrent *t, size_t *len)
{
	*len = t->source_len;
	return t->source;
}

void
torrent_source_clear(struct mbt_torrent *t)
{
	free(t->source);
	t->source = NULL;
	t->source_len = 0;
}

struct mbt_session *
torrent_session(struct mbt_torrent *t)
{
	return t->session;
}

uint64_t
torrent_total_length(struct mbt_torrent *t)
{
	return t->total_length;
}

int
torrent_webseed_wanted(struct mbt_torrent *t)
{
	return t->piece_count > 0 && !t->verifying && !t->error && !t->no_download &&
	       t->storage_h && t->have_count < t->piece_count;
}

int
torrent_webseed_throttled(struct mbt_torrent *t)
{
	return mbt_ratelimit_delay(t->download_limit, BLOCK_SIZE) > 0 ||
	       mbt_ratelimit_delay(mbt_session_get_download_limit(t->session), BLOCK_SIZE) > 0;
}

void
torrent_webseed_consume(struct mbt_torrent *t, size_t len)
{
	mbt_ratelimit_consume(t->download_limit, len);
	mbt_ratelimit_consume(mbt_session_get_download_limit(t->session), len);
}

int
torrent_webseed_limited(struct mbt_torrent *t)
{
	return t->download_limit || mbt_session_get_download_limit(t->session);
}

/* The lowest missing piece with no active state, or -1. */
int
torrent_webseed_pick(struct mbt_torrent *t)
{
	for (uint32_t i = 0; i < t->piece_count; i++)
		if (mbt_bitmap_isset(t->have, i) <= 0 && !piece_info_find(t, i) &&
		    piece_verifiable(t, i))
			return (int)i;
	return -1;
}

/* First piece after a free run from first, at most max long. first is free. */
uint32_t
torrent_webseed_run_end(struct mbt_torrent *t, uint32_t first, uint32_t max, uint64_t *bytes)
{
	uint32_t end = first;

	*bytes = 0;
	while (end < t->piece_count && end - first < max &&
	       mbt_bitmap_isset(t->have, end) <= 0 && !piece_info_find(t, end))
		*bytes += piece_length_for(t, end++);
	return end;
}

/* Hold a piece with no owner. It counts as fully requested, so peers skip it. */
int
torrent_webseed_claim(struct mbt_torrent *t, uint32_t piece, size_t *len)
{
	struct piece_info *pi;

	if (mbt_bitmap_isset(t->have, piece) > 0 || piece_info_find(t, piece))
		return -1;
	if ((pi = piece_info_alloc(t, piece)) == NULL)
		return -1;
	*len = piece_length_for(t, piece);
	pi->requested = *len;
	bucket_piece_complete(t, piece);
	return 0;
}

void
torrent_webseed_release(struct mbt_torrent *t, uint32_t piece)
{
	struct piece_info *pi = piece_info_find(t, piece);

	/* A peer in endgame can hold it now. Then the peer finishes it. */
	if (pi && !pi->owner && !pi->data)
		piece_info_free_one(t, pi);
}

/* A released piece is pending again, so drive peers to it. */
void
torrent_webseed_drive(struct mbt_torrent *t)
{
	struct torrent_peer *tp;

	TAILQ_FOREACH(tp, &t->peers, entry)
		if (tp->peer && tp->failures < 10 && !mbt_peer_choked(tp->peer))
			torrent_drive_peer(t, tp);
}

int
torrent_webseed_commit(struct mbt_torrent *t, uint32_t piece, const void *buf, size_t len)
{
	uint8_t digest[20];
	int rv;

	if (mbt_bitmap_isset(t->have, piece) > 0)
		return TORRENT_COMMIT_OK;
	rv = piece_store(t, piece, buf, len, digest);
	if (rv < 0)
		return rv;
	if (rv == PIECE_BAD_HASH) {
		t->hash_failures++;
		return TORRENT_COMMIT_BAD_HASH;
	}
	mbt_log_debug(MBT_LOG_TORRENT, "piece %u verified from web seed", piece);
	return piece_announce(t, piece) ? TORRENT_COMMIT_DONE : TORRENT_COMMIT_OK;
}

void
torrent_webseed_sources_empty(struct mbt_torrent *t)
{
	webseed_set_sources_empty(t->webseeds);
}

void
mbt_torrent_set_no_upload(struct mbt_torrent *t, int on)
{
	struct torrent_peer *tp;

	t->no_upload = on != 0;
	if (!t->no_upload)
		return;
	TAILQ_FOREACH(tp, &t->peers, entry) {
		if (tp->peer && !tp->am_choking) {
			mbt_peer_send_choke(tp->peer, 1);
			tp->am_choking = 1;
		}
		while (!TAILQ_EMPTY(&tp->pending_sends)) {
			struct pending_req *pr = TAILQ_FIRST(&tp->pending_sends);

			TAILQ_REMOVE(&tp->pending_sends, pr, entry);
			free(pr);
		}
	}
}

int
mbt_torrent_add_webseed(struct mbt_torrent *t, const char *url)
{
	ASSERT_RETURN(t, -EINVAL);
	ASSERT_RETURN(url, -EINVAL);
	int rv;

	if (strncasecmp(url, "http://", 7) != 0 && strncasecmp(url, "https://", 8) != 0)
		return -EINVAL;
	if (!t->webseeds &&
	    (rv = webseed_set_new(&t->webseeds, t, t->ev, &t->webseed_policy)) < 0)
		return rv;
	if ((rv = webseed_set_add(t->webseeds, url)) < 0)
		return rv;
	mbt_session_save_torrent(t->session, t);
	return 0;
}

int
mbt_torrent_webseed_count(struct mbt_torrent *t)
{
	return webseed_set_count(t->webseeds);
}

const char *
mbt_torrent_webseed(struct mbt_torrent *t, int idx)
{
	return webseed_set_url(t->webseeds, idx);
}

unsigned
mbt_torrent_webseed_failures(struct mbt_torrent *t, int idx)
{
	return webseed_set_failures(t->webseeds, idx);
}

const char *
mbt_torrent_webseed_error(struct mbt_torrent *t, int idx)
{
	return webseed_set_error(t->webseeds, idx);
}

uint64_t
mbt_torrent_webseed_bytes(struct mbt_torrent *t)
{
	return webseed_set_bytes(t->webseeds);
}

int
mbt_torrent_webseed_requests(struct mbt_torrent *t)
{
	return webseed_set_requests(t->webseeds);
}

int
mbt_torrent_webseed_waiting(struct mbt_torrent *t)
{
	return t->webseeds && session_webseed_waiting(torrent_session(t), t->webseeds);
}

static void
on_metadata_request(struct mbt_peer *p, int piece, void *arg)
{
	struct mbt_torrent *t = arg;
	mbt_log_debug(MBT_LOG_TORRENT, "on_metadata_request piece=%d metadata=%p len=%zu",
	              piece, (void*)t->metadata, t->metadata_len);
	if (!t->metadata || t->metadata_len == 0)
		return;

	size_t offset = (size_t)piece * METADATA_BLOCK_SIZE;
	if (offset >= t->metadata_len)
		return;
	size_t len = t->metadata_len - offset;
	if (len > METADATA_BLOCK_SIZE)
		len = METADATA_BLOCK_SIZE;

	mbt_peer_send_metadata_data(p, piece, t->metadata_len,
	                            t->metadata + offset, len);
}

static void
on_metadata(struct mbt_peer *p, int piece, const void *data, size_t len, void *arg)
{
	struct mbt_torrent *t = arg;

	/* Complete metadata is immutable: it holds the piece hashes. */
	if (!t->metadata || t->piece_count > 0)
		return;

	size_t offset = (size_t)piece * METADATA_BLOCK_SIZE;
	if (offset >= t->metadata_len)
		return;

	size_t copy_len = MIN(len, t->metadata_len - offset);
	/* Only count this piece once — duplicate delivery from multiple peers */
	if (!t->metadata_recv || !mbt_bitmap_isset(t->metadata_recv, piece)) {
		memcpy(t->metadata + offset, data, copy_len);
		t->metadata_have += copy_len;
		t->metadata_last_progress = now_usec();
		if (t->metadata_recv)
			mbt_bitmap_set(t->metadata_recv, piece);
	}

	/* Still incomplete: immediately request the next window from this peer so
	 * the fetch pipelines at network speed instead of waiting for the timeout
	 * scanner. (The scanner remains the backstop / re-drive on stall.) */
	if (t->metadata_have < t->metadata_len) {
		struct torrent_peer *tp = find_torrent_peer(t, p);
		if (tp)
			torrent_request_metadata(t, tp);
	}

	/* All metadata received? */
	if (t->metadata_have >= t->metadata_len) {
		/* Verify SHA1 matches infohash */
		SHA1_CTX ctx;
		uint8_t digest[20];

		SHA1Init(&ctx);
		SHA1Update(&ctx, t->metadata, t->metadata_len);
		SHA1Final(digest, &ctx);

		/* A torrent known by its v2 hash checks the SHA-256 of the info. */
		if (torrent_id_is_v2(t)) {
			SHA2_CTX c2;
			uint8_t d2[32];

			SHA256Init(&c2);
			SHA256Update(&c2, t->metadata, t->metadata_len);
			SHA256Final(d2, &c2);
			memcpy(digest, memcmp(d2, t->ih_v2->hash_sha256, 32) == 0 ? t->ih->hash_sha1 : d2, 20);
		}

		/* Compare with our infohash */
		if (memcmp(digest, t->ih->hash_sha1, 20) != 0) {
			char got[41], want[41];
			mbt_hex_encode(digest, 20, got, sizeof(got));
			mbt_hex_encode(t->ih->hash_sha1, 20, want, sizeof(want));
			mbt_log_debug(MBT_LOG_TORRENT,
			    "metadata hash mismatch: got=%s want=%s len=%zu have=%zu",
			    got, want, t->metadata_len, t->metadata_have);
			t->metadata_have = 0;
			memset(t->metadata, 0, t->metadata_len);
			if (t->metadata_recv)
				mbt_bitmap_clear(t->metadata_recv);
			return;
		}

		/* Parse and set metadata */
		mbt_log_info(MBT_LOG_TORRENT, "metadata complete from %s:%hu (%zu bytes)",
		             mbt_peer_addr(p), mbt_peer_conn_port(p), t->metadata_len);
		int mrv = mbt_torrent_set_metadata(t, t->metadata, t->metadata_len);
		if (mrv < 0) {
			t->error = 0; /* set_metadata reports by return only */
			torrent_fail(t, mrv);
			return;
		}
		if (t->v2_only && (mrv = layers_fetch_start(t)) < 0) {
			torrent_fail(t, mrv);
			return;
		}

		if (t->piece_count > 0)
			mbt_log_info(MBT_LOG_TORRENT, "name=\"%s\" pieces=%u piece_length=%u total=%llu",
			             t->name ? t->name : "?", t->piece_count,
			             t->piece_length, (unsigned long long)t->total_length);

		/* Drive all peers now that we have metadata */
		struct torrent_peer *tp, *ntp;
		int npeers = 0;
		for (tp = TAILQ_FIRST(&t->peers); tp; tp = ntp) {
			ntp = TAILQ_NEXT(tp, entry);
			npeers++;
			/* Applies a deferred HAVE_ALL, and checks an early bitfield. */
			if (mbt_peer_set_piece_count(tp->peer, t->piece_count) < 0) {
				mbt_peer_disconnect(tp->peer);
				continue;
			}
			/* Re-send interested in case it was missed */
			mbt_peer_send_interested(tp->peer, 1);
			mbt_log_debug(MBT_LOG_TORRENT, "post-metadata: peer %s:%hu choked=%d pieces=%p",
			              mbt_peer_addr(tp->peer), mbt_peer_port(tp->peer),
			              mbt_peer_choked(tp->peer), (void*)(uintptr_t)t->piece_count);
			if (!mbt_peer_choked(tp->peer) && t->piece_count > 0)
				torrent_drive_peer(t, tp);
		}
		mbt_log_debug(MBT_LOG_TORRENT, "post-metadata: %d peers in list", npeers);
	}
}

static void
on_interest(struct mbt_peer *p, int interested, void *arg)
{
	struct mbt_torrent *t = arg;
	struct torrent_peer *tp = find_torrent_peer(t, p);
	mbt_log_debug(MBT_LOG_TORRENT, "%s:%hu: %s",
	              mbt_peer_addr(p), mbt_peer_conn_port(p),
	              interested ? "peer INTERESTED" : "peer NOT_INTERESTED");
	if (tp) tp->peer_interested = interested;
}

static void
torrent_peer_writecb(struct mbt_conn *c, void *arg)
{
	(void)c;
	struct torrent_peer *tp = arg;
	struct mbt_torrent *t = tp->torrent;

	while (!TAILQ_EMPTY(&tp->pending_sends)) {
		struct pending_req *pr = TAILQ_FIRST(&tp->pending_sends);

		uint32_t plen = t->piece_length;
		if (pr->piece == t->piece_count - 1) {
			uint32_t rem = t->total_length % t->piece_length;
			if (rem) plen = rem;
		}
		uint8_t *buf = malloc(plen);
		if (!buf)
			break;
		int rv = t->storage->ops->read_piece(t->storage_h, pr->piece, buf, plen);
		if (rv < 0) {
			free(buf);
			TAILQ_REMOVE(&tp->pending_sends, pr, entry);
			free(pr);
			continue;
		}

		int sv = mbt_peer_send_piece(tp->peer, pr->piece, pr->offset,
		                             buf + pr->offset, pr->length);
		free(buf);
		if (sv == -ENOBUFS) {
			/* Still full — re-arm and leave entry at head */
			mbt_peer_set_writecb(tp->peer, torrent_peer_writecb, tp);
			return;
		}
		TAILQ_REMOVE(&tp->pending_sends, pr, entry);
		if (sv == 0) {
			tp->bytes_to += pr->length;
			tp->total_up += pr->length;
			tp->last_sent = now_sec();
		}
		free(pr);
	}
}

static void
on_request(struct mbt_peer *p, uint32_t piece, uint32_t offset, uint32_t length, void *arg)
{
	struct mbt_torrent *t = arg;
	struct torrent_peer *tp = find_torrent_peer(t, p);

	mbt_log_debug(MBT_LOG_TORRENT, "%s:%hu: on_request piece=%u off=%u len=%u",
	              mbt_peer_addr(p), mbt_peer_conn_port(p), piece, offset, length);

	/* BEP 3: a choked peer gets nothing. Before the metadata, no peer does. */
	if (t->no_upload || t->error || !tp || tp->am_choking || !t->have) {
		mbt_peer_send_reject(p, piece, offset, length);
		return;
	}

	/* Only serve if we have the piece */
	if (mbt_bitmap_isset(t->have, piece) <= 0)
		return;

	if (!t->storage_h || !t->storage->ops->read_piece)
		return;

	/* Read full piece from storage, then send the requested block */
	uint32_t plen = t->piece_length;
	if (piece == t->piece_count - 1) {
		uint32_t rem = t->total_length % t->piece_length;
		if (rem) plen = rem;
	}
	/* Do not add: offset and length come from the peer, and the sum can wrap. */
	if (length == 0 || length > REQUEST_MAX || offset > plen || length > plen - offset) {
		mbt_peer_send_reject(p, piece, offset, length);
		return;
	}

	uint8_t *buf = malloc(plen);
	if (!buf)
		return;

	int rv = t->storage->ops->read_piece(t->storage_h, piece, buf, plen);
	if (rv < 0 || seed_check(t, piece, buf, plen) < 0) {
		free(buf);
		return;
	}

	/* Check upload rate limits (per-torrent and session) */
	if (mbt_ratelimit_delay(t->upload_limit, length) > 0 ||
	    mbt_ratelimit_delay(mbt_session_get_upload_limit(t->session), length) > 0) {
		free(buf);
		return; /* drop request — peer will re-request */
	}
	mbt_ratelimit_consume(t->upload_limit, length);
	mbt_ratelimit_consume(mbt_session_get_upload_limit(t->session), length);

	int sv = mbt_peer_send_piece(p, piece, offset, buf + offset, length);
	free(buf);
	if (sv == -ENOBUFS && tp) {
		struct pending_req *pr = malloc(sizeof(*pr));
		if (pr) {
			pr->piece  = piece;
			pr->offset = offset;
			pr->length = length;
			int was_empty = TAILQ_EMPTY(&tp->pending_sends);
			TAILQ_INSERT_TAIL(&tp->pending_sends, pr, entry);
			if (was_empty)
				mbt_peer_set_writecb(p, torrent_peer_writecb, tp);
		}
		return;
	}
	if (sv == 0 && tp) {
		tp->bytes_to += length;
		tp->total_up += length;
		tp->last_sent = now_sec();
	}
}

static void
on_pex(struct mbt_peer *p, const char *addr, uint16_t port, uint8_t flags, void *arg)
{
	struct mbt_torrent *t = arg;
	if (t->is_private) return; /* BEP 27: no PEX for private torrents */
	if (port == 0) return;    /* port 0 is invalid */
	struct mbt_peer_entry *pe = mbt_peerdb_insert(&t->peerdb, addr, port, MBT_SOURCE_PEX);
	if (pe) {
		pe->flags = flags;
		/* Remember who told us, as a BEP 55 relay candidate: the
		 * sender is connected to this peer (that is what PEX lists). */
		if (mbt_peer_supports_holepunch(p)) {
			snprintf(pe->via_addr, sizeof(pe->via_addr), "%s", mbt_peer_addr(p));
			pe->via_port = mbt_peer_port(p) ? mbt_peer_port(p)
			                                : mbt_peer_conn_port(p);
		}
		/* added.f bit MBT_PEX_UTP = peer supports uTP. Seed our learned
		 * capability to YES, but never upgrade a peer we've proven uTP_NO on. */
		if ((flags & MBT_PEX_UTP) && pe->utp_cap != MBT_UTP_NO)
			pe->utp_cap = MBT_UTP_YES;
	}
	mbt_log_debug(MBT_LOG_TORRENT, "PEX: %s:%hu flags=0x%02x", addr, port, flags);
}

static void
on_reject(struct mbt_peer *p, uint32_t piece, uint32_t offset, uint32_t length, void *arg)
{
	struct mbt_torrent *t = arg;
	(void)offset; (void)length;
	struct torrent_peer *op;

	if (piece >= t->piece_count) return;
	struct piece_info *pi = piece_info_find(t, piece);

	/* Reset piece if this peer owned it */
	struct torrent_peer *tp = find_torrent_peer(t, p);
	if (tp && pi && pi->owner == tp) {
		piece_info_free_one(t, pi);
		if (tp->outstanding > 0) tp->outstanding--;
		/* Try to re-request from someone else */
		TAILQ_FOREACH(op, &t->peers, entry) {
			if (op != tp && !mbt_peer_choked(op->peer))
				torrent_drive_peer(t, op);
		}
	}
}

static void
on_error(struct mbt_peer *p, int err, void *arg)
{
	struct mbt_torrent *t = arg;
	struct torrent_peer *tp = find_torrent_peer(t, p);
	if (!tp) return;

	layers_peer_gone(t, tp);

	/* MSE failed on a conn we dialed: use plaintext on the next dial. */
	if (mbt_peer_mse_incomplete(p)) {
		/* mbt_session_add_peer does not record the peer, so do that here. */
		struct mbt_peer_entry *pe = mbt_peerdb_insert(&t->peerdb, mbt_peer_addr(p),
		                                              mbt_peer_conn_port(p),
		                                              mbt_peer_source(p));
		if (pe) {
			pe->mse_no = 1;
			pe->state = MBT_PEERDB_KNOWN;
		}
	}

	/* We dialed ourselves: remember the address so we never dial it again,
	 * and drop the entry from the peer list. */
	if (err == -ELOOP) {
		struct mbt_peer_entry *pe = mbt_peerdb_find(&t->peerdb, mbt_peer_addr(p),
		                                            mbt_peer_conn_port(p));
		if (pe)
			pe->state = MBT_PEERDB_BANNED;
		if (t->session)
			mbt_session_note_self_addr(t->session, mbt_peer_addr(p));
	}

	{
		struct mbt_bitmap *pb = mbt_peer_bitfield(p);
		uint32_t have = pb ? mbt_bitmap_count(pb) : 0;
		mbt_log_debug(MBT_LOG_PEER, "%s:%hu: disconnected (had %u/%u pieces, err=%d)",
		              mbt_peer_addr(p), mbt_peer_conn_port(p),
		              have, t->piece_count, err);
	}

	/* Decrement availability for all pieces this peer had */
	{
		struct mbt_bitmap *pb = mbt_peer_bitfield(p);
		if (pb)
			for (uint32_t i = 0; i < t->piece_count; i++)
				if (mbt_bitmap_isset(pb, i) > 0)
					bucket_piece_dec(t, i);
	}

	/* Reset any pieces this peer was downloading */
	{
		struct piece_info *pi, *npi;
		SLIST_FOREACH_SAFE(pi, &tp->active_pieces, owner_entry, npi)
			piece_info_free_one(t, pi);
	}

	/* Drive only idle peers to pick up released pieces */
	{
		struct torrent_peer *rtp;
		TAILQ_FOREACH(rtp, &t->peers, entry) {
			if (rtp != tp && rtp->peer && rtp->failures < 10 &&
			    !mbt_peer_choked(rtp->peer) && !rtp->snubbed &&
			    rtp->outstanding == 0)
				torrent_drive_peer(t, rtp);
		}
	}

	/* Remove peer from list */
	if (tp->peer && (tp->total_down > 0 || tp->total_up > 0))
		totals_add(t->gone_peers, &t->gone_peer_count, MBT_PEER_TOTALS, 1,
		           mbt_peer_addr(tp->peer), peer_dial_port(tp->peer),
		           tp->total_down, tp->total_up);
	t->down_gone += tp->total_down;
	t->up_gone += tp->total_up;
	t->gone_by_source[tp->source].downloaded += tp->total_down;
	t->gone_by_source[tp->source].uploaded += tp->total_up;
	TAILQ_REMOVE(&t->peers, tp, entry);

	/* Don't free tp->peer here — we may be inside its callback chain.
	 * The peer is already CLOSED and will not deliver more callbacks.
	 * Free on next event loop iteration via deferred timer. */
	if (tp->failures < 10)
		tp->failures += 5; /* prevent re-use */

	/* Schedule deferred free */
	TAILQ_INSERT_TAIL(&t->gone, tp, gone_entry);
	if (!t->gone_timer)
		mbt_ev_timer_new(t->ev, &t->gone_timer, 0, torrent_deferred_peer_free, t);

	t->peer_count--;
}

/* --- Holepunch (BEP 55) --- */

/*
 * The endpoint to give one peer for reaching another, as seen from here.
 * For a uTP connection that is the address the datagrams come from: the
 * peer's NAT mapping of its shared listen socket, which is exactly where a
 * simultaneous uTP open has to aim. For TCP the connection's source port is
 * an ephemeral one, so use the listen port from the extension handshake.
 * Returns 0, or -1 if no usable endpoint is known.
 */
static int
holepunch_endpoint(struct mbt_peer *p, struct sockaddr_storage *out)
{
	socklen_t len;
	uint16_t port;

	if (strcmp(mbt_peer_transport_name(p), "utp") == 0)
		port = mbt_peer_conn_port(p);
	else
		port = mbt_peer_port(p);
	if (port == 0)
		return -1;
	return mbt_sockaddr_build(mbt_peer_addr(p), port, out, &len) < 0 ? -1 : 0;
}

/* Find the connected peer an endpoint names: same address, and the port is
 * either its listen port or its connection's source port. */
static struct torrent_peer *
holepunch_find(struct mbt_torrent *t, const char *addr, uint16_t port)
{
	struct torrent_peer *tp;

	TAILQ_FOREACH(tp, &t->peers, entry) {
		if (!tp->peer || mbt_peer_state(tp->peer) != MBT_PEER_ACTIVE)
			continue;
		if (strcmp(mbt_peer_addr(tp->peer), addr) != 0)
			continue;
		if (mbt_peer_port(tp->peer) == port ||
		    mbt_peer_conn_port(tp->peer) == port)
			return tp;
	}
	return NULL;
}

static void
holepunch_send_error(struct mbt_peer *p, const struct mbt_hp_msg *req, uint32_t err)
{
	struct mbt_hp_msg m = *req;   /* addr/port MUST echo the rendezvous */

	m.type = MBT_HP_ERROR;
	m.err = err;
	mbt_log_debug(MBT_LOG_TORRENT, "%s: holepunch rendezvous refused: %s",
	              mbt_peer_addr(p), mbt_hp_error_str(err));
	mbt_peer_send_holepunch(p, &m);
}

/* Relay: `from` asks us to introduce it to the endpoint in `req`. */
static void
holepunch_relay(struct mbt_torrent *t, struct mbt_peer *from,
                const struct mbt_hp_msg *req)
{
	char addr[INET6_ADDRSTRLEN];
	uint16_t port;
	struct mbt_hp_msg m;

	mbt_sockaddr_split(&req->addr, addr, sizeof(addr), &port);
	if (port == 0) {
		holepunch_send_error(from, req, MBT_HP_ERR_NO_SUCH_PEER);
		return;
	}
	if (t->session && mbt_session_is_self(t->session, addr, port)) {
		holepunch_send_error(from, req, MBT_HP_ERR_NO_SELF);
		return;
	}

	struct torrent_peer *target = holepunch_find(t, addr, port);
	if (!target || target->peer == from) {
		holepunch_send_error(from, req, MBT_HP_ERR_NOT_CONNECTED);
		return;
	}
	if (!mbt_peer_supports_holepunch(target->peer)) {
		holepunch_send_error(from, req, MBT_HP_ERR_NO_SUPPORT);
		return;
	}

	/* connect to each side, carrying the other's endpoint */
	memset(&m, 0, sizeof(m));
	m.type = MBT_HP_CONNECT;
	if (holepunch_endpoint(target->peer, &m.addr) < 0) {
		holepunch_send_error(from, req, MBT_HP_ERR_NOT_CONNECTED);
		return;
	}
	struct mbt_hp_msg m2;
	memset(&m2, 0, sizeof(m2));
	m2.type = MBT_HP_CONNECT;
	if (holepunch_endpoint(from, &m2.addr) < 0) {
		holepunch_send_error(from, req, MBT_HP_ERR_NOT_CONNECTED);
		return;
	}
	mbt_log_debug(MBT_LOG_TORRENT, "holepunch: relaying %s:%hu <-> %s:%hu",
	             mbt_peer_addr(from), mbt_peer_conn_port(from),
	             mbt_peer_addr(target->peer), mbt_peer_conn_port(target->peer));
	mbt_peer_send_holepunch(from, &m);
	mbt_peer_send_holepunch(target->peer, &m2);
}

static void
on_holepunch(struct mbt_peer *p, const struct mbt_hp_msg *msg, void *arg)
{
	struct mbt_torrent *t = arg;
	char addr[INET6_ADDRSTRLEN];
	uint16_t port;

	if (t->is_private)
		return; /* peers of a private torrent come from its tracker only */
	mbt_sockaddr_split(&msg->addr, addr, sizeof(addr), &port);

	switch (msg->type) {
	case MBT_HP_RENDEZVOUS:
		holepunch_relay(t, p, msg);
		break;
	case MBT_HP_CONNECT:
		/* From a relay: dial the endpoint over uTP. Already connected
		 * peers, a full peer list and so on are ignored silently, as
		 * BEP 55 requires (no error back to the relay). */
		if (!t->session || port == 0)
			break;
		mbt_log_debug(MBT_LOG_TORRENT, "holepunch: connect to %s:%hu via %s",
		             addr, port, mbt_peer_addr(p));
		mbt_session_holepunch_connect(t->session, t, addr, port);
		break;
	case MBT_HP_ERROR:
		mbt_log_debug(MBT_LOG_TORRENT, "holepunch: %s could not reach %s:%hu: %s",
		             mbt_peer_addr(p), addr, port, mbt_hp_error_str(msg->err));
		break;
	}
}

/* Minimum spacing of rendezvous requests for one target. */
#define HOLEPUNCH_RETRY_USEC (5ULL * 60 * 1000000)

int
mbt_torrent_holepunch_rendezvous(struct mbt_torrent *t, const char *addr, uint16_t port)
{
	struct mbt_peer_entry *pe;
	struct torrent_peer *relay;
	struct mbt_hp_msg m;
	socklen_t len;
	uint64_t now = now_usec();

	if (t->is_private)
		return -EPERM;
	pe = mbt_peerdb_find(&t->peerdb, addr, port);
	if (!pe || !pe->via_addr[0] || !(pe->flags & MBT_PEX_HOLEPUNCH))
		return -ENOENT;
	if (pe->last_holepunch && now - pe->last_holepunch < HOLEPUNCH_RETRY_USEC)
		return -EAGAIN;
	relay = holepunch_find(t, pe->via_addr, pe->via_port);
	if (!relay || !mbt_peer_supports_holepunch(relay->peer))
		return -ENOTCONN;

	memset(&m, 0, sizeof(m));
	m.type = MBT_HP_RENDEZVOUS;
	if (mbt_sockaddr_build(addr, port, &m.addr, &len) < 0)
		return -EINVAL;
	pe->last_holepunch = now;
	mbt_log_debug(MBT_LOG_TORRENT, "holepunch: asking %s to introduce %s:%hu",
	             mbt_peer_addr(relay->peer), addr, port);
	return mbt_peer_send_holepunch(relay->peer, &m);
}

static void
on_port(struct mbt_peer *p, uint16_t dht_port, void *arg)
{
	struct mbt_torrent *t = arg;
	if (!t->session || dht_port == 0)
		return;
	/* Feed peer's DHT node into our routing table */
	mbt_session_dht_bootstrap(t->session, mbt_peer_addr(p), dht_port);
}

static struct mbt_peer_callbacks torrent_peer_cbs = {
	.on_active   = on_active,
	.on_choke    = on_choke,
	.on_have     = on_have,
	.on_bitfield = on_bitfield,
	.on_piece    = on_piece,
	.on_metadata = on_metadata,
	.on_metadata_request = on_metadata_request,
	.on_interest = on_interest,
	.on_request  = on_request,
	.on_reject   = on_reject,
	.on_error    = on_error,
	.on_pex      = on_pex,
	.on_port     = on_port,
	.on_holepunch = on_holepunch,
	.on_hash_request = on_hash_request,
	.on_hashes = on_hashes,
	.on_hash_reject = on_hash_reject,
};

/* --- Drive piece requests --- */

static void
torrent_drive_all_peers(struct mbt_torrent *t)
{
	struct torrent_peer *tp;
	TAILQ_FOREACH(tp, &t->peers, entry)
		torrent_drive_peer(t, tp);
}

static void
torrent_drive_peer(struct mbt_torrent *t, struct torrent_peer *tp)
{
	if (t->error || t->no_download)
		return;
	if (!t->storage)
		return;
	if (t->fetch_left > 0 && t->piece_count > 0)
		layers_request(t, tp);
	if (t->piece_count == 0 || mbt_peer_choked(tp->peer) || t->verifying) {
		mbt_log_debug(MBT_LOG_TORRENT, "drive_peer: skip (no_metadata=%d choked=%d verifying=%d)",
		              t->piece_count == 0, mbt_peer_choked(tp->peer), t->verifying);
		return;
	}
	int min_peers = mbt_session_min_peers_before_download(t->session);
	if (min_peers > 0 && t->peers_with_avail < min_peers)
		return;
	if (tp->snubbed)
		return;
	if (t->have_count == t->piece_count)
		return; /* complete — nothing to request */
	struct mbt_bitmap *drive_bf = mbt_peer_bitfield(tp->peer);
	if (!drive_bf || mbt_bitmap_count(drive_bf) == 0)
		return; /* peer has nothing — HAVE_NONE or no bitfield yet */

	/* Throttle requests if download rate exceeded */
	uint64_t d1 = mbt_ratelimit_delay(t->download_limit, BLOCK_SIZE);
	uint64_t d2 = mbt_ratelimit_delay(mbt_session_get_download_limit(t->session), BLOCK_SIZE);
	uint64_t d = d1 > d2 ? d1 : d2;
	if (d > 0) {
		if (d < 10000) d = 10000; /* min 10ms to avoid busy-loop */
		if (!t->ratelimit_timer)
			mbt_ev_timer_new(t->ev, &t->ratelimit_timer, d, torrent_ratelimit_retry, t);
		return;
	}
	if (tp->reqq_window == 0)
		tp->reqq_window = PIPELINE_INIT;
	int limit = tp->reqq_window;
	int peer_limit = mbt_peer_reqq(tp->peer);
	if (peer_limit > 0 && peer_limit < limit)
		limit = peer_limit;
	int max_pipeline = mbt_session_max_pipeline(t->session);
	if (max_pipeline == 0) max_pipeline = PIPELINE_DEPTH;
	if (limit > max_pipeline)
		limit = max_pipeline;

	int parked_now = 0;

	while (tp->outstanding < limit) {
		/* Prefer continuing a piece this peer already owns */
		int idx = -1;
		struct piece_info *api;
		SLIST_FOREACH(api, &tp->active_pieces, owner_entry) {
			if (api->requested < piece_fetch_len(t, api->piece)) {
				idx = (int)api->piece;
				break;
			}
		}
		/* Don't pick a new piece if already at cap; finish requesting existing ones */
		int max_pp = t->max_pieces_per_peer ? t->max_pieces_per_peer : 4;
		if (t->piece_length > 0) {
			int bpp = (int)((t->piece_length + BLOCK_SIZE - 1) / BLOCK_SIZE);
			int needed = (limit + bpp - 1) / bpp;
			if (needed > max_pp) max_pp = needed;
		}
		if (idx < 0 && tp->active_count >= max_pp)
			break;
		/* If no existing piece, pick a new one */
		if (idx < 0)
			idx = t->picker(t, tp->peer, t->picker_ctx);
		/* Hold off a piece with no hash to check it against yet. */
		if (idx >= 0 && !piece_verifiable(t, (uint32_t)idx)) {
			piece_park(t, (uint32_t)idx);
			if (++parked_now > (int)t->piece_count)
				break;
			continue;
		}
		if (idx < 0) {
			if (mbt_peer_bitfield(tp->peer))
				mbt_log_debug(MBT_LOG_TORRENT, "drive_peer: picker returned -1 (have=%u/%u)",
				              t->have_count, t->piece_count);
			/* picker returned -1: every piece this peer has is already fully
			 * requested. Near completion, flag endgame so on_piece cancels
			 * duplicates per-block and accepts blocks from any peer. The
			 * actual tail recovery rides the request-timeout scanner, which
			 * frees a stalled piece (choked/slow owner) and re-drives it to
			 * other peers; that path is owner-accounted, so it cannot orphan
			 * the outstanding counter the way ad-hoc duplicate requests do.
			 * (A true multi-peer duplicate-request endgame needs per-block,
			 * per-piece request tracking across peers -- see notes.) */
			if (t->piece_count > 0) {
				uint32_t remaining = t->piece_count - t->have_count;
				if (remaining > 0 && remaining <= ENDGAME_THRESHOLD && !t->endgame) {
					t->endgame = 1;
					mbt_log_debug(MBT_LOG_TORRENT, "entering endgame mode (%u pieces remaining)", remaining);
				}
			}
			break;
		}

		if (mbt_bitmap_isset(t->have, idx) > 0)
			continue;

		struct piece_info *pi = piece_info_find(t, (uint32_t)idx);
		size_t pi_len = piece_fetch_len(t, (uint32_t)idx);

		/* Already fully requested — skip */
		if (pi && pi->requested >= pi_len)
			continue;

		if (!pi) {
			pi = piece_info_alloc(t, (uint32_t)idx);
			if (!pi) break;
			piece_assign(pi, tp);
			pi->last_activity = now_usec();
		}

		/* Request unrequested blocks for this piece */
		size_t off;
		int blocked = 0;
		for (off = pi->requested; off < pi_len && tp->outstanding < limit; off += BLOCK_SIZE) {
			uint32_t req_len = MIN(BLOCK_SIZE, pi_len - off);
			if (mbt_ratelimit_delay(t->download_limit, req_len) > 0 ||
			    mbt_ratelimit_delay(mbt_session_get_download_limit(t->session), req_len) > 0) {
				blocked = 1;
				break;
			}
			mbt_ratelimit_consume(t->download_limit, req_len);
			mbt_ratelimit_consume(mbt_session_get_download_limit(t->session), req_len);
			mbt_peer_send_request(tp->peer, idx, off, req_len);
			tp->outstanding++;
		}
		pi->requested = MIN(off, pi_len);   /* the last block can be short */
		if (pi->requested >= pi_len)
			bucket_piece_complete(t, pi->piece);
		if (blocked) break;
	}

}

static void
torrent_ratelimit_retry(struct mbt_ev_timer *timer, void *arg)
{
	struct mbt_torrent *t = arg;
	mbt_ev_timer_free(timer);
	t->ratelimit_timer = NULL;

	struct torrent_peer *tp;
	TAILQ_FOREACH(tp, &t->peers, entry) {
		if (tp->failures < 10 && tp->peer && !mbt_peer_choked(tp->peer))
			torrent_drive_peer(t, tp);
	}

	/* If still incomplete and no timer was scheduled, retry in 10ms */
	if (!t->ratelimit_timer && t->have_count < t->piece_count)
		mbt_ev_timer_new(t->ev, &t->ratelimit_timer, 10000, torrent_ratelimit_retry, t);
}

static void
torrent_request_metadata(struct mbt_torrent *t, struct torrent_peer *tp)
{
	if (t->error)
		return;

	/*
	 * Request only the metadata pieces we don't yet have, capped to a small
	 * in-flight window. Peers (e.g. transmission) limit outstanding
	 * ut_metadata requests and silently drop the excess, so blasting all
	 * pieces at once stalls after the first few. metadata_recv is the source
	 * of truth; this is re-driven from the timeout scanner until complete.
	 */
	enum { METADATA_REQ_WINDOW = 4 };
	int sent = 0;
	for (int i = 0; i < t->metadata_pieces && sent < METADATA_REQ_WINDOW; i++) {
		if (t->metadata_recv && mbt_bitmap_isset(t->metadata_recv, i) > 0)
			continue; /* already have this piece */
		if (mbt_peer_send_metadata_request(tp->peer, i) == 0)
			sent++;
	}
	mbt_log_debug(MBT_LOG_TORRENT, "metadata: requested %d piece(s) (have %zu/%zu bytes)",
	              sent, t->metadata_have, t->metadata_len);
}

/* --- Public API --- */

int
mbt_torrent_new(struct mbt_torrent **out, struct mbt_torrent_config *cfg)
{
	ASSERT_RETURN(out, -EINVAL);
	ASSERT_RETURN(cfg, -EINVAL);
	ASSERT_RETURN(cfg->ev, -EINVAL);
	ASSERT_RETURN(cfg->ih, -EINVAL);
	ASSERT_RETURN(cfg->peer_id, -EINVAL);
#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
	fuzz_now = 1000000000000ULL;   /* each run starts at the same time */
#endif
	struct mbt_torrent *t;

	t = calloc(1, sizeof(*t));
	if (!t)
		return -ENOMEM;

	t->ev = cfg->ev;
	t->ih = mbt_infohash_ref(cfg->ih);
	memcpy(t->peer_id, cfg->peer_id, 20);
	t->storage = mbt_storage_ref(cfg->storage);
	if (cfg->data_dir)
		t->data_dir = strdup(cfg->data_dir);
	t->picker = cfg->picker ? cfg->picker : mbt_picker_rarest;
	t->picker_ctx = cfg->picker_ctx;
	t->timers = cfg->timers;
	t->webseed_policy = cfg->webseed;
	t->no_upload = cfg->no_upload;
	t->seed_mode = cfg->seed;
	if (cfg->resume && cfg->resume_len > 0 && (t->resume = malloc(cfg->resume_len))) {
		memcpy(t->resume, cfg->resume, cfg->resume_len);
		t->resume_len = cfg->resume_len;
	}

	mbt_peerdb_init(&t->peerdb);
	TAILQ_INIT(&t->peers);
	TAILQ_INIT(&t->gone);

	/* Start timeout scanner */
	uint64_t timeout_interval = t->timers.request_timeout_ms > 0
	    ? (uint64_t)t->timers.request_timeout_ms * 1000ULL
	    : 5 * 1000000ULL;
	mbt_ev_timer_new(t->ev, &t->timeout_timer, timeout_interval, torrent_timeout_cb, t);
	mbt_ev_timer_new(t->ev, &t->choke_timer, (uint64_t)t->timers.choke_interval_ms * 1000ULL, torrent_choke_cb, t);
	mbt_ev_timer_new(t->ev, &t->pex_timer, (uint64_t)t->timers.pex_interval_ms * 1000ULL, torrent_pex_cb, t);

	*out = t;
	return 0;
}

void
mbt_torrent_free(struct mbt_torrent *t)
{
	if (!t)
		return;

	if (t->move)
		move_finish(t, -ECANCELED);
	webseed_set_free(t->webseeds);
	t->webseeds = NULL;
	torrent_source_clear(t);
	free(t->resume);

	/* Free peers: the removed ones first, before their conns go. */
	if (t->gone_timer)
		mbt_ev_timer_free(t->gone_timer);
	torrent_gone_free(t);
	while (!TAILQ_EMPTY(&t->peers)) {
		struct torrent_peer *tp = TAILQ_FIRST(&t->peers);
		TAILQ_REMOVE(&t->peers, tp, entry);
		mbt_peer_free(tp->peer);
		free(tp);
	}

	/* Free active pieces */
	for (int _b = 0; _b < PIECE_TABLE_BUCKETS; _b++) {
		struct piece_info *pi, *npi;
		SLIST_FOREACH_SAFE(pi, &t->piece_table[_b], table_entry, npi) {
			free(pi->data);
			if (pi->blocks) mbt_bitmap_unref(pi->blocks);
			free(pi);
		}
	}
	bucket_free(t);

	if (t->timeout_timer)
		mbt_ev_timer_free(t->timeout_timer);
	if (t->choke_timer)
		mbt_ev_timer_free(t->choke_timer);
	if (t->pex_timer)
		mbt_ev_timer_free(t->pex_timer);
	if (t->ratelimit_timer)
		mbt_ev_timer_free(t->ratelimit_timer);
	if (t->verify_timer)
		mbt_ev_timer_free(t->verify_timer);
	free(t->verify_buf);
	mbt_peerdb_free(&t->peerdb);
	mbt_bitmap_unref(t->have);
	mbt_bitmap_unref(t->checked);
	mbt_bitmap_unrefp(&t->metadata_recv);
	free(t->metadata);
	free(t->name);
	if (t->files) {
		for (int i = 0; i < t->file_count; i++)
			free(t->files[i].path);
		free(t->files);
	}
	layers_fetch_free(t);
	free(t->layers);
	free(t->file_layer);
	free(t->data_dir);
	mbt_infohash_unref(t->ih);
	mbt_infohash_unrefp(&t->ih_v2);
	mbt_infohash_unrefp(&t->swarm_v2);
	mbt_ratelimit_free(t->upload_limit);
	mbt_ratelimit_free(t->download_limit);
	if (t->storage_h && t->storage->ops->close)
		t->storage->ops->close(t->storage_h);
	mbt_storage_unref(t->storage);
	free(t);
}

void
mbt_torrent_set_callbacks(struct mbt_torrent *t, struct mbt_torrent_callbacks *cb, void *arg)
{
	t->cb = *cb;
	t->cb_arg = arg;
}

struct mbt_peerdb *
mbt_torrent_peerdb(struct mbt_torrent *t)
{
	return &t->peerdb;
}






static void
metadata_files_free(struct mbt_torrent *t)
{
	for (int i = 0; t->files && i < t->file_count; i++)
		free(t->files[i].path);
	free(t->files);
	t->files = NULL;
	t->file_count = 0;
	t->has_pad = 0;
	t->v2_only = 0;
	t->total_length = 0;
	layers_fetch_free(t);
	free(t->layers);
	free(t->file_layer);
	t->layers = NULL;
	t->file_layer = NULL;
}

/* Open storage and start a verify of data already there. */
/*
 * Seed mode: take each piece as had, with no verify. The completion
 * callbacks run from the loop, as after a verify.
 */
static int
seed_attach(struct mbt_torrent *t)
{
	if (!t->checked && mbt_bitmap_new_bits(&t->checked, t->piece_count) < 0)
		return -ENOMEM;
	for (uint32_t i = 0; i < t->piece_count; i++)
		if (mbt_bitmap_isset(t->have, i) <= 0) {
			mbt_bitmap_set(t->have, i);
			t->have_count++;
			bucket_piece_complete(t, i);
		}
	t->verify_cursor = t->piece_count;
	return mbt_ev_timer_new(t->ev, &t->verify_timer, 0, verify_tick, t);
}

/* Seed mode: hash a piece at its first read for upload. */
static int
seed_check(struct mbt_torrent *t, uint32_t piece, const uint8_t *buf, size_t len)
{
	uint8_t digest[20];

	if (!t->checked || mbt_bitmap_isset(t->checked, piece) > 0)
		return 0;
	if (!piece_hash_ok(t, piece, buf, len, digest)) {
		mbt_log_warn(MBT_LOG_TORRENT, "seed piece %u does not match its hash", piece);
		t->hash_failures++;
		torrent_fail(t, -EIO);
		return -EIO;
	}
	mbt_bitmap_set(t->checked, piece);
	return 0;
}

/* A list of [size, mtime sec, mtime nsec] for each file with data on disk. */
static int
resume_stamps(struct mbt_torrent *t, struct mbt_be_value **out)
{
	_cleanup_be_ struct mbt_be_value *list = NULL;
	int rv;

	if (!t->storage_h || !t->storage->ops->stamp)
		return -ENOTSUP;
	if ((rv = mbt_be_list_new(&list)) < 0)
		return rv;
	for (int i = 0; i < t->file_count; i++) {
		_cleanup_be_ struct mbt_be_value *l = NULL, *v = NULL;
		struct mbt_file_stamp st;
		int64_t f[3];

		if (t->files[i].pad)
			continue;
		if ((rv = t->storage->ops->stamp(t->storage_h, i, &st)) < 0)
			return rv;
		f[0] = (int64_t)st.size;
		f[1] = st.mtime_sec;
		f[2] = st.mtime_nsec;
		if ((rv = mbt_be_list_new(&l)) < 0)
			return rv;
		for (int k = 0; k < 3; k++) {
			if ((rv = mbt_be_integer_new(&v, f[k])) < 0)
				return rv;
			mbt_be_list_append(l, v);
			mbt_be_unrefp(&v);
		}
		mbt_be_list_append(list, l);
	}
	*out = list;
	list = NULL;
	return 0;
}

int
mbt_torrent_resume_data(struct mbt_torrent *t, void **out, size_t *len)
{
	_cleanup_be_ struct mbt_be_value *d = NULL, *stamps = NULL;
	unsigned char *enc;
	uint8_t *bits;
	size_t nbytes;
	int rv;

	ASSERT_RETURN(t && out && len, -EINVAL);
	/* Bits from a partial verify would mark the rest as missing. */
	if (!t->have || t->verifying || t->move)
		return -EAGAIN;
	if ((rv = resume_stamps(t, &stamps)) < 0)
		return rv;
	nbytes = mbt_bitmap_bytes(t->have);
	if ((bits = malloc(nbytes)) == NULL)
		return -ENOMEM;
	mbt_bitmap_raw(t->have, bits, nbytes);
	rv = mbt_be_dict_new(&d);
	if (rv == 0)
		rv = mbt_be_dict_append(d, "files", stamps);
	if (rv == 0)
		rv = mbt_be_dict_append_string(d, "pieces", bits, nbytes);
	free(bits);
	if (rv < 0 || (rv = mbt_be_value_encode(d, &enc, len)) < 0)
		return rv;
	*out = enc;
	return 0;
}

/* Take the saved have bits if the files are as they were. Returns 1 if taken. */
static int
resume_apply(struct mbt_torrent *t)
{
	_cleanup_be_ struct mbt_be_value *d = NULL, *now = NULL;
	struct mbt_be_value *saved, *bits, *a, *b;
	size_t nbytes = (t->piece_count + 7) / 8;
	const uint8_t *p;

	if (mbt_be_value_parse(t->resume, t->resume_len, &d) <= 0 || d->type != BE_DICTIONARY ||
	    resume_stamps(t, &now) < 0)
		return 0;
	saved = mbt_be_find(d, "files");
	bits = mbt_be_find(d, "pieces");
	if (!saved || saved->type != BE_LIST || !bits || bits->type != BE_STRING ||
	    bits->string.len != nbytes)
		return 0;
	/* Same stamps in the same order. Encoded lists compare as bytes. */
	a = TAILQ_FIRST(&saved->listhead);
	b = TAILQ_FIRST(&now->listhead);
	for (; a && b; a = TAILQ_NEXT(a, next), b = TAILQ_NEXT(b, next)) {
		struct mbt_be_value *x = TAILQ_FIRST(&a->listhead), *y = TAILQ_FIRST(&b->listhead);

		if (a->type != BE_LIST)
			return 0;
		for (; x && y; x = TAILQ_NEXT(x, next), y = TAILQ_NEXT(y, next))
			if (x->type != BE_INTEGER || x->integer != y->integer)
				return 0;
		if (x || y)
			return 0;
	}
	if (a || b)
		return 0;
	p = bits->string.buf;
	for (uint32_t i = 0; i < t->piece_count; i++)
		if ((p[i / 8] & (0x80 >> (i % 8))) && mbt_bitmap_isset(t->have, i) <= 0) {
			mbt_bitmap_set(t->have, i);
			t->have_count++;
			bucket_piece_complete(t, i);
		}
	return 1;
}

static int
storage_attach(struct mbt_torrent *t)
{
	if (t->storage && t->storage->ops->open) {
		int rv = t->storage->ops->open(t->storage->ctx, t, &t->storage_h);

		if (rv < 0) {
			mbt_log_warn(MBT_LOG_STORAGE, "storage open failed: %s", strerror(-rv));
			return rv;
		}
	}
	t->no_download = t->storage_h && t->storage->ops->read_only &&
	                 t->storage->ops->read_only(t->storage_h) > 0;
	if (t->storage_h && t->storage->ops->read_piece && !t->verifying && t->seed_mode)
		return seed_attach(t);
	if (t->resume) {
		int ok = t->storage_h && !t->verifying && resume_apply(t);

		free(t->resume);
		t->resume = NULL;
		if (ok) {
			mbt_log_info(MBT_LOG_TORRENT, "resume data: %u of %u pieces, no verify",
			             t->have_count, t->piece_count);
			t->verify_cursor = t->piece_count;
			return mbt_ev_timer_new(t->ev, &t->verify_timer, 0, verify_tick, t);
		}
		mbt_log_info(MBT_LOG_TORRENT, "resume data does not match the files: verify");
	}
	if (t->storage_h && t->storage->ops->read_piece && !t->verifying) {
		t->verify_buf = malloc(t->piece_length);
		if (t->verify_buf) {
			t->verifying = 1;
			t->verify_cursor = 0;
			mbt_ev_timer_new(t->ev, &t->verify_timer, 0, verify_tick, t);
		}
	}
	return 0;
}

/* Fill the torrent from an info dict. On failure the caller clears it. */
static int
metadata_parse(struct mbt_torrent *t, const void *info, size_t len)
{
	struct mbt_info in;
	int rv;

	if ((rv = info_parse(&in, info, len)) < 0)
		return rv;
	/* With no name in info, the magnet name names the data directory. */
	if (!in.name && t->name) {
		char *name = info_clean_name(t->name, strlen(t->name));

		if (!name) {
			info_clear(&in);
			return -ENOMEM;
		}
		free(t->name);
		t->name = name;
	}
	if (in.name) {
		free(t->name);
		t->name = in.name;
	}
	t->piece_length = in.piece_length;
	t->is_private = in.is_private;
	t->files = in.files;
	t->file_count = in.file_count;
	t->has_pad = in.has_pad;
	t->total_length = in.total_length;
	t->piece_count = in.piece_count;
	t->v2_only = in.v2_only;
	t->pieces_hash_len = in.v2_only ? 0 : (size_t)in.piece_count * 20;
	t->pieces_hash = in.v2_only ? NULL : t->metadata + in.pieces_off;
	if (in.meta_version == 2)
		return torrent_set_v2(t, in.sha256);
	return 0;
}

int
mbt_torrent_set_metadata(struct mbt_torrent *t, const void *info, size_t len)
{
	ASSERT_RETURN(t, -EINVAL);
	ASSERT_RETURN(info, -EINVAL);
	int rv;

	/* Already have metadata parsed — skip */
	if (t->piece_count > 0)
		return 0;

	/* Store raw metadata for BEP 9 serving. It replaces a partial fetch. */
	if (t->metadata != info) {
		uint8_t *copy = malloc(len);

		if (!copy)
			return -ENOMEM;
		memcpy(copy, info, len);
		free(t->metadata);
		mbt_bitmap_unrefp(&t->metadata_recv);
		t->metadata = copy;
		t->metadata_len = len;
		t->metadata_have = 0;
		t->metadata_pieces = 0;
	}

	rv = metadata_parse(t, info, len);
	if (rv < 0) {
		metadata_files_free(t);
		t->piece_count = 0;
		t->pieces_hash = NULL;
		t->pieces_hash_len = 0;
		if (t->metadata != info) {
			free(t->metadata);
			t->metadata = NULL;
			t->metadata_len = 0;
		}
		return rv;
	}

	/* Allocate bucket queue entries */
	t->piece_entries = calloc(t->piece_count, sizeof(*t->piece_entries));
	if (t->piece_entries)
		bucket_init(t);

	/* Allocate have bitmap */
	mbt_bitmap_new_bits(&t->have, t->piece_count);

	rv = storage_attach(t);
	if (rv < 0) {
		t->error = rv;
		return rv;
	}
	if (t->cb.on_metadata)
		t->cb.on_metadata(t, t->cb_arg);
	return 0;
}

int
mbt_torrent_set_storage(struct mbt_torrent *t, struct mbt_storage *st, const char *data_dir)
{
	ASSERT_RETURN(t, -EINVAL);
	ASSERT_RETURN(st, -EINVAL);
	struct torrent_peer *tp;
	char *dir = NULL;
	int rv;

	if (!st)
		return -EINVAL;
	if (t->storage)
		return -EBUSY;
	if (data_dir && (dir = strdup(data_dir)) == NULL)
		return -ENOMEM;
	t->storage = mbt_storage_ref(st);
	if (t->piece_count > 0 && (rv = storage_attach(t)) < 0) {
		mbt_storage_unref(t->storage);
		t->storage = NULL;
		free(dir);
		return rv;
	}
	if (dir) {
		free(t->data_dir);
		t->data_dir = dir;
	}
	TAILQ_FOREACH(tp, &t->peers, entry)
		torrent_drive_peer(t, tp);
	return 0;
}

/* --- Moving to another storage --- */

/*
 * Order matters for a crash: the new data is durable, then saved state points
 * to it, then the old data goes. At each step one whole copy can be found.
 */
static int
move_commit(struct mbt_torrent *t, struct torrent_move *m)
{
	struct mbt_storage *old = t->storage, *dst = m->dst;
	struct mbt_storage_handle *old_h = t->storage_h;
	char *old_dir = t->data_dir;
	int rv = 0;

	if (dst->ops->sync)
		rv = dst->ops->sync(m->h);
	else
		mbt_log_warn(MBT_LOG_STORAGE, "move: target storage cannot sync");
	if (rv < 0)
		return rv;

	if (m->data_dir)
		t->data_dir = m->data_dir;
	if (t->session && (rv = mbt_session_save_torrent(t->session, t)) < 0) {
		t->data_dir = old_dir;
		return rv;
	}
	if (m->data_dir) {
		free(old_dir);
		m->data_dir = NULL;
	}

	t->storage = dst;
	t->storage_h = m->h;
	m->dst = NULL;
	if (dst->ops->mark)
		dst->ops->mark(dst->ctx, t, 0);
	rv = old->ops->remove(old_h);
	if (rv < 0)
		mbt_log_warn(MBT_LOG_STORAGE, "move: cannot delete old data: %s", strerror(-rv));
	old->ops->close(old_h);
	mbt_storage_unref(old);
	return 0;
}

static void
move_finish(struct mbt_torrent *t, int err)
{
	struct torrent_move *m = t->move;

	t->move = NULL;
	if (m->timer)
		mbt_ev_timer_free(m->timer);
	if (err == 0)
		err = move_commit(t, m);
	if (err < 0) {
		mbt_log_warn(MBT_LOG_STORAGE, "move failed: %s", strerror(-err));
		m->dst->ops->remove(m->h);
		m->dst->ops->close(m->h);
		if (m->dst->ops->mark)
			m->dst->ops->mark(m->dst->ctx, t, 0);
	}
	mbt_storage_unref(m->dst);
	free(m->buf);
	free(m->data_dir);
	m->cb(t, err, m->arg);
	free(m);
}

/* Copy one piece, then read it back from dst and check its hash. */
static int
move_copy_piece(struct mbt_torrent *t, struct torrent_move *m, uint32_t piece, size_t plen)
{
	uint8_t digest[20];
	int rv;

	rv = t->storage->ops->read_piece(t->storage_h, piece, m->buf, plen);
	if (rv < 0)
		return rv;
	rv = m->dst->ops->write_piece(m->h, piece, m->buf, plen);
	if (rv < 0)
		return rv;
	rv = m->dst->ops->read_piece(m->h, piece, m->buf, plen);
	if (rv < 0)
		return rv;
	return piece_hash_ok(t, piece, m->buf, plen, digest) ? 0 : -EIO;
}

static void
move_tick(struct mbt_ev_timer *timer, void *arg)
{
	struct mbt_torrent *t = arg;
	struct torrent_move *m = t->move;
	size_t copied = 0;

	while (m->cursor < t->piece_count && copied < MOVE_BATCH_BYTES) {
		uint32_t piece = m->cursor;
		size_t plen = piece_length_for(t, piece);

		if (mbt_bitmap_isset(t->have, piece) > 0) {
			int rv = move_copy_piece(t, m, piece, plen);

			if (rv < 0) {
				move_finish(t, rv);
				return;
			}
			copied += plen;
		}
		m->cursor++;
	}
	if (m->cursor < t->piece_count) {
		mbt_ev_timer_mod(timer, 0);
		return;
	}
	move_finish(t, 0);
}

int
mbt_torrent_move_storage(struct mbt_torrent *t, struct mbt_storage *dst, const char *data_dir,
                         mbt_torrent_move_cb cb, void *arg)
{
	ASSERT_RETURN(t, -EINVAL);
	ASSERT_RETURN(dst, -EINVAL);
	ASSERT_RETURN(cb, -EINVAL);
	const struct mbt_storage_ops *src_ops, *dst_ops;
	struct torrent_move *m;
	int rv;

	if (!dst || !cb || !t->storage_h || dst == t->storage)
		return -EINVAL;
	if (t->error)
		return t->error;
	if (t->move || t->verifying)
		return -EBUSY;
	src_ops = t->storage->ops;
	dst_ops = dst->ops;
	if (!src_ops->read_piece || !src_ops->remove || !dst_ops->open || !dst_ops->write_piece ||
	    !dst_ops->read_piece || !dst_ops->remove)
		return -ENOTSUP;
	if (dst_ops->exists) {
		rv = dst_ops->exists(dst->ctx, t);
		if (rv != 0)
			return rv < 0 ? rv : -EEXIST;
	}
	if (dst_ops->mark && (rv = dst_ops->mark(dst->ctx, t, 1)) < 0)
		return rv;
	if ((m = calloc(1, sizeof(*m))) == NULL) {
		if (dst_ops->mark)
			dst_ops->mark(dst->ctx, t, 0);
		return -ENOMEM;
	}
	m->cb = cb;
	m->arg = arg;
	m->buf = malloc(t->piece_length);
	m->data_dir = data_dir ? strdup(data_dir) : NULL;
	if (!m->buf || (data_dir && !m->data_dir)) {
		rv = -ENOMEM;
		goto fail;
	}
	rv = dst_ops->open(dst->ctx, t, &m->h);
	if (rv < 0)
		goto fail;
	rv = mbt_ev_timer_new(t->ev, &m->timer, 0, move_tick, t);
	if (rv < 0) {
		dst_ops->remove(m->h);
		dst_ops->close(m->h);
		goto fail;
	}
	m->dst = mbt_storage_ref(dst);
	t->move = m;
	return 0;

fail:
	if (dst_ops->mark)
		dst_ops->mark(dst->ctx, t, 0);
	free(m->buf);
	free(m->data_dir);
	free(m);
	return rv;
}

int
mbt_torrent_add_peer(struct mbt_torrent *t, struct mbt_conn *conn, enum mbt_peer_source source)
{
	return torrent_add_peer_ih(t, conn, source, t->ih);
}

/* A peer we dial with ih: the v1 hash, or the v2 swarm hash of a hybrid. */
int
torrent_add_peer_ih(struct mbt_torrent *t, struct mbt_conn *conn, enum mbt_peer_source source,
                    struct mbt_infohash *ih)
{
	struct mbt_infohash *v2 = torrent_swarm_v2(t);
	struct torrent_peer *tp;
	struct mbt_peer *peer;
	int rv;

	tp = calloc(1, sizeof(*tp));
	if (!tp)
		return -ENOMEM;
	TAILQ_INIT(&tp->pending_sends);
	tp->am_choking = 1; /* BEP 3: connections start choked */

	rv = peer_new_alt(&peer, t->ev, conn, ih, v2 ? (ih == v2 ? t->ih : v2) : NULL, t->peer_id,
	                  t->piece_count, source, &torrent_peer_cbs, t);
	if (rv < 0) {
		free(tp);
		return rv;
	}
	mbt_peer_set_keepalive(peer, t->timers.keepalive_interval_ms);

	mbt_peer_set_our_metadata_size(peer, t->metadata_len);
	if (mbt_session_reqq(t->session) > 0)
		mbt_peer_set_our_reqq(peer, mbt_session_reqq(t->session));
	if (mbt_session_listen_port(t->session) > 0)
		mbt_peer_set_our_listen_port(peer, mbt_session_listen_port(t->session));

	tp->peer    = peer;
	tp->torrent = t;
	tp->source  = source;
	mbt_peer_set_user(peer, tp);
	tp->last_recv = now_sec();
	/* New peers start at the tail: they are choked and unproven. They earn
	 * their way toward the head (where the unchoked, actively-delivering peers
	 * sit) via the bytes_from reorder on each block received. */
	TAILQ_INSERT_TAIL(&t->peers, tp, entry);
	t->peer_count++;

	return 0;
}

int
mbt_torrent_add_peer_incoming(struct mbt_torrent *t, struct mbt_conn *conn,
                              const uint8_t ext[8], const uint8_t their_id[20])
{
	return torrent_add_peer_incoming_ih(t, conn, ext, their_id, t->ih);
}

/* An incoming peer that asked for ih: the v1 hash or the v2 swarm hash. */
int
torrent_add_peer_incoming_ih(struct mbt_torrent *t, struct mbt_conn *conn,
                             const uint8_t ext[8], const uint8_t their_id[20],
                             struct mbt_infohash *ih)
{
	struct torrent_peer *tp;
	struct mbt_peer *peer;
	int rv;

	tp = calloc(1, sizeof(*tp));
	if (!tp)
		return -ENOMEM;
	TAILQ_INIT(&tp->pending_sends);
	tp->am_choking = 1; /* BEP 3: connections start choked */

	rv = mbt_peer_new_incoming(&peer, t->ev, conn, ih, t->peer_id,
	                           t->piece_count, MBT_SOURCE_INCOMING, ext, their_id,
	                           t->metadata_len, mbt_session_listen_port(t->session),
	                           &torrent_peer_cbs, t);
	if (rv < 0) {
		free(tp);
		return rv;
	}
	mbt_peer_set_keepalive(peer, t->timers.keepalive_interval_ms);

	tp->peer    = peer;
	tp->torrent = t;
	tp->source  = MBT_SOURCE_INCOMING;
	mbt_peer_set_user(peer, tp);
	tp->last_recv = now_sec();
	/* New peers start at the tail: they are choked and unproven. They earn
	 * their way toward the head (where the unchoked, actively-delivering peers
	 * sit) via the bytes_from reorder on each block received. */
	TAILQ_INSERT_TAIL(&t->peers, tp, entry);
	t->peer_count++;

	/* A peer with no BEP 10 is active already. */
	if (!(mbt_peer_flags(peer) & MBT_PEER_FLAG_EXTENSION))
		on_active(peer, t);

	return 0;
}

struct mbt_infohash *
mbt_torrent_infohash(struct mbt_torrent *t)
{
	return t->ih;
}

struct mbt_infohash *
mbt_torrent_infohash_v2(struct mbt_torrent *t)
{
	return t->ih_v2;
}

/* A second swarm hash, or NULL when t->ih is the v2 swarm hash already. */
struct mbt_infohash *
torrent_swarm_v2(struct mbt_torrent *t)
{
	if (t->v2_only || !t->swarm_v2 || mbt_infohash_cmp(t->swarm_v2, t->ih) == 0)
		return NULL;
	return t->swarm_v2;
}

/* Take the BEP 52 hash, from metadata or a magnet. */
int
torrent_set_v2(struct mbt_torrent *t, const uint8_t sha256[32])
{
	struct mbt_infohash *v2, *swarm;
	char hex[65];
	int rv;

	if (t->ih_v2 && memcmp(t->ih_v2->hash_sha256, sha256, 32) == 0)
		return 0;
	mbt_hex_encode((unsigned char *)sha256, 32, hex, sizeof(hex));
	if ((rv = mbt_infohash_new(&v2, MBT_INFOHASH_SHA256, hex)) < 0)
		return rv;
	hex[40] = '\0';
	if ((rv = mbt_infohash_new(&swarm, MBT_INFOHASH_SHA1, hex)) < 0) {
		mbt_infohash_unref(v2);
		return rv;
	}
	mbt_infohash_unrefp(&t->ih_v2);
	mbt_infohash_unrefp(&t->swarm_v2);
	t->ih_v2 = v2;
	t->swarm_v2 = swarm;
	return 0;
}

mbt_picker_fn
mbt_torrent_picker(const struct mbt_torrent *t)
{
	return t->picker;
}

const char *
mbt_torrent_name(struct mbt_torrent *t)
{
	return t->name;
}

const char *
mbt_torrent_data_dir(struct mbt_torrent *t)
{
	return t->data_dir;
}

const void *
mbt_torrent_metadata(struct mbt_torrent *t, size_t *len_out)
{
	if (len_out) *len_out = t->metadata_len;
	return t->metadata;
}

float
mbt_torrent_progress(struct mbt_torrent *t)
{
	if (!t->piece_count)
		return 0.0f;
	return (float)t->have_count / (float)t->piece_count;
}

int
mbt_torrent_complete(struct mbt_torrent *t)
{
	return t->piece_count > 0 && t->have_count == t->piece_count;
}

enum mbt_torrent_state
mbt_torrent_state(struct mbt_torrent *t)
{
	if (t->error)
		return MBT_TORRENT_ERROR;
	if (t->piece_count == 0)
		return MBT_TORRENT_INIT;
	if (!t->storage)
		return MBT_TORRENT_NO_STORAGE;
	if (t->verifying)
		return MBT_TORRENT_VERIFYING;
	if (t->have_count == t->piece_count)
		return MBT_TORRENT_SEEDING;

	if (webseed_set_busy(t->webseeds))
		return MBT_TORRENT_DOWNLOADING;

	/* Check if any unchoked peer has a piece we need */
	struct torrent_peer *tp;
	TAILQ_FOREACH(tp, &t->peers, entry) {
		if (tp->failures >= 10 || !tp->peer) continue;
		if (mbt_peer_choked(tp->peer)) continue;
		struct mbt_bitmap *bf = mbt_peer_bitfield(tp->peer);
		if (!bf) continue;
		for (uint32_t i = 0; i < t->piece_count; i++) {
			if (mbt_bitmap_isset(t->have, i) <= 0 &&
			    mbt_bitmap_isset(bf, i) > 0)
				return MBT_TORRENT_DOWNLOADING;
		}
	}
	return MBT_TORRENT_STALLED;
}

int
mbt_torrent_is_private(struct mbt_torrent *t)
{
	return t->is_private;
}
uint32_t
mbt_torrent_piece_count(struct mbt_torrent *t)
{
	return t->piece_count;
}

uint32_t
mbt_torrent_piece_length(struct mbt_torrent *t)
{
	return t->piece_length;
}

uint32_t
mbt_torrent_have_count(struct mbt_torrent *t)
{
	return t->have_count;
}

uint64_t
mbt_torrent_bytes_downloaded(struct mbt_torrent *t)
{
	uint64_t total = t->down_gone;
	struct torrent_peer *tp;
	TAILQ_FOREACH(tp, &t->peers, entry)
		total += tp->total_down;
	return total;
}

uint64_t
mbt_torrent_bytes_uploaded(struct mbt_torrent *t)
{
	uint64_t total = t->up_gone;
	struct torrent_peer *tp;
	TAILQ_FOREACH(tp, &t->peers, entry)
		total += tp->total_up;
	return total;
}

void
mbt_torrent_bytes_by_source(struct mbt_torrent *t, struct mbt_source_bytes *out)
{
	struct torrent_peer *tp;

	memcpy(out, t->gone_by_source, sizeof(t->gone_by_source));
	TAILQ_FOREACH(tp, &t->peers, entry) {
		out[tp->source].downloaded += tp->total_down;
		out[tp->source].uploaded += tp->total_up;
	}
}

uint64_t
mbt_torrent_hash_failures(struct mbt_torrent *t)
{
	return t->hash_failures;
}

int
mbt_torrent_peer_count(struct mbt_torrent *t)
{
	return t->peer_count;
}

struct mbt_peer *
mbt_torrent_peer_at(struct mbt_torrent *t, int idx)
{
	struct torrent_peer *tp = TAILQ_FIRST(&t->peers);
	for (int i = 0; tp && i < idx; i++) tp = TAILQ_NEXT(tp, entry);
	return tp ? tp->peer : NULL;
}
int
mbt_torrent_error(struct mbt_torrent *t)
{
	return t->error;
}

int
mbt_torrent_has_metadata(struct mbt_torrent *t)
{
	return t->piece_count > 0;
}

int
mbt_torrent_has_piece(struct mbt_torrent *t, uint32_t piece)
{
	if (!t->have || piece >= t->piece_count)
		return 0;
	return mbt_bitmap_isset(t->have, piece) > 0;
}

size_t
mbt_torrent_piece_size(struct mbt_torrent *t, uint32_t piece)
{
	if (piece >= t->piece_count)
		return 0;
	return piece_length_for(t, piece);
}

uint64_t
mbt_torrent_data_length(struct mbt_torrent *t)
{
	uint64_t n = 0;

	for (int i = 0; i < t->file_count; i++)
		if (!t->files[i].pad)
			n += t->files[i].length;
	return n;
}

/* The bytes of a piece in real files: padding does not count. */
size_t
mbt_torrent_piece_data_length(struct mbt_torrent *t, uint32_t piece)
{
	uint64_t start, end, n = 0;

	if (piece >= t->piece_count)
		return 0;
	start = (uint64_t)piece * t->piece_length;
	end = start + piece_length_for(t, piece);
	for (int i = 0; i < t->file_count; i++) {
		const struct mbt_file *f = &t->files[i];
		uint64_t a = f->offset > start ? f->offset : start;
		uint64_t b = f->offset + f->length < end ? f->offset + f->length : end;

		if (f->offset >= end)
			break;
		if (!f->pad && b > a)
			n += b - a;
	}
	return (size_t)n;
}

int
mbt_torrent_read_piece(struct mbt_torrent *t, uint32_t piece, void *buf, size_t len)
{
	ASSERT_RETURN(t, -EINVAL);
	ASSERT_RETURN(buf, -EINVAL);
	size_t plen = mbt_torrent_piece_size(t, piece);

	if (plen == 0)
		return -ERANGE;
	if (len < plen)
		return -EMSGSIZE;
	if (!mbt_torrent_has_piece(t, piece))
		return -ENOENT;
	if (!t->storage_h || !t->storage->ops->read_piece)
		return -ENOTSUP;
	return t->storage->ops->read_piece(t->storage_h, piece, buf, plen);
}

struct mbt_bitmap *
mbt_torrent_have_bitmap(struct mbt_torrent *t)
{
	return t ? t->have : NULL;
}

int
mbt_torrent_piece_active(struct mbt_torrent *t, uint32_t piece)
{
	if (piece >= t->piece_count) return 0;
	return piece_info_find(t, piece) != NULL;
}

int
mbt_torrent_piece_fully_requested(struct mbt_torrent *t, uint32_t piece)
{
	if (piece >= t->piece_count) return 0;
	struct piece_info *pi = piece_info_find(t, piece);
	if (!pi) return 0;
	return pi->requested >= piece_fetch_len(t, piece);
}

int
mbt_torrent_piece_avail(struct mbt_torrent *t, uint32_t piece)
{
	if (!t->piece_entries || piece >= t->piece_count)
		return 0;
	return t->piece_entries[piece].avail;
}

void
mbt_torrent_piece_map(struct mbt_torrent *t, uint8_t *out, uint32_t count)
{
	uint32_t n = count < t->piece_count ? count : t->piece_count;
	for (uint32_t i = 0; i < n; i++) {
		if (mbt_bitmap_isset(t->have, i) > 0)
			out[i] = 2;
		else if (piece_info_find(t, i) != NULL)
			out[i] = 1;
		else
			out[i] = 0;
	}
}

int
mbt_torrent_file_count(struct mbt_torrent *t)
{
	return t->file_count;
}

const struct mbt_file *
mbt_torrent_file(struct mbt_torrent *t, int index)
{
	if (index < 0 || index >= t->file_count)
		return NULL;
	return &t->files[index];
}

void
mbt_torrent_set_session(struct mbt_torrent *t, struct mbt_session *s)
{
	t->session = s;
	t->max_pieces_per_peer = mbt_session_max_pieces_per_peer(s);
}

void
mbt_torrent_set_upload_rate(struct mbt_torrent *t, uint64_t bytes_per_sec)
{
	if (!t->upload_limit && bytes_per_sec)
		mbt_ratelimit_new(&t->upload_limit, bytes_per_sec, 0);
	else if (t->upload_limit)
		mbt_ratelimit_set_rate(t->upload_limit, bytes_per_sec);
}

void
mbt_torrent_set_download_rate(struct mbt_torrent *t, uint64_t bytes_per_sec)
{
	if (!t->download_limit && bytes_per_sec)
		mbt_ratelimit_new(&t->download_limit, bytes_per_sec, 0);
	else if (t->download_limit)
		mbt_ratelimit_set_rate(t->download_limit, bytes_per_sec);
}

uint64_t
mbt_torrent_upload_rate(struct mbt_torrent *t)
{
	return mbt_ratelimit_rate(t->upload_limit);
}

uint64_t
mbt_torrent_download_rate(struct mbt_torrent *t)
{
	return mbt_ratelimit_rate(t->download_limit);
}

int
mbt_torrent_peer_stats(struct mbt_torrent *t, int idx, struct mbt_peer_stats *out)
{
	struct torrent_peer *tp;
	int i = 0;
	TAILQ_FOREACH(tp, &t->peers, entry) {
		if (tp->failures >= 10 || !tp->peer) continue;
		if (i == idx) {
			out->addr = mbt_peer_addr(tp->peer);
			out->port = mbt_peer_port(tp->peer);
			out->conn_port = mbt_peer_conn_port(tp->peer);
			out->choked = mbt_peer_choked(tp->peer);
			out->interested = mbt_peer_interested(tp->peer);
			out->snubbed = tp->snubbed;
			out->encryption = mbt_peer_encryption(tp->peer);
			out->utp = strcmp(mbt_peer_transport_name(tp->peer), "utp") == 0;
			out->v2 = t->v2_only || (t->swarm_v2 &&
			          mbt_infohash_cmp(mbt_peer_infohash(tp->peer), t->swarm_v2) == 0);
			out->outstanding = tp->outstanding;
			out->hash_failures = tp->hash_failures;
			out->score = tp->failures;
			out->source = mbt_peer_source(tp->peer);
			out->dial_port = peer_dial_port(tp->peer);
			out->client_version = mbt_peer_version(tp->peer);
			out->downloaded = tp->total_down;
			out->uploaded = tp->total_up;
			struct mbt_bitmap *bf = mbt_peer_bitfield(tp->peer);
			if (bf && t->piece_count > 0)
				out->done_pct = (100 * mbt_bitmap_count(bf) + t->piece_count / 2) / t->piece_count;
			else
				out->done_pct = 0;
			return 0;
		}
		i++;
	}
	return -1;
}

int
mbt_picker_rarest_bucket(struct mbt_torrent *t, void *peer, void *ctx)
{
	(void)ctx;
	struct mbt_peer *p = peer;
	struct mbt_bitmap *peer_bits = mbt_peer_bitfield(p);
	if (!peer_bits || !t->avail_buckets || t->piece_count == 0) return -1;

	if (mbt_torrent_have_count(t) == 0)
		return mbt_picker_random(t, peer, ctx);

	for (int b = 0; b < t->avail_buckets_n; b++) {
		struct piece_entry *e;
		LIST_FOREACH(e, &t->avail_buckets[b], bucket_entry) {
			uint32_t piece = (uint32_t)(e - t->piece_entries);
			if (mbt_torrent_has_piece(t, piece)) continue;
			if (mbt_bitmap_isset(peer_bits, piece) <= 0) continue;
			if (mbt_torrent_piece_fully_requested(t, piece)) continue;
			return (int)piece;
		}
	}
	return -1;
}

int
mbt_torrent_peer_totals(struct mbt_torrent *t, struct mbt_peer_total *out, int max)
{
	struct torrent_peer *tp;
	int n;

	ASSERT_RETURN(t, -EINVAL);
	ASSERT_RETURN(out || max == 0, -EINVAL);
	n = t->gone_peer_count < max ? t->gone_peer_count : max;
	if (n > 0)
		memcpy(out, t->gone_peers, (size_t)n * sizeof(*out));
	TAILQ_FOREACH(tp, &t->peers, entry)
		if (tp->peer && (tp->total_down > 0 || tp->total_up > 0))
			totals_add(out, &n, max, 0, mbt_peer_addr(tp->peer), peer_dial_port(tp->peer),
			           tp->total_down, tp->total_up);
	return n;
}
