// SPDX-License-Identifier: ISC
/*
 * A fixed listen port that another socket holds, for TCP or for UDP, fails
 * the session with EADDRINUSE. Every socket of the session closes on exec.
 */
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "mbt/event.h"
#include "mbt/http_curl.h"
#include "mbt/infohash.h"
#include "mbt/session.h"
#include "mbt/storage.h"
#include "mbt/torrent.h"
#include "test_util.h"

#define FD_MAX 256

static struct mbt_ev *ev;
static int before[FD_MAX];  /* open before the test: the event loop's own */

static int
new_session(struct mbt_session **s, uint16_t port, int tcp, int utp)
{
	struct mbt_session_config cfg = {.ev = ev, .listen_port = port, .disable_tcp = !tcp,
	    .disable_utp = !utp, .dht_no_bootstrap = 1};

	return mbt_session_new(s, &cfg);
}

/* A UDP socket on a free port, held. */
static int
udp_on(uint16_t *port)
{
	struct sockaddr_in sa = {.sin_family = AF_INET};
	socklen_t len = sizeof(sa);
	int fd = socket(AF_INET, SOCK_DGRAM, 0);

	assert(fd >= 0);
	assert(bind(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
	assert(getsockname(fd, (struct sockaddr *)&sa, &len) == 0);
	*port = ntohs(sa.sin_port);
	return fd;
}

/*
 * Each fd that mbt opened closes on exec. The event loop is not checked:
 * libevent opens a kqueue without FD_CLOEXEC, but fork does not copy one.
 */
static void
check_cloexec(const char *when)
{
	for (int fd = 3; fd < FD_MAX; fd++) {
		int fl = fcntl(fd, F_GETFD);

		if (fl < 0 || before[fd])
			continue;
		if (!(fl & FD_CLOEXEC)) {
			fprintf(stderr, "%s: fd %d stays open on exec\n", when, fd);
			assert(0);
		}
	}
}

int
main(void)
{
	struct mbt_session *a, *b;
	struct mbt_infohash *ih;
	struct mbt_torrent *ta;
	uint16_t port;
	int fd;

	assert(mbt_ev_new_default(&ev) == 0);
	for (int i = 3; i < FD_MAX; i++)
		before[i] = fcntl(i, F_GETFD) >= 0;

	/* The same port again: TCP and UDP are both in use. */
	assert(new_session(&a, 0, 1, 1) == 0);
	port = mbt_session_listen_port(a);
	assert(new_session(&b, port, 1, 1) == -EADDRINUSE);
	assert(new_session(&b, port, 1, 0) == -EADDRINUSE);
	assert(new_session(&b, port, 0, 1) == -EADDRINUSE);
	check_cloexec("listen");

	/* A dial and an accept. */
	assert(mbt_infohash_new(&ih, MBT_INFOHASH_SHA1,
	                        "00112233445566778899aabbccddeeff00112233") == 0);
	assert(new_session(&b, 0, 1, 0) == 0);
	assert(mbt_session_add_infohash(a, ih, NULL, &ta) == 0);
	assert(mbt_session_add_infohash(b, ih, NULL, NULL) == 0);
	assert(mbt_session_add_peer(b, ih, "127.0.0.1", port, MBT_SOURCE_MANUAL, 0) == 0);
	for (int i = 0; i < 300 && mbt_torrent_peer_count(ta) == 0; i++)
		mbt_ev_step(ev, 10);
	assert(mbt_torrent_peer_count(ta) == 1);
	check_cloexec("dial and accept");
	mbt_session_free(b);
	mbt_session_free(a);

	/* Only UDP is in use: a fixed port fails, port 0 finds another. */
	fd = udp_on(&port);
	assert(new_session(&a, port, 1, 1) == -EADDRINUSE);
	assert(new_session(&a, 0, 1, 1) == 0);
	assert(mbt_session_listen_port(a) != port);
	mbt_session_free(a);

	/* A failed session leaves the http client to the caller. */
	struct mbt_http_curl *http;
	struct mbt_session_config cfg = {.ev = ev, .listen_port = port, .dht_no_bootstrap = 1};

	assert(mbt_http_curl_new(&http, ev) == 0);
	cfg.http = mbt_http_curl_fn;
	cfg.http_arg = http;
	cfg.http_free = mbt_http_curl_free;
	assert(mbt_session_new(&a, &cfg) == -EADDRINUSE);
	mbt_http_curl_free(http);
	close(fd);

	/* With TCP off, no listener: free must not close fd 0. */
	assert(fcntl(0, F_GETFD) >= 0 || open("/dev/null", O_RDONLY) == 0);
	assert(new_session(&a, 0, 0, 1) == 0);
	mbt_session_free(a);
	assert(fcntl(0, F_GETFD) >= 0);

	mbt_infohash_unref(ih);
	mbt_ev_destroy(ev);
	puts("listen: ok");
	return 0;
}
