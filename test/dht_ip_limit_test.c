// SPDX-License-Identifier: ISC
/*
 * One IP that answers on many ports cannot trap a lookup. Its nodes point
 * only at each other and sit closest to the target. With the IP limit, the
 * lookup still reaches the nodes on other IPs and finds the peer.
 */
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "mbt/be.h"
#include "mbt/dht.h"
#include "mbt/event.h"
#include "mbt/infohash.h"

#define TARGET "ffffffffffffffffffffffffffffffffffffffff"
#define NUM_BAD 12  /* nodes on 127.0.0.1, more than a bucket holds */
#define NUM_GOOD 3  /* a chain on 127.0.0.2 and up; the last has the peer */
#define NUM_FAKE (NUM_BAD + NUM_GOOD)
#define WAIT_STEPS 1000 /* at 10 ms a step */

struct fake {
	int fd;
	struct mbt_ev_io *io;
	uint8_t id[20];
	struct sockaddr_in sin;
	struct fake *refer; /* nodes this one gives in a reply */
	int nrefer;
	int has_peer;
	int queries;
};

static struct mbt_ev *ev;
static struct fake fakes[NUM_FAKE];
static int peers, done;

/* Answer each query with our id, the referred nodes and, for the holder, a peer. */
static void
fake_cb(struct mbt_ev_io *io, int fd, uint32_t events, void *v)
{
	static const uint8_t peer[6] = {10, 1, 2, 3, 0x11, 0x5c};
	struct fake *f = v;
	struct sockaddr_storage from;
	socklen_t flen = sizeof(from);
	struct mbt_be_value *msg = NULL, *t;
	uint8_t in[1500], out[1500];
	size_t o;
	ssize_t n;

	(void)io;
	(void)events;
	n = recvfrom(fd, in, sizeof(in), 0, (struct sockaddr *)&from, &flen);
	if (n <= 0 || mbt_be_value_parse(in, (size_t)n, &msg) < 0)
		return;
	t = mbt_be_find(msg, "t");
	if (!t || !mbt_be_find(msg, "q") || t->string.len > 16) {
		mbt_be_unref(msg);
		return;
	}
	f->queries++;
	o = (size_t)snprintf((char *)out, sizeof(out), "d1:rd2:id20:");
	memcpy(out + o, f->id, 20);
	o += 20;
	o += (size_t)snprintf((char *)out + o, sizeof(out) - o, "5:nodes%d:", f->nrefer * 26);
	for (int i = 0; i < f->nrefer; i++) {
		memcpy(out + o, f->refer[i].id, 20);
		memcpy(out + o + 20, &f->refer[i].sin.sin_addr, 4);
		memcpy(out + o + 24, &f->refer[i].sin.sin_port, 2);
		o += 26;
	}
	o += (size_t)snprintf((char *)out + o, sizeof(out) - o, "5:token2:tk");
	if (f->has_peer) {
		o += (size_t)snprintf((char *)out + o, sizeof(out) - o, "6:valuesl6:");
		memcpy(out + o, peer, 6);
		o += 6;
		out[o++] = 'e';
	}
	o += (size_t)snprintf((char *)out + o, sizeof(out) - o, "e1:t%zu:", t->string.len);
	memcpy(out + o, t->string.buf, t->string.len);
	o += t->string.len;
	o += (size_t)snprintf((char *)out + o, sizeof(out) - o, "1:y1:re");
	(void)sendto(fd, out, o, 0, (struct sockaddr *)&from, flen);
	mbt_be_unref(msg);
}

/* Bind a fake node to ip. Returns 0 when the host does not have ip. */
static int
fake_open(struct fake *f, const char *ip, uint8_t first, uint8_t last)
{
	socklen_t len = sizeof(f->sin);

	memset(f, 0, sizeof(*f));
	memset(f->id, first, 19);
	f->id[19] = last;
	f->sin.sin_family = AF_INET;
	assert(inet_pton(AF_INET, ip, &f->sin.sin_addr) == 1);
	f->fd = socket(AF_INET, SOCK_DGRAM, 0);
	assert(f->fd >= 0);
	if (bind(f->fd, (struct sockaddr *)&f->sin, sizeof(f->sin)) < 0) {
		close(f->fd);
		return 0;
	}
	assert(getsockname(f->fd, (struct sockaddr *)&f->sin, &len) == 0);
	assert(mbt_ev_io_new(ev, &f->io, f->fd, MBT_EV_READ, fake_cb, f) == 0);
	return 1;
}

