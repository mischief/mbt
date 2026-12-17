// SPDX-License-Identifier: ISC
/*
 * The session closes incoming TCP and uTP peers it refuses: an early close,
 * the wrong encryption, our own peer id, an unknown infohash, a duplicate
 * peer id, one over the peer limit, and one over the socket cap.
 */
#include <arpa/inet.h>
#include <assert.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "mbt/conn.h"
#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/session.h"
#include "mbt/utp.h"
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

static int utp_on;               /* start() makes a session with uTP */
static int max_conns;

static struct mbt_session *
start(enum mbt_encryption enc, int max_peers)
{
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = !utp_on, .encryption = enc,
	    .max_peers = max_peers, .max_connections = max_conns};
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

/* --- uTP: a client conn on its own uTP context --- */

static struct mbt_utp_ctx *uctx;

struct uc {
	struct mbt_conn *c;
	int events;                     /* 1: connected; 2: then closed */
	uint8_t in[128];
	size_t got;
};

static void
uc_read(struct mbt_conn *c, void *arg)
{
	struct uc *u = arg;
	ssize_t n;

	while ((n = mbt_conn_read(c, u->in + u->got, sizeof(u->in) - u->got)) > 0)
		u->got += (size_t)n;
}

static void
uc_event(struct mbt_conn *c, int err, void *arg)
{
	struct uc *u = arg;

	(void)c;
	u->events += u->events == 0 && err < 0 ? 2 : 1;
}

static void
uc_open(struct uc *u, struct mbt_session *s)
{
	struct sockaddr_in sa = {.sin_family = AF_INET};

	memset(u, 0, sizeof(*u));
	sa.sin_port = htons(mbt_session_listen_port(s));
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert(mbt_utp_connect(uctx, &u->c, (struct sockaddr *)&sa, sizeof(sa),
	                       uc_read, uc_event, u) == 0);
	for (int i = 0; i < 200 && u->events == 0; i++)
		mbt_ev_step(ev, 10);
	assert(u->events >= 1);          /* a refused one can close first */
}

static void
uc_handshake(struct uc *u, uint8_t h, const void *id)
{
	uint8_t hs[68] = {19};

	memcpy(hs + 1, "BitTorrent protocol", 19);
	memset(hs + 28, h, 20);
	memcpy(hs + 48, id, 20);
	assert(mbt_conn_write(u->c, hs, sizeof(hs)) == (ssize_t)sizeof(hs));
}

/* Step until the session closes u: 1, or 0 if it stays open after steps. */
static int
uc_closes_in(struct uc *u, int steps)
{
	for (int i = 0; i < steps && u->events < 2; i++)
		mbt_ev_step(ev, 10);
	return u->events >= 2;
}

static void
uc_close(struct uc *u)
{
	mbt_conn_free(u->c);
	mbt_ev_step(ev, 10);
}

static void
test_utp(void)
{
	static const char a[] = "-XX0000-utppeeraaaaa", b[] = "-XX0000-utppeerbbbbb";
	struct uc good, u, third;
	struct mbt_session *s;
	uint8_t self[20];

	assert(mbt_utp_ctx_new(&uctx, &(struct mbt_utp_config){.ev = ev}) == 0);
	utp_on = 1;
	s = start(MBT_ENCRYPTION_DISABLE, 2);

	uc_open(&good, s);
	uc_handshake(&good, 0xab, a);
	assert(!uc_closes_in(&good, OPEN_STEPS));
	assert(good.got >= 68);
	memcpy(self, good.in + 48, 20);

	uc_open(&u, s);                                 /* not plaintext */
	assert(mbt_conn_write(u.c, (uint8_t[68]){1, 2, 3}, 68) == 68);
	assert(uc_closes_in(&u, CLOSE_STEPS));
	uc_close(&u);

	uc_open(&u, s);                                 /* ourselves */
	uc_handshake(&u, 0xab, self);
	assert(uc_closes_in(&u, CLOSE_STEPS));
	uc_close(&u);

	uc_open(&u, s);                                 /* unknown infohash */
	uc_handshake(&u, 0xcd, b);
	assert(uc_closes_in(&u, CLOSE_STEPS));
	uc_close(&u);

	uc_open(&u, s);                                 /* duplicate peer id */
	uc_handshake(&u, 0xab, a);
	assert(uc_closes_in(&u, CLOSE_STEPS));
	uc_close(&u);

	uc_open(&u, s);                                 /* the second peer */
	uc_handshake(&u, 0xab, b);
	assert(!uc_closes_in(&u, OPEN_STEPS));
	uc_open(&third, s);                             /* over max_peers */
	uc_handshake(&third, 0xab, "-XX0000-utppeerccccc");
	assert(uc_closes_in(&third, CLOSE_STEPS));
	uc_close(&third);
	uc_close(&u);
	uc_close(&good);
	mbt_session_free(s);

	/* Plaintext with encryption required; then a socket over the cap. */
	s = start(MBT_ENCRYPTION_REQUIRE, 0);
	uc_open(&u, s);
	uc_handshake(&u, 0xab, a);
	assert(uc_closes_in(&u, CLOSE_STEPS));
	uc_close(&u);
	mbt_session_free(s);

	max_conns = 1;
	s = start(MBT_ENCRYPTION_DISABLE, 0);
	uc_open(&good, s);
	uc_handshake(&good, 0xab, a);
	assert(!uc_closes_in(&good, OPEN_STEPS));
	uc_open(&u, s);
	assert(uc_closes_in(&u, CLOSE_STEPS));
	struct mbt_session_stats st;
	mbt_session_stats(s, &st);
	assert(st.accepts_capped >= 1);
	uc_close(&u);
	uc_close(&good);
	mbt_session_free(s);
	max_conns = 0;
	utp_on = 0;
	mbt_utp_ctx_free(uctx);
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

	test_utp();
	mbt_ev_destroy(ev);
	puts("session_accept: ok");
	return 0;
}
