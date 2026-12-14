// SPDX-License-Identifier: ISC
/*
 * A BEP 52 hybrid torrent is in two swarms. Its tracker sees both hashes, and
 * a peer that asks for either one gets a handshake with the hash it asked for.
 */
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sha1.h>
#include <sha2.h>
#include <unistd.h>

#include "mbt/be.h"
#include "mbt/event.h"
#include "mbt/hex.h"
#include "mbt/infohash.h"
#include "mbt/session.h"
#include "mbt/storage.h"
#include "mbt/torrent.h"
#include "mbt/tracker_server.h"
#include "test_util.h"

#define PLEN 16384
#define LEN 20000
#define WAIT_STEPS 1000         /* 10 seconds at 10 ms */

static struct mbt_ev *ev;
static char tmpdir[] = "/tmp/mbt_hybrid_XXXXXX";
static uint8_t data[LEN];
static uint8_t v1[20], v2[32];

/* A single-file hybrid torrent "h" with one tracker. */
static void
make_torrent(uint16_t tracker_port, unsigned char **out, size_t *out_len)
{
	struct mbt_be_value *root, *info, *tree, *file, *leaf;
	uint8_t pieces[40], leaves[64], froot[32];
	unsigned char *enc;
	size_t enc_len;
	char url[64];
	SHA2_CTX c2;
	SHA1_CTX c1;

	for (int i = 0; i < 2; i++) {
		size_t off = (size_t)i * PLEN, n = i ? LEN - PLEN : PLEN;

		SHA1Init(&c1);
		SHA1Update(&c1, data + off, n);
		SHA1Final(pieces + i * 20, &c1);
		SHA256Init(&c2);
		SHA256Update(&c2, data + off, n);
		SHA256Final(leaves + i * 32, &c2);
	}
	/* One block per piece: the root is the hash of the two block hashes. */
	SHA256Init(&c2);
	SHA256Update(&c2, leaves, 64);
	SHA256Final(froot, &c2);

	assert(mbt_be_dict_new(&leaf) == 0);
	assert(mbt_be_dict_append_number(leaf, "length", LEN) == 0);
	assert(mbt_be_dict_append_string(leaf, "pieces root", froot, 32) == 0);
	assert(mbt_be_dict_new(&file) == 0);
	assert(mbt_be_dict_append_key(file, "", 0, leaf) == 0);
	assert(mbt_be_dict_new(&tree) == 0);
	assert(mbt_be_dict_append(tree, "h", file) == 0);
	assert(mbt_be_dict_new(&info) == 0);
	assert(mbt_be_dict_append(info, "file tree", tree) == 0);
	assert(mbt_be_dict_append_number(info, "length", LEN) == 0);
	assert(mbt_be_dict_append_number(info, "meta version", 2) == 0);
	assert(mbt_be_dict_append_string(info, "name", "h", 1) == 0);
	assert(mbt_be_dict_append_number(info, "piece length", PLEN) == 0);
	assert(mbt_be_dict_append_string(info, "pieces", pieces, sizeof(pieces)) == 0);
	assert(mbt_be_value_encode(info, &enc, &enc_len) == 0);
	SHA1Init(&c1);
	SHA1Update(&c1, enc, enc_len);
	SHA1Final(v1, &c1);
	SHA256Init(&c2);
	SHA256Update(&c2, enc, enc_len);
	SHA256Final(v2, &c2);
	free(enc);

	snprintf(url, sizeof(url), "udp://127.0.0.1:%hu/announce", tracker_port);
	assert(mbt_be_dict_new(&root) == 0);
	assert(mbt_be_dict_append_string(root, "announce", url, strlen(url)) == 0);
	assert(mbt_be_dict_append(root, "info", info) == 0);
	assert(mbt_be_value_encode(root, out, out_len) == 0);
	mbt_be_unref(leaf);
	mbt_be_unref(file);
	mbt_be_unref(tree);
	mbt_be_unref(info);
	mbt_be_unref(root);
}

/* Send a handshake for hash. Return 1 and the reply's hash, or 0 if refused. */
static int handshake_fd(uint16_t port, const uint8_t hash[20], uint8_t got[20], int keep);

static int
handshake(uint16_t port, const uint8_t hash[20], uint8_t got[20])
{
	return handshake_fd(port, hash, got, 0);
}

