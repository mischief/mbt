// SPDX-License-Identifier: ISC
/*
 * mbt_dht_find_peers: foreground lookups send first, a timeout ends a
 * lookup, cancel stops the callbacks, announce with implied_port reaches
 * the nodes, and a freed node ends each find with -ECANCELED.
 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "mbt/dht.h"
#include "mbt/event.h"
#include "mbt/infohash.h"

static struct mbt_ev *ev;

struct find {
	int done;
	int err;
	int peers;
	int announced;
	uint16_t want_port;  /* a peer with this port sets found */
	int found;
	int order;           /* place among the finds that ended */
};

static int ended;

static void
on_peer(const char *addr, uint16_t port, void *arg)
{
	struct find *f = arg;

	(void)addr;
	if (f->want_port != 0 && port == f->want_port)
		f->found = 1;
}

static void
on_done(int err, int peers, int announced, void *arg)
{
	struct find *f = arg;

	f->done = 1;
	f->err = err;
	f->peers = peers;
	f->announced = announced;
	f->order = ++ended;
}

static void
step_until(const int *flag, int ms)
{
	for (int i = 0; i < ms / 10 && !*flag; i++)
		mbt_ev_step(ev, 10);
}

static struct mbt_infohash *
hash(char c)
{
	struct mbt_infohash *ih;
	char hex[41];

	memset(hex, c, 40);
	hex[40] = '\0';
	assert(mbt_infohash_new(&ih, MBT_INFOHASH_SHA1, hex) == 0);
	return ih;
}

static struct mbt_dht *
node(int node_timeout_ms)
{
	struct mbt_dht_config cfg = {.ev = ev, .node_timeout_ms = node_timeout_ms};
	struct mbt_dht *d;

	assert(mbt_dht_new(&d, &cfg) == 0);
	return d;
}

static void
join(struct mbt_dht *d, struct mbt_dht *to)
{
	assert(mbt_dht_bootstrap(d, "127.0.0.1", mbt_dht_port(to)) == 0);
	for (int i = 0; i < 300 && mbt_dht_node_count(d) == 0; i++)
		mbt_ev_step(ev, 10);
	assert(mbt_dht_node_count(d) > 0);
}

/* Background finds start first, but the foreground find ends first. */
static void
test_order(struct mbt_dht *a, struct mbt_infohash *ih)
{
	struct mbt_dht_find_opts bg = {.flags = MBT_DHT_BACKGROUND};
	struct find f[4] = {{0}};

	ended = 0;
	for (int i = 0; i < 3; i++)
		assert(mbt_dht_find_peers(a, ih, &bg, on_peer, on_done, &f[i], NULL) == 0);
	assert(mbt_dht_find_peers(a, ih, NULL, on_peer, on_done, &f[3], NULL) == 0);
	assert(!f[3].done);  /* never inside the call */
	for (int i = 0; i < 4; i++)
		step_until(&f[i].done, 3000);
	for (int i = 0; i < 4; i++)
		assert(f[i].done && f[i].err == 0);
	printf("order: fg %d, bg %d %d %d\n", f[3].order, f[0].order, f[1].order, f[2].order);
	assert(f[3].order == 1);
}

/* A slow node holds a lookup; the timeout ends it. */
static void
test_timeout(struct mbt_infohash *ih)
{
	struct mbt_dht *d = node(5000);
	struct mbt_dht_find_opts opts = {.timeout_ms = 100};
	struct find f = {0};
	int i;

	assert(mbt_dht_bootstrap(d, "127.0.0.1", 1) == 0);
	assert(mbt_dht_find_peers(d, ih, &opts, NULL, on_done, &f, NULL) == 0);
	for (i = 0; i < 300 && !f.done; i++)
		mbt_ev_step(ev, 10);
	assert(f.done && f.err == -ETIMEDOUT && i < 100);
	mbt_dht_free(d);
}

/* After cancel, no callback runs, and the node counts no lookup. */
static void
test_cancel(struct mbt_dht *a, struct mbt_infohash *ih)
{
	struct mbt_dht_find *h;
	struct find f = {0};

	assert(mbt_dht_find_peers(a, ih, NULL, on_peer, on_done, &f, &h) == 0);
	assert(mbt_dht_lookup_count(a) == 1);
	mbt_dht_find_cancel(h);
	assert(mbt_dht_lookup_count(a) == 0);
	for (int i = 0; i < 50; i++)
		mbt_ev_step(ev, 10);
	assert(!f.done);
}

/* With implied_port, the nodes take the UDP port of a. */
static void
test_announce(struct mbt_dht *a, struct mbt_dht *c, struct mbt_infohash *ih)
{
	struct mbt_dht_find_opts opts = {.flags = MBT_DHT_ANNOUNCE | MBT_DHT_IMPLIED_PORT};
	struct find f = {0}, g = {.want_port = mbt_dht_port(a)};

	assert(mbt_dht_find_peers(a, ih, &opts, NULL, on_done, &f, NULL) == 0);
	step_until(&f.done, 3000);
	assert(f.done && f.err == 0 && f.announced >= 1);
	assert(mbt_dht_find_peers(c, ih, NULL, on_peer, on_done, &g, NULL) == 0);
	step_until(&g.done, 3000);
	assert(g.done && g.found && g.peers >= 1);
	opts.flags = MBT_DHT_ANNOUNCE;
	assert(mbt_dht_find_peers(a, ih, &opts, NULL, on_done, &f, NULL) == -EINVAL);
}

/* A freed node ends each find with -ECANCELED. */
static void
test_free(struct mbt_infohash *ih)
{
	struct mbt_dht *d = node(5000);
	struct find f = {0};

	assert(mbt_dht_bootstrap(d, "127.0.0.1", 1) == 0);
	assert(mbt_dht_find_peers(d, ih, NULL, NULL, on_done, &f, NULL) == 0);
	mbt_ev_step(ev, 10);
	mbt_dht_free(d);
	assert(f.done && f.err == -ECANCELED);
}

int
main(void)
{
	struct mbt_infohash *one = hash('1'), *two = hash('2');
	struct mbt_dht *a, *b, *c;

	assert(mbt_ev_new_default(&ev) == 0);
	a = node(0);
	b = node(0);
	c = node(0);
	join(a, b);
	join(c, b);

	test_order(a, one);
	test_timeout(one);
	test_cancel(a, one);
	test_announce(a, c, two);
	test_free(one);

	mbt_infohash_unref(one);
	mbt_infohash_unref(two);
	mbt_dht_free(a);
	mbt_dht_free(b);
	mbt_dht_free(c);
	mbt_ev_destroy(ev);
	printf("PASS\n");
	return 0;
}
