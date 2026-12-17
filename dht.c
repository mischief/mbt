// SPDX-License-Identifier: ISC
/*
 * dht.c — BitTorrent DHT (BEP 5) implementation
 *
 * Kademlia-based distributed hash table over UDP.
 * Standalone: only depends on event loop, bencode, infohash, logging.
 */
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/queue.h>
#include "mbt/compat.h"
#include <sha1.h>
#include <stdint.h>
#include <sys/types.h>

#define DHT_PEER_ID_LEN 20
#define DHT_PEER_ID_STRLEN (DHT_PEER_ID_LEN * 2)

#include "mbt/dht.h"
#include "mbt/ed25519.h"
#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/be.h"
#include "mbt/log.h"
#include "mbt/hex.h"
#include "mbt/ratelimit.h"
#include "mbt/resolve.h"
#include "net.h"
#include "udp_mux.h"
#include "internal.h"
#include "mbt/useful.h"
#include "banned.h"

struct mbt_ev_io;
struct mbt_ev_timer;

/* --- Constants --- */
#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
/* Small limits, so that fuzz input reaches the full and overflow paths. */
#define MAX_LOOKUP_NODES 8
#define MAX_RPCS 4
#define DHT_MSG_MAX 256
#else
#define MAX_LOOKUP_NODES 64  /* nodes tracked per lookup */
#define MAX_RPCS 128         /* find_node, ping and announce in flight */
#define DHT_MSG_MAX 2048     /* more than any KRPC message we send */
#endif
#define K 8              /* nodes per bucket */
#define ALPHA 3          /* lookup parallelism */
#define DHT_MAX_LOOKUPS 256     /* the largest max_lookups config */
#define DHT_TOKEN_SETS 64       /* token sets kept for mbt_dht_announce */
#define TOKEN_LEN 8
#define TOKEN_SET_MS (5 * 60 * 1000) /* nodes take a token for 10 min */
#define TXN_LEN 4
#define NODE_COMPACT_LEN 26   /* 20 id + 4 ip + 2 port */
#define NODE6_COMPACT_LEN 38  /* 20 id + 16 ip + 2 port */
#define QUERY_TIMEOUT_US (5 * 1000000ULL)   /* 5s per raw query */
#define LOOKUP_TICK_US (100 * 1000ULL)
#define DHT_ERR_PROTOCOL 203
#define DHT_ERR_METHOD 204
#define DHT_ERR_TOO_BIG 205
#define DHT_ERR_SIGNATURE 206
#define DHT_ERR_SALT 207
#define DHT_ERR_CAS 301
#define DHT_ERR_SEQ 302
#define LOOKUP_NODE_TIMEOUT_MS 2000         /* then a node counts as silent */
#define LOOKUP_NODE_SLOW_DIV 4              /* at timeout/4 a query stops holding a slot */
#define RPC_TIMEOUT_MS 5000                /* then a reply counts as forged */
#define VERIFY_RATE 5                      /* pings per second to unproved nodes */
#define REFRESH_US       (15 * 60 * 1000000ULL) /* 15 min bucket refresh */

/* Helper: format sockaddr_storage for logging (returns static buffer) */
static const char *
sa_str(const struct sockaddr_storage *sa, char *buf, size_t len)
{
	return mbt_sockaddr_str(sa, buf, len);
}

/*
 * How far an address reaches. A node or peer goes only to an asker with the
 * same reach or less, so a public asker gets no loopback or LAN address.
 */
enum addr_scope { SCOPE_NONE, SCOPE_LOOPBACK, SCOPE_PRIVATE, SCOPE_PUBLIC };

static enum addr_scope
scope_v4(const uint8_t a[4])
{
	if (a[0] == 0)
		return SCOPE_NONE;
	if (a[0] == 127)
		return SCOPE_LOOPBACK;
	if (a[0] == 10 || (a[0] == 172 && (a[1] & 0xf0) == 16) ||
	    (a[0] == 192 && a[1] == 168) || (a[0] == 169 && a[1] == 254) ||
	    (a[0] == 100 && (a[1] & 0xc0) == 64))
		return SCOPE_PRIVATE;
	return SCOPE_PUBLIC;
}

static enum addr_scope
scope_raw(int family, const uint8_t *a)
{
	static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
	static const uint8_t zero[16];

	if (family != AF_INET6)
		return scope_v4(a);
	if (memcmp(a, mapped, 12) == 0)
		return scope_v4(a + 12);
	if (memcmp(a, zero, 16) == 0)
		return SCOPE_NONE;
	if (memcmp(a, zero, 15) == 0 && a[15] == 1)
		return SCOPE_LOOPBACK;
	if ((a[0] & 0xfe) == 0xfc || (a[0] == 0xfe && (a[1] & 0xc0) == 0x80))
		return SCOPE_PRIVATE;
	return SCOPE_PUBLIC;
}

static enum addr_scope
scope_sa(const struct sockaddr_storage *sa)
{
	if (sa->ss_family == AF_INET6)
		return scope_raw(AF_INET6, ((const struct sockaddr_in6 *)sa)->sin6_addr.s6_addr);
	return scope_raw(AF_INET, (const uint8_t *)&((const struct sockaddr_in *)sa)->sin_addr);
}

static int
sa_equal(const struct sockaddr_storage *a, const struct sockaddr_storage *b)
{
	if (a->ss_family != b->ss_family) return 0;
	if (a->ss_family == AF_INET6) {
		struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)a;
		struct sockaddr_in6 *b6 = (struct sockaddr_in6 *)b;
		return a6->sin6_port == b6->sin6_port &&
		       memcmp(&a6->sin6_addr, &b6->sin6_addr, 16) == 0;
	}
	struct sockaddr_in *a4 = (struct sockaddr_in *)a;
	struct sockaddr_in *b4 = (struct sockaddr_in *)b;
	return a4->sin_port == b4->sin_port &&
	       a4->sin_addr.s_addr == b4->sin_addr.s_addr;
}

/* Same host: the same IPv4 address, or the same IPv6 /64. */
static int
ip_equal(const struct sockaddr_storage *a, const struct sockaddr_storage *b)
{
	if (a->ss_family != b->ss_family)
		return 0;
	if (a->ss_family == AF_INET6)
		return memcmp(&((const struct sockaddr_in6 *)a)->sin6_addr,
		              &((const struct sockaddr_in6 *)b)->sin6_addr, 8) == 0;
	return ((const struct sockaddr_in *)a)->sin_addr.s_addr ==
	       ((const struct sockaddr_in *)b)->sin_addr.s_addr;
}

static uint64_t
mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* --- Data structures --- */

struct dht_node {
	uint8_t id[20];
	struct sockaddr_storage addr;
	time_t last_seen;
	int pinged;
	int verified;            /* it answered a query of ours under this id */
	SLIST_ENTRY(dht_node) entry;
};

struct dht_bucket {
	SLIST_HEAD(, dht_node) nodes;
	int count;
	int depth;           /* bit prefix depth */
	time_t last_changed;
	struct dht_bucket *next;
};
/* A node encountered during lookup */
struct lookup_node {
	uint8_t id[20];
	struct sockaddr_storage addr;
	uint8_t token[TOKEN_LEN]; /* token from get_peers response */
	int token_len;
	int queried;
	int responded;     /* also set for a node that stayed silent */
	int silent;
	int slow;          /* still may answer, but no longer in lk->pending */
	int put;           /* a put went to this node */
	uint64_t sent_ms;
	uint8_t txn[TXN_LEN];
};

enum lookup_kind {
	LOOKUP_PEERS,        /* get_peers */
	LOOKUP_GET,          /* BEP 44 get, to find an item */
	LOOKUP_PUT,          /* BEP 44 get for tokens, then put */
};

/* The item of a LOOKUP_PUT, or the key of a mutable LOOKUP_GET. */
struct dht_put {
	int mutable;
	uint8_t k[MBT_DHT_PUBKEY_LEN];
	uint8_t sig[MBT_DHT_SIG_LEN];
	int64_t seq;
	int newer;           /* a search: only items above seq */
	char salt[64];
	size_t salt_len;
	uint8_t v[MBT_DHT_MAX_VALUE];
	size_t vlen;
};

enum { LOOKUP_FG, LOOKUP_BG, LOOKUP_QUEUES };

struct dht_lookup {
	TAILQ_ENTRY(dht_lookup) entry;
	int queue;           /* LOOKUP_FG or LOOKUP_BG */
	int cancelled;       /* mbt_dht_find_cancel: freed by the next pump */
	unsigned flags;      /* MBT_DHT_ flags */
	uint64_t deadline_ms; /* 0 = no limit */
	unsigned born;       /* pump pass that saw it start */
	unsigned served;     /* last pump pass that served it */
	int peers;           /* peers found, with repeats */
	uint8_t target[20];  /* infohash we're looking for */
	struct lookup_node nodes[MAX_LOOKUP_NODES];
	int node_count;
	int pending;  /* outstanding RPCs */
	enum lookup_kind kind;
	int putting;         /* LOOKUP_PUT: puts are sent, wait for replies */
	int found;           /* items found, or nodes that took the put */
	struct dht_put *item;
	mbt_dht_peers_cb peers_cb;
	mbt_dht_done_cb done_cb;
	mbt_dht_found_cb found_cb;
	mbt_dht_result_cb result_cb;
	mbt_dht_find_done_cb find_done;
	void *arg;
	struct mbt_dht *d;
	uint16_t announce_port; /* LOOKUP_PEERS: announce when it ends */
};

/* The closest nodes that gave a token in a finished get_peers lookup. */
struct dht_token_set {
	uint8_t target[20];
	uint64_t at_ms; /* 0 marks a free set */
	int count;
	struct {
		struct sockaddr_storage addr;
		uint8_t token[TOKEN_LEN];
		int token_len;
	} nodes[K];
};

/* A query that no lookup or caller waits on. sent_ms 0 marks a free slot. */
struct dht_rpc {
	uint8_t txn[TXN_LEN];
	uint64_t sent_ms;
	struct sockaddr_storage addr;
};

/* A pending mbt_dht_query. */
struct dht_query {
	SLIST_ENTRY(dht_query) entry;
	struct mbt_dht *d;
	uint8_t txn[TXN_LEN];
	struct sockaddr_storage addr;
	struct mbt_ev_timer *timer;
	mbt_dht_query_cb cb;
	void *arg;
};

#define DHT_DEFAULT_MAX_ITEMS 64
#define DHT_ITEM_EXPIRE_MS (7200 * 1000ULL)
#define DHT_DEFAULT_MAX_STORED 64
#define DHT_DEFAULT_SEND_RATE 50
#define DHT_STORED_PEERS 8
#define DHT_PEER_TTL_MS (2 * 60 * 60 * 1000)
#define STORED_SWEEP_MS 100        /* the least time between sweeps of the store */

/* Compact, since a node can hold thousands of these. */
struct dht_peer {
	uint64_t at;      /* mono_ms */
	uint8_t family;
	uint8_t addr[16];
	uint16_t port;    /* network order */
};

struct dht_stored {
	uint8_t infohash[20];
	struct dht_peer peers[DHT_STORED_PEERS];
	int peer_count;
};

struct dht_item {
	uint8_t target[20];
	uint8_t *v;
	size_t vlen;
	uint8_t k[MBT_DHT_PUBKEY_LEN];
	uint8_t sig[MBT_DHT_SIG_LEN];
	int64_t seq;
	char *salt;
	size_t salt_len;
	int mutable;
	uint64_t stored_at;	/* mono_ms */
};

struct mbt_dht {
	SLIST_HEAD(, dht_query) queries;
	struct mbt_ev *ev;
	struct mbt_udp_mux *mux;   /* UDP socket, shared with uTP or owned */
	int owns_mux;              /* free mux in dht_free if we created it */
	uint8_t id[20];  /* our node ID */
	uint16_t port;
	int ip_limit;    /* MBT_DHT_IP_LIMIT_* */

	/* Routing table: 160 buckets */
	struct dht_bucket *buckets; /* linked list of split buckets */
	int bucket_count;

	/* Peer storage: announced peers for infohashes we've seen */
	struct dht_stored *stored;
	int stored_count;
	int stored_max;
	uint64_t peer_ttl_ms;      /* how long an announce lasts */
	uint64_t node_timeout_ms;  /* then a node counts as silent in a lookup */
	uint64_t query_timeout_us; /* then a raw query fails with ETIMEDOUT */
	uint64_t stored_swept;     /* last run of stored_expire, mono_ms */

	/* Lookups, oldest first. One timer serves them all. */
	TAILQ_HEAD(, dht_lookup) lookups[LOOKUP_QUEUES];
	int lookup_count;
	int lookup_max;            /* config only */
	struct mbt_ev_timer *lookup_timer;
	unsigned pump_pass;
	unsigned finishes;         /* lookups ended; the pump starts over after one */
	int closing;               /* mbt_dht_free runs: no new lookups */
	struct dht_token_set token_sets[DHT_TOKEN_SETS];

	struct dht_rpc rpcs[MAX_RPCS];

	/* Refresh timer */
	struct mbt_ev_timer *refresh_timer;

	/* Token secrets: rotate every 5 min, accept tokens from either */
#define TOKEN_SECRET_LEN 8
#define TOKEN_ROTATE_US  (5 * 60 * 1000000ULL)
	uint8_t token_secret[TOKEN_SECRET_LEN];
	uint8_t token_secret_prev[TOKEN_SECRET_LEN];
	struct mbt_ev_timer *token_timer;

	/* Query rate limit (messages/sec as bytes, 1 msg = 1 token) */
	struct mbt_ratelimit *send_limit;
	struct mbt_ratelimit *verify_limit;

	/* BEP 44: item storage */
	struct dht_item *items;
	int item_count;
	int item_max;

	mbt_dht_verify_cb verify_cb;
	void *verify_arg;
};

static int dht_check_sig(struct mbt_dht *d, const uint8_t k[MBT_DHT_PUBKEY_LEN],
                         const uint8_t sig[MBT_DHT_SIG_LEN], int64_t seq,
                         const char *salt, size_t salt_len, const void *v, size_t vlen);
static int dht_store_mutable(struct mbt_dht *d, const uint8_t k[MBT_DHT_PUBKEY_LEN],
                             const uint8_t sig[MBT_DHT_SIG_LEN], int64_t seq,
                             const char *salt, size_t salt_len,
                             const void *v, size_t vlen, const int64_t *cas);

/* --- Helpers --- */

