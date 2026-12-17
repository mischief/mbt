// SPDX-License-Identifier: ISC
#ifndef MBT_DHT_H
#define MBT_DHT_H

#include "export.h"

#include <stdint.h>
#include <stddef.h>

struct mbt_ev;
struct mbt_dht;
struct mbt_infohash;

/* Callback: called for each peer discovered during get_peers */
typedef void (*mbt_dht_peers_cb)(const char *addr, uint16_t port, void *arg);

/* Callback: called when a get_peers lookup completes (all rounds done) */
typedef void (*mbt_dht_done_cb)(void *arg);

#define MBT_DHT_PUBKEY_LEN 32
#define MBT_DHT_SIG_LEN    64
#define MBT_DHT_MAX_VALUE   1000

/* Callback: verify mutable put signature. Return 0 = reject, nonzero = accept.
 * buf/buflen is the signed payload (e.g. "3:seqi1e1:v12:Hello World!"). */
typedef int (*mbt_dht_verify_cb)(const uint8_t k[MBT_DHT_PUBKEY_LEN],
                                 const uint8_t sig[MBT_DHT_SIG_LEN],
                                 const void *buf, size_t buflen, void *arg);

/*
 * ip_limit: how many nodes on one IP the routing table and a lookup keep.
 * An IP is an IPv4 address or an IPv6 /64.
 */
#define MBT_DHT_IP_LIMIT_OFF     (-1) /* no limit */
#define MBT_DHT_IP_LIMIT_DEFAULT 0    /* one node per IP, loopback exempt */
#define MBT_DHT_IP_LIMIT_STRICT  1    /* one node per IP, loopback too */

/* DHT node configuration. Zero values select the defaults. */
struct mbt_dht_config {
	struct mbt_ev *ev;
	uint16_t port;              /* 0 = bind a free port */
	const uint8_t *node_id;     /* 20 bytes; NULL = from machine and port */
	int max_stored;             /* infohashes stored, about 300 bytes each; default 64 */
	int max_items;              /* BEP 44 items stored, up to about 1.3 KB each; default 64 */
	int peer_ttl_ms;            /* how long an announce lasts; default 7200000 */
	int send_rate;              /* queries per second; default 50 */
	int max_lookups;            /* no effect; 0 to 256 */
	int node_timeout_ms;        /* then a node counts as silent in a lookup; default 2000 */
	int query_timeout_ms;       /* then mbt_dht_query fails; default 5000 */
	int ip_limit;               /* MBT_DHT_IP_LIMIT_*; default one node per IP */
	mbt_dht_verify_cb verify;   /* NULL = the built-in ed25519 check */
	void *verify_arg;
	const void *state;          /* from mbt_dht_export: our id, unless node_id, and nodes */
	size_t state_len;
};

/* Create a DHT node. */
MBT_API int mbt_dht_new(struct mbt_dht **out, const struct mbt_dht_config *cfg);
MBT_API void mbt_dht_free(struct mbt_dht *d);

/* Bootstrap: send find_node to a known node to populate routing table */
MBT_API int mbt_dht_bootstrap(struct mbt_dht *d, const char *addr, uint16_t port);

/*
 * Each call starts one lookup; the caller sets how many run at once. The
 * oldest foreground lookup gets the send_rate budget first, then background.
 * A lookup ends when the closest nodes answer, or at its timeout. Callbacks
 * run from the event loop, never inside the call that starts the lookup.
 */
#define MBT_DHT_ANNOUNCE     (1u << 0) /* announce port when the lookup ends */
#define MBT_DHT_IMPLIED_PORT (1u << 1) /* nodes take the UDP source port */
#define MBT_DHT_BACKGROUND   (1u << 2) /* send after all foreground lookups */

struct mbt_dht_find_opts {
	unsigned flags;
	uint16_t port;        /* with MBT_DHT_ANNOUNCE */
	unsigned timeout_ms;  /* from the call; 0 = no limit */
};

/*
 * The end of a find. err is 0, -ETIMEDOUT, or -ECANCELED when the node is
 * freed first. peers is the number of peers found, with repeats. announced
 * is the number of nodes told.
 */
typedef void (*mbt_dht_find_done_cb)(int err, int peers, int announced, void *arg);

struct mbt_dht_find;

