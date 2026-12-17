// SPDX-License-Identifier: ISC
/*
 * Outgoing TCP connects that get no answer: the connect timeout marks the
 * peer failed, removing the torrent cancels its connects, and freeing the
 * session frees the ones left.
 */
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/peerdb.h"
#include "mbt/session.h"
#include "mbt/torrent.h"

#define HASH "abababababababababababababababababababab"
#define FILL 8                   /* connects that fill the listen queue */

static struct mbt_ev *ev;
static int lfd, fill[FILL];
static uint16_t port;

/*
 * A listener that never accepts, with a full queue: a new SYN gets no
 * answer, so a connect to it hangs. 0 if this system answers anyway.
 */
static int
hang_listener(void)
{
	struct sockaddr_in sa = {.sin_family = AF_INET};
	socklen_t len = sizeof(sa);
	int probe, rv;

	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert((lfd = socket(AF_INET, SOCK_STREAM, 0)) >= 0);
	assert(bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
	assert(listen(lfd, 0) == 0);
	assert(getsockname(lfd, (struct sockaddr *)&sa, &len) == 0);
	port = ntohs(sa.sin_port);
	for (int i = 0; i < FILL; i++) {
		assert((fill[i] = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0)) >= 0);
		(void)connect(fill[i], (struct sockaddr *)&sa, sizeof(sa));
	}
	usleep(100000);
	assert((probe = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0)) >= 0);
	(void)connect(probe, (struct sockaddr *)&sa, sizeof(sa));
	usleep(200000);
	rv = send(probe, "x", 1, MSG_NOSIGNAL) < 0;
	close(probe);
	return rv;
}

static struct mbt_session *
start(struct mbt_torrent **t)
{
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1,
	    .timers = {.connect_timeout_ms = 200, .maintain_interval_ms = 3600000}};
	struct mbt_session *s;
	struct mbt_infohash *ih;

	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_dht(s);
	mbt_session_disable_lsd(s);
	assert(mbt_infohash_new(&ih, MBT_INFOHASH_SHA1, HASH) == 0);
	assert(mbt_session_add_infohash(s, ih, NULL, t) == 0);
	mbt_infohash_unref(ih);
	return s;
}

static void
dial(struct mbt_session *s, struct mbt_torrent *t, uint16_t p)
{
	assert(mbt_peerdb_insert(mbt_torrent_peerdb(t), "127.0.0.1", p, MBT_SOURCE_MANUAL));
	assert(mbt_session_add_peer(s, mbt_torrent_infohash(t), "127.0.0.1", p,
	                            MBT_SOURCE_MANUAL, 0) == 0);
}

int
main(void)
{
	struct mbt_peer_entry *pe;
	struct mbt_torrent *t;
	struct mbt_session *s;

	if (!hang_listener()) {
		puts("session_connect: a full listen queue still answers here, skipped");
		return 77;
	}
	assert(mbt_ev_new_default(&ev) == 0);

	/* The timeout marks the peer failed. */
	s = start(&t);
	dial(s, t, port);
	pe = mbt_peerdb_find(mbt_torrent_peerdb(t), "127.0.0.1", port);
	assert(pe && pe->state != MBT_PEERDB_FAILED);
	for (int i = 0; i < 100 && pe->state != MBT_PEERDB_FAILED; i++)
		mbt_ev_step(ev, 10);
	assert(pe->state == MBT_PEERDB_FAILED && pe->failures == 1);

	/* Removing the torrent cancels its connect; nothing fires later. */
	dial(s, t, port);
	assert(mbt_session_remove_torrent(s, mbt_torrent_infohash(t)) == 0);
	for (int i = 0; i < 40; i++)
		mbt_ev_step(ev, 10);
	mbt_session_free(s);

	/* Freeing the session frees a connect in flight. */
	s = start(&t);
	dial(s, t, port);
	mbt_ev_step(ev, 10);
	mbt_session_free(s);

	for (int i = 0; i < FILL; i++)
		close(fill[i]);
	close(lfd);
	mbt_ev_destroy(ev);
	puts("session_connect: ok");
	return 0;
}