static struct dht_item *dht_item_find(struct mbt_dht *d, const uint8_t *target);
static struct dht_item *dht_item_alloc(struct mbt_dht *d, const uint8_t *target);
/* Stable per machine and port: several nodes on one machine must differ. */
static void
dht_init_node_id(uint8_t *id, uint16_t port)
{
	FILE *fp = fopen("/etc/machine-id", "r");
	if (fp) {
		char buf[64] = {0};
		if (fread(buf, 1, 32, fp) == 32) {
			SHA1_CTX ctx;
			uint8_t pb[2] = {(uint8_t)(port >> 8), (uint8_t)port};

			SHA1Init(&ctx);
			SHA1Update(&ctx, (uint8_t *)buf, 32);
			SHA1Update(&ctx, pb, sizeof(pb));
			SHA1Final(id, &ctx);
			fclose(fp);
			return;
		}
		fclose(fp);
	}
	/* Fallback: random */
	arc4random_buf(id, 20);
}

/* XOR distance — returns bucket index (0 = closest to us) */
static int
bucket_index(const uint8_t *a, const uint8_t *b)
{
	for (int i = 0; i < 20; i++) {
		uint8_t x = a[i] ^ b[i];
		if (x == 0) continue;
		/* Find highest bit set */
		int bit = 7;
		while (bit > 0 && !(x & (1 << bit))) bit--;
		return 159 - (i * 8 + (7 - bit));
	}
	return 0;
}

/* Compare XOR distance to target */
static int
closer_to(const uint8_t *target, const uint8_t *a, const uint8_t *b)
{
	for (int i = 0; i < 20; i++) {
		uint8_t da = a[i] ^ target[i];
		uint8_t db = b[i] ^ target[i];
		if (da < db) return -1;
		if (da > db) return 1;
	}
	return 0;
}

static void
make_txn(struct mbt_dht *d, uint8_t txn[TXN_LEN])
{
	/* Random: a sender that cannot see the query cannot guess the reply. */
	uint32_t t = arc4random();

#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
	t = 0;
#endif
	(void)d;
	memcpy(txn, &t, TXN_LEN);
}

/* Remember a query, so that its reply can prove its source. */
static void
rpc_track(struct mbt_dht *d, const struct sockaddr_storage *addr, uint8_t txn[TXN_LEN])
{
	struct dht_rpc *slot = &d->rpcs[0];

	for (int i = 1; i < MAX_RPCS; i++)
		if (d->rpcs[i].sent_ms < slot->sent_ms)
			slot = &d->rpcs[i];
	make_txn(d, txn);
	memcpy(slot->txn, txn, TXN_LEN);
	slot->addr = *addr;
	slot->sent_ms = mono_ms();
}

/* True once, for a reply to a tracked query. */
static int
rpc_take(struct mbt_dht *d, const uint8_t *txn, const struct sockaddr_storage *from)
{
	uint64_t now = mono_ms();

	for (int i = 0; i < MAX_RPCS; i++) {
		struct dht_rpc *r = &d->rpcs[i];

		if (r->sent_ms && now - r->sent_ms < RPC_TIMEOUT_MS &&
		    sa_equal(&r->addr, from) && memcmp(r->txn, txn, TXN_LEN) == 0) {
			r->sent_ms = 0;
			return 1;
		}
	}
	return 0;
}

/* Compute token = first TOKEN_LEN bytes of SHA1(secret || IP bytes) */
static void
make_token_with_secret(const uint8_t *secret, const struct sockaddr_storage *sa,
                       uint8_t out[TOKEN_LEN])
{
	SHA1_CTX ctx;
	SHA1Init(&ctx);
	SHA1Update(&ctx, secret, TOKEN_SECRET_LEN);
	if (sa->ss_family == AF_INET6) {
		SHA1Update(&ctx, (const uint8_t *)&((const struct sockaddr_in6 *)sa)->sin6_addr, 16);
	} else {
		SHA1Update(&ctx, (const uint8_t *)&((const struct sockaddr_in *)sa)->sin_addr, 4);
	}
	uint8_t digest[20];
	SHA1Final(digest, &ctx);
	memcpy(out, digest, TOKEN_LEN);
}

static void
dht_make_token(struct mbt_dht *d, const struct sockaddr_storage *sa, uint8_t out[TOKEN_LEN])
{
	make_token_with_secret(d->token_secret, sa, out);
}

/* Returns 1 if token matches current or previous secret */
static int
dht_verify_token(struct mbt_dht *d, const struct sockaddr_storage *sa,
                 const uint8_t *token, size_t token_len)
{
	if (token_len != TOKEN_LEN) return 0;
#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
	return 1;
#endif
	uint8_t expected[TOKEN_LEN];
	make_token_with_secret(d->token_secret, sa, expected);
	if (memcmp(expected, token, TOKEN_LEN) == 0) return 1;
	make_token_with_secret(d->token_secret_prev, sa, expected);
	return memcmp(expected, token, TOKEN_LEN) == 0;
}

static void
dht_token_rotate_cb(struct mbt_ev_timer *timer, void *v)
{
	struct mbt_dht *d = v;
	memcpy(d->token_secret_prev, d->token_secret, TOKEN_SECRET_LEN);
	arc4random_buf(d->token_secret, TOKEN_SECRET_LEN);
	mbt_ev_timer_mod(timer, TOKEN_ROTATE_US);
}

/* --- Routing table (split-bucket) --- */

/* Find the bucket that covers the given ID */
static struct dht_bucket *
routing_bucket_for(struct mbt_dht *d, const uint8_t *id)
{
	int depth = bucket_index(d->id, id);
	struct dht_bucket *best = d->buckets;    /* mbt_dht_new makes the first bucket */
	for (struct dht_bucket *b = best->next; b; b = b->next) {
		if (b->depth <= depth)
			best = b;
	}
	return best;
}

/* Check if our own ID falls within this bucket's range */
static int
bucket_contains_self(struct mbt_dht *d, struct dht_bucket *b)
{
	(void)d;
	/* The bucket at depth N covers nodes with prefix length >= N.
	 * Our own ID always has prefix length 159 (distance 0 to itself).
	 * The deepest bucket (highest depth) always contains us. */
	struct dht_bucket *next = b->next;
	if (!next) return 1; /* last bucket always contains us */
	return 0;
}

/* Split a bucket into two: one for depth, one for depth+1 */
static void
routing_split(struct mbt_dht *d, struct dht_bucket *b)
{
	struct dht_bucket *nb = calloc(1, sizeof(*nb));
	if (!nb) return;
	SLIST_INIT(&nb->nodes);
	nb->depth = b->depth + 1;
	nb->last_changed = time(NULL);

	/* Insert new bucket after b in the list */
	nb->next = b->next;
	b->next = nb;
	d->bucket_count++;

	/* Redistribute nodes */
	struct dht_node *n, *tmp; (void)tmp;
	SLIST_HEAD(, dht_node) keep = SLIST_HEAD_INITIALIZER(keep);
	int keep_count = 0, moved_count = 0;

	while ((n = SLIST_FIRST(&b->nodes)) != NULL) {
		SLIST_REMOVE_HEAD(&b->nodes, entry);
		int depth = bucket_index(d->id, n->id);
		if (depth >= nb->depth) {
			SLIST_INSERT_HEAD(&nb->nodes, n, entry);
			moved_count++;
		} else {
			SLIST_INSERT_HEAD(&keep, n, entry);
			keep_count++;
		}
	}
	SLIST_FIRST(&b->nodes) = SLIST_FIRST(&keep);
	b->count = keep_count;
	nb->count = moved_count;
}

static void
node_insert(struct dht_bucket *b, const uint8_t *id, const struct sockaddr_storage *addr, int proved)
{
	struct dht_node *n = calloc(1, sizeof(*n));

	if (!n)
		return;
	memcpy(n->id, id, DHT_PEER_ID_LEN);
	n->addr = *addr;
	n->last_seen = time(NULL);
	n->verified = proved;
	SLIST_INSERT_HEAD(&b->nodes, n, entry);
	b->count++;
	b->last_changed = n->last_seen;
}

/* The IP limit applies to addr. Loopback is exempt unless the limit is strict. */
static int
ip_limited(const struct mbt_dht *d, const struct sockaddr_storage *addr)
{
	if (d->ip_limit == MBT_DHT_IP_LIMIT_OFF)
		return 0;
	return d->ip_limit == MBT_DHT_IP_LIMIT_STRICT || scope_sa(addr) != SCOPE_LOOPBACK;
}

/*
 * The table keeps one node per IP, so one host cannot fill it. Returns 1
 * when a node can go in at addr. self is the node that moves there, or NULL.
 * A proved node removes an unproved one on its IP; otherwise the old one stays.
 */
static int
routing_ip_free(struct mbt_dht *d, const struct sockaddr_storage *addr,
                const struct dht_node *self, int proved)
{
	if (!ip_limited(d, addr))
		return 1;
	for (struct dht_bucket *b = d->buckets; b; b = b->next) {
		struct dht_node *n, *tmp;

		SLIST_FOREACH_SAFE(n, &b->nodes, entry, tmp) {
			if (n == self || !ip_equal(&n->addr, addr))
				continue;
			if (!proved || n->verified)
				return 0;
			SLIST_REMOVE(&b->nodes, n, dht_node, entry);
			b->count--;
			free(n);
		}
	}
	return 1;
}

/*
 * proved: the node answered a query of ours from addr. Without proof, addr is
 * only a claim. A claim cannot change a proved node, or push one out.
 */
static void
routing_add(struct mbt_dht *d, const uint8_t *id, const struct sockaddr_storage *addr, int proved)
{
	if (memcmp(id, d->id, DHT_PEER_ID_LEN) == 0) return;
	if (scope_sa(addr) == SCOPE_NONE)
		return;

	struct dht_bucket *b = routing_bucket_for(d, id);

	/* Already in bucket? Update */
	struct dht_node *n;
	SLIST_FOREACH(n, &b->nodes, entry) {
		if (memcmp(n->id, id, DHT_PEER_ID_LEN) != 0)
			continue;
		if (!sa_equal(&n->addr, addr) && !routing_ip_free(d, addr, n, proved))
			return;
		if (proved || !n->verified) {
			n->addr = *addr;
			n->verified |= proved;
			n->last_seen = time(NULL);
		} else if (sa_equal(&n->addr, addr)) {
			n->last_seen = time(NULL);
		}
		return;
	}

	if (!routing_ip_free(d, addr, NULL, proved))
		return;
	/* routing_ip_free can remove a node from this bucket */
	b = routing_bucket_for(d, id);

	/* Room in bucket? Add */
	if (b->count < K) {
		node_insert(b, id, addr, proved);
		mbt_log_debug(MBT_LOG_DHT, "routing add bucket=%d count=%d", b->depth, b->count);
		return;
	}

	/* Bucket full — split if it contains our own ID */
	if (bucket_contains_self(d, b)) {
		routing_split(d, b);
		/* Retry add into the (now smaller) appropriate bucket */
		routing_add(d, id, addr, proved);
		return;
	}

	/* Bucket full and can't split: replace a stale or unproved node. */
	time_t now = time(NULL);
	struct dht_node *stale = NULL;
	SLIST_FOREACH(n, &b->nodes, entry) {
		if (now - n->last_seen > 300 || (proved && !n->verified)) { stale = n; break; }
	}
	if (stale) {
		SLIST_REMOVE(&b->nodes, stale, dht_node, entry);
		b->count--;
		free(stale);
		node_insert(b, id, addr, proved);
	}
}

/* Drop nodes at addr under an id other than id. NULL drops all of them. */
static void
routing_drop_addr(struct mbt_dht *d, const struct sockaddr_storage *addr, const uint8_t *id,
                  int keep_proved)
{
	for (struct dht_bucket *b = d->buckets; b; b = b->next) {
		struct dht_node *n, *tmp;

		SLIST_FOREACH_SAFE(n, &b->nodes, entry, tmp) {
			if (!sa_equal(&n->addr, addr) ||
			    (keep_proved && n->verified) ||
			    (id && memcmp(n->id, id, DHT_PEER_ID_LEN) == 0))
				continue;
			SLIST_REMOVE(&b->nodes, n, dht_node, entry);
			b->count--;
			free(n);
		}
	}
}

/*
 * Note a message from addr. A reply proves its id, and replaces a placeholder
 * from bootstrap. Our own id means we reached ourselves: returns 1.
 */
static int
routing_heard(struct mbt_dht *d, const uint8_t *id, const struct sockaddr_storage *addr, int proved)
{
	if (memcmp(id, d->id, DHT_PEER_ID_LEN) == 0) {
		routing_drop_addr(d, addr, NULL, !proved);
		return 1;
	}
	if (proved)
		routing_drop_addr(d, addr, id, 0);
	routing_add(d, id, addr, proved);
	return 0;
}

/* Tell others only about nodes that answered us, and that the asker can reach. */
static int
routing_closest(struct mbt_dht *d, const uint8_t *target, struct dht_node *out, int max,
                int verified_only, enum addr_scope reach)
{
	/* Collect all nodes, sort by XOR distance to target */
	struct dht_node *all[256];
	int total = 0;

	for (struct dht_bucket *b = d->buckets; b && total < 256; b = b->next) {
		struct dht_node *n;
		SLIST_FOREACH(n, &b->nodes, entry) {
			if (verified_only && !n->verified)
				continue;
			if (scope_sa(&n->addr) < reach)
				continue;
			if (total < 256) all[total++] = n;
		}
	}

	/* Sort by distance to target */
	for (int i = 0; i < total - 1; i++)
		for (int j = i + 1; j < total; j++)
			if (closer_to(target, all[j]->id, all[i]->id) < 0) {
				struct dht_node *tmp = all[i]; all[i] = all[j]; all[j] = tmp;
			}

	int count = total < max ? total : max;
	for (int i = 0; i < count; i++)
		memcpy(&out[i], all[i], sizeof(out[i]));
	return count;
}

/* --- Send helpers --- */

static int
dht_send(struct mbt_dht *d, const struct sockaddr_storage *addr,
         const void *data, size_t len)
{
#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
	return 0; /* fuzz input names real addresses */
#endif
	socklen_t salen = (addr->ss_family == AF_INET6) ?
		sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
	return mbt_udp_mux_sendto(d->mux, data, len,
	                          (const struct sockaddr *)addr, salen);
}

/* A KRPC query: id comes first in "a", then the caller adds sorted arguments. */
static void
query_begin(struct mbt_bew *w, void *buf, size_t size, struct mbt_dht *d)
{
	mbt_bew_init(w, buf, size);
	mbt_bew_dict(w);
	mbt_bew_key(w, "a");
	mbt_bew_dict(w);
	mbt_bew_key(w, "id");
	mbt_bew_str(w, d->id, 20);
}

