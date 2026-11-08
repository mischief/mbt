// SPDX-License-Identifier: ISC
/* A saved routing table comes back after a restart, with the same node id. */
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "mbt/be.h"
#include "mbt/dht.h"
#include "mbt/event.h"
#include "mbt/session.h"

#define NODES 3
#define NODE_LEN 26
#define BAD_ID "d2:id3:abce"
#define BAD_NODES "d2:id20:aaaaaaaaaaaaaaaaaaaa5:nodes3:abce"

static struct mbt_ev *ev;

static void
steps(int n)
{
	for (int i = 0; i < n; i++)
		mbt_ev_step(ev, 10);
}

/* A UDP port with no one behind it. */
static uint16_t
silent_port(void)
{
	struct sockaddr_in sin = {.sin_family = AF_INET};
	socklen_t len = sizeof(sin);
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	uint16_t port;

	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert(fd >= 0 && bind(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0);
	assert(getsockname(fd, (struct sockaddr *)&sin, &len) == 0);
	port = ntohs(sin.sin_port);
	close(fd);
	return port;
}

struct found {
	int done;
	int nodes;
	int dead;              /* nodes on the silent port */
	uint16_t dead_port;
};

static void
find_cb(struct mbt_be_value *m, int err, void *arg)
{
	struct found *f = arg;
	struct mbt_be_value *r = err == 0 ? mbt_be_find(m, "r") : NULL;
	struct mbt_be_value *n = r ? mbt_be_find(r, "nodes") : NULL;

	f->done = 1;
	if (!n || n->type != BE_STRING)
		return;
	for (size_t i = 0; i + NODE_LEN <= n->string.len; i += NODE_LEN) {
		const uint8_t *p = (const uint8_t *)n->string.buf + i;

		f->nodes++;
		f->dead += (p[24] << 8 | p[25]) == f->dead_port;
	}
}

/* Ask d, from probe, for the nodes close to its own id. */
static void
ask(struct mbt_dht *probe, struct mbt_dht *d, struct found *f)
{
	struct mbt_be_value *a;

	f->done = f->nodes = f->dead = 0;
	assert(mbt_be_dict_new(&a) == 0);
	assert(mbt_be_dict_append_string(a, "id", mbt_dht_node_id(probe), 20) == 0);
	assert(mbt_be_dict_append_string(a, "target", mbt_dht_node_id(d), 20) == 0);
	assert(mbt_dht_query(probe, "127.0.0.1", mbt_dht_port(d), "find_node", a, find_cb, f) == 0);
	mbt_be_unref(a);
	for (int i = 0; i < 500 && !f->done; i++)
		mbt_ev_step(ev, 10);
	assert(f->done);
}

/* A state with one node, on port, and no reply behind it. */
static size_t
dead_state(uint8_t *buf, size_t cap, const uint8_t id[20], uint16_t port)
{
	uint8_t node[NODE_LEN] = {0x77, 0x77};
	struct mbt_bew w;
	size_t len;

	node[20] = 127;
	node[23] = 1;
	node[24] = (uint8_t)(port >> 8);
	node[25] = (uint8_t)port;
	mbt_bew_init(&w, buf, cap);
	mbt_bew_dict(&w);
	mbt_bew_key(&w, "id");
	mbt_bew_str(&w, id, 20);
	mbt_bew_key(&w, "nodes");
	mbt_bew_str(&w, node, sizeof(node));
	mbt_bew_end(&w);
	assert(mbt_bew_finish(&w, &len) == 0);
	return len;
}

int
main(void)
{
	struct mbt_dht *node[NODES], *probe, *again;
	struct mbt_dht_config cfg = {0};
	uint8_t id[20], *state, dead[128];
	size_t len, dead_len;
	int before;
	struct found f = {0};

	assert(mbt_ev_new_default(&ev) == 0);
	cfg.ev = ev;
	for (int i = 0; i < NODES; i++)
		assert(mbt_dht_new(&node[i], &cfg) == 0);
	assert(mbt_dht_new(&probe, &cfg) == 0);
	for (int round = 0; round < 2; round++) {
		for (int i = 1; i < NODES; i++)
			assert(mbt_dht_bootstrap(node[0], "127.0.0.1", mbt_dht_port(node[i])) == 0);
		steps(100);
	}

	/* Save node 0, then start it again from the state. */
	assert(mbt_dht_export(node[0], &state, &len) == 0);
	memcpy(id, mbt_dht_node_id(node[0]), 20);
	mbt_dht_free(node[0]);
	cfg.state = state;
	cfg.state_len = len;
	assert(mbt_dht_new(&again, &cfg) == 0);
	assert(memcmp(mbt_dht_node_id(again), id, 20) == 0);
	assert(mbt_dht_node_count(again) == NODES - 1);
	steps(100);
	ask(probe, again, &f);
	assert(f.nodes >= NODES - 1);
	mbt_dht_free(again);

	/* node_id wins over the id in the state. */
	cfg.node_id = (const uint8_t *)"nnnnnnnnnnnnnnnnnnnn";
	assert(mbt_dht_new(&again, &cfg) == 0);
	assert(memcmp(mbt_dht_node_id(again), "nnnnnnnnnnnnnnnnnnnn", 20) == 0);
	mbt_dht_free(again);
	cfg.node_id = NULL;

	/* A saved node that does not answer goes out in no reply. */
	f.dead_port = silent_port();
	dead_len = dead_state(dead, sizeof(dead), id, f.dead_port);
	cfg.state = dead;
	cfg.state_len = dead_len;
	assert(mbt_dht_new(&again, &cfg) == 0);
	assert(mbt_dht_node_count(again) == 1);
	steps(50);
	ask(probe, again, &f);
	assert(f.dead == 0);

	/* Import adds nodes and keeps the id. A bad state is refused. */
	before = mbt_dht_node_count(again);
	assert(mbt_dht_import(again, state, len) == 0);
	assert(memcmp(mbt_dht_node_id(again), id, 20) == 0);
	assert(mbt_dht_node_count(again) == before + NODES - 1);
	assert(mbt_dht_import(again, "junk", 4) == -EINVAL);
	assert(mbt_dht_import(again, BAD_ID, strlen(BAD_ID)) == -EINVAL);
	assert(mbt_dht_import(again, BAD_NODES, strlen(BAD_NODES)) == -EINVAL);
	mbt_dht_free(again);
	cfg.state = "le";
	cfg.state_len = 2;
	assert(mbt_dht_new(&again, &cfg) == -EINVAL);

	/* A session keeps a copy: the caller can free the state at once. */
	{
		struct mbt_session_config scfg = {.ev = ev, .disable_utp = 1, .dht_no_bootstrap = 1};
		struct mbt_session *s;
		uint8_t *copy = malloc(len);

		assert(copy);
		memcpy(copy, state, len);
		scfg.dht.state = copy;
		scfg.dht.state_len = len;
		assert(mbt_session_new(&s, &scfg) == 0);
		memset(copy, 'x', len);
		free(copy);
		mbt_session_disable_lsd(s);
		assert(mbt_session_enable_dht_local(s) == 0);
		assert(memcmp(mbt_dht_node_id(mbt_session_dht(s)), id, 20) == 0);
		assert(mbt_dht_node_count(mbt_session_dht(s)) == NODES - 1);
		mbt_session_free(s);
	}

	free(state);
	for (int i = 1; i < NODES; i++)
		mbt_dht_free(node[i]);
	mbt_dht_free(probe);
	mbt_ev_destroy(ev);
	puts("dht_state: ok");
	return 0;
}
