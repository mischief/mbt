// SPDX-License-Identifier: ISC
#ifndef MBT_PEER_H
#define MBT_PEER_H

#include "export.h"
#include "peer_source.h"
#include "conn.h"

#include <netinet/in.h>
#include <stdint.h>
#include <string.h>
#include <sys/queue.h>

#define MBT_PEER_ID_LEN 20
#define MBT_PEER_ID_STRLEN (MBT_PEER_ID_LEN * 2)

static inline int mbt_peer_id_eq(const uint8_t *a, const uint8_t *b)
{
	return memcmp(a, b, MBT_PEER_ID_LEN) == 0;
}

struct mbt_peer;
struct mbt_conn;
struct mbt_ev;
struct mbt_infohash;
struct mbt_bitmap;
struct mbt_hp_msg;

/* Peer states */
enum mbt_peer_state {
	MBT_PEER_CONNECTING,
	MBT_PEER_HANDSHAKE,
	MBT_PEER_EXTENSION,
	MBT_PEER_ACTIVE,
	MBT_PEER_CLOSED,
};

/* Reserved byte flags from handshake (BEP 3/4) */
enum mbt_peer_flags {
	MBT_PEER_FLAG_DHT       = 1 << 0, /* ext[7] & 0x01 — BEP 5 */
	MBT_PEER_FLAG_FAST      = 1 << 1, /* ext[7] & 0x04 — BEP 6 */
	MBT_PEER_FLAG_EXTENSION = 1 << 2, /* ext[5] & 0x10 — BEP 10 */
};

/*
 * PEX "added.f" per-peer flag byte (BEP 11). These are wire values delivered in
 * the on_pex callback's flags argument; use the named bits rather than literals.
 */
enum mbt_pex_flags {
	MBT_PEX_ENCRYPT    = 0x01, /* peer prefers encrypted connections */
	MBT_PEX_SEED       = 0x02, /* peer is a seed / upload-only */
	MBT_PEX_UTP        = 0x04, /* peer supports uTP (BEP 29) */
	MBT_PEX_HOLEPUNCH  = 0x08, /* peer supports uTP holepunch (BEP 55) */
	MBT_PEX_REACHABLE  = 0x10, /* peer is connectable (outgoing) */
};

/* Events reported up to the torrent/owner */
/* BEP 52: a hash request, and the header of hashes and hash reject. */
struct mbt_hash_req {
	uint8_t root[32];      /* pieces root of a file */
	uint32_t base;         /* layers above the leaves: 0 for 16 KiB blocks */
	uint32_t index;        /* first hash in the base layer; a multiple of length */
	uint32_t length;       /* hashes from the base layer; a power of two, 2 or more */
	uint32_t proof;        /* proof layers */
};

struct mbt_peer_callbacks {
	/* Handshake complete — peer is now usable */
	void (*on_active)(struct mbt_peer *p, void *arg);

	/* Choke state changed */
	void (*on_choke)(struct mbt_peer *p, int choked, void *arg);

	/* Peer expressed interest (wants data from us) */
	void (*on_interest)(struct mbt_peer *p, int interested, void *arg);

	/* Peer has a piece */
	void (*on_have)(struct mbt_peer *p, uint32_t piece, void *arg);

	/* Full bitfield received */
	void (*on_bitfield)(struct mbt_peer *p, struct mbt_bitmap *bits, void *arg);

	/* Piece block received */
	void (*on_piece)(struct mbt_peer *p, uint32_t piece, uint32_t offset,
	                 const void *data, size_t len, void *arg);

	/* Peer requests a block from us */
	void (*on_request)(struct mbt_peer *p, uint32_t piece, uint32_t offset,
	                   uint32_t length, void *arg);

	/* Metadata block received (BEP 9) */
	void (*on_metadata)(struct mbt_peer *p, int piece, const void *data,
	                    size_t len, void *arg);
	/* BEP 9: peer requests metadata piece from us */
	void (*on_metadata_request)(struct mbt_peer *p, int piece, void *arg);

	/* Peer disconnected or errored */
	void (*on_error)(struct mbt_peer *p, int err, void *arg);