static int
query_send(struct mbt_dht *d, struct mbt_bew *w, const struct sockaddr_storage *addr,
           const char *q, const uint8_t txn[TXN_LEN])
{
	size_t len;
	int rv;

	mbt_bew_end(w);
	mbt_bew_key(w, "q");
	mbt_bew_str(w, q, strlen(q));
	mbt_bew_key(w, "t");
	mbt_bew_str(w, txn, TXN_LEN);
	mbt_bew_key(w, "y");
	mbt_bew_str(w, "q", 1);
	mbt_bew_end(w);
	rv = mbt_bew_finish(w, &len);
	return rv < 0 ? rv : dht_send(d, addr, w->start, len);
}

/* A KRPC reply: id comes first in "r", then the caller adds sorted results. */
static void
reply_begin(struct mbt_bew *w, void *buf, size_t size, struct mbt_dht *d)
{
	mbt_bew_init(w, buf, size);
	mbt_bew_dict(w);
	mbt_bew_key(w, "r");
	mbt_bew_dict(w);
	mbt_bew_key(w, "id");
	mbt_bew_str(w, d->id, 20);
}

static void
reply_send(struct mbt_dht *d, struct mbt_bew *w, const struct sockaddr_storage *addr,
           struct mbt_be_value *t)
{
	size_t len;

	mbt_bew_end(w);
	mbt_bew_key(w, "t");
	mbt_bew_str(w, t->string.buf, t->string.len);
	mbt_bew_key(w, "y");
	mbt_bew_str(w, "r", 1);
	mbt_bew_end(w);
	if (mbt_bew_finish(w, &len) == 0)
		dht_send(d, addr, w->start, len);
}

/* BEP 5 error reply. t is the transaction string of the query. */
static void
dht_send_error(struct mbt_dht *d, const struct sockaddr_storage *addr,
               struct mbt_be_value *t, int code, const char *text)
{
	uint8_t buf[DHT_MSG_MAX];
	struct mbt_bew w;
	size_t len;

	mbt_bew_init(&w, buf, sizeof(buf));
	mbt_bew_dict(&w);
	mbt_bew_key(&w, "e");
	mbt_bew_list(&w);
	mbt_bew_int(&w, code);
	mbt_bew_str(&w, text, strlen(text));
	mbt_bew_end(&w);
	mbt_bew_key(&w, "t");
	mbt_bew_str(&w, t->string.buf, t->string.len);
	mbt_bew_key(&w, "y");
	mbt_bew_str(&w, "e", 1);
	mbt_bew_end(&w);
	if (mbt_bew_finish(&w, &len) == 0)
		dht_send(d, addr, buf, len);
}

static int
dht_send_find_node(struct mbt_dht *d, const struct sockaddr_storage *addr, const uint8_t *target)
{
	uint8_t buf[DHT_MSG_MAX], txn[TXN_LEN];
	struct mbt_bew w;

	if (!mbt_ratelimit_allow(d->send_limit, 1))
		return 0;
	rpc_track(d, addr, txn);
	query_begin(&w, buf, sizeof(buf), d);
	mbt_bew_key(&w, "target");
	mbt_bew_str(&w, target, 20);
	return query_send(d, &w, addr, "find_node", txn);
}

static int
dht_send_get_peers(struct mbt_dht *d, const struct sockaddr_storage *addr, const uint8_t *infohash,
                   uint8_t txn[TXN_LEN])
{
	uint8_t buf[DHT_MSG_MAX];
	struct mbt_bew w;

	make_txn(d, txn);
	query_begin(&w, buf, sizeof(buf), d);
	mbt_bew_key(&w, "info_hash");
	mbt_bew_str(&w, infohash, 20);
	return query_send(d, &w, addr, "get_peers", txn);
}

/* With seq 0 or more, a node that has no newer item sends no v. */
static int
dht_send_get(struct mbt_dht *d, const struct sockaddr_storage *addr, const uint8_t *target,
             int64_t seq, uint8_t txn[TXN_LEN])
{
	uint8_t buf[DHT_MSG_MAX];
	struct mbt_bew w;

	make_txn(d, txn);
	query_begin(&w, buf, sizeof(buf), d);
	if (seq >= 0) {
		mbt_bew_key(&w, "seq");
		mbt_bew_int(&w, seq);
	}
	mbt_bew_key(&w, "target");
	mbt_bew_str(&w, target, 20);
	return query_send(d, &w, addr, "get", txn);
}

/* BEP 44 put. The keys of "a" are in sorted order. */
static int
dht_send_put(struct mbt_dht *d, const struct sockaddr_storage *addr, const struct dht_put *it,
             const uint8_t *token, int token_len, uint8_t txn[TXN_LEN])
{
	uint8_t buf[DHT_MSG_MAX];
	struct mbt_bew w;

	make_txn(d, txn);
	query_begin(&w, buf, sizeof(buf), d);
	if (it->mutable) {
		mbt_bew_key(&w, "k");
		mbt_bew_str(&w, it->k, MBT_DHT_PUBKEY_LEN);
		if (it->salt_len > 0) {
			mbt_bew_key(&w, "salt");
			mbt_bew_str(&w, it->salt, it->salt_len);
		}
		mbt_bew_key(&w, "seq");
		mbt_bew_int(&w, it->seq);
		mbt_bew_key(&w, "sig");
		mbt_bew_str(&w, it->sig, MBT_DHT_SIG_LEN);
	}
	mbt_bew_key(&w, "token");
	mbt_bew_str(&w, token, (size_t)token_len);
	mbt_bew_key(&w, "v");
	mbt_bew_raw(&w, it->v, it->vlen);
	return query_send(d, &w, addr, "put", txn);
}

static int
dht_send_announce(struct mbt_dht *d, const struct sockaddr_storage *addr,
                  const uint8_t *infohash, uint16_t port, int implied,
                  const uint8_t *token, int token_len)
{
	uint8_t buf[DHT_MSG_MAX], txn[TXN_LEN];
	struct mbt_bew w;

	rpc_track(d, addr, txn);
	query_begin(&w, buf, sizeof(buf), d);
	mbt_bew_key(&w, "implied_port");
	mbt_bew_int(&w, implied);
	mbt_bew_key(&w, "info_hash");
	mbt_bew_str(&w, infohash, 20);
	mbt_bew_key(&w, "port");
	mbt_bew_int(&w, port);
	mbt_bew_key(&w, "token");
	mbt_bew_str(&w, token, (size_t)token_len);
	return query_send(d, &w, addr, "announce_peer", txn);
}

static int
dht_send_ping(struct mbt_dht *d, const struct sockaddr_storage *addr)
{
	uint8_t buf[DHT_MSG_MAX], txn[TXN_LEN];
	struct mbt_bew w;

	rpc_track(d, addr, txn);
	query_begin(&w, buf, sizeof(buf), d);
	return query_send(d, &w, addr, "ping", txn);
}

/* --- Lookup management --- */

static void
lookup_add_node(struct dht_lookup *lk, const uint8_t *id, const struct sockaddr_storage *addr)
{
	/* Dedup. One node per IP, so one host cannot fill the list. */
	int limited = ip_limited(lk->d, addr);

	for (int i = 0; i < lk->node_count; i++)
		if (memcmp(lk->nodes[i].id, id, 20) == 0 ||
		    sa_equal(&lk->nodes[i].addr, addr) ||
		    (limited && ip_equal(&lk->nodes[i].addr, addr)))
			return;

	struct lookup_node *ln;

	if (lk->node_count < MAX_LOOKUP_NODES) {
		ln = &lk->nodes[lk->node_count++];
	} else {
		/* Full: a closer node replaces the farthest one not in flight. */
		int worst = -1;

		for (int i = 0; i < lk->node_count; i++) {
			if (lk->nodes[i].queried && !lk->nodes[i].responded)
				continue;
			if (worst < 0 || closer_to(lk->target, lk->nodes[i].id, lk->nodes[worst].id) > 0)
				worst = i;
		}
		if (worst < 0 || closer_to(lk->target, id, lk->nodes[worst].id) >= 0)
			return;
		ln = &lk->nodes[worst];
		memset(ln, 0, sizeof(*ln));
	}
	memcpy(ln->id, id, 20);
	ln->addr = *addr;
	ln->queried = 0;
	ln->responded = 0;
	ln->token_len = 0;
}

static int lookup_rank(struct dht_lookup *lk, int *order);

/* A fresh token set for target, or NULL. */
static struct dht_token_set *
token_set_find(struct mbt_dht *d, const uint8_t *target)
{
	uint64_t now = mono_ms();

	for (int i = 0; i < DHT_TOKEN_SETS; i++) {
		struct dht_token_set *ts = &d->token_sets[i];

		if (ts->at_ms != 0 && now - ts->at_ms < TOKEN_SET_MS &&
		    memcmp(ts->target, target, 20) == 0)
			return ts;
	}
	return NULL;
}

/* Keep the tokens of lk, in the set for its target, a free set, or the oldest. */
static struct dht_token_set *
token_set_save(struct mbt_dht *d, struct dht_lookup *lk)
{
	struct dht_token_set *ts = NULL;
	int order[MAX_LOOKUP_NODES];
	int n = lookup_rank(lk, order);
	int tokens = 0;

	for (int i = 0; i < n; i++)
		tokens += lk->nodes[order[i]].token_len > 0;
	if (tokens == 0)
		return NULL;
	ts = &d->token_sets[0];
	for (int i = 0; i < DHT_TOKEN_SETS; i++) {
		struct dht_token_set *t = &d->token_sets[i];

		if (t->at_ms != 0 && memcmp(t->target, lk->target, 20) == 0) {
			ts = t;
			break;
		}
		if (t->at_ms < ts->at_ms)
			ts = t;
	}
	memcpy(ts->target, lk->target, 20);
	ts->at_ms = mono_ms();
	ts->count = 0;
	/* The closest nodes that gave a token are the ones a search will reach. */
	for (int i = 0; i < n && ts->count < K; i++) {
		struct lookup_node *ln = &lk->nodes[order[i]];

		if (ln->token_len <= 0)
			continue;
		ts->nodes[ts->count].addr = ln->addr;
		memcpy(ts->nodes[ts->count].token, ln->token, (size_t)ln->token_len);
		ts->nodes[ts->count].token_len = ln->token_len;
		ts->count++;
	}
	return ts;
}

static int
token_set_announce(struct mbt_dht *d, struct dht_token_set *ts, uint16_t port, int implied)
{
	for (int i = 0; i < ts->count; i++)
		dht_send_announce(d, &ts->nodes[i].addr, ts->target, port, implied,
		                  ts->nodes[i].token, ts->nodes[i].token_len);
	mbt_log_debug(MBT_LOG_DHT, "announced to %d nodes", ts->count);
	return ts->count;
}

/* End lk and free it. A freed node calls no done_cb of mbt_dht_get_peers. */
static void
lookup_finish(struct dht_lookup *lk, int err)
{
	struct mbt_dht *d = lk->d;

	TAILQ_REMOVE(&d->lookups[lk->queue], lk, entry);
	d->lookup_count--;
	d->finishes++;
	if (lk->kind == LOOKUP_PEERS) {
		struct dht_token_set *ts = err == -ECANCELED ? NULL : token_set_save(d, lk);
		int announced = 0;

		if (ts != NULL && lk->announce_port != 0)
			announced = token_set_announce(d, ts, lk->announce_port,
			                               (lk->flags & MBT_DHT_IMPLIED_PORT) != 0);
		if (lk->find_done)
			lk->find_done(err, lk->peers, announced, lk->arg);
		else if (lk->done_cb && err != -ECANCELED)
			lk->done_cb(lk->arg);
	} else if (lk->result_cb) {
		lk->result_cb(err, lk->found, lk->arg);
	}
	free(lk->item);
	free(lk);
}

/* Fill order with the usable nodes, closest to the target first. */
static int
lookup_rank(struct dht_lookup *lk, int *order)
{
	int n = 0;

	for (int i = 0; i < lk->node_count; i++) {
		int at = n++;

		if (lk->nodes[i].silent) {
			n--;
			continue;
		}
		while (at > 0 && closer_to(lk->target, lk->nodes[i].id,
		    lk->nodes[order[at - 1]].id) < 0) {
			order[at] = order[at - 1];
			at--;
		}
		order[at] = i;
	}
	return n;
}

/* Put to the K closest nodes that gave a token. Returns the number sent. */
static int
lookup_put_begin(struct mbt_dht *d, struct dht_lookup *lk)
{
	int order[MAX_LOOKUP_NODES];
	int n = lookup_rank(lk, order);
	int sent = 0;

	lk->putting = 1;
	for (int i = 0; i < n && sent < K; i++) {
		struct lookup_node *ln = &lk->nodes[order[i]];

		if (ln->token_len == 0)
			continue;
		if (dht_send_put(d, &ln->addr, lk->item, ln->token, ln->token_len, ln->txn) < 0)
			continue;
		/* The tick marks a silent node as it does in the search. */
		ln->put = 1;
		ln->queried = 1;
		ln->responded = 0;
		ln->silent = 0;
		ln->slow = 1;
		ln->sent_ms = mono_ms();
		sent++;
	}
	mbt_log_debug(MBT_LOG_DHT, "put sent to %d nodes", sent);
	return sent;
}

static void
lookup_put_check(struct dht_lookup *lk)
{
	for (int i = 0; i < lk->node_count; i++)
		if (lk->nodes[i].put && !lk->nodes[i].responded)
			return;
	lookup_finish(lk, 0);
}

/* The seq a get can send: the newest item found, or the floor of a newer search. */
static int64_t
lookup_known_seq(const struct dht_lookup *lk)
{
	if (lk->kind != LOOKUP_GET || !lk->item || !lk->item->mutable)
		return -1;
	return lk->found > 0 || lk->item->newer ? lk->item->seq : -1;
}

/* A lookup ends when the K closest live nodes have all answered. */
static void
lookup_advance(struct mbt_dht *d, struct dht_lookup *lk)
{
	int order[MAX_LOOKUP_NODES];
	int n;
	int answered = 0, waiting = 0;

	if (lk->putting) {
		lookup_put_check(lk);
		return;
	}
	n = lookup_rank(lk, order);

	for (int i = 0; i < n && answered < K; i++) {
		struct lookup_node *ln = &lk->nodes[order[i]];

		if (ln->responded) {
			answered++;
			continue;
		}
		waiting = 1;
		if (ln->queried || lk->pending >= ALPHA)
			continue;
		if (!mbt_ratelimit_allow(d->send_limit, 1))
			break;
		ln->queried = 1;
		lk->pending++;
		ln->sent_ms = mono_ms();
		if (lk->kind == LOOKUP_PEERS)
			dht_send_get_peers(d, &ln->addr, lk->target, ln->txn);
		else
			dht_send_get(d, &ln->addr, lk->target, lookup_known_seq(lk), ln->txn);
		{ char _b[64]; mbt_log_debug(MBT_LOG_DHT, "%s sent to %s",
		              lk->kind == LOOKUP_PEERS ? "get_peers" : "get",
		              sa_str(&ln->addr, _b, sizeof(_b))); }
	}

	if (waiting)
		return;
	mbt_log_debug(MBT_LOG_DHT, "lookup complete, %d nodes known", lk->node_count);
	if (lk->kind == LOOKUP_PUT && lookup_put_begin(d, lk) > 0)
		return;
	lookup_finish(lk, 0);
}

