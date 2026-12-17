// SPDX-License-Identifier: ISC
/*
 * LSD announces to a session: a known torrent gets the peer and an unknown
 * one is skipped. With on_lsd_announce set, the callback picks the torrents
 * to add and connect.
 */
#include <arpa/inet.h>
#include <assert.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/lsd.h"
#include "mbt/peerdb.h"
#include "mbt/session.h"
#include "mbt/torrent.h"

#define KNOWN "5e55101d5e55101d5e55101d5e55101d5e55101d"
#define OTHER "5e55101e5e55101e5e55101e5e55101e5e55101e"
#define THIRD "5e55101f5e55101f5e55101f5e55101f5e55101f"
#define STEPS 300                /* 3 seconds at 10 ms */
#define RESEND 50                /* send again after this many steps */

static struct mbt_ev *ev;
static struct mbt_lsd *lsd;
static int lfd;
static uint16_t lport;
static struct mbt_infohash *known, *other, *third;
static int calls;
static char from[64];

/* Add and connect known and other. Packets from other hosts are ignored. */
static int
pick(struct mbt_session *s, struct mbt_infohash *ih, const char *addr, uint16_t port,
     void *arg)
{
	(void)s;
	(void)arg;
	if (port != lport)
		return 0;
	calls++;
	snprintf(from, sizeof(from), "%s", addr);
	return mbt_infohash_cmp(ih, known) == 0 || mbt_infohash_cmp(ih, other) == 0;
}

/* Send hashes until the session dials our listener. */
static void
announce_until_dial(const char **hashes, int n)
{
	int fd = -1;

	for (int i = 0; i < STEPS && fd < 0; i++) {
		if (i % RESEND == 0)
			assert(mbt_lsd_announce_multi(lsd, hashes, n, lport) == n);
		mbt_ev_step(ev, 10);
		fd = accept(lfd, NULL, NULL);
	}
	assert(fd >= 0);
	close(fd);
}

static struct mbt_infohash *
hash(const char *hex)
{
	struct mbt_infohash *ih;

	assert(mbt_infohash_new(&ih, MBT_INFOHASH_SHA1, hex) == 0);
	return ih;
}

int
main(void)
{
	struct sockaddr_in sa = {.sin_family = AF_INET};
	struct mbt_session_config cfg = {.disable_utp = 1};
	struct mbt_session_stats st;
	struct mbt_torrent *t;
	struct mbt_session *s;
	socklen_t len = sizeof(sa);

	known = hash(KNOWN);
	other = hash(OTHER);
	third = hash(THIRD);
	if (mbt_lsd_init(&lsd, O_NONBLOCK) < 0) {
		puts("session_lsd: no multicast here, skipped");
		return 77;
	}
	assert((lfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0)) >= 0);
	assert(bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
	assert(listen(lfd, 8) == 0);
	assert(getsockname(lfd, (struct sockaddr *)&sa, &len) == 0);
	lport = ntohs(sa.sin_port);

	assert(mbt_ev_new_default(&ev) == 0);
	cfg.ev = ev;
	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_dht(s);
	assert(mbt_session_enable_lsd(s) == 0);
	assert(mbt_session_add_infohash(s, known, NULL, &t) == 0);

	/* No callback: the known torrent gets the peer, the other is skipped. */
	announce_until_dial((const char *[]){KNOWN, OTHER}, 2);
	assert(mbt_session_torrent_count(s) == 1);
	assert(mbt_peerdb_total(mbt_torrent_peerdb(t)) == 1);
	mbt_session_stats(s, &st);
	assert(st.lsd_announces >= 1 && st.lsd_peers >= 1);

	/* The callback adds OTHER and skips THIRD. */
	mbt_session_set_callbacks(s, &(struct mbt_session_callbacks){.on_lsd_announce = pick});
	announce_until_dial((const char *[]){OTHER, THIRD}, 2);
	assert(calls >= 2);
	assert((t = mbt_session_find_torrent(s, other)) != NULL);
	assert(mbt_peerdb_find(mbt_torrent_peerdb(t), from, lport) != NULL);
	assert(mbt_session_find_torrent(s, third) == NULL);
	assert(mbt_session_torrent_count(s) == 2);

	mbt_infohash_unref(known);
	mbt_infohash_unref(other);
	mbt_infohash_unref(third);
	mbt_session_free(s);
	mbt_lsd_freep(&lsd);
	close(lfd);
	mbt_ev_destroy(ev);
	puts("session_lsd: ok");
	return 0;
}
