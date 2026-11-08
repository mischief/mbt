// SPDX-License-Identifier: ISC
/* A torrent added with seed set has every piece at once, and hashes each piece at upload. */
#include <assert.h>
#include <errno.h>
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

#define PIECE_LEN 16384
#define NUM_PIECES 4
#define TOTAL_LEN (PIECE_LEN * NUM_PIECES)
#define WAIT_STEPS 2000          /* 20 seconds at 10 ms */
#define BAD_PIECE 2

static uint8_t data[TOTAL_LEN];
static struct mbt_ev *ev;
static unsigned char *enc;
static size_t enc_len;

static struct mbt_session *
new_session(struct mbt_storage_memory *m)
{
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1,
	    .default_storage = mbt_storage_memory_storage(m)};
	struct mbt_session *s;

	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_lsd(s);
	return s;
}

/* A leecher fetches from a seed in seed mode. bad flips one byte of the seed data. */
static void
run(int bad)
{
	struct mbt_storage_memory *sm = mbt_storage_memory_new();
	struct mbt_storage_memory *lm = mbt_storage_memory_new();
	struct mbt_session *seed = new_session(sm), *leech = new_session(lm);
	struct mbt_add_torrent_cfg acfg = {.seed = 1};
	struct mbt_torrent *st, *lt;

	assert(mbt_storage_memory_put_file(sm, 0, data, TOTAL_LEN) == 0);
	if (bad)
		mbt_storage_memory_data(sm)[PIECE_LEN * BAD_PIECE] ^= 0xff;
	assert(mbt_session_add_torrent_buf(seed, enc, enc_len, &acfg, &st) == 0);
	assert(mbt_torrent_have_count(st) == NUM_PIECES);
	assert(mbt_torrent_complete(st));
	assert(mbt_torrent_state(st) == MBT_TORRENT_SEEDING);

	assert(mbt_session_add_torrent_buf(leech, enc, enc_len, NULL, &lt) == 0);
	test_wait_verified(ev, lt);
	assert(mbt_session_add_peer(leech, mbt_torrent_infohash(lt), "127.0.0.1",
	                            mbt_session_listen_port(seed), MBT_SOURCE_MANUAL, 0) == 0);
	for (int i = 0; i < WAIT_STEPS && !mbt_torrent_complete(lt) && !mbt_torrent_error(st); i++)
		mbt_ev_step(ev, 10);
	if (bad) {
		assert(mbt_torrent_error(st) == -EIO);
		assert(mbt_torrent_hash_failures(st) == 1);
		assert(mbt_torrent_hash_failures(lt) == 0);
		assert(!mbt_torrent_complete(lt));
	} else {
		assert(mbt_torrent_complete(lt));
		assert(mbt_torrent_error(st) == 0);
		assert(memcmp(mbt_storage_memory_data(lm), data, TOTAL_LEN) == 0);
	}
	mbt_session_free(leech);
	mbt_session_free(seed);
	mbt_storage_memory_destroy(sm);
	mbt_storage_memory_destroy(lm);
}

int
main(void)
{
	char path[] = "/tmp/mbt_seed_XXXXXX";
	struct mbt_metainfo *mi;
	int fd = mkstemp(path);

	assert(fd >= 0);
	for (size_t i = 0; i < sizeof(data); i++)
		data[i] = (uint8_t)(i * 31 + i / 251);
	assert(write(fd, data, sizeof(data)) == (ssize_t)sizeof(data));
	close(fd);
	assert(mbt_metainfo_new(&mi) == 0);
	assert(mbt_metainfo_set_content(mi, path, PIECE_LEN) == 0);
	assert(mbt_metainfo_encode(mi, &enc, &enc_len) == 0);
	mbt_metainfo_free(mi);
	unlink(path);
	assert(mbt_ev_new_default(&ev) == 0);

	run(0);
	run(1);

	free(enc);
	mbt_ev_destroy(ev);
	puts("seed_mode: ok");
	return 0;
}