/* Mark the silent nodes. Then end lk at its deadline, or let it send. */
static void
lookup_service(struct mbt_dht *d, struct dht_lookup *lk, uint64_t now)
{
	for (int i = 0; i < lk->node_count; i++) {
		struct lookup_node *ln = &lk->nodes[i];

		if (!ln->queried || ln->responded)
			continue;
		if (!ln->slow && now - ln->sent_ms >= d->node_timeout_ms / LOOKUP_NODE_SLOW_DIV) {
			ln->slow = 1;
			lk->pending--;
		}
		if (now - ln->sent_ms >= d->node_timeout_ms) {
			ln->responded = 1;
			ln->silent = 1;
		}
	}
	if (lk->deadline_ms != 0 && now >= lk->deadline_ms) {
		mbt_log_debug(MBT_LOG_DHT, "lookup timed out");
		/* A slow search still puts to the nodes it knows, with time for replies. */
		if (lk->kind == LOOKUP_PUT && !lk->putting && lookup_put_begin(d, lk) > 0) {
			lk->deadline_ms = now + QUERY_TIMEOUT_US / 1000;
			return;
		}
		lookup_finish(lk, -ETIMEDOUT);
		return;
	}
	lookup_advance(d, lk);
}

static void
lookup_free(struct mbt_dht *d, struct dht_lookup *lk)
{
	TAILQ_REMOVE(&d->lookups[lk->queue], lk, entry);
	free(lk->item);
	free(lk);
}

/*
 * Serve each lookup once, oldest first, so the first ones get the send
 * budget. A callback can start or cancel lookups, so after a lookup ends
 * the walk starts again. A lookup started in this pass waits for the next.
 */
static void
lookup_pump_cb(struct mbt_ev_timer *timer, void *v)
{
	struct mbt_dht *d = v;
	unsigned pass = ++d->pump_pass;
	struct dht_lookup *lk, *next;

again:
	for (int q = 0; q < LOOKUP_QUEUES; q++) {
		for (lk = TAILQ_FIRST(&d->lookups[q]); lk != NULL; lk = next) {
			unsigned finishes = d->finishes;

			next = TAILQ_NEXT(lk, entry);
			if (lk->cancelled) {
				lookup_free(d, lk);
				continue;
			}
			if (lk->born == pass || lk->served == pass)
				continue;
			lk->served = pass;
			lookup_service(d, lk, mono_ms());
			if (d->finishes != finishes)
				goto again;
		}
	}
	if (d->lookup_count > 0)
		mbt_ev_timer_mod(timer, LOOKUP_TICK_US);
}

/* --- Receive handler --- */

static void
parse_compact_nodes(struct mbt_dht *d, const uint8_t *data, size_t len, struct dht_lookup *lk)
{
	int count = len / NODE_COMPACT_LEN;
	for (int i = 0; i < count; i++) {
		const uint8_t *p = data + i * NODE_COMPACT_LEN;
		struct sockaddr_storage addr = {0};
		struct sockaddr_in *a4 = (struct sockaddr_in *)&addr;
		a4->sin_family = AF_INET;
		memcpy(&a4->sin_addr, p + 20, 4);
		memcpy(&a4->sin_port, p + 24, 2); /* already network order */

		/* Skip bogus nodes */
		if (a4->sin_addr.s_addr == 0 || a4->sin_port == 0)
			continue;

		if (memcmp(p, d->id, DHT_PEER_ID_LEN) == 0)
			continue;
		routing_add(d, p, &addr, 0);
		if (lk)
			lookup_add_node(lk, p, &addr);
	}
}


static void
parse_compact_nodes6(struct mbt_dht *d, const uint8_t *data, size_t len, struct dht_lookup *lk)
{
	int count = len / NODE6_COMPACT_LEN;
	for (int i = 0; i < count; i++) {
		const uint8_t *p = data + i * NODE6_COMPACT_LEN;
		struct sockaddr_storage addr = {0};
		struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)&addr;
		a6->sin6_family = AF_INET6;
		memcpy(&a6->sin6_addr, p + 20, 16);
		memcpy(&a6->sin6_port, p + 36, 2);

		/* Skip bogus */
		if (a6->sin6_port == 0) continue;
		if (memcmp(&a6->sin6_addr, &in6addr_any, 16) == 0) continue;

		if (memcmp(p, d->id, DHT_PEER_ID_LEN) == 0)
			continue;
		routing_add(d, p, &addr, 0);
		if (lk)
			lookup_add_node(lk, p, &addr);
	}
}

/* Count a peer of lk, and pass it on. */
static void
lookup_peer(const char *addr, uint16_t port, void *arg)
{
	struct dht_lookup *lk = arg;

	if (lk->cancelled || lk->peers_cb == NULL)
		return;
	lk->peers++;
	lk->peers_cb(addr, port, lk->arg);
}

static void
parse_compact_peers(const uint8_t *data, size_t len,
                    mbt_dht_peers_cb cb, void *arg)
{
	if (len == 18) {
		/* Single IPv6 peer: 16 addr + 2 port */
		char addr[INET6_ADDRSTRLEN];
		uint16_t port;
		inet_ntop(AF_INET6, data, addr, sizeof(addr));
		memcpy(&port, data + 16, 2);
		port = ntohs(port);
		if (port > 0) cb(addr, port, arg);
		return;
	}
	int count = len / 6;
	for (int i = 0; i < count; i++) {
		char addr[INET_ADDRSTRLEN];
		uint16_t port;
		inet_ntop(AF_INET, data + i * 6, addr, sizeof(addr));
		memcpy(&port, data + i * 6 + 4, 2);
		port = ntohs(port);
		if (port < 1024) continue;
		cb(addr, port, arg);
	}
}

/* A get reply with "v": report it if it is good and newer. */
static void
lookup_item_reply(struct mbt_dht *d, struct dht_lookup *lk, const uint8_t *buf,
                  struct mbt_be_value *r)
{
	struct mbt_be_value *v = mbt_be_find(r, "v");
	struct mbt_dht_item it = {.seq = -1};
	uint8_t target[20];

	if (!v || v->src_len > MBT_DHT_MAX_VALUE)
		return;
	it.v = buf + r->src_off + v->src_off;
	it.vlen = v->src_len;
	if (!lk->item) {
		mbt_dht_immutable_target(it.v, it.vlen, target);
		if (lk->found > 0 || memcmp(target, lk->target, 20) != 0)
			return;
	} else {
		struct mbt_be_value *k = mbt_be_find(r, "k");
		struct mbt_be_value *sig = mbt_be_find(r, "sig");
		struct mbt_be_value *seq = mbt_be_find(r, "seq");
		struct dht_put *want = lk->item;

		if (!k || k->type != BE_STRING || k->string.len != MBT_DHT_PUBKEY_LEN ||
		    memcmp(k->string.buf, want->k, MBT_DHT_PUBKEY_LEN) != 0 ||
		    !sig || sig->type != BE_STRING || sig->string.len != MBT_DHT_SIG_LEN ||
		    !seq || seq->type != BE_INTEGER)
			return;
		if ((lk->found > 0 || want->newer) && seq->integer <= want->seq)
			return;
		if (dht_check_sig(d, want->k, sig->string.buf, seq->integer, want->salt,
		    want->salt_len, it.v, it.vlen) < 0)
			return;
		want->seq = seq->integer;
		it.k = want->k;
		it.sig = sig->string.buf;
		it.seq = seq->integer;
	}
	lk->found++;
	if (lk->found_cb)
		lk->found_cb(&it, lk->arg);
}

static void
dht_send_put_error(struct mbt_dht *d, const struct sockaddr_storage *addr,
                   struct mbt_be_value *t, int err)
{
	switch (err) {
	case -EEXIST:
		dht_send_error(d, addr, t, DHT_ERR_SEQ, "sequence number too old");
		break;
	case -ESTALE:
		dht_send_error(d, addr, t, DHT_ERR_CAS, "cas mismatch");
		break;
	case -EACCES:
	case -ENOSYS:
		dht_send_error(d, addr, t, DHT_ERR_SIGNATURE, "invalid signature");
		break;
	case -EMSGSIZE:
		dht_send_error(d, addr, t, DHT_ERR_SALT, "salt too big");
		break;
	default:
		dht_send_error(d, addr, t, DHT_ERR_PROTOCOL, "cannot store");
		break;
	}
}

static void
query_finish(struct dht_query *q, struct mbt_be_value *reply, int err)
{
	SLIST_REMOVE(&q->d->queries, q, dht_query, entry);
	mbt_ev_timer_free(q->timer);
	q->cb(reply, err, q->arg);
	free(q);
}

static void
query_timeout_cb(struct mbt_ev_timer *timer, void *v)
{
	(void)timer;
	query_finish(v, NULL, -ETIMEDOUT);
}

static int
query_reply(struct mbt_dht *d, struct mbt_be_value *msg, const struct sockaddr_storage *from)
{
	struct mbt_be_value *t = mbt_be_find(msg, "t");
	struct dht_query *q;

	if (!t || t->type != BE_STRING || t->string.len != TXN_LEN)
		return 0;
	SLIST_FOREACH(q, &d->queries, entry) {
		if (sa_equal(&q->addr, from) && memcmp(q->txn, t->string.buf, TXN_LEN) == 0) {
			query_finish(q, msg, 0);
			return 1;
		}
	}
	return 0;
}

/* Add "nodes", and "nodes6" if wanted: the K closest nodes that answered us. */
static void
reply_add_nodes(struct mbt_dht *d, struct mbt_bew *w, const uint8_t *target, int with_v6,
                const struct sockaddr_storage *to)
{
	struct dht_node closest[K];
	uint8_t v4[K * NODE_COMPACT_LEN], v6[K * NODE6_COMPACT_LEN];
	size_t len4 = 0, len6 = 0;
	int n = routing_closest(d, target, closest, K, 1, scope_sa(to));

	for (int i = 0; i < n; i++) {
		if (closest[i].addr.ss_family == AF_INET6) {
			struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&closest[i].addr;

			memcpy(v6 + len6, closest[i].id, 20);
			memcpy(v6 + len6 + 20, &s6->sin6_addr, 16);
			memcpy(v6 + len6 + 36, &s6->sin6_port, 2);
			len6 += NODE6_COMPACT_LEN;
		} else {
			struct sockaddr_in *s4 = (struct sockaddr_in *)&closest[i].addr;

			memcpy(v4 + len4, closest[i].id, 20);
			memcpy(v4 + len4 + 20, &s4->sin_addr, 4);
			memcpy(v4 + len4 + 24, &s4->sin_port, 2);
			len4 += NODE_COMPACT_LEN;
		}
	}
	if (len4 > 0) {
		mbt_bew_key(w, "nodes");
		mbt_bew_str(w, v4, len4);
	}
	if (with_v6 && len6 > 0) {
		mbt_bew_key(w, "nodes6");
		mbt_bew_str(w, v6, len6);
	}
}

/* Drop announces past their time, and infohashes left with no peers. */
static void
stored_expire(struct mbt_dht *d)
{
	uint64_t now = mono_ms();

	if (d->stored_swept && now - d->stored_swept < STORED_SWEEP_MS)
		return;
	d->stored_swept = now;
	for (int i = 0; i < d->stored_count; ) {
		int kept = 0;

		for (int j = 0; j < d->stored[i].peer_count; j++) {
			if (now - d->stored[i].peers[j].at < d->peer_ttl_ms)
				d->stored[i].peers[kept++] = d->stored[i].peers[j];
		}
		d->stored[i].peer_count = kept;
		if (kept == 0)
			d->stored[i] = d->stored[--d->stored_count];
		else
			i++;
	}
}

static uint64_t
stored_newest(struct mbt_dht *d, int slot)
{
	uint64_t newest = 0;

	for (int j = 0; j < d->stored[slot].peer_count; j++)
		if (d->stored[slot].peers[j].at > newest)
			newest = d->stored[slot].peers[j].at;
	return newest;
}

/* The slot whose newest announce is the oldest. */
static int
stored_oldest(struct mbt_dht *d)
{
	int slot = 0;

	for (int i = 1; i < d->stored_count; i++)
		if (stored_newest(d, i) < stored_newest(d, slot))
			slot = i;
	return slot;
}

static void
peer_pack(struct dht_peer *p, const struct sockaddr_storage *addr)
{
	memset(p, 0, sizeof(*p));
	p->family = (uint8_t)addr->ss_family;
	if (addr->ss_family == AF_INET6) {
		const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)addr;

		memcpy(p->addr, &s6->sin6_addr, 16);
		p->port = s6->sin6_port;
	} else {
		const struct sockaddr_in *s4 = (const struct sockaddr_in *)addr;

		memcpy(p->addr, &s4->sin_addr, 4);
		p->port = s4->sin_port;
	}
}

/* Keep the newest announces: when full, the oldest gives way. */
static void
stored_put(struct mbt_dht *d, const uint8_t *infohash, const struct sockaddr_storage *addr)
{
	struct dht_peer packed;
	int slot = -1, target;

	peer_pack(&packed, addr);
	stored_expire(d);
	for (int i = 0; i < d->stored_count; i++) {
		if (memcmp(d->stored[i].infohash, infohash, 20) == 0) {
			slot = i;
			break;
		}
	}
	if (slot < 0) {
		slot = d->stored_count < d->stored_max ? d->stored_count++ : stored_oldest(d);
		memcpy(d->stored[slot].infohash, infohash, 20);
		d->stored[slot].peer_count = 0;
	}

	target = -1;
	for (int j = 0; j < d->stored[slot].peer_count; j++) {
		struct dht_peer *p = &d->stored[slot].peers[j];

		if (p->family == packed.family && p->port == packed.port &&
		    memcmp(p->addr, packed.addr, sizeof(p->addr)) == 0) {
			target = j;
			break;
		}
	}
	if (target < 0) {
		if (d->stored[slot].peer_count < DHT_STORED_PEERS) {
			target = d->stored[slot].peer_count++;
		} else {
			target = 0;
			for (int j = 1; j < DHT_STORED_PEERS; j++)
				if (d->stored[slot].peers[j].at < d->stored[slot].peers[target].at)
					target = j;
		}
	}
	packed.at = mono_ms();
	d->stored[slot].peers[target] = packed;
}

/* The lookup query that this reply answers. */
static struct lookup_node *
lookup_match(struct mbt_dht *d, const uint8_t *txn, const struct sockaddr_storage *from,
             struct dht_lookup **lk)
{
	struct dht_lookup *l;

