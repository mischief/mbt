// SPDX-License-Identifier: ISC
/* BEP 44 items go out to other nodes and come back from a search. */
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "mbt/dht.h"
#include "mbt/ed25519.h"
#include "mbt/event.h"
#include "mbt/hex.h"

#define NODES 6
#define WAIT_STEPS 2000          /* 20 seconds at 10 ms */
#define NODE_TIMEOUT_MS 200     /* a freed node holds a search this long */
#define DHT_LOOKUPS 12           /* above the default of 8 */
#define STALE_ID "ssssssssssssssssssss"

static struct mbt_ev *ev;
static struct mbt_dht *node[NODES];

struct result {
	int done, err, n, found;
	int64_t seq;
	char v[64];
};

static void
found_cb(const struct mbt_dht_item *it, void *arg)
{
	struct result *r = arg;

	assert(it->vlen < sizeof(r->v));
	memcpy(r->v, it->v, it->vlen);
	r->v[it->vlen] = '\0';
	r->seq = it->seq;
	r->found++;
}

static void
done_cb(int err, int n, void *arg)
{
	struct result *r = arg;

	assert(!r->done);
	r->done = 1;
	r->err = err;
	r->n = n;
}

static int
accept_all(const uint8_t k[MBT_DHT_PUBKEY_LEN], const uint8_t sig[MBT_DHT_SIG_LEN],
           const void *buf, size_t len, void *arg)
{
	return 1;
}

static int
reject_all(const uint8_t k[MBT_DHT_PUBKEY_LEN], const uint8_t sig[MBT_DHT_SIG_LEN],
           const void *buf, size_t len, void *arg)
{
	return 0;
}

/* Each node knows at least n others. */
static int
all_know(int n)
{
	for (int i = 0; i < NODES; i++)
		if (mbt_dht_node_count(node[i]) < n)
			return 0;
	return 1;
}

struct has_id {
	const uint8_t *id;
	int found;
};

static void
has_id_cb(const uint8_t id[20], const char *addr, uint16_t port, void *arg)
{
	struct has_id *h = arg;

	(void)addr; (void)port;
	h->found |= memcmp(id, h->id, 20) == 0;
}

/* Each node has id in its routing table. */
static int
all_have(const uint8_t *id)
{
	for (int i = 0; i < NODES; i++) {
		struct has_id h = {.id = id};

		mbt_dht_foreach_node(node[i], has_id_cb, &h);
		if (!h.found)
			return 0;
	}
	return 1;
}

/* Returns the 10 ms steps it took. */
static int
wait_done(struct result *r)
{
	int i;

	for (i = 0; i < WAIT_STEPS && !r->done; i++)
		mbt_ev_step(ev, 10);
	assert(r->done);
	return i;
}

/* The BEP 44 payload: bencoded salt, seq and v, with no outer dict. */
static void
sign(uint8_t sig[64], const uint8_t seed[32], const char *salt, int64_t seq, const char *v)
{
	char buf[256];
	int n;

	n = snprintf(buf, sizeof(buf), "4:salt%zu:%s3:seqi%llde1:v%s", strlen(salt), salt,
	             (long long)seq, v);
	mbt_ed25519_sign(sig, seed, buf, (size_t)n);
}

static void
publish(int at, const uint8_t seed[32], const uint8_t k[32], int64_t seq, const char *v)
{
	struct result r = {0};
	uint8_t sig[64];

	sign(sig, seed, "feed", seq, v);
	assert(mbt_dht_publish_mutable(node[at], k, sig, seq, "feed", 4, v, strlen(v),
	                               done_cb, &r) == 0);
	wait_done(&r);
	assert(r.err == 0 && r.n >= 1);
}

