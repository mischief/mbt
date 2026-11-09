// SPDX-License-Identifier: ISC
/*
 * Dials to our public address. Without hairpin NAT, one failed dial stops
 * the others. With it, a dial that connects keeps them all. A dial to our
 * mapped port there is a dial to us.
 */
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/session.h"
#include "mbt/storage.h"
#include "test_util.h"

#define HEX "1234567890abcdef1234567890abcdef12345678"

static struct mbt_ev *ev;
static struct mbt_storage_memory *mem;
static struct mbt_infohash *ih;

/* A TCP socket on loopback; listening, or closed so a dial gets refused. */
static uint16_t
port_on(int *fd, int listening)
{
	struct sockaddr_in sa = {.sin_family = AF_INET};
	socklen_t len = sizeof(sa);

	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert((*fd = socket(AF_INET, SOCK_STREAM, 0)) >= 0);
	assert(bind(*fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
	assert(getsockname(*fd, (struct sockaddr *)&sa, &len) == 0);
	if (listening) {
		assert(listen(*fd, 4) == 0);
	} else {
		close(*fd);
		*fd = -1;
	}
	return ntohs(sa.sin_port);
}

static struct mbt_session *
new_session(void)
{
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1, .dht_no_bootstrap = 1,
	    .default_storage = mbt_storage_memory_storage(mem)};
	struct mbt_session *s;

	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_dht(s);
	mbt_session_disable_lsd(s);
	assert(mbt_session_add_infohash(s, ih, NULL, NULL) == 0);
	assert(mbt_session_set_external_addr(s, "127.0.0.1", 0) == 0);
	return s;
}

static struct mbt_session_stats
stats(struct mbt_session *s)
{
	struct mbt_session_stats st;

	mbt_session_stats(s, &st);
	return st;
}

/* Step until no dial is pending. */
static void
settle(struct mbt_session *s)
{
	for (int i = 0; i < 300 && stats(s).connections > 0; i++)
		mbt_ev_step(ev, 10);
}

static void
dial(struct mbt_session *s, uint16_t port)
{
	assert(mbt_session_add_peer(s, ih, "127.0.0.1", port, MBT_SOURCE_MANUAL, 0) == 0);
}

int
main(void)
{
	struct mbt_session *s;
	int fd;

	/* The listener closes under a handshake: OpenBSD has no MSG_NOSIGNAL. */
	signal(SIGPIPE, SIG_IGN);
	assert(mbt_ev_new_default(&ev) == 0);
	assert((mem = mbt_storage_memory_new()) != NULL);
	assert(mbt_infohash_new(&ih, MBT_INFOHASH_SHA1, HEX) == 0);

	/* No hairpin: the first dial is refused, then the next one is skipped. */
	s = new_session();
	assert(stats(s).hairpin == -1);
	dial(s, port_on(&fd, 0));
	assert(stats(s).connections == 1);
	dial(s, port_on(&fd, 0));
	assert(stats(s).same_nat_skipped == 1);  /* one probe at a time */
	settle(s);
	assert(stats(s).hairpin == 0);
	dial(s, port_on(&fd, 0));
	assert(stats(s).same_nat_skipped == 2 && stats(s).connections == 0);
	mbt_session_free(s);

	/* Hairpin: the probe connects, and later dials go out. */
	s = new_session();
	uint16_t open = port_on(&fd, 1);
	dial(s, open);
	for (int i = 0; i < 300 && stats(s).hairpin != 1; i++)
		mbt_ev_step(ev, 10);
	assert(stats(s).hairpin == 1);
	close(fd);
	settle(s);
	dial(s, port_on(&fd, 0));
	assert(stats(s).connections == 1 && stats(s).same_nat_skipped == 0);
	settle(s);
	assert(stats(s).hairpin == 1);
	mbt_session_free(s);

	/* Our mapped port at the public address is us: no dial. */
	s = new_session();
	assert(mbt_session_set_external_addr(s, "127.0.0.1", 7777) == 0);
	dial(s, 7777);
	assert(stats(s).connections == 0 && stats(s).same_nat_skipped == 0);
	assert(mbt_session_set_external_addr(s, "not an address", 0) == -EINVAL);
	mbt_session_free(s);

	mbt_infohash_unref(ih);
	mbt_storage_memory_destroy(mem);
	mbt_ev_destroy(ev);
	puts("hairpin: ok");
	return 0;
}