	for (int q = 0; q < LOOKUP_QUEUES; q++) {
		TAILQ_FOREACH(l, &d->lookups[q], entry) {
			if (l->cancelled)
				continue;
			for (int j = 0; j < l->node_count; j++) {
				struct lookup_node *ln = &l->nodes[j];

				if (ln->queried && !ln->responded && sa_equal(&ln->addr, from) &&
				    memcmp(ln->txn, txn, TXN_LEN) == 0) {
					*lk = l;
					return ln;
				}
			}
		}
	}
	return NULL;
}

/* A query proves nothing, since its source can be forged. Ask the node once. */
static void
routing_verify(struct mbt_dht *d, const uint8_t *id, const struct sockaddr_storage *addr)
{
	struct dht_bucket *b = routing_bucket_for(d, id);
	struct dht_node *n;

	SLIST_FOREACH(n, &b->nodes, entry) {
		if (memcmp(n->id, id, DHT_PEER_ID_LEN) != 0)
			continue;
		if (!n->verified && !n->pinged && sa_equal(&n->addr, addr) &&
		    mbt_ratelimit_allow(d->verify_limit, 1)) {
			n->pinged = 1;
			dht_send_ping(d, addr);
		}
		return;
	}
}

static void
dht_handle(struct mbt_dht *d, const uint8_t *buf, ssize_t n,
           const struct sockaddr_storage *fromp)
{
	struct sockaddr_storage from = *fromp;

	/* Parse bencode */
	struct mbt_be_value *msg = NULL;
	int rv = mbt_be_value_parse(buf, n, &msg);
	if (rv <= 0) return;

	struct mbt_be_value *y = mbt_be_find(msg, "y");
	if (!y || y->type != BE_STRING) goto out;

	char type = *(char *)y->string.buf;

	if (type == 'r' || type == 'e') {
		struct mbt_be_value *rt = mbt_be_find(msg, "t");
		struct dht_lookup *lk = NULL;
		struct lookup_node *ln = NULL;
		int asked;

		if (!rt || rt->type != BE_STRING || rt->string.len != TXN_LEN)
			goto out;
		asked = query_reply(d, msg, &from);
		ln = lookup_match(d, rt->string.buf, &from, &lk);
		if (type == 'e') {
			/* An error answers the query, as for a node with no BEP 44. */
			if (ln) {
				ln->responded = 1;
				if (!ln->slow)
					lk->pending--;
				lookup_advance(d, lk);
			}
			goto out;
		}
		asked |= ln != NULL;
		asked |= rpc_take(d, rt->string.buf, &from);
		if (!asked)
			goto out; /* an answer to no query of ours proves nothing */

		/* Response */
		struct mbt_be_value *r = mbt_be_find(msg, "r");
		if (!r) goto out;

		/* Extract sender's node ID and add to routing table */
		struct mbt_be_value *rid = mbt_be_find(r, "id");
		int have_id = rid && rid->type == BE_STRING && rid->string.len == 20;

		if (have_id && routing_heard(d, rid->string.buf, &from, 1)) {
			if (ln)
				ln->silent = 1;
			goto out;
		}

		/* Check for nodes (find_node or get_peers response) */
		struct mbt_be_value *nodes = mbt_be_find(r, "nodes");
		struct mbt_be_value *nodes6 = mbt_be_find(r, "nodes6");
		struct mbt_be_value *values = mbt_be_find(r, "values");
		struct mbt_be_value *token = mbt_be_find(r, "token");

		if (ln) {
			ln->responded = 1;
			if (!ln->slow)
				lk->pending--;
			if (have_id)
				memcpy(ln->id, rid->string.buf, 20);
			if (token && token->type == BE_STRING && token->string.len <= TOKEN_LEN) {
				memcpy(ln->token, token->string.buf, token->string.len);
				ln->token_len = token->string.len;
			}
			/* A late answer to a get is not a put. */
			if (lk->putting) {
				if (ln->put)
					lk->found++;
				lookup_advance(d, lk);
				goto out;
			}
			if (lk->kind == LOOKUP_GET)
				lookup_item_reply(d, lk, buf, r);
			if (lk->cancelled)
				lk = NULL;
		}

		/* Parse nodes */
		if (nodes && nodes->type == BE_STRING)
			parse_compact_nodes(d, nodes->string.buf, nodes->string.len, lk);
		if (nodes6 && nodes6->type == BE_STRING)
			parse_compact_nodes6(d, nodes6->string.buf, nodes6->string.len, lk);

		/* Parse peers (values is a list of compact peer strings) */
		if (values && values->type == BE_LIST && lk && lk->peers_cb) {
			struct mbt_be_value *val;
			TAILQ_FOREACH(val, &values->listhead, next) {
				if (val->type == BE_STRING && val->string.len >= 6)
					parse_compact_peers(val->string.buf, val->string.len,
					                    lookup_peer, lk);
			}
		}

		/* A callback can cancel lk. */
		if (lk && !lk->cancelled)
			lookup_advance(d, lk);

	} else if (type == 'q') {
		/* Query — respond to pings, ignore others for now */
		struct mbt_be_value *q = mbt_be_find(msg, "q");
		struct mbt_be_value *t = mbt_be_find(msg, "t");
		struct mbt_be_value *a = mbt_be_find(msg, "a");

		if (!t || t->type != BE_STRING)
			goto out;
		if (!q || q->type != BE_STRING || !a || a->type != BE_DICTIONARY) {
			dht_send_error(d, &from, t, DHT_ERR_PROTOCOL, "bad query");
			goto out;
		}

		char _qaddr[64];
		mbt_log_debug(MBT_LOG_DHT, "query %.*s from %s",
		              (int)q->string.len, (char *)q->string.buf,
		              sa_str(&from, _qaddr, sizeof(_qaddr)));

		/* Add querying node to routing table */
		struct mbt_be_value *qid = mbt_be_find(a, "id");
		if (!qid || qid->type != BE_STRING || qid->string.len != 20) {
			dht_send_error(d, &from, t, DHT_ERR_PROTOCOL, "bad id");
			goto out;
		}
		if (routing_heard(d, qid->string.buf, &from, 0))
			goto out;

		uint8_t rbuf[DHT_MSG_MAX];
		struct mbt_bew w;

		if (mbt_be_streq(q, "ping")) {
			reply_begin(&w, rbuf, sizeof(rbuf), d);
			reply_send(d, &w, &from, t);
		} else if (mbt_be_streq(q, "find_node")) {
			/* Respond with closest nodes */
			struct mbt_be_value *target_v = mbt_be_find(a, "target");
			if (!target_v || target_v->type != BE_STRING || target_v->string.len != 20) {
				dht_send_error(d, &from, t, DHT_ERR_PROTOCOL, "bad arguments");
				goto out;
			}
			reply_begin(&w, rbuf, sizeof(rbuf), d);
			reply_add_nodes(d, &w, target_v->string.buf, 1, &from);
			reply_send(d, &w, &from, t);

		} else if (mbt_be_streq(q, "get_peers")) {
			/* Check if we have stored peers for this infohash */
			stored_expire(d);
			struct mbt_be_value *ih_v = mbt_be_find(a, "info_hash");
			if (!ih_v || ih_v->type != BE_STRING || ih_v->string.len != 20) {
				dht_send_error(d, &from, t, DHT_ERR_PROTOCOL, "bad arguments");
				goto out;
			}
			uint8_t token[TOKEN_LEN];
			dht_make_token(d, &from, token);
			reply_begin(&w, rbuf, sizeof(rbuf), d);

			struct dht_stored *found = NULL;

			for (int i = 0; i < d->stored_count; i++) {
				if (memcmp(d->stored[i].infohash, ih_v->string.buf, 20) == 0) {
					found = &d->stored[i];
					break;
				}
			}
			if (!found)
				reply_add_nodes(d, &w, ih_v->string.buf, 1, &from);
			mbt_bew_key(&w, "token");
			mbt_bew_str(&w, token, TOKEN_LEN);
			if (found) {
				mbt_bew_key(&w, "values");
				mbt_bew_list(&w);
				for (int j = 0; j < found->peer_count; j++) {
					struct dht_peer *pa = &found->peers[j];
					uint8_t cp[18];
					size_t alen = pa->family == AF_INET6 ? 16 : 4;

					if (scope_raw(pa->family, pa->addr) < scope_sa(&from))
						continue;
					memcpy(cp, pa->addr, alen);
					memcpy(cp + alen, &pa->port, 2);
					mbt_bew_str(&w, cp, alen + 2);
				}
				mbt_bew_end(&w);
			}
			reply_send(d, &w, &from, t);

		} else if (mbt_be_streq(q, "announce_peer")) {
			/* Store the announcing peer */
			struct mbt_be_value *ih_v = mbt_be_find(a, "info_hash");
			struct mbt_be_value *port_v = mbt_be_find(a, "port");
			struct mbt_be_value *tok_v = mbt_be_find(a, "token");
			if (!ih_v || ih_v->type != BE_STRING || ih_v->string.len != 20) {
				dht_send_error(d, &from, t, DHT_ERR_PROTOCOL, "bad arguments");
				goto out;
			}
			if (!tok_v || tok_v->type != BE_STRING ||
			    !dht_verify_token(d, &from, tok_v->string.buf, tok_v->string.len)) {
				dht_send_error(d, &from, t, DHT_ERR_PROTOCOL, "bad token");
				goto out;
			}
			uint16_t from_port = (from.ss_family == AF_INET6) ?
				ntohs(((struct sockaddr_in6 *)&from)->sin6_port) :
				ntohs(((struct sockaddr_in *)&from)->sin_port);
			struct mbt_be_value *implied = mbt_be_find(a, "implied_port");
			int use_source = implied && implied->type == BE_INTEGER && implied->integer != 0;

			if (!use_source && (!port_v || port_v->type != BE_INTEGER ||
			    port_v->integer <= 0 || port_v->integer > UINT16_MAX)) {
				dht_send_error(d, &from, t, DHT_ERR_PROTOCOL, "bad port");
				goto out;
			}
			uint16_t aport = use_source ? from_port : (uint16_t)port_v->integer;
			char ih_hex[41];

			mbt_hex_encode(ih_v->string.buf, 20, ih_hex, sizeof(ih_hex));
			mbt_log_debug(MBT_LOG_DHT, "announce %s port %hu from %s", ih_hex, aport,
			              sa_str(&from, _qaddr, sizeof(_qaddr)));
			struct sockaddr_storage pa = from;
			if (pa.ss_family == AF_INET6)
				((struct sockaddr_in6 *)&pa)->sin6_port = htons(aport);
			else
				((struct sockaddr_in *)&pa)->sin_port = htons(aport);
			stored_put(d, ih_v->string.buf, &pa);
			reply_begin(&w, rbuf, sizeof(rbuf), d);
			reply_send(d, &w, &from, t);
		} else if (mbt_be_streq(q, "sample_infohashes")) {
			/* BEP 51: return sample of stored infohashes */
			stored_expire(d);
			struct mbt_be_value *tgt = mbt_be_find(a, "target");
			if (!tgt || tgt->type != BE_STRING || tgt->string.len != 20) {
				dht_send_error(d, &from, t, DHT_ERR_PROTOCOL, "bad arguments");
				goto out;
			}
			/* Build samples: up to 20 random infohashes, by reservoir */
			int nsamp = d->stored_count < 20 ? d->stored_count : 20;
			uint8_t samples[20 * 20];
			for (int i = 0; i < d->stored_count; i++) {
				int at = i < nsamp ? i : (int)arc4random_uniform((uint32_t)i + 1);

				if (at < nsamp)
					memcpy(samples + at * 20, d->stored[i].infohash, 20);
			}
			reply_begin(&w, rbuf, sizeof(rbuf), d);
			mbt_bew_key(&w, "interval");
			mbt_bew_int(&w, 3600);
			reply_add_nodes(d, &w, tgt->string.buf, 0, &from);
			mbt_bew_key(&w, "num");
			mbt_bew_int(&w, d->stored_count);
			mbt_bew_key(&w, "samples");
			mbt_bew_str(&w, samples, (size_t)nsamp * 20);
			reply_send(d, &w, &from, t);
		} else if (mbt_be_streq(q, "get")) {
			/* BEP 44: get */
			struct mbt_be_value *tgt = mbt_be_find(a, "target");
			if (!tgt || tgt->type != BE_STRING || tgt->string.len != 20) {
				dht_send_error(d, &from, t, DHT_ERR_PROTOCOL, "bad arguments");
				goto out;
			}
			struct dht_item *it = dht_item_find(d, tgt->string.buf);
			struct mbt_be_value *have = mbt_be_find(a, "seq");
			uint8_t tok[TOKEN_LEN];
			/* A querier with this seq or newer needs only our seq. */
			bool seq_only = it && it->mutable && have && have->type == BE_INTEGER &&
			    it->seq <= have->integer;

			dht_make_token(d, &from, tok);
			reply_begin(&w, rbuf, sizeof(rbuf), d);
			if (it && it->mutable && !seq_only) {
				mbt_bew_key(&w, "k");
				mbt_bew_str(&w, it->k, MBT_DHT_PUBKEY_LEN);
			}
			reply_add_nodes(d, &w, tgt->string.buf, 0, &from);
			if (it && it->mutable) {
				mbt_bew_key(&w, "seq");
				mbt_bew_int(&w, it->seq);
			}
			if (it && it->mutable && !seq_only) {
				mbt_bew_key(&w, "sig");
				mbt_bew_str(&w, it->sig, MBT_DHT_SIG_LEN);
			}
			mbt_bew_key(&w, "token");
			mbt_bew_str(&w, tok, TOKEN_LEN);
			if (it && !seq_only) {
				/* it->v is bencoded, and goes on the wire as that value. */
				mbt_bew_key(&w, "v");
				mbt_bew_raw(&w, it->v, it->vlen);
			}
			reply_send(d, &w, &from, t);
		} else if (mbt_be_streq(q, "put")) {
			/* BEP 44: put */
			struct mbt_be_value *v_val = mbt_be_find(a, "v");
			struct mbt_be_value *tok_v = mbt_be_find(a, "token");
			if (!v_val || !tok_v || tok_v->type != BE_STRING) {
				dht_send_error(d, &from, t, DHT_ERR_PROTOCOL, "bad arguments");
				goto out;
			}
			if (!dht_verify_token(d, &from, tok_v->string.buf, tok_v->string.len)) {
				dht_send_error(d, &from, t, DHT_ERR_PROTOCOL, "bad token");
				goto out;
			}
			/* The target covers the value as sent, so keep those bytes. */
			const uint8_t *v_enc = buf + a->src_off + v_val->src_off;
			size_t v_enc_len = v_val->src_len;
			if (v_enc_len > MBT_DHT_MAX_VALUE) {
				dht_send_error(d, &from, t, DHT_ERR_TOO_BIG, "value too big");
				goto out;
			}
			struct mbt_be_value *k_val = mbt_be_find(a, "k");
			int prv;
			if (k_val) {
				struct mbt_be_value *sig_val = mbt_be_find(a, "sig");
				struct mbt_be_value *seq_val = mbt_be_find(a, "seq");
				struct mbt_be_value *salt_val = mbt_be_find(a, "salt");
				struct mbt_be_value *cas_val = mbt_be_find(a, "cas");
				if (k_val->type != BE_STRING || k_val->string.len != MBT_DHT_PUBKEY_LEN ||
				    !sig_val || sig_val->type != BE_STRING ||
				    sig_val->string.len != MBT_DHT_SIG_LEN ||
				    !seq_val || seq_val->type != BE_INTEGER ||
				    (salt_val && salt_val->type != BE_STRING) ||
				    (cas_val && cas_val->type != BE_INTEGER)) {
					dht_send_error(d, &from, t, DHT_ERR_PROTOCOL, "bad arguments");
					goto out;
				}
				int64_t cas = cas_val ? cas_val->integer : 0;
				const char *salt = NULL; size_t slen = 0;
				if (salt_val) {
					salt = (const char *)salt_val->string.buf;
					slen = salt_val->string.len;
				}
				prv = dht_store_mutable(d, k_val->string.buf,
				    sig_val->string.buf, seq_val->integer,
				    salt, slen, v_enc, v_enc_len,
				    cas_val ? &cas : NULL);
			} else {
				prv = mbt_dht_put_immutable(d, v_enc, v_enc_len, NULL, NULL);
			}
			if (prv < 0) {
				dht_send_put_error(d, &from, t, prv);
				goto out;
			}
			reply_begin(&w, rbuf, sizeof(rbuf), d);
			reply_send(d, &w, &from, t);
		} else {
			dht_send_error(d, &from, t, DHT_ERR_METHOD, "unknown method");
		}
		routing_verify(d, qid->string.buf, &from);
	}

out:
	mbt_be_unref(msg);
}