/* With keep, the connection stays open and its fd is returned. */
static int
handshake_fd(uint16_t port, const uint8_t hash[20], uint8_t got[20], int keep)
{
	struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons(port)};
	uint8_t hs[68] = {19}, reply[68];
	size_t n = 0;
	int fd;

	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	memcpy(hs + 1, "BitTorrent protocol", 19);
	memcpy(hs + 28, hash, 20);
	memcpy(hs + 48, "-XX0000-hybridtest00", 20);
	hs[67] = hash[0];   /* one peer id per hash */
	assert((fd = test_connect(ev, &sa)) >= 0);
	assert(send(fd, hs, sizeof(hs), 0) == (ssize_t)sizeof(hs));
	for (int i = 0; i < WAIT_STEPS && n < sizeof(reply); i++) {
		ssize_t r = recv(fd, reply + n, sizeof(reply) - n, MSG_DONTWAIT);

		if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK))
			break;
		if (r > 0)
			n += (size_t)r;
		else
			mbt_ev_step(ev, 10);
	}
	if (!keep)
		close(fd);
	if (n < sizeof(reply))
		return 0;
	memcpy(got, reply + 28, 20);
	return keep ? fd : 1;
}

/* A listening socket for a fake peer. */
static int
fake_listen(uint16_t *port)
{
	struct sockaddr_in sa = {.sin_family = AF_INET};
	socklen_t len = sizeof(sa);
	int fd = socket(AF_INET, SOCK_STREAM, 0);

	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert(fd >= 0);
	assert(bind(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
	assert(listen(fd, 4) == 0);
	assert(getsockname(fd, (struct sockaddr *)&sa, &len) == 0);
	*port = ntohs(sa.sin_port);
	return fd;
}

/* Accept the leecher's dial and read its handshake. */
static int
fake_accept(int ls, uint8_t hs[68])
{
	size_t n = 0;
	int fd = -1;

	for (int i = 0; i < WAIT_STEPS && fd < 0; i++) {
		fd = accept4(ls, NULL, NULL, SOCK_NONBLOCK);
		if (fd < 0)
			mbt_ev_step(ev, 10);
	}
	assert(fd >= 0);
	for (int i = 0; i < WAIT_STEPS && n < 68; i++) {
		ssize_t r = recv(fd, hs + n, 68 - n, 0);

		if (r > 0)
			n += (size_t)r;
		else
			mbt_ev_step(ev, 10);
	}
	assert(n == 68);
	return fd;
}

/*
 * Dials for a hybrid: a peer from the v2 swarm gets the v2 hash, and the
 * handshake offers v2. A peer dialed with v1 can answer with v2.
 */
static void
test_dial(const unsigned char *enc, size_t enc_len)
{
	struct mbt_storage_memory *m = mbt_storage_memory_new();
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1,
	    .encryption = MBT_ENCRYPTION_DISABLE, .default_storage = mbt_storage_memory_storage(m)};
	struct mbt_infohash *swarm;
	struct mbt_peer_stats ps;
	struct mbt_session *s;
	struct mbt_torrent *t;
	uint8_t hs[68], reply[68] = {19};
	char hex[41];
	uint16_t port;
	int ls, fd;

	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_lsd(s);
	assert(mbt_session_add_torrent_buf(s, enc, enc_len, NULL, &t) == 0);
	test_wait_verified(ev, t);
	mbt_hex_encode(v2, 20, hex, sizeof(hex));
	assert(mbt_infohash_new(&swarm, MBT_INFOHASH_SHA1, hex) == 0);

	ls = fake_listen(&port);
	assert(mbt_session_add_peer(s, swarm, "127.0.0.1", port, MBT_SOURCE_MANUAL, 0) == 0);
	fd = fake_accept(ls, hs);
	assert(memcmp(hs + 28, v2, 20) == 0);
	assert(hs[27] & 0x10);
	close(fd);
	close(ls);
	for (int i = 0; i < WAIT_STEPS && mbt_torrent_peer_count(t) > 0; i++)
		mbt_ev_step(ev, 10);
	assert(mbt_torrent_peer_count(t) == 0);

	/* Dialed with v1, the fake peer answers with the v2 hash: the upgrade. */
	ls = fake_listen(&port);
	assert(mbt_session_add_peer(s, mbt_torrent_infohash(t), "127.0.0.1", port,
	                            MBT_SOURCE_MANUAL, 0) == 0);
	fd = fake_accept(ls, hs);
	assert(memcmp(hs + 28, v1, 20) == 0);
	assert(hs[27] & 0x10);
	memcpy(reply + 1, "BitTorrent protocol", 19);
	memcpy(reply + 28, v2, 20);
	memcpy(reply + 48, "-XX0000-upgradepeer0", 20);
	assert(send(fd, reply, sizeof(reply), 0) == (ssize_t)sizeof(reply));
	for (int i = 0; i < WAIT_STEPS && mbt_torrent_peer_count(t) < 1; i++)
		mbt_ev_step(ev, 10);
	for (int i = 0; i < 50; i++)
		mbt_ev_step(ev, 10);
	assert(mbt_torrent_peer_count(t) == 1);
	assert(mbt_torrent_peer_stats(t, 0, &ps) == 0 && ps.v2);
	close(fd);
	close(ls);

	mbt_infohash_unref(swarm);
	mbt_session_free(s);
	mbt_storage_memory_destroy(m);
}

int
main(void)
{
	struct mbt_tracker_server *ts;
	struct mbt_session *s;
	struct mbt_torrent *t;
	unsigned char *enc;
	size_t enc_len;
	uint8_t got[20], other[20];
	char path[300];
	FILE *fp;

	for (size_t i = 0; i < sizeof(data); i++)
		data[i] = (uint8_t)(i * 7 + i / 300);
	assert(mkdtemp(tmpdir));
	snprintf(path, sizeof(path), "%s/h", tmpdir);
	assert((fp = fopen(path, "wb")) != NULL);
	assert(fwrite(data, 1, sizeof(data), fp) == sizeof(data));
	fclose(fp);

	assert(mbt_ev_new_default(&ev) == 0);
	assert(mbt_tracker_server_new(&ts, ev, 0, NULL) == 0);
	make_torrent(mbt_tracker_server_port(ts), &enc, &enc_len);

	struct mbt_storage *st = mbt_storage_file_new(tmpdir);
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1, .default_storage = st};

	assert(st);
	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_storage_unref(st);
	assert(mbt_session_add_torrent_buf(s, enc, enc_len, NULL, &t) == 0);
	test_wait_verified(ev, t);
	assert(mbt_torrent_complete(t));
	assert(mbt_torrent_infohash_v2(t) != NULL);
	assert(memcmp(mbt_torrent_infohash_v2(t)->hash_sha256, v2, 32) == 0);

	/* The tracker gets an announce for each swarm. */
	for (int i = 0; i < WAIT_STEPS && mbt_tracker_server_num_torrents(ts) < 2; i++)
		mbt_ev_step(ev, 10);
	printf("hybrid_swarm: tracker swarms %d\n", mbt_tracker_server_num_torrents(ts));
	assert(mbt_tracker_server_num_torrents(ts) == 2);

	/* Each handshake gets its own hash back. */
	assert(handshake(mbt_session_listen_port(s), v2, got));
	assert(memcmp(got, v2, 20) == 0);
	assert(handshake(mbt_session_listen_port(s), v1, got));
	assert(memcmp(got, v1, 20) == 0);
	memset(other, 0x5a, sizeof(other));
	assert(!handshake(mbt_session_listen_port(s), other, got));

	/* Peer stats tell a peer in the v2 swarm from one in the v1 swarm. */
	{
		struct mbt_peer_stats ps;
		int fd2 = handshake_fd(mbt_session_listen_port(s), v2, got, 1);
		int fd1, n = 0;

		assert(fd2 > 0);
		for (int i = 0; i < WAIT_STEPS && mbt_torrent_peer_count(t) < 1; i++)
			mbt_ev_step(ev, 10);
		assert(mbt_torrent_peer_stats(t, 0, &ps) == 0 && ps.v2);
		fd1 = handshake_fd(mbt_session_listen_port(s), v1, got, 1);
		assert(fd1 > 0);
		for (int i = 0; i < WAIT_STEPS && mbt_torrent_peer_count(t) < 2; i++)
			mbt_ev_step(ev, 10);
		for (int i = 0; i < mbt_torrent_peer_count(t); i++) {
			assert(mbt_torrent_peer_stats(t, i, &ps) == 0);
			n += ps.v2 ? 2 : 1;
		}
		assert(n == 3);
		close(fd1);
		close(fd2);
	}

	mbt_session_free(s);
	mbt_tracker_server_free(ts);
	/* With the seed and the tracker gone, the only peers are the fake ones. */
	test_dial(enc, enc_len);
	mbt_ev_destroy(ev);
	free(enc);
	snprintf(path, sizeof(path), "rm -rf %s", tmpdir);
	assert(system(path) == 0);
	puts("hybrid_swarm: ok");
	return 0;
}