	/* PEX: peer exchange — new peer discovered */
	void (*on_pex)(struct mbt_peer *p, const char *addr, uint16_t port,
	               uint8_t flags, void *arg);

	/* BEP 5: peer's DHT port */
	void (*on_port)(struct mbt_peer *p, uint16_t dht_port, void *arg);

	/* BEP 6 Fast: peer rejected our request */
	void (*on_reject)(struct mbt_peer *p, uint32_t piece, uint32_t offset,
	                  uint32_t length, void *arg);

	/* BEP 55: a well-formed ut_holepunch message from a peer that
	 * advertised the extension (others are dropped before this). */
	void (*on_holepunch)(struct mbt_peer *p, const struct mbt_hp_msg *msg,
	                     void *arg);

	/* BEP 52: a hash request; answer with hashes or a hash reject. */
	void (*on_hash_request)(struct mbt_peer *p, const struct mbt_hash_req *req, void *arg);
	/* BEP 52: n hashes: the base layer hashes, then the uncle hashes. */
	void (*on_hashes)(struct mbt_peer *p, const struct mbt_hash_req *req,
	                  const uint8_t *hashes, size_t n, void *arg);
	void (*on_hash_reject)(struct mbt_peer *p, const struct mbt_hash_req *req, void *arg);
};

/* Create peer from a connected mbt_conn (takes ownership of conn) */
MBT_API int mbt_peer_new(struct mbt_peer **out, struct mbt_ev *ev, struct mbt_conn *conn,
                 struct mbt_infohash *ih, const uint8_t peer_id[20],
                 uint32_t piece_count, enum mbt_peer_source source,
                 struct mbt_peer_callbacks *cb, void *arg);

/* Create peer from an already-accepted incoming connection (handshake already read) */
/* With no BEP 10 flag in ext, the peer is active on return and on_active does not run. */
MBT_API int mbt_peer_new_incoming(struct mbt_peer **out, struct mbt_ev *ev, struct mbt_conn *conn,
                          struct mbt_infohash *ih, const uint8_t peer_id[20],
                          uint32_t piece_count, enum mbt_peer_source source, const uint8_t ext[8], const uint8_t their_id[20],
                          size_t metadata_size, uint16_t our_listen_port,
                          struct mbt_peer_callbacks *cb, void *arg);

MBT_API void mbt_peer_set_our_metadata_size(struct mbt_peer *p, size_t sz);
MBT_API void mbt_peer_set_our_reqq(struct mbt_peer *p, int reqq);
/* Keepalives: the first after ms milliseconds, then each ms/2. The default is 120000. */
MBT_API void mbt_peer_set_keepalive(struct mbt_peer *p, int ms);
MBT_API int mbt_peer_set_piece_count(struct mbt_peer *p, uint32_t count);
MBT_API uint8_t mbt_peer_ut_pex_id(struct mbt_peer *p);
/* BEP 55: does the peer support ut_holepunch (advertised in its handshake)? */
MBT_API int mbt_peer_supports_holepunch(struct mbt_peer *p);
/* BEP 55: send a ut_holepunch message. -ENOTSUP if the peer did not
 * advertise the extension. */
MBT_API int mbt_peer_send_holepunch(struct mbt_peer *p, const struct mbt_hp_msg *msg);

/* Free peer (closes connection) */
MBT_API void mbt_peer_free(struct mbt_peer *p);

/* Disconnect peer (triggers on_error callback asynchronously) */
MBT_API void mbt_peer_disconnect(struct mbt_peer *p);

/* Query state */
MBT_API enum mbt_peer_state mbt_peer_state(struct mbt_peer *p);
MBT_API int mbt_peer_choked(struct mbt_peer *p);      /* are we choked by them? */
MBT_API int mbt_peer_interested(struct mbt_peer *p);   /* are we interested? */
/* Selected mbt_mse_method, or 0 for a plaintext conn. */
MBT_API unsigned mbt_peer_encryption(struct mbt_peer *p);
/* The infohash of the handshake: the v1 hash, or the 20-byte BEP 52 swarm hash. */
MBT_API struct mbt_infohash *mbt_peer_infohash(struct mbt_peer *p);
/* 1 if the MSE handshake did not finish on this peer's conn. */
MBT_API int mbt_peer_mse_incomplete(struct mbt_peer *p);
MBT_API struct mbt_bitmap *mbt_peer_bitfield(struct mbt_peer *p);