void
mbt_dht_input(struct mbt_dht *d, const void *buf, size_t len, const struct sockaddr_storage *from)
{
	dht_handle(d, buf, (ssize_t)len, from);
}

static int
dht_mux_handler(const void *buf, size_t len,
                const struct sockaddr *src, socklen_t srclen, void *arg)
{
	struct mbt_dht *d = arg;
	struct sockaddr_storage from;
	memcpy(&from, src, srclen < sizeof(from) ? srclen : sizeof(from));
	dht_handle(d, buf, (ssize_t)len, &from);
	return 1; /* consumed */
}

/* --- Refresh timer --- */

static void
dht_refresh_cb(struct mbt_ev_timer *timer, void *v)
{
	struct mbt_dht *d = v;
	int total = mbt_dht_node_count(d);

	/* Evict stale nodes (no activity in 5 min) */
	time_t now = time(NULL);
	for (struct dht_bucket *b = d->buckets; b; b = b->next) {
		struct dht_node *n, *tmp;
		SLIST_FOREACH_SAFE(n, &b->nodes, entry, tmp) {
			if (now - n->last_seen > 300) {
				SLIST_REMOVE(&b->nodes, n, dht_node, entry);
				b->count--;
				free(n);
			}
		}
	}

	/* Send find_node to up to 8 known nodes to expand routing table */
	int sent = 0;
	for (struct dht_bucket *b = d->buckets; b && sent < 8; b = b->next) {
		struct dht_node *n;
		SLIST_FOREACH(n, &b->nodes, entry) {
			if (sent >= 8) break;
			dht_send_find_node(d, &n->addr, d->id);
			sent++;
		}
	}

	/* Ping a random node to keep routing table alive */
	if (total > 0) {
		uint32_t pick = arc4random_uniform((uint32_t)total);
		uint32_t idx = 0;
		for (struct dht_bucket *b = d->buckets; b; b = b->next) {
			struct dht_node *n;
			SLIST_FOREACH(n, &b->nodes, entry) {
				if (idx++ == pick) {
					dht_send_ping(d, &n->addr);
					goto pinged;
				}
			}
		}
		pinged:;
	}

	/* Reschedule: aggressive (10s) while small, normal (15min) when populated */
	uint64_t next = (total < 20) ? 10 * 1000000ULL : REFRESH_US;
	mbt_ev_timer_mod(timer, next);
}

/* --- Public API --- */

static int
dht_ed25519_verify(const uint8_t k[MBT_DHT_PUBKEY_LEN], const uint8_t sig[MBT_DHT_SIG_LEN],
                   const void *buf, size_t buflen, void *arg)
{
	(void)arg;
	return mbt_ed25519_verify(k, sig, buf, buflen);
}

int
mbt_dht_new(struct mbt_dht **out, const struct mbt_dht_config *cfg)
{
	ASSERT_RETURN(out, -EINVAL);
	ASSERT_RETURN(cfg, -EINVAL);
	ASSERT_RETURN(cfg->ev, -EINVAL);
	/* Standalone: own a private mux on this port. */
	struct mbt_udp_mux *mux;
	int rv = mbt_udp_mux_new(&mux, cfg->ev, cfg->port);
	if (rv < 0)
		return rv;
	rv = mbt_dht_new_mux(out, cfg, mux);
	if (rv < 0) {
		mbt_udp_mux_free(mux);
		return rv;
	}
	(*out)->owns_mux = 1;
	return 0;
}

/* The parts of a state blob. The pointers go into its parse tree. */
struct dht_state {
	struct mbt_be_value *root;
	const uint8_t *id;
	const uint8_t *nodes, *nodes6;
	size_t nodes_len, nodes6_len;
};

static int state_parse(const void *buf, size_t len, struct dht_state *st);
static void state_load(struct mbt_dht *d, const struct dht_state *st);

int
mbt_dht_new_mux(struct mbt_dht **out, const struct mbt_dht_config *cfg, struct mbt_udp_mux *mux)
{
	if (cfg->max_stored < 0 || cfg->max_items < 0 || cfg->peer_ttl_ms < 0 || cfg->send_rate < 0 ||
	    cfg->max_lookups < 0 || cfg->max_lookups > DHT_MAX_LOOKUPS ||
	    cfg->node_timeout_ms < 0 || cfg->query_timeout_ms < 0 ||
	    cfg->ip_limit < MBT_DHT_IP_LIMIT_OFF || cfg->ip_limit > MBT_DHT_IP_LIMIT_STRICT)
		return -EINVAL;
	struct dht_state st = {0};

	if (cfg->state && state_parse(cfg->state, cfg->state_len, &st) < 0)
		return -EINVAL;

	struct mbt_dht *d = calloc(1, sizeof(*d));
	if (!d) {
		mbt_be_unref(st.root);
		return -ENOMEM;
	}

	struct mbt_ev *ev = cfg->ev;

	d->ev = ev;
	d->port = cfg->port;
	d->verify_cb = cfg->verify ? cfg->verify : dht_ed25519_verify;
	d->verify_arg = cfg->verify ? cfg->verify_arg : NULL;

	/* Initialize routing table with one bucket covering all IDs */
	d->buckets = calloc(1, sizeof(struct dht_bucket));
	d->peer_ttl_ms = cfg->peer_ttl_ms ? (uint64_t)cfg->peer_ttl_ms : DHT_PEER_TTL_MS;
	d->stored_max = cfg->max_stored ? cfg->max_stored : DHT_DEFAULT_MAX_STORED;
	d->stored = calloc((size_t)d->stored_max, sizeof(*d->stored));
	d->item_max = cfg->max_items ? cfg->max_items : DHT_DEFAULT_MAX_ITEMS;
	d->items = calloc((size_t)d->item_max, sizeof(*d->items));
	d->lookup_max = cfg->max_lookups;
	d->ip_limit = cfg->ip_limit;
	d->node_timeout_ms = cfg->node_timeout_ms ? (uint64_t)cfg->node_timeout_ms : LOOKUP_NODE_TIMEOUT_MS;
	d->query_timeout_us = cfg->query_timeout_ms ? (uint64_t)cfg->query_timeout_ms * 1000 :
	                     QUERY_TIMEOUT_US;
	for (int q = 0; q < LOOKUP_QUEUES; q++)
		TAILQ_INIT(&d->lookups[q]);
	if (!d->buckets || !d->stored || !d->items) {
		free(d->buckets);
		free(d->stored);
		free(d->items);
		free(d);
		mbt_be_unref(st.root);
		return -ENOMEM;
	}
	SLIST_INIT(&d->buckets->nodes);
	d->bucket_count = 1;

	/* Use the shared mux for UDP (uTP may share this socket). */
	d->mux = mux;
	d->owns_mux = 0;

	/* Derive stable node ID from machine-id, or fall back to random */
	if (cfg->node_id)
		memcpy(d->id, cfg->node_id, sizeof(d->id));
	else if (st.root)
		memcpy(d->id, st.id, sizeof(d->id));
	else
		dht_init_node_id(d->id, mbt_udp_mux_port(mux));
	mbt_udp_mux_set_dht(mux, dht_mux_handler, d);

	/* Refresh timer — first fire at 5s to populate routing table quickly */
	mbt_ev_timer_new(ev, &d->refresh_timer, 5 * 1000000ULL, dht_refresh_cb, d);

	/* Token secrets */
	arc4random_buf(d->token_secret, TOKEN_SECRET_LEN);
	arc4random_buf(d->token_secret_prev, TOKEN_SECRET_LEN);
	mbt_ev_timer_new(ev, &d->token_timer, TOKEN_ROTATE_US, dht_token_rotate_cb, d);

	int rate = cfg->send_rate ? cfg->send_rate : DHT_DEFAULT_SEND_RATE;

	mbt_ratelimit_new(&d->send_limit, (uint64_t)rate, (uint64_t)rate * 2);
	mbt_ratelimit_new(&d->verify_limit, VERIFY_RATE, VERIFY_RATE * 2);

	char hex[41];
	mbt_hex_encode(d->id, 20, hex, sizeof(hex));
	mbt_log_info(MBT_LOG_DHT, "DHT started, node_id=%s port=%hu", hex, d->port);
	if (st.root) {
		state_load(d, &st);
		mbt_be_unref(st.root);
	}

	*out = d;
	return 0;
}

void
mbt_dht_free(struct mbt_dht *d)
{
	if (!d) return;
	while (!SLIST_EMPTY(&d->queries))
		query_finish(SLIST_FIRST(&d->queries), NULL, -ECANCELED);
	/* Each lookup but a get_peers learns of the end. */
	d->closing = 1;
	for (int q = 0; q < LOOKUP_QUEUES; q++) {
		struct dht_lookup *lk;

		while ((lk = TAILQ_FIRST(&d->lookups[q])) != NULL) {
			if (lk->cancelled)
				lookup_free(d, lk);
			else
				lookup_finish(lk, -ECANCELED);
		}
	}
	if (d->lookup_timer)
		mbt_ev_timer_free(d->lookup_timer);
	if (d->refresh_timer) mbt_ev_timer_free(d->refresh_timer);
	if (d->token_timer) mbt_ev_timer_free(d->token_timer);
	for (int i = 0; i < d->item_count; i++) {
		free(d->items[i].v);
		free(d->items[i].salt);
	}
	free(d->items);
	/* Free routing table */
	struct dht_bucket *b = d->buckets;
	while (b) {
		struct dht_node *n;
		while ((n = SLIST_FIRST(&b->nodes)) != NULL) {
			SLIST_REMOVE_HEAD(&b->nodes, entry);
			free(n);
		}
		struct dht_bucket *next = b->next;
		free(b);
		b = next;
	}
	free(d->stored);
	mbt_ratelimit_free(d->send_limit);
	mbt_ratelimit_free(d->verify_limit);
	if (d->mux) {
		mbt_udp_mux_set_dht(d->mux, NULL, NULL);
		if (d->owns_mux)
			mbt_udp_mux_free(d->mux);
	}
	free(d);
}

struct dht_bootstrap_ctx {
	struct mbt_dht *d;
};

static void
dht_bootstrap_resolved(struct sockaddr_storage *addr, socklen_t len, int err, void *arg)
{
	struct dht_bootstrap_ctx *ctx = arg;
	(void)len;
	if (err < 0 || !addr) { free(ctx); return; }

	uint8_t fake_id[20];
	arc4random_buf(fake_id, 20);
	routing_add(ctx->d, fake_id, addr, 0);

	char buf[INET6_ADDRSTRLEN];
	if (addr->ss_family == AF_INET)
		inet_ntop(AF_INET, &((struct sockaddr_in *)addr)->sin_addr, buf, sizeof(buf));
	else
		inet_ntop(AF_INET6, &((struct sockaddr_in6 *)addr)->sin6_addr, buf, sizeof(buf));
	mbt_log_info(MBT_LOG_DHT, "bootstrapping from %s", buf);

	dht_send_find_node(ctx->d, addr, ctx->d->id);
	free(ctx);
}

int
mbt_dht_bootstrap(struct mbt_dht *d, const char *addr, uint16_t port)
{
	ASSERT_RETURN(d, -EINVAL);
	ASSERT_RETURN(addr, -EINVAL);
	struct sockaddr_storage sa = {0};
	struct sockaddr_in *s4 = (struct sockaddr_in *)&sa;
	struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&sa;

	if (inet_pton(AF_INET6, addr, &s6->sin6_addr) > 0) {
		s6->sin6_family = AF_INET6;
		s6->sin6_port = htons(port);
	} else if (inet_pton(AF_INET, addr, &s4->sin_addr) > 0) {
		s4->sin_family = AF_INET;
		s4->sin_port = htons(port);
	} else {
		/* Async DNS resolution */
		struct dht_bootstrap_ctx *ctx = calloc(1, sizeof(*ctx));
		if (!ctx) return -ENOMEM;
		ctx->d = d;
		return mbt_resolve(d->ev, addr, port, dht_bootstrap_resolved, ctx, NULL);
	}

	/* IP literal — immediate */
	uint8_t fake_id[20];
	arc4random_buf(fake_id, 20);
	routing_add(d, fake_id, &sa, 0);

	mbt_log_info(MBT_LOG_DHT, "bootstrapping from %s:%hu", addr, port);
	return dht_send_find_node(d, &sa, d->id);
}

/* A new lookup of target, not yet started. NULL when out of memory. */
static struct dht_lookup *
lookup_alloc(struct mbt_dht *d, const uint8_t *target, enum lookup_kind kind)
{
	struct dht_lookup *lk = calloc(1, sizeof(*lk));

	if (lk == NULL)
		return NULL;
	memcpy(lk->target, target, 20);
	lk->kind = kind;
	lk->d = d;
	return lk;
}