/* Whether a search sends seq in its get. seq -1 is a plain search. */
static int
get_has_seq(const uint8_t k[32], int64_t seq)
{
	struct sockaddr_in sin = {.sin_family = AF_INET};
	socklen_t slen = sizeof(sin);
	struct mbt_dht_config cfg = {.ev = ev};
	struct result r = {0};
	struct mbt_dht *d;
	uint8_t buf[2048];
	ssize_t n = -1;
	int fd = socket(AF_INET, SOCK_DGRAM, 0), rv;

	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert(fd >= 0 && bind(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0);
	assert(getsockname(fd, (struct sockaddr *)&sin, &slen) == 0);
	assert(mbt_dht_new(&d, &cfg) == 0);
	assert(mbt_dht_bootstrap(d, "127.0.0.1", ntohs(sin.sin_port)) == 0);
	if (seq >= 0)
		rv = mbt_dht_search_mutable_newer(d, k, "feed", 4, seq, found_cb, done_cb, &r);
	else
		rv = mbt_dht_search_mutable(d, k, "feed", 4, found_cb, done_cb, &r);
	assert(rv == 0);
	/* Skip the find_node of the bootstrap. */
	for (int i = 0; i < 100; i++) {
		mbt_ev_step(ev, 10);
		while ((n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT)) > 0)
			if (memmem(buf, n, "1:q3:get", 8))
				goto got;
	}
	assert(!"no get");
got:
	mbt_dht_free(d);
	close(fd);
	if (seq < 0)
		return memmem(buf, n, "3:seq", 5) != NULL;
	char want[32];
	int wlen = snprintf(want, sizeof(want), "3:seqi%llde", (long long)seq);

	return memmem(buf, n, want, wlen) != NULL;
}