/* Commands (call down from torrent) */
MBT_API int mbt_peer_send_interested(struct mbt_peer *p, int interested);
MBT_API int mbt_peer_send_choke(struct mbt_peer *p, int choke);
MBT_API int mbt_peer_send_request(struct mbt_peer *p, uint32_t piece, uint32_t offset, uint32_t length);
/* BEP 6: refuse a request. Does nothing for a peer without the fast extension. */
MBT_API int mbt_peer_send_reject(struct mbt_peer *p, uint32_t piece, uint32_t offset, uint32_t length);
/* BEP 52 hash messages. hashes holds n hashes of 32 bytes. */
MBT_API int mbt_peer_send_hash_request(struct mbt_peer *p, const struct mbt_hash_req *req);
MBT_API int mbt_peer_send_hashes(struct mbt_peer *p, const struct mbt_hash_req *req,
                                 const uint8_t *hashes, size_t n);
MBT_API int mbt_peer_send_hash_reject(struct mbt_peer *p, const struct mbt_hash_req *req);
MBT_API int mbt_peer_send_cancel(struct mbt_peer *p, uint32_t piece, uint32_t offset, uint32_t length);
MBT_API int mbt_peer_send_have(struct mbt_peer *p, uint32_t piece);
MBT_API int mbt_peer_send_port(struct mbt_peer *p, uint16_t port);
MBT_API int mbt_peer_send_bitfield(struct mbt_peer *p, struct mbt_bitmap *bm);
MBT_API int mbt_peer_send_msg(struct mbt_peer *p, const void *buf, size_t len);
MBT_API int mbt_peer_send_piece(struct mbt_peer *p, uint32_t piece, uint32_t offset,
                        const void *data, size_t len);

/* BEP 9: request metadata piece from peer */
MBT_API int mbt_peer_send_metadata_request(struct mbt_peer *p, int piece);
MBT_API int mbt_peer_send_metadata_data(struct mbt_peer *p, int piece, size_t total_size,
                                const void *data, size_t len);

/* Extension info (available after on_active) */
MBT_API int mbt_peer_has_extension(struct mbt_peer *p);       /* BEP 10 supported? */
MBT_API uint32_t mbt_peer_flags(struct mbt_peer *p);          /* mbt_peer_flags bitmask */
MBT_API size_t mbt_peer_metadata_size(struct mbt_peer *p);    /* 0 if unknown */
MBT_API int mbt_peer_reqq(struct mbt_peer *p);                /* max outstanding, 0=unknown */
MBT_API const char *mbt_peer_addr(struct mbt_peer *p);
MBT_API uint16_t mbt_peer_conn_port(struct mbt_peer *p);   /* ephemeral TCP source port */
MBT_API const char *mbt_peer_transport_name(struct mbt_peer *p); /* "tcp" / "utp" */
MBT_API const char *mbt_peer_version(struct mbt_peer *p);  /* BEP 10 "v" client string, NULL if unknown */
MBT_API const char *mbt_peer_yourip(struct mbt_peer *p);   /* BEP 10 "yourip": our address as the peer sees it, NULL if not sent */
MBT_API const uint8_t *mbt_peer_id(struct mbt_peer *p);
MBT_API uint16_t mbt_peer_port(struct mbt_peer *p);        /* listen port from BEP 10, 0 if unknown */
MBT_API void mbt_peer_set_our_listen_port(struct mbt_peer *p, uint16_t port);
MBT_API enum mbt_peer_source mbt_peer_source(struct mbt_peer *p);
MBT_API const char *mbt_peer_source_str(enum mbt_peer_source source);

/* Register a one-shot callback for when the peer's send buffer drains.
 * No-op for TCP (kernel-buffered). */
MBT_API void mbt_peer_set_writecb(struct mbt_peer *p,
                                   mbt_conn_write_cb cb, void *arg);

#endif