/* Queue lk; the pump sends its first queries. On error, free lk. */
static int
lookup_start(struct mbt_dht *d, struct dht_lookup *lk)
{
	struct dht_node closest[K];
	int n, rv = 0;
	char hex[41];

	if (d->closing)
		rv = -ECANCELED;
	else if (d->lookup_timer == NULL)
		rv = mbt_ev_timer_new(d->ev, &d->lookup_timer, 0, lookup_pump_cb, d);
	else
		rv = mbt_ev_timer_mod(d->lookup_timer, 0);
	if (rv < 0) {
		free(lk->item);
		free(lk);
		return rv;
	}
	n = routing_closest(d, lk->target, closest, K, 0, SCOPE_NONE);
	for (int i = 0; i < n; i++)
		lookup_add_node(lk, closest[i].id, &closest[i].addr);
	mbt_hex_encode(lk->target, 20, hex, sizeof(hex));
	mbt_log_debug(MBT_LOG_DHT, "lookup for %s (%d seed nodes)", hex, n);
	lk->born = d->pump_pass;
	lk->served = d->pump_pass;
	TAILQ_INSERT_TAIL(&d->lookups[lk->queue], lk, entry);
	d->lookup_count++;
	return 0;
}

static int
item_lookup(struct mbt_dht *d, const uint8_t *target, enum lookup_kind kind,
            struct dht_put *item, mbt_dht_found_cb found_cb, mbt_dht_result_cb done_cb,
            void *arg)
{
	struct dht_lookup *lk = lookup_alloc(d, target, kind);

	if (!lk) {
		free(item);
		return -ENOMEM;
	}
	lk->item = item;
	lk->found_cb = found_cb;
	lk->result_cb = done_cb;
	lk->arg = arg;
	return lookup_start(d, lk);
}

int
mbt_dht_search_immutable(struct mbt_dht *d, const uint8_t target[20],
                         mbt_dht_found_cb found_cb, mbt_dht_result_cb done_cb, void *arg)
{
	ASSERT_RETURN(d, -EINVAL);
	ASSERT_RETURN(target, -EINVAL);
	return item_lookup(d, target, LOOKUP_GET, NULL, found_cb, done_cb, arg);
}

/* seq -1 takes any item. */
static int
search_mutable(struct mbt_dht *d, const uint8_t k[MBT_DHT_PUBKEY_LEN], const char *salt,
               size_t salt_len, int64_t seq, mbt_dht_found_cb found_cb,
               mbt_dht_result_cb done_cb, void *arg)
{
	struct dht_put *want;
	uint8_t target[20];

	if (salt_len > sizeof(want->salt))
		return -EMSGSIZE;
	if ((want = calloc(1, sizeof(*want))) == NULL)
		return -ENOMEM;
	want->mutable = 1;
	want->newer = seq >= 0;
	want->seq = seq;
	memcpy(want->k, k, MBT_DHT_PUBKEY_LEN);
	if (salt_len > 0)
		memcpy(want->salt, salt, salt_len);
	want->salt_len = salt_len;
	mbt_dht_mutable_target(k, salt, salt_len, target);
	return item_lookup(d, target, LOOKUP_GET, want, found_cb, done_cb, arg);
}

int
mbt_dht_search_mutable(struct mbt_dht *d, const uint8_t k[MBT_DHT_PUBKEY_LEN],
                       const char *salt, size_t salt_len,
                       mbt_dht_found_cb found_cb, mbt_dht_result_cb done_cb, void *arg)
{
	ASSERT_RETURN(d, -EINVAL);
	ASSERT_RETURN(k, -EINVAL);
	return search_mutable(d, k, salt, salt_len, -1, found_cb, done_cb, arg);
}

int
mbt_dht_search_mutable_newer(struct mbt_dht *d, const uint8_t k[MBT_DHT_PUBKEY_LEN],
                             const char *salt, size_t salt_len, int64_t seq,
                             mbt_dht_found_cb found_cb, mbt_dht_result_cb done_cb,
                             void *arg)
{
	ASSERT_RETURN(d, -EINVAL);
	ASSERT_RETURN(k, -EINVAL);
	if (seq < 0)
		return -EINVAL;
	return search_mutable(d, k, salt, salt_len, seq, found_cb, done_cb, arg);
}

int
mbt_dht_publish_immutable(struct mbt_dht *d, const void *v, size_t vlen,
                          mbt_dht_result_cb done_cb, void *arg)
{
	ASSERT_RETURN(d, -EINVAL);
	ASSERT_RETURN(v, -EINVAL);
	struct dht_put *it;
	uint8_t target[20];
	int rv;

	if ((rv = mbt_dht_put_immutable(d, v, vlen, NULL, NULL)) < 0)
		return rv;
	if ((it = calloc(1, sizeof(*it))) == NULL)
		return -ENOMEM;
	memcpy(it->v, v, vlen);
	it->vlen = vlen;
	mbt_dht_immutable_target(v, vlen, target);
	return item_lookup(d, target, LOOKUP_PUT, it, NULL, done_cb, arg);
}

int
mbt_dht_publish_mutable(struct mbt_dht *d, const uint8_t k[MBT_DHT_PUBKEY_LEN],
                        const uint8_t sig[MBT_DHT_SIG_LEN], int64_t seq,
                        const char *salt, size_t salt_len, const void *v, size_t vlen,
                        mbt_dht_result_cb done_cb, void *arg)
{
	ASSERT_RETURN(d, -EINVAL);
	ASSERT_RETURN(k, -EINVAL);
	ASSERT_RETURN(sig, -EINVAL);
	ASSERT_RETURN(v, -EINVAL);
	struct dht_put *it;
	uint8_t target[20];
	int rv;

	/* A newer item here is no reason to stop: other nodes may not have it. */
	rv = dht_store_mutable(d, k, sig, seq, salt, salt_len, v, vlen, NULL);
	if (rv < 0 && rv != -EEXIST)
		return rv;
	if ((it = calloc(1, sizeof(*it))) == NULL)
		return -ENOMEM;
	it->mutable = 1;
	memcpy(it->k, k, MBT_DHT_PUBKEY_LEN);
	memcpy(it->sig, sig, MBT_DHT_SIG_LEN);
	it->seq = seq;
	if (salt_len > 0)
		memcpy(it->salt, salt, salt_len);
	it->salt_len = salt_len;
	memcpy(it->v, v, vlen);
	it->vlen = vlen;
	mbt_dht_mutable_target(k, salt, salt_len, target);
	return item_lookup(d, target, LOOKUP_PUT, it, NULL, done_cb, arg);
}

int
mbt_dht_get_peers(struct mbt_dht *d, struct mbt_infohash *ih,
                  mbt_dht_peers_cb peers_cb, mbt_dht_done_cb done_cb, void *arg)
{
	ASSERT_RETURN(d, -EINVAL);
	ASSERT_RETURN(ih, -EINVAL);
	struct dht_lookup *lk = lookup_alloc(d, ih->hash_sha1, LOOKUP_PEERS);

	if (!lk)
		return -ENOMEM;
	lk->peers_cb = peers_cb;
	lk->done_cb = done_cb;
	lk->arg = arg;
	return lookup_start(d, lk);
}

int
mbt_dht_find_peers(struct mbt_dht *d, struct mbt_infohash *ih,
                   const struct mbt_dht_find_opts *opts,
                   mbt_dht_peers_cb peers_cb, mbt_dht_find_done_cb done_cb,
                   void *arg, struct mbt_dht_find **out)
{
	ASSERT_RETURN(d, -EINVAL);
	ASSERT_RETURN(ih, -EINVAL);
	static const struct mbt_dht_find_opts none;
	struct dht_lookup *lk;
	int rv;

	if (opts == NULL)
		opts = &none;
	if ((opts->flags & MBT_DHT_ANNOUNCE) && opts->port == 0 &&
	    !(opts->flags & MBT_DHT_IMPLIED_PORT))
		return -EINVAL;
	if ((lk = lookup_alloc(d, ih->hash_sha1, LOOKUP_PEERS)) == NULL)
		return -ENOMEM;
	lk->flags = opts->flags;
	lk->queue = (opts->flags & MBT_DHT_BACKGROUND) ? LOOKUP_BG : LOOKUP_FG;
	if (opts->flags & MBT_DHT_ANNOUNCE)
		lk->announce_port = opts->port != 0 ? opts->port : 1; /* nonzero: announce */
	if (opts->timeout_ms != 0)
		lk->deadline_ms = mono_ms() + opts->timeout_ms;
	lk->peers_cb = peers_cb;
	lk->find_done = done_cb;
	lk->arg = arg;
	if ((rv = lookup_start(d, lk)) < 0)
		return rv;
	if (out != NULL)
		*out = (struct mbt_dht_find *)lk;
	return 0;
}

void
mbt_dht_find_cancel(struct mbt_dht_find *f)
{
	struct dht_lookup *lk = (struct dht_lookup *)f;

	if (lk == NULL || lk->cancelled)
		return;
	/* A callback up the stack can still hold lk: the pump frees it. */
	lk->cancelled = 1;
	lk->d->lookup_count--;
	if (lk->d->lookup_timer)
		mbt_ev_timer_mod(lk->d->lookup_timer, 0);
}

int
mbt_dht_announce(struct mbt_dht *d, struct mbt_infohash *ih, uint16_t listen_port)
{
	ASSERT_RETURN(d, -EINVAL);
	ASSERT_RETURN(ih, -EINVAL);
	ASSERT_RETURN(listen_port != 0, -EINVAL);
	struct dht_token_set *ts = token_set_find(d, ih->hash_sha1);
	struct dht_lookup *lk;

	if (ts != NULL)
		return token_set_announce(d, ts, listen_port, 0);
	/* No tokens: a get_peers lookup gets them, then announces. */
	for (int q = 0; q < LOOKUP_QUEUES; q++) {
		TAILQ_FOREACH(lk, &d->lookups[q], entry) {
			if (!lk->cancelled && lk->kind == LOOKUP_PEERS &&
			    (lk->announce_port == 0 || lk->announce_port == listen_port) &&
			    !(lk->flags & MBT_DHT_IMPLIED_PORT) &&
			    memcmp(lk->target, ih->hash_sha1, 20) == 0) {
				lk->announce_port = listen_port;
				return 0;
			}
		}
	}
	if ((lk = lookup_alloc(d, ih->hash_sha1, LOOKUP_PEERS)) == NULL)
		return -ENOMEM;
	lk->announce_port = listen_port;
	mbt_log_debug(MBT_LOG_DHT, "announce: no tokens, get_peers first");
	return lookup_start(d, lk);
}

static int
parse_literal(const char *addr, uint16_t port, struct sockaddr_storage *sa)
{
	struct sockaddr_in *s4 = (struct sockaddr_in *)sa;
	struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)sa;

	memset(sa, 0, sizeof(*sa));
	if (inet_pton(AF_INET6, addr, &s6->sin6_addr) > 0) {
		s6->sin6_family = AF_INET6;
		s6->sin6_port = htons(port);
		return 0;
	}
	if (inet_pton(AF_INET, addr, &s4->sin_addr) > 0) {
		s4->sin_family = AF_INET;
		s4->sin_port = htons(port);
		return 0;
	}
	return -EINVAL;
}

const uint8_t *
mbt_dht_node_id(struct mbt_dht *d)
{
	return d->id;
}

int
mbt_dht_send_raw(struct mbt_dht *d, const char *addr, uint16_t port, const void *data, size_t len)
{
	ASSERT_RETURN(d, -EINVAL);
	ASSERT_RETURN(addr, -EINVAL);
	ASSERT_RETURN(data, -EINVAL);
	struct sockaddr_storage sa;
	int rv = parse_literal(addr, port, &sa);

	return rv < 0 ? rv : dht_send(d, &sa, data, len);
}

int
mbt_dht_query(struct mbt_dht *d, const char *addr, uint16_t port, const char *qname,
              struct mbt_be_value *args, mbt_dht_query_cb cb, void *arg)
{
	ASSERT_RETURN(d, -EINVAL);
	ASSERT_RETURN(addr, -EINVAL);
	ASSERT_RETURN(qname, -EINVAL);
	ASSERT_RETURN(args, -EINVAL);
	ASSERT_RETURN(cb, -EINVAL);
	_cleanup_be_ struct mbt_be_value *msg = NULL;
	unsigned char *enc;
	size_t enc_len;
	struct dht_query *q;
	int rv;

	if ((q = calloc(1, sizeof(*q))) == NULL)
		return -ENOMEM;
	q->d = d;
	q->cb = cb;
	q->arg = arg;
	make_txn(d, q->txn);
	if ((rv = parse_literal(addr, port, &q->addr)) < 0)
		goto fail;
	rv = -ENOMEM;
	if (mbt_be_dict_new(&msg) < 0 ||
	    mbt_be_dict_append_string(msg, "t", q->txn, TXN_LEN) < 0 ||
	    mbt_be_dict_append_string(msg, "y", "q", 1) < 0 ||
	    mbt_be_dict_append_string(msg, "q", qname, strlen(qname)) < 0 ||
	    mbt_be_dict_append(msg, "a", args) < 0 ||
	    mbt_be_value_encode(msg, &enc, &enc_len) < 0)
		goto fail;
	rv = dht_send(d, &q->addr, enc, enc_len);
	free(enc);
	if (rv < 0)
		goto fail;
	rv = mbt_ev_timer_new(d->ev, &q->timer, d->query_timeout_us, query_timeout_cb, q);
	if (rv < 0)
		goto fail;
	SLIST_INSERT_HEAD(&d->queries, q, entry);
	return 0;

fail:
	free(q);
	return rv;
}

void
mbt_dht_foreach_node(struct mbt_dht *d, mbt_dht_node_cb cb, void *arg)
{
	for (struct dht_bucket *b = d->buckets; b; b = b->next) {
		struct dht_node *n;

		SLIST_FOREACH(n, &b->nodes, entry) {
			char addr[INET6_ADDRSTRLEN];
			uint16_t port;

			if (n->addr.ss_family == AF_INET6) {
				const struct sockaddr_in6 *in = (const struct sockaddr_in6 *)&n->addr;

				inet_ntop(AF_INET6, &in->sin6_addr, addr, sizeof(addr));
				port = ntohs(in->sin6_port);
			} else {
				const struct sockaddr_in *in = (const struct sockaddr_in *)&n->addr;

				inet_ntop(AF_INET, &in->sin_addr, addr, sizeof(addr));
				port = ntohs(in->sin_port);
			}
			cb(n->id, addr, port, arg);
		}
	}
}

int
mbt_dht_node_count(struct mbt_dht *d)
{
	int total = 0;
	for (struct dht_bucket *b = d->buckets; b; b = b->next)
		total += b->count;
	return total;
}

