// SPDX-License-Identifier: ISC
/* A node tells an asker only about nodes and peers that the asker can reach. */
#include <arpa/inet.h>
#include <assert.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

#include "mbt/be.h"
#include "mbt/dht.h"
#include "mbt/event.h"

#define STEPS 500                /* 5 seconds at 10 ms */
#define NODE_LEN 26
#define PEER_PORT 7777

static struct mbt_ev *ev;
static struct mbt_dht *node, *probe;
static const uint8_t ih[20] = {0x5c, 0x09, 0xe5};

struct reply {
	int done;
	int loopback_nodes, nodes;   /* in "nodes" */
	int loopback_peers, peers;   /* in "values" */
};

/* The token from the last reply that had one. */
static uint8_t token[64];
static size_t token_len;

static void
reply_cb(struct mbt_be_value *m, int err, void *arg)
{
	struct reply *r = arg;
	struct mbt_be_value *body = err == 0 ? mbt_be_find(m, "r") : NULL;
	struct mbt_be_value *nodes = body ? mbt_be_find(body, "nodes") : NULL;
	struct mbt_be_value *values = body ? mbt_be_find(body, "values") : NULL;
	struct mbt_be_value *tok = body ? mbt_be_find(body, "token") : NULL;
	struct mbt_be_value *v;

	assert(body);
	r->done = 1;
	if (nodes && nodes->type == BE_STRING)
		for (size_t i = 0; i + NODE_LEN <= nodes->string.len; i += NODE_LEN) {
			r->nodes++;
			r->loopback_nodes += ((const uint8_t *)nodes->string.buf)[i + 20] == 127;
		}
	if (values && values->type == BE_LIST)
		TAILQ_FOREACH(v, &values->listhead, next) {
			r->peers++;
			r->loopback_peers += ((const uint8_t *)v->string.buf)[0] == 127;
		}
	if (tok && tok->type == BE_STRING && tok->string.len <= sizeof(token)) {
		memcpy(token, tok->string.buf, tok->string.len);
		token_len = tok->string.len;
	}
}

/* Send q to node at addr, and wait for the reply. */
static void
ask(const char *addr, const char *q, struct reply *r, int announce)
{
	uint8_t id[20];
	struct mbt_be_value *a;

	memcpy(id, mbt_dht_node_id(probe), 20);
	memset(r, 0, sizeof(*r));
	assert(mbt_be_dict_new(&a) == 0);
	assert(mbt_be_dict_append_string(a, "id", id, 20) == 0);
	assert(mbt_be_dict_append_string(a, "info_hash", ih, 20) == 0);
	assert(mbt_be_dict_append_string(a, "target", ih, 20) == 0);
	if (announce) {
		assert(mbt_be_dict_append_number(a, "port", PEER_PORT) == 0);
		assert(mbt_be_dict_append_string(a, "token", token, token_len) == 0);
	}
	assert(mbt_dht_query(probe, addr, mbt_dht_port(node), q, a, reply_cb, r) == 0);
	mbt_be_unref(a);
	for (int i = 0; i < STEPS && !r->done; i++)
		mbt_ev_step(ev, 10);
	assert(r->done);
}

/* An IPv4 address of this host that is not loopback, or 0. */
static int
lan_addr(char *buf, size_t len)
{
	struct ifaddrs *ifa, *i;
	int found = 0;

	if (getifaddrs(&ifa) < 0)
		return 0;
	for (i = ifa; i && !found; i = i->ifa_next) {
		const struct sockaddr_in *sin = (const struct sockaddr_in *)i->ifa_addr;

		if (!sin || sin->sin_family != AF_INET ||
		    ((const uint8_t *)&sin->sin_addr)[0] == 127)
			continue;
		found = inet_ntop(AF_INET, &sin->sin_addr, buf, (socklen_t)len) != NULL;
	}
	freeifaddrs(ifa);
	return found;
}

int
main(void)
{
	struct mbt_dht *local;
	struct reply r = {0};
	char lan[INET_ADDRSTRLEN];

	if (!lan_addr(lan, sizeof(lan))) {
		puts("dht_scope: skip, no address but loopback");
		return 77;
	}
	assert(mbt_ev_new_default(&ev) == 0);
	assert(mbt_dht_new(&node, &(struct mbt_dht_config){.ev = ev}) == 0);
	assert(mbt_dht_new(&probe, &(struct mbt_dht_config){.ev = ev}) == 0);
	assert(mbt_dht_new(&local, &(struct mbt_dht_config){.ev = ev}) == 0);

	/* The node learns a node on loopback, and one that answered it. */
	assert(mbt_dht_bootstrap(node, "127.0.0.1", mbt_dht_port(local)) == 0);
	for (int i = 0; i < 100; i++)
		mbt_ev_step(ev, 10);

	/* A peer on loopback announces. */
	ask("127.0.0.1", "get_peers", &r, 0);
	assert(token_len > 0);
	ask("127.0.0.1", "announce_peer", &r, 1);

	/* A loopback asker gets it all. */
	ask("127.0.0.1", "find_node", &r, 0);
	assert(r.loopback_nodes > 0);
	ask("127.0.0.1", "get_peers", &r, 0);
	assert(r.peers == 1 && r.loopback_peers == 1);

	/* An asker on the LAN gets no loopback node or peer. */
	ask(lan, "find_node", &r, 0);
	assert(r.loopback_nodes == 0);
	ask(lan, "get_peers", &r, 0);
	assert(r.loopback_peers == 0);

	mbt_dht_free(local);
	mbt_dht_free(probe);
	mbt_dht_free(node);
	mbt_ev_destroy(ev);
	printf("dht_scope: ok, lan %s\n", lan);
	return 0;
}
