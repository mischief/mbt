// SPDX-License-Identifier: ISC
/* max_connections caps the peer sockets of a session: dials and accepts. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "mbt/event.h"
#include "mbt/metainfo.h"
#include "mbt/session.h"
#include "mbt/storage.h"
#include "mbt/torrent.h"
#include "test_util.h"

#define TORRENTS 3
#define FILE_LEN 20000
#define STEPS 200                /* 2 seconds at 10 ms */

static struct mbt_ev *ev;
static unsigned char *enc[TORRENTS];
static size_t enc_len[TORRENTS];

static struct mbt_session *
new_session(int max_connections)
{
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1, .dht_no_bootstrap = 1,
	    .max_connections = max_connections};
	struct mbt_session *s;

	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_dht(s);
	mbt_session_disable_lsd(s);
	return s;
}

/* Add each torrent, on memory. With data set, as a seed. */
static void
add_all(struct mbt_session *s, struct mbt_storage_memory **m, int data)
{
	static uint8_t buf[FILE_LEN];

	for (int i = 0; i < TORRENTS; i++) {
		struct mbt_add_torrent_cfg ac = {.seed = data};
		struct mbt_torrent *t;

		m[i] = mbt_storage_memory_new();
		ac.storage = mbt_storage_memory_storage(m[i]);
		memset(buf, 'a' + i, sizeof(buf));
		if (data)
			assert(mbt_storage_memory_put_file(m[i], 0, buf, sizeof(buf)) == 0);
		assert(mbt_session_add_torrent_buf(s, enc[i], enc_len[i], &ac, &t) == 0);
		if (!data)
			test_wait_verified(ev, t);
	}
}

static void
steps(int n)
{
	for (int i = 0; i < n; i++)
		mbt_ev_step(ev, 10);
}

int
main(void)
{
	struct mbt_storage_memory *sm[TORRENTS], *lm[TORRENTS], *km[TORRENTS];
	struct mbt_session *seed, *leech, *other;
	struct mbt_session_stats st;
	static uint8_t buf[FILE_LEN];

	assert(mbt_ev_new_default(&ev) == 0);
	for (int i = 0; i < TORRENTS; i++) {
		char path[] = "/tmp/mbt_cap_XXXXXX";
		struct mbt_metainfo *mi;
		int fd = mkstemp(path);

		memset(buf, 'a' + i, sizeof(buf));
		assert(fd >= 0 && write(fd, buf, sizeof(buf)) == (ssize_t)sizeof(buf));
		close(fd);
		assert(mbt_metainfo_new(&mi) == 0);
		assert(mbt_metainfo_set_content(mi, path, 16384) == 0);
		assert(mbt_metainfo_encode(mi, &enc[i], &enc_len[i]) == 0);
		mbt_metainfo_free(mi);
		unlink(path);
	}

	/* The leecher may hold two sockets: the third dial does not go out. */
	seed = new_session(0);
	leech = new_session(2);
	add_all(seed, sm, 1);
	add_all(leech, lm, 0);
	for (int i = 0; i < TORRENTS; i++) {
		struct mbt_metainfo *mi;

		assert(mbt_metainfo_parse(&mi, enc[i], enc_len[i]) == 0);
		assert(mbt_session_add_peer(leech, mbt_metainfo_infohash(mi), "127.0.0.1",
		                            mbt_session_listen_port(seed), MBT_SOURCE_MANUAL, 0) == 0);
		mbt_metainfo_free(mi);
	}
	steps(STEPS);
	mbt_session_stats(leech, &st);
	assert(st.connections <= 2);
	assert(st.dials_capped >= 1);

	/* A seed that may hold one socket closes the second accept. */
	mbt_session_free(leech);
	mbt_session_free(seed);
	for (int i = 0; i < TORRENTS; i++) {
		mbt_storage_memory_destroy(sm[i]);
		mbt_storage_memory_destroy(lm[i]);
	}
	seed = new_session(1);
	leech = new_session(0);
	other = new_session(0);
	add_all(seed, sm, 1);
	add_all(leech, lm, 0);
	add_all(other, km, 0);
	for (int i = 0; i < 2; i++) {
		struct mbt_session *s = i == 0 ? leech : other;
		struct mbt_metainfo *mi;

		assert(mbt_metainfo_parse(&mi, enc[0], enc_len[0]) == 0);
		assert(mbt_session_add_peer(s, mbt_metainfo_infohash(mi), "127.0.0.1",
		                            mbt_session_listen_port(seed), MBT_SOURCE_MANUAL, 0) == 0);
		mbt_metainfo_free(mi);
		steps(STEPS / 2);
	}
	mbt_session_stats(seed, &st);
	assert(st.connections <= 1);
	assert(st.accepts_capped >= 1);
	assert(st.dials_capped == 0);

	mbt_session_free(other);
	mbt_session_free(leech);
	mbt_session_free(seed);
	for (int i = 0; i < TORRENTS; i++) {
		mbt_storage_memory_destroy(sm[i]);
		mbt_storage_memory_destroy(lm[i]);
		mbt_storage_memory_destroy(km[i]);
		free(enc[i]);
	}
	mbt_ev_destroy(ev);
	puts("conn_cap: ok");
	return 0;
}