/*
 * Find peers for ih, and with MBT_DHT_ANNOUNCE, announce to the closest
 * nodes that gave a token. opts can be NULL. *out, if not NULL, is a handle
 * for mbt_dht_find_cancel, valid until done_cb runs.
 */
MBT_API int mbt_dht_find_peers(struct mbt_dht *d, struct mbt_infohash *ih,
                               const struct mbt_dht_find_opts *opts,
                               mbt_dht_peers_cb peers_cb, mbt_dht_find_done_cb done_cb,
                               void *arg, struct mbt_dht_find **out);

/* Stop a find. Its callbacks do not run again, and it announces to no node. */
MBT_API void mbt_dht_find_cancel(struct mbt_dht_find *f);

/* Look up peers for an infohash. Calls peers_cb for each discovered peer,
 * done_cb when the lookup is finished (may be NULL). A freed node calls no
 * done_cb. */
MBT_API int mbt_dht_get_peers(struct mbt_dht *d, struct mbt_infohash *ih,
                      mbt_dht_peers_cb peers_cb, mbt_dht_done_cb done_cb, void *arg);

/*
 * Announce to the K closest nodes that gave a token in a get_peers for this
 * infohash in the last 5 minutes. Returns the number of nodes told. With no
 * such get_peers, start one that announces when it ends, and return 0.
 */
MBT_API int mbt_dht_announce(struct mbt_dht *d, struct mbt_infohash *ih, uint16_t listen_port);

/* Visit each node in the routing table. cb must not call into d. */
typedef void (*mbt_dht_node_cb)(const uint8_t id[20], const char *addr, uint16_t port, void *arg);
MBT_API void mbt_dht_foreach_node(struct mbt_dht *d, mbt_dht_node_cb cb, void *arg);

/* Our node ID, 20 bytes. */
MBT_API const uint8_t *mbt_dht_node_id(struct mbt_dht *d);

/*
 * Raw KRPC, for tests and tools. reply is the whole message, "r" or "e", and
 * valid only during cb. err is 0, -ETIMEDOUT, or -ECANCELED from mbt_dht_free.
 * addr is an IP literal. args is the "a" dict, sent as it is.
 */
struct mbt_be_value;
typedef void (*mbt_dht_query_cb)(struct mbt_be_value *reply, int err, void *arg);
MBT_API int mbt_dht_query(struct mbt_dht *d, const char *addr, uint16_t port, const char *q,
                          struct mbt_be_value *args, mbt_dht_query_cb cb, void *arg);
MBT_API int mbt_dht_send_raw(struct mbt_dht *d, const char *addr, uint16_t port,
                             const void *data, size_t len);

/* Number of nodes in routing table */
MBT_API int mbt_dht_node_count(struct mbt_dht *d);

/* Port the DHT is listening on (useful with port=0) */
MBT_API uint16_t mbt_dht_port(struct mbt_dht *d);

/* The max_lookups config. It has no effect. */
MBT_API int mbt_dht_max_lookups(struct mbt_dht *d);
MBT_API int mbt_dht_lookup_count(struct mbt_dht *d); /* lookups running now */

/*
 * Save the routing table: our id and the nodes that answered us, bencoded.
 * Free *out with free(). Give it back as config state, or to mbt_dht_import,
 * after a restart. Saved nodes are only claims until they answer again.
 */
MBT_API int mbt_dht_export(struct mbt_dht *d, uint8_t **out, size_t *out_len);
/* Add the nodes of a saved state. Our id stays. -EINVAL for a bad state. */
MBT_API int mbt_dht_import(struct mbt_dht *d, const void *buf, size_t len);

/* --- BEP 44: Arbitrary data storage --- */

/* Callback: called when a BEP 44 get completes */
typedef void (*mbt_dht_item_cb)(const uint8_t *value, size_t vlen,
                                int64_t seq, /* -1 for immutable */
                                const uint8_t *k, /* NULL for immutable */
                                void *arg);

/* Item storage keys. An immutable value is its bencoded form. */
MBT_API void mbt_dht_immutable_target(const void *v, size_t vlen, uint8_t target[20]);
MBT_API void mbt_dht_mutable_target(const uint8_t k[MBT_DHT_PUBKEY_LEN], const char *salt,
                                    size_t salt_len, uint8_t target[20]);