static void
on_peer(const char *addr, uint16_t port, void *arg)
{
	(void)arg;
	assert(strcmp(addr, "10.1.2.3") == 0 && port == 0x115c);
	peers++;
}

static void
on_done(void *arg)
{
	(void)arg;
	done = 1;
}

static void
bootstrap(struct mbt_dht *d, struct fake *f, const char *ip)
{
	assert(mbt_dht_bootstrap(d, ip, ntohs(f->sin.sin_port)) == 0);
	for (int i = 0; i < WAIT_STEPS && f->queries == 0; i++)
		mbt_ev_step(ev, 10);
	assert(f->queries > 0);
	for (int i = 0; i < 5; i++)
		mbt_ev_step(ev, 10);
}

/* Peers that a lookup finds, or -1 when the host has only 127.0.0.1. */
static int
run(int ip_limit, int *table)
{
	static const uint8_t self[20] = {[19] = 1};
	struct fake *bad = fakes, *good = fakes + NUM_BAD;
	struct mbt_infohash *ih;
	struct mbt_dht *d;
	int opened = 0;

	/* The bad nodes are the closest to the target. The good ones are
	 * in the other half of the id space, so no bad node pushes them out.
	 */
	for (int i = 0; i < NUM_BAD; i++) {
		assert(fake_open(&bad[i], "127.0.0.1", 0xff, (uint8_t)i));
		opened++;
		bad[i].refer = bad;
		bad[i].nrefer = NUM_BAD;
	}
	for (int i = 0; i < NUM_GOOD; i++) {
		char ip[16];

		snprintf(ip, sizeof(ip), "127.0.0.%d", i + 2);
		if (!fake_open(&good[i], ip, (uint8_t)(0x40 + 0x10 * i), 0))
			break;
		opened++;
		if (i + 1 < NUM_GOOD) {
			good[i].refer = &good[i + 1];
			good[i].nrefer = 1;
		}
	}
	good[NUM_GOOD - 1].has_peer = 1;
	peers = -1;
	if (opened == NUM_FAKE) {
		assert(mbt_dht_new(&d, &(struct mbt_dht_config){.ev = ev, .node_id = self,
		                   .node_timeout_ms = 200, .ip_limit = ip_limit}) == 0);
		bootstrap(d, &good[0], "127.0.0.2");
		bootstrap(d, &bad[0], "127.0.0.1");
		*table = mbt_dht_node_count(d);

		peers = 0;
		done = 0;
		assert(mbt_infohash_new(&ih, MBT_INFOHASH_SHA1, TARGET) == 0);
		assert(mbt_dht_get_peers(d, ih, on_peer, on_done, NULL) == 0);
		for (int i = 0; i < WAIT_STEPS && !done; i++)
			mbt_ev_step(ev, 10);
		assert(done);
		mbt_infohash_unref(ih);
		mbt_dht_free(d);
	}
	for (int i = 0; i < opened; i++) {
		mbt_ev_io_free(fakes[i].io);
		close(fakes[i].fd);
	}
	return peers;
}

int
main(void)
{
	int found, table = 0;

	assert(mbt_ev_new_default(&ev) == 0);
	/* Without the limit the bad nodes fill a bucket and trap the lookup. */
	found = run(MBT_DHT_IP_LIMIT_OFF, &table);
	if (found < 0) {
		puts("dht_ip_limit: skip, no 127.0.0.2");
		mbt_ev_destroy(ev);
		return 77;
	}
	assert(found == 0);
	assert(table > 8);

	/* With it, the table has one node for each IP it heard of. */
	found = run(MBT_DHT_IP_LIMIT_STRICT, &table);
	assert(found == 1);
	assert(table == 3);

	mbt_ev_destroy(ev);
	puts("dht_ip_limit: ok");
	return 0;
}