/* Items found from a node that sends seq 1 to each get, as an old node can. */
static int
stale_found(const uint8_t seed[32], const uint8_t k[32], int64_t seq)
{
	struct sockaddr_in sin = {.sin_family = AF_INET}, from;
	socklen_t slen = sizeof(sin), flen;
	struct mbt_dht_config cfg = {.ev = ev};
	struct result r = {0};
	struct mbt_dht *d;
	uint8_t buf[2048], sig[64], out[512];
	int fd = socket(AF_INET, SOCK_DGRAM, 0), rv;

	sign(sig, seed, "feed", 1, "5:first");
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert(fd >= 0 && bind(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0);
	assert(getsockname(fd, (struct sockaddr *)&sin, &slen) == 0);
	assert(mbt_dht_new(&d, &cfg) == 0);
	assert(mbt_dht_bootstrap(d, "127.0.0.1", ntohs(sin.sin_port)) == 0);
	if (seq >= 0)
		rv = mbt_dht_search_mutable_newer(d, k, "feed", 4, seq, found_cb, done_cb, &r);
	else
		rv = mbt_dht_search_mutable(d, k, "feed", 4, found_cb, done_cb, &r);
	assert(rv == 0);
	for (int i = 0; i < 300 && !r.done; i++) {
		ssize_t n;

		mbt_ev_step(ev, 10);
		flen = sizeof(from);
		while ((n = recvfrom(fd, buf, sizeof(buf), MSG_DONTWAIT, (struct sockaddr *)&from,
		                     &flen)) > 0) {
			uint8_t *t = memmem(buf, n, "1:t4:", 5);
			size_t o = 0;

			if (!memmem(buf, n, "1:q3:get", 8) || !t || t + 9 > buf + n)
				continue;
			o += snprintf((char *)out, sizeof(out), "d1:rd2:id20:%.20s1:k32:", STALE_ID);
			memcpy(out + o, k, 32), o += 32;
			o += snprintf((char *)out + o, sizeof(out) - o, "3:seqi1e3:sig64:");
			memcpy(out + o, sig, 64), o += 64;
			o += snprintf((char *)out + o, sizeof(out) - o, "5:token4:tttt1:v5:firste1:t4:");
			memcpy(out + o, t + 5, 4), o += 4;
			o += snprintf((char *)out + o, sizeof(out) - o, "1:y1:re");
			assert(sendto(fd, out, o, 0, (struct sockaddr *)&from, flen) == (ssize_t)o);
		}
	}
	assert(r.done);
	mbt_dht_free(d);
	close(fd);
	return r.found;
}

int
main(void)
{
	uint8_t seed[32], k[32], sig[64], target[20];
	struct result r = {0};

	assert(mbt_ev_new_default(&ev) == 0);
	for (int i = 0; i < NODES; i++) {
		struct mbt_dht_config cfg = {.ev = ev, .node_timeout_ms = NODE_TIMEOUT_MS};

		assert(mbt_dht_new(&node[i], &cfg) == 0);
	}
	for (int round = 0; round < 3; round++) {
		for (int i = 0; i < NODES; i++)
			assert(mbt_dht_bootstrap(node[i], "127.0.0.1",
			                         mbt_dht_port(node[(i + 1) % NODES])) == 0);
		for (int i = 0; i < 100 && !all_know(2); i++)
			mbt_ev_step(ev, 10);
	}
	assert(all_know(2));

	assert(mbt_hex_decode(seed, 32, "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60") >= 0);
	mbt_ed25519_public_key(k, seed);

	/* One node publishes, and a search from another node finds it. */
	publish(1, seed, k, 1, "5:first");
	assert(mbt_dht_search_mutable(node[NODES - 1], k, "feed", 4, found_cb, done_cb, &r) == 0);
	wait_done(&r);
	assert(r.err == 0 && r.n == 1 && r.seq == 1 && strcmp(r.v, "5:first") == 0);

	/* A node with no key publishes a newer signed item again. */
	publish(2, seed, k, 2, "6:second");
	memset(&r, 0, sizeof(r));
	assert(mbt_dht_search_mutable(node[4], k, "feed", 4, found_cb, done_cb, &r) == 0);
	wait_done(&r);
	assert(r.err == 0 && r.seq == 2 && strcmp(r.v, "6:second") == 0);

	/* A search above a seq skips items at or below it. */
	memset(&r, 0, sizeof(r));
	assert(mbt_dht_search_mutable_newer(node[4], k, "feed", 4, 2, found_cb, done_cb, &r) == 0);
	wait_done(&r);
	assert(r.err == 0 && r.n == 0 && r.found == 0);
	memset(&r, 0, sizeof(r));
	assert(mbt_dht_search_mutable_newer(node[4], k, "feed", 4, 1, found_cb, done_cb, &r) == 0);
	wait_done(&r);
	assert(r.err == 0 && r.n == 1 && r.seq == 2 && strcmp(r.v, "6:second") == 0);
	assert(mbt_dht_search_mutable_newer(node[4], k, "feed", 4, -1, found_cb, done_cb,
	                                    &r) == -EINVAL);
	assert(get_has_seq(k, 5) == 1);
	assert(get_has_seq(k, -1) == 0);
	assert(stale_found(seed, k, -1) == 1);
	assert(stale_found(seed, k, 1) == 0);

	/* A node that stores anything serves a forged, newer item. Search skips it. */
	{
		struct mbt_dht_config cfg = {.ev = ev, .verify = accept_all};
		struct mbt_dht *liar;

		assert(mbt_dht_new(&liar, &cfg) == 0);
		memset(sig, 7, sizeof(sig));
		assert(mbt_dht_put_mutable(liar, k, sig, 99, "feed", 4, "4:fake", 6,
		                           NULL, NULL) == 0);
		for (int i = 0; i < NODES; i++)
			assert(mbt_dht_bootstrap(liar, "127.0.0.1", mbt_dht_port(node[i])) == 0);
		for (int i = 0; i < 300 && !all_have(mbt_dht_node_id(liar)); i++)
			mbt_ev_step(ev, 10);
		memset(&r, 0, sizeof(r));
		assert(mbt_dht_search_mutable(node[4], k, "feed", 4, found_cb, done_cb, &r) == 0);
		wait_done(&r);
		assert(r.err == 0 && r.seq == 2 && strcmp(r.v, "6:second") == 0);
		mbt_dht_free(liar);
	}

	/* The wrong salt is another target. */
	memset(&r, 0, sizeof(r));
	assert(mbt_dht_search_mutable(node[4], k, "other", 5, found_cb, done_cb, &r) == 0);
	wait_done(&r);
	assert(r.err == 0 && r.n == 0 && r.found == 0);

	/* A bad signature goes nowhere. */
	sign(sig, seed, "feed", 3, "5:third");
	sig[0] ^= 1;
	assert(mbt_dht_publish_mutable(node[2], k, sig, 3, "feed", 4, "5:third", 7,
	                               done_cb, &r) == -EACCES);

	/* Immutable items, by the hash of the bencoded value. */
	memset(&r, 0, sizeof(r));
	assert(mbt_dht_publish_immutable(node[0], "4:head", 6, done_cb, &r) == 0);
	wait_done(&r);
	assert(r.err == 0 && r.n >= 1);
	mbt_dht_immutable_target("4:head", 6, target);
	memset(&r, 0, sizeof(r));
	assert(mbt_dht_search_immutable(node[3], target, found_cb, done_cb, &r) == 0);
	wait_done(&r);
	assert(r.err == 0 && r.n == 1 && r.seq == -1 && strcmp(r.v, "4:head") == 0);

	/* An error reply ends the wait for that node: no 2 s silent timeout. */
	{
		struct mbt_dht_config cfg = {.ev = ev, .verify = reject_all};
		struct mbt_dht *pub, *refuser;

		assert(mbt_dht_new(&pub, &(struct mbt_dht_config){.ev = ev}) == 0);
		assert(mbt_dht_new(&refuser, &cfg) == 0);
		assert(mbt_dht_bootstrap(pub, "127.0.0.1", mbt_dht_port(refuser)) == 0);
		assert(mbt_dht_bootstrap(refuser, "127.0.0.1", mbt_dht_port(pub)) == 0);
		for (int i = 0; i < 100 && (mbt_dht_node_count(pub) == 0 ||
		                             mbt_dht_node_count(refuser) == 0); i++)
			mbt_ev_step(ev, 10);
		sign(sig, seed, "feed", 2, "6:second");
		memset(&r, 0, sizeof(r));
		assert(mbt_dht_publish_mutable(pub, k, sig, 2, "feed", 4, "6:second", 8,
		                               done_cb, &r) == 0);
		assert(wait_done(&r) < 100);
		assert(r.err == 0 && r.n == 0);
		mbt_dht_free(refuser);
		mbt_dht_free(pub);
	}

	/* max_lookups sets the slots: 1 to 256, and EBUSY past them. */
	{
		struct mbt_dht_config cfg = {.ev = ev, .max_lookups = DHT_LOOKUPS};
		struct result slot[DHT_LOOKUPS + 1];
		struct mbt_dht *d;

		cfg.max_lookups = 257;
		assert(mbt_dht_new(&d, &cfg) == -EINVAL);
		cfg.max_lookups = DHT_LOOKUPS;
		assert(mbt_dht_new(&d, &cfg) == 0);
		/* A silent node keeps each search open. */
		assert(mbt_dht_bootstrap(d, "127.0.0.1", 1) == 0);
		memset(slot, 0, sizeof(slot));
		for (int i = 0; i < DHT_LOOKUPS; i++)
			assert(mbt_dht_search_mutable(d, k, "feed", 4, found_cb, done_cb,
			                              &slot[i]) == 0);
		assert(mbt_dht_search_mutable(d, k, "feed", 4, found_cb, done_cb,
		                              &slot[DHT_LOOKUPS]) == -EBUSY);
		mbt_dht_free(d);
		for (int i = 0; i < DHT_LOOKUPS; i++)
			assert(slot[i].done && slot[i].err == -ECANCELED);
		assert(!slot[DHT_LOOKUPS].done);
	}

	/* A freed node ends its searches and publishes with -ECANCELED. */
	{
		struct result a = {0}, b = {0};

		assert(mbt_dht_search_mutable(node[3], k, "feed", 4, found_cb, done_cb, &a) == 0);
		sign(sig, seed, "feed", 2, "6:second");
		assert(mbt_dht_publish_mutable(node[3], k, sig, 2, "feed", 4, "6:second", 8,
		                               done_cb, &b) == 0);
		mbt_dht_free(node[3]);
		node[3] = NULL;
		assert(a.done && a.err == -ECANCELED);
		assert(b.done && b.err == -ECANCELED);
	}

	for (int i = 0; i < NODES; i++)
		mbt_dht_free(node[i]);
	mbt_ev_destroy(ev);
	puts("dht_items: ok");
	return 0;
}
