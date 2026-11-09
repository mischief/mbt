// SPDX-License-Identifier: ISC
/*
 * mbt_dht_announce uses the tokens of a get_peers lookup after other lookups
 * reuse its slot. With no tokens, it does a get_peers lookup first.
 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "mbt/dht.h"
#include "mbt/event.h"
#include "mbt/infohash.h"

#define ANNOUNCED_PORT 7777

static struct mbt_ev *ev;

struct search {
	int done;
	int found;
};

static void
search_done(void *arg)
{
	((struct search *)arg)->done = 1;
}

static void
on_peer(const char *addr, uint16_t port, void *arg)
{
	(void)addr;
	if (port == ANNOUNCED_PORT)
		((struct search *)arg)->found = 1;
}

static void
step_until(const int *flag)
{
	for (int i = 0; i < 500 && !*flag; i++)
		mbt_ev_step(ev, 10);
	assert(*flag);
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

/* Returns 1 if the search finds ANNOUNCED_PORT. */
static int
get_peers(struct mbt_dht *d, struct mbt_infohash *ih)
{
	struct search sr = {0};

	assert(mbt_dht_get_peers(d, ih, on_peer, search_done, &sr) == 0);
	step_until(&sr.done);
	return sr.found;
}

int
main(void)
{
	struct mbt_dht *a, *b, *c;
	struct mbt_infohash *one = hash('1'), *two = hash('2'), *three = hash('3');
	struct mbt_infohash *four = hash('4');
	int found;

	assert(mbt_ev_new_default(&ev) == 0);
	/* One lookup slot: each lookup reuses the slot of the one before. */
	struct mbt_dht_config ca = {.ev = ev, .max_lookups = 1};
	struct mbt_dht_config cb = {.ev = ev};
	assert(mbt_dht_new(&a, &ca) == 0);
	assert(mbt_dht_new(&b, &cb) == 0);
	assert(mbt_dht_new(&c, &cb) == 0);
	assert(mbt_dht_bootstrap(a, "127.0.0.1", mbt_dht_port(b)) == 0);
	assert(mbt_dht_bootstrap(c, "127.0.0.1", mbt_dht_port(b)) == 0);
	for (int i = 0; i < 500 && (mbt_dht_node_count(a) == 0 || mbt_dht_node_count(c) == 0); i++)
		mbt_ev_step(ev, 10);

	get_peers(a, one);
	get_peers(a, two);
	assert(mbt_dht_announce(a, one, ANNOUNCED_PORT) > 0);
	found = get_peers(c, one);
	printf("announce after slot reuse: %s\n", found ? "ok" : "lost");
	assert(found);

	assert(mbt_dht_announce(a, three, ANNOUNCED_PORT) == 0);
	assert(mbt_dht_announce(a, four, ANNOUNCED_PORT) == -EBUSY);
	for (int i = 0; i < 300 && mbt_dht_lookup_count(a) > 0; i++)
		mbt_ev_step(ev, 10);
	found = get_peers(c, three);
	printf("announce with no tokens: %s\n", found ? "ok" : "lost");
	assert(found);

	mbt_infohash_unref(one);
	mbt_infohash_unref(two);
	mbt_infohash_unref(three);
	mbt_infohash_unref(four);
	mbt_dht_free(a);
	mbt_dht_free(b);
	mbt_dht_free(c);
	mbt_ev_destroy(ev);
	printf("PASS\n");
	return 0;
}
