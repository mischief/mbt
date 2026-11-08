// SPDX-License-Identifier: ISC
#ifndef MBT_TEST_UTIL_H
#define MBT_TEST_UTIL_H

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <mbt/torrent.h>
#include <mbt/event.h>

/* Run one event loop iteration with a timeout (ms), then dispatch. */
static inline void
test_ev_step(struct mbt_ev *ev, int timeout_ms)
{
	mbt_ev_step(ev, timeout_ms);
}

/* Pump the event loop until async SHA1 verify completes. */
static inline void
test_wait_verified(struct mbt_ev *ev, struct mbt_torrent *t)
{
	while (mbt_torrent_state(t) == MBT_TORRENT_VERIFYING)
		test_ev_step(ev, 10);
}

/* Pump until at least n peers are connected to the torrent. */
static inline void
test_wait_peers(struct mbt_ev *ev, struct mbt_torrent *t, int n)
{
	while (mbt_torrent_peer_count(t) < n)
		test_ev_step(ev, 10);
}

/*
 * Connect a TCP socket to sa, and step ev during the handshake, so a server
 * in this process can accept. A SYN can get lost: OpenBSD drops one that
 * meets a TIME_WAIT of the same ports. Then a new socket tries after 1 s.
 * Returns a blocking socket, or -1.
 */
static inline int
test_connect(struct mbt_ev *ev, const struct sockaddr_in *sa)
{
	for (int tries = 0; tries < 10; tries++) {
		int fd = socket(AF_INET, SOCK_STREAM, 0), flags, err = 0;
		socklen_t len = sizeof(err);

		if (fd < 0)
			return -1;
		flags = fcntl(fd, F_GETFL);
		fcntl(fd, F_SETFL, flags | O_NONBLOCK);
		if (connect(fd, (const struct sockaddr *)sa, sizeof(*sa)) == 0) {
			fcntl(fd, F_SETFL, flags);
			return fd;
		}
		int pending = errno == EINPROGRESS;

		for (int i = 0; pending && i < 100; i++) {
			struct pollfd p = {.fd = fd, .events = POLLOUT};

			if (poll(&p, 1, 0) == 1) {
				if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0) {
					fcntl(fd, F_SETFL, flags);
					return fd;
				}
				break;
			}
			mbt_ev_step(ev, 10);
		}
		close(fd);
	}
	return -1;
}

/* Pump until a piece reaches at least the given availability. */
static inline void
test_wait_avail(struct mbt_ev *ev, struct mbt_torrent *t, uint32_t piece, int avail)
{
	while (mbt_torrent_piece_avail(t, piece) < avail)
		test_ev_step(ev, 10);
}

#endif