uint16_t
mbt_dht_port(struct mbt_dht *d)
{
	return mbt_udp_mux_port(d->mux);
}

int
mbt_dht_max_lookups(struct mbt_dht *d)
{
	return d->lookup_max;
}

int
mbt_dht_lookup_count(struct mbt_dht *d)
{
	return d->lookup_count;
}

/* --- Saved state --- */

static int
state_parse(const void *buf, size_t len, struct dht_state *st)
{
	struct mbt_be_value *id, *n4, *n6;

	memset(st, 0, sizeof(*st));
	if (mbt_be_value_parse(buf, len, &st->root) <= 0)
		return -EINVAL;
	if (st->root->type != BE_DICTIONARY) {
		mbt_be_unref(st->root);
		return -EINVAL;
	}
	id = mbt_be_find(st->root, "id");
	n4 = mbt_be_find(st->root, "nodes");
	n6 = mbt_be_find(st->root, "nodes6");
	if (!id || id->type != BE_STRING || id->string.len != 20 ||
	    (n4 && (n4->type != BE_STRING || n4->string.len % NODE_COMPACT_LEN)) ||
	    (n6 && (n6->type != BE_STRING || n6->string.len % NODE6_COMPACT_LEN))) {
		mbt_be_unref(st->root);
		return -EINVAL;
	}
	st->id = id->string.buf;
	if (n4) {
		st->nodes = n4->string.buf;
		st->nodes_len = n4->string.len;
	}
	if (n6) {
		st->nodes6 = n6->string.buf;
		st->nodes6_len = n6->string.len;
	}
	return 0;
}

/* Saved nodes are only claims: they go out in no reply until they answer us. */
static void
state_load(struct mbt_dht *d, const struct dht_state *st)
{
	int asked = 0;

	for (size_t i = 0; i < st->nodes_len; i += NODE_COMPACT_LEN) {
		const uint8_t *p = st->nodes + i;
		struct sockaddr_storage sa = {0};
		struct sockaddr_in *a4 = (struct sockaddr_in *)&sa;

		a4->sin_family = AF_INET;
		memcpy(&a4->sin_addr, p + 20, 4);
		memcpy(&a4->sin_port, p + 24, 2);
		routing_add(d, p, &sa, 0);
		if (asked < K && dht_send_find_node(d, &sa, d->id) == 0)
			asked++;
	}
	for (size_t i = 0; i < st->nodes6_len; i += NODE6_COMPACT_LEN) {
		const uint8_t *p = st->nodes6 + i;
		struct sockaddr_storage sa = {0};
		struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)&sa;

		a6->sin6_family = AF_INET6;
		memcpy(&a6->sin6_addr, p + 20, 16);
		memcpy(&a6->sin6_port, p + 36, 2);
		routing_add(d, p, &sa, 0);
		if (asked < K && dht_send_find_node(d, &sa, d->id) == 0)
			asked++;
	}
}

int
mbt_dht_export(struct mbt_dht *d, uint8_t **out, size_t *out_len)
{
	ASSERT_RETURN(d, -EINVAL);
	ASSERT_RETURN(out, -EINVAL);
	ASSERT_RETURN(out_len, -EINVAL);
	size_t n4 = 0, n6 = 0, cap;
	uint8_t *buf, *v4, *v6;
	struct mbt_bew w;
	int rv;

	for (struct dht_bucket *b = d->buckets; b; b = b->next) {
		struct dht_node *n;

		SLIST_FOREACH(n, &b->nodes, entry)
			if (n->verified)
				*(n->addr.ss_family == AF_INET6 ? &n6 : &n4) += 1;
	}
	v4 = malloc(n4 * NODE_COMPACT_LEN + 1);
	v6 = malloc(n6 * NODE6_COMPACT_LEN + 1);
	cap = 64 + n4 * NODE_COMPACT_LEN + n6 * NODE6_COMPACT_LEN;
	buf = malloc(cap);
	if (!v4 || !v6 || !buf) {
		free(v4);
		free(v6);
		free(buf);
		return -ENOMEM;
	}
	n4 = n6 = 0;
	for (struct dht_bucket *b = d->buckets; b; b = b->next) {
		struct dht_node *n;

		SLIST_FOREACH(n, &b->nodes, entry) {
			if (!n->verified)
				continue;
			if (n->addr.ss_family == AF_INET6) {
				const struct sockaddr_in6 *a6 = (const struct sockaddr_in6 *)&n->addr;
				uint8_t *p = v6 + n6++ * NODE6_COMPACT_LEN;

				memcpy(p, n->id, 20);
				memcpy(p + 20, &a6->sin6_addr, 16);
				memcpy(p + 36, &a6->sin6_port, 2);
			} else {
				const struct sockaddr_in *a4 = (const struct sockaddr_in *)&n->addr;
				uint8_t *p = v4 + n4++ * NODE_COMPACT_LEN;

				memcpy(p, n->id, 20);
				memcpy(p + 20, &a4->sin_addr, 4);
				memcpy(p + 24, &a4->sin_port, 2);
			}
		}
	}
	mbt_bew_init(&w, buf, cap);
	mbt_bew_dict(&w);
	mbt_bew_key(&w, "id");
	mbt_bew_str(&w, d->id, 20);
	mbt_bew_key(&w, "nodes");
	mbt_bew_str(&w, v4, n4 * NODE_COMPACT_LEN);
	mbt_bew_key(&w, "nodes6");
	mbt_bew_str(&w, v6, n6 * NODE6_COMPACT_LEN);
	mbt_bew_end(&w);
	free(v4);
	free(v6);
	if ((rv = mbt_bew_finish(&w, out_len)) < 0) {
		free(buf);
		return rv;
	}
	*out = buf;
	return 0;
}

int
mbt_dht_import(struct mbt_dht *d, const void *buf, size_t len)
{
	ASSERT_RETURN(d, -EINVAL);
	ASSERT_RETURN(buf, -EINVAL);
	struct dht_state st;
	int rv;

	if ((rv = state_parse(buf, len, &st)) < 0)
		return rv;
	state_load(d, &st);
	mbt_be_unref(st.root);
	return 0;
}

/* --- BEP 44 --- */

static struct dht_item *
dht_item_find(struct mbt_dht *d, const uint8_t *target)
{
	uint64_t now = mono_ms();

	for (int i = 0; i < d->item_count; i++)
		if (memcmp(d->items[i].target, target, 20) == 0 &&
		    now - d->items[i].stored_at <= DHT_ITEM_EXPIRE_MS)
			return &d->items[i];
	return NULL;
}

static void
dht_item_drop(struct mbt_dht *d, struct dht_item *it)
{
	free(it->v);
	free(it->salt);
	*it = d->items[--d->item_count];
}

/* Room for a new item: expired ones go, and when full the oldest gives way. */
static struct dht_item *
dht_item_alloc(struct mbt_dht *d, const uint8_t *target)
{
	uint64_t now = mono_ms();

	for (int i = 0; i < d->item_count; ) {
		if (now - d->items[i].stored_at > DHT_ITEM_EXPIRE_MS)
			dht_item_drop(d, &d->items[i]);
		else
			i++;
	}
	if (d->item_count >= d->item_max) {
		int oldest = 0;

		for (int i = 1; i < d->item_count; i++)
			if (d->items[i].stored_at < d->items[oldest].stored_at)
				oldest = i;
		dht_item_drop(d, &d->items[oldest]);
	}
	struct dht_item *it = &d->items[d->item_count++];
	memset(it, 0, sizeof(*it));
	memcpy(it->target, target, 20);
	it->stored_at = now;
	return it;
}

void
mbt_dht_immutable_target(const void *v, size_t vlen, uint8_t target[20])
{
	SHA1_CTX ctx;

	SHA1Init(&ctx);
	SHA1Update(&ctx, v, vlen);
	SHA1Final(target, &ctx);
}

void
mbt_dht_mutable_target(const uint8_t k[MBT_DHT_PUBKEY_LEN], const char *salt, size_t salt_len,
                       uint8_t target[20])
{
	SHA1_CTX ctx;

	SHA1Init(&ctx);
	SHA1Update(&ctx, k, MBT_DHT_PUBKEY_LEN);
	if (salt && salt_len > 0)
		SHA1Update(&ctx, (const uint8_t *)salt, salt_len);
	SHA1Final(target, &ctx);
}

int
mbt_dht_get_item(struct mbt_dht *d, const uint8_t target[20], mbt_dht_item_cb cb, void *arg)
{
	ASSERT_RETURN(d, -EINVAL);
	ASSERT_RETURN(target, -EINVAL);
	ASSERT_RETURN(cb, -EINVAL);
	struct dht_item *it = dht_item_find(d, target);

	if (!it)
		return -ENOENT;
	cb(it->v, it->vlen, it->mutable ? it->seq : -1, it->mutable ? it->k : NULL, arg);
	return 0;
}

int
mbt_dht_put_immutable(struct mbt_dht *d, const void *v, size_t vlen,
                      mbt_dht_done_cb done_cb, void *arg)
{
	ASSERT_RETURN(d, -EINVAL);
	ASSERT_RETURN(v, -EINVAL);
	if (vlen > MBT_DHT_MAX_VALUE) return -EINVAL;
	uint8_t target[20];

	mbt_dht_immutable_target(v, vlen, target);

	struct dht_item *it = dht_item_find(d, target);
	if (!it) {
		it = dht_item_alloc(d, target);
		if (!it) return -ENOMEM;
		it->v = malloc(vlen);
		if (!it->v) { dht_item_drop(d, it); return -ENOMEM; }
		memcpy(it->v, v, vlen);
		it->vlen = vlen;
		it->mutable = 0;
		it->seq = -1;
	}
	it->stored_at = mono_ms();
	(void)done_cb; (void)arg;
	return 0;
}

int
mbt_dht_get_immutable(struct mbt_dht *d, const uint8_t target[20],
                      mbt_dht_item_cb cb, void *arg)
{
	ASSERT_RETURN(d, -EINVAL);
	ASSERT_RETURN(target, -EINVAL);
	struct dht_item *it = dht_item_find(d, target);
	if (it) {
		if (cb) cb(it->v, it->vlen, -1, NULL, arg);
		return 0;
	}
	return -ENOENT;
}

/* BEP 44 signs the bencoded salt, seq and v, with no outer dict. */
static int
dht_check_sig(struct mbt_dht *d, const uint8_t k[MBT_DHT_PUBKEY_LEN],
              const uint8_t sig[MBT_DHT_SIG_LEN], int64_t seq,
              const char *salt, size_t salt_len, const void *v, size_t vlen)
{
	uint8_t buf[1200];
	int off = 0;

	if (vlen > MBT_DHT_MAX_VALUE || salt_len > 64)
		return -EINVAL;
	if (salt && salt_len > 0) {
		off += snprintf((char *)buf + off, sizeof(buf) - off, "4:salt%zu:", salt_len);
		memcpy(buf + off, salt, salt_len);
		off += salt_len;
	}
	off += snprintf((char *)buf + off, sizeof(buf) - off, "3:seqi%llde1:v", (long long)seq);
	if ((size_t)off + vlen > sizeof(buf))
		return -EINVAL;
	memcpy(buf + off, v, vlen);
	off += vlen;
	return d->verify_cb(k, sig, buf, off, d->verify_arg) ? 0 : -EACCES;
}

/*
 * cas, if set, must match the stored seq. With no stored item it has no effect.
 * Returns -ESTALE on a cas mismatch and -EEXIST on an old seq. The same seq
 * with the same value only renews the item.
 */
static int
dht_store_mutable(struct mbt_dht *d,
                  const uint8_t k[MBT_DHT_PUBKEY_LEN],
                  const uint8_t sig[MBT_DHT_SIG_LEN],
                  int64_t seq,
                  const char *salt, size_t salt_len,
                  const void *v, size_t vlen, const int64_t *cas)
{
	if (vlen > MBT_DHT_MAX_VALUE) return -EINVAL;
	if (salt_len > 64) return -EMSGSIZE;

	uint8_t target[20];
	int rv;

	mbt_dht_mutable_target(k, salt, salt_len, target);
	if ((rv = dht_check_sig(d, k, sig, seq, salt, salt_len, v, vlen)) < 0)
		return rv;

	struct dht_item *it = dht_item_find(d, target);
	if (it) {
		if (cas && *cas != it->seq) return -ESTALE;
		if (seq < it->seq) return -EEXIST;
		if (seq == it->seq) {
			if (vlen != it->vlen || memcmp(v, it->v, vlen) != 0)
				return -EEXIST;
			it->stored_at = mono_ms();
			return 0;
		}
		free(it->v);
		it->v = NULL;
	} else {
		it = dht_item_alloc(d, target);
		if (!it) return -ENOMEM;
	}
	it->v = malloc(vlen);
	if (!it->v) { dht_item_drop(d, it); return -ENOMEM; }
	memcpy(it->v, v, vlen);
	it->vlen = vlen;
	memcpy(it->k, k, MBT_DHT_PUBKEY_LEN);
	memcpy(it->sig, sig, MBT_DHT_SIG_LEN);
	it->seq = seq;
	it->mutable = 1;
	free(it->salt);
	it->salt = NULL;
	if (salt && salt_len > 0 && (it->salt = malloc(salt_len)) != NULL)
		memcpy(it->salt, salt, salt_len);
	it->salt_len = salt_len;
	it->stored_at = mono_ms();
	return 0;
}

int
mbt_dht_put_mutable(struct mbt_dht *d,
                    const uint8_t k[MBT_DHT_PUBKEY_LEN],
                    const uint8_t sig[MBT_DHT_SIG_LEN],
                    int64_t seq,
                    const char *salt, size_t salt_len,
                    const void *v, size_t vlen,
                    mbt_dht_done_cb done_cb, void *arg)
{
	ASSERT_RETURN(d, -EINVAL);
	ASSERT_RETURN(k, -EINVAL);
	ASSERT_RETURN(sig, -EINVAL);
	ASSERT_RETURN(v, -EINVAL);
	(void)done_cb; (void)arg;
	return dht_store_mutable(d, k, sig, seq, salt, salt_len, v, vlen, NULL);
}

int
mbt_dht_get_mutable(struct mbt_dht *d,
                    const uint8_t k[MBT_DHT_PUBKEY_LEN],
                    const char *salt, size_t salt_len,
                    mbt_dht_item_cb cb, void *arg)
{
	ASSERT_RETURN(d, -EINVAL);
	ASSERT_RETURN(k, -EINVAL);
	uint8_t target[20];

	mbt_dht_mutable_target(k, salt, salt_len, target);

	struct dht_item *it = dht_item_find(d, target);
	if (it) {
		if (cb) cb(it->v, it->vlen, it->seq, it->k, arg);
		return 0;
	}
	return -ENOENT;
}