/* Read any stored item. cb runs before this returns. -ENOENT if absent. */
MBT_API int mbt_dht_get_item(struct mbt_dht *d, const uint8_t target[20],
                             mbt_dht_item_cb cb, void *arg);

/* The get and put below act on the local store only, which serves other nodes. */

/* Get an immutable item by its SHA-1 hash */
MBT_API int mbt_dht_get_immutable(struct mbt_dht *d, const uint8_t target[20],
                                  mbt_dht_item_cb cb, void *arg);

/* Put an immutable item (value will be stored under SHA-1(v)) */
MBT_API int mbt_dht_put_immutable(struct mbt_dht *d, const void *v, size_t vlen,
                                  mbt_dht_done_cb done_cb, void *arg);

/* Get a mutable item by public key (+ optional salt) */
MBT_API int mbt_dht_get_mutable(struct mbt_dht *d,
                                const uint8_t k[MBT_DHT_PUBKEY_LEN],
                                const char *salt, size_t salt_len,
                                mbt_dht_item_cb cb, void *arg);

/* Put a mutable item (caller provides key, sig, seq, value) */
MBT_API int mbt_dht_put_mutable(struct mbt_dht *d,
                                const uint8_t k[MBT_DHT_PUBKEY_LEN],
                                const uint8_t sig[MBT_DHT_SIG_LEN],
                                int64_t seq,
                                const char *salt, size_t salt_len,
                                const void *v, size_t vlen,
                                mbt_dht_done_cb done_cb, void *arg);

/* --- BEP 44 on the network --- */

/* An item from another node. v is bencoded. k and sig are NULL, and seq is -1, if immutable. */
struct mbt_dht_item {
	const uint8_t *v;
	size_t vlen;
	const uint8_t *k;
	const uint8_t *sig;
	int64_t seq;
};
typedef void (*mbt_dht_found_cb)(const struct mbt_dht_item *it, void *arg);

/*
 * The end of a search or publish. err is 0, or -ECANCELED when the node is
 * freed first. n is the number of items found, or of nodes that took the put.
 */
typedef void (*mbt_dht_result_cb)(int err, int n, void *arg);

/*
 * Ask the nodes closest to the target. found_cb gets each good item: an
 * immutable value that hashes to the target, or a mutable item with a good
 * signature and a higher seq than the one before. The last one is the newest.
 * The callbacks must not free d.
 */
MBT_API int mbt_dht_search_immutable(struct mbt_dht *d, const uint8_t target[20],
                                     mbt_dht_found_cb found_cb, mbt_dht_result_cb done_cb,
                                     void *arg);
MBT_API int mbt_dht_search_mutable(struct mbt_dht *d, const uint8_t k[MBT_DHT_PUBKEY_LEN],
                                   const char *salt, size_t salt_len,
                                   mbt_dht_found_cb found_cb, mbt_dht_result_cb done_cb,
                                   void *arg);
/*
 * The same, for an item above seq, such as the last one this caller has. A node
 * with no newer item sends its seq and no value, so a poll costs little.
 * -EINVAL if seq is below 0.
 */
MBT_API int mbt_dht_search_mutable_newer(struct mbt_dht *d, const uint8_t k[MBT_DHT_PUBKEY_LEN],
                                         const char *salt, size_t salt_len, int64_t seq,
                                         mbt_dht_found_cb found_cb,
                                         mbt_dht_result_cb done_cb, void *arg);

/*
 * Store the item here, then put it on the K closest nodes that gave a token.
 * A mutable item must be signed already: anyone can publish it again without
 * the key. -EACCES for a bad signature. v is bencoded.
 */
MBT_API int mbt_dht_publish_immutable(struct mbt_dht *d, const void *v, size_t vlen,
                                      mbt_dht_result_cb done_cb, void *arg);
MBT_API int mbt_dht_publish_mutable(struct mbt_dht *d, const uint8_t k[MBT_DHT_PUBKEY_LEN],
                                    const uint8_t sig[MBT_DHT_SIG_LEN], int64_t seq,
                                    const char *salt, size_t salt_len,
                                    const void *v, size_t vlen,
                                    mbt_dht_result_cb done_cb, void *arg);

#endif
