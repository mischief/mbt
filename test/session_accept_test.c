// SPDX-License-Identifier: ISC
/*
 * The session closes incoming TCP peers it refuses: an early close, the
 * wrong encryption, our own peer id, an unknown infohash, a duplicate peer
 * id, and one over the peer limit. A good peer stays.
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
#include "mbt/session.h"
#include "test_util.h"

#define HASH "abababababababababababababababababababab"
#define CLOSE_STEPS 300          /* 3 seconds at 10 ms */
#define OPEN_STEPS 30            /* a peer that stays open for this long stays */

static struct mbt_ev *ev;

static int
dial(struct mbt_session *s)
{
	struct sockaddr_in sa = {.sin_family = AF_INET};
	int fd;

	sa.sin_port = htons(mbt_session_listen_port(s));
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert((fd = test_connect(ev, &sa)) >= 0);
	assert(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
	return fd;
}

/* Send a plain BT handshake for hash byte h, from peer id id. */
static void
handshake(int fd, uint8_t h, const void *id)
{
	uint8_t hs[68] = {19};

	memcpy(hs + 1, "BitTorrent protocol", 19);
	memset(hs + 28, h, 20);
	memcpy(hs + 48, id, 20);
	assert(write(fd, hs, sizeof(hs)) == (ssize_t)sizeof(hs));
}

/* Step until the session closes fd: 1, or 0 if it is still open after
 * steps. Any bytes from the session go to buf, if there is room. */
static int
closes_in(int fd, int steps, uint8_t *buf, size_t cap, size_t *got)
{
	for (int i = 0; i < steps; i++) {
		ssize_t n;

		mbt_ev_step(ev, 10);
		while ((n = recv(fd, buf ? buf + *got : (uint8_t[64]){0},
		    buf ? cap - *got : 64, 0)) > 0)
			if (buf)
				*got += (size_t)n;
		if (n == 0)
			return 1;
	}
	return 0;
}

#define closes(fd) closes_in(fd, CLOSE_STEPS, NULL, 0, NULL)
#define stays(fd) (!closes_in(fd, OPEN_STEPS, NULL, 0, NULL))

static struct mbt_session *
start(enum mbt_encryption enc, int max_peers)
{
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1, .encryption = enc,
	    .max_peers = max_peers};
	struct mbt_session *s;
	struct mbt_infohash *ih;

	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_dht(s);
	mbt_session_disable_lsd(s);
	assert(mbt_infohash_new(&ih, MBT_INFOHASH_SHA1, HASH) == 0);
	assert(mbt_session_add_infohash(s, ih, NULL, NULL) == 0);
	mbt_infohash_unref(ih);
	return s;
}

int
main(void)
{
	static const char a[] = "-XX0000-peeraaaaaaaa", b[] = "-XX0000-peerbbbbbbbb";
	uint8_t reply[128], self[20];
	size_t got = 0;
	struct mbt_session *s;
	int good, fd;

	assert(mbt_ev_new_default(&ev) == 0);
	s = start(MBT_ENCRYPTION_DISABLE, 2);

	/* A good peer gets the session's handshake, with its peer id. */
	good = dial(s);
	handshake(good, 0xab, a);
	assert(!closes_in(good, OPEN_STEPS, reply, sizeof(reply), &got));
	assert(got >= 68);
	memcpy(self, reply + 48, 20);

	/* A close before the handshake. */
	fd = dial(s);
	shutdown(fd, SHUT_WR);
	assert(closes(fd));
	close(fd);

	/* Not plaintext, with encryption off. */
	fd = dial(s);
	assert(write(fd, (uint8_t[68]){1, 2, 3}, 68) == 68);
	assert(closes(fd));
	close(fd);

	/* Our own peer id: we dialed ourselves. */
	fd = dial(s);
	handshake(fd, 0xab, self);
	assert(closes(fd));
	close(fd);

	/* An infohash the session does not have. */
	fd = dial(s);
	handshake(fd, 0xcd, b);
	assert(closes(fd));
	close(fd);

	/* The peer id of a peer that is connected: the old one stays. */
	fd = dial(s);
	handshake(fd, 0xab, a);
	assert(closes(fd));
	close(fd);
	assert(stays(good));

	/* Over max_peers. */
	fd = dial(s);
	handshake(fd, 0xab, b);
	assert(stays(fd));
	int third = dial(s);
	handshake(third, 0xab, "-XX0000-peercccccccc");
	assert(closes(third));
	close(third);
	close(fd);
	close(good);
	mbt_session_free(s);

	/* Plaintext, with encryption required. */
	s = start(MBT_ENCRYPTION_REQUIRE, 0);
	fd = dial(s);
	handshake(fd, 0xab, a);
	assert(closes(fd));
	close(fd);
	mbt_session_free(s);

	mbt_ev_destroy(ev);
	puts("session_accept: ok");
	return 0;
}
