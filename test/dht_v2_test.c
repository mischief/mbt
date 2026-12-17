// SPDX-License-Identifier: ISC
/*
 * BEP 52 over the DHT in one process: a DHT node as the only bootstrap, a
 * seed, and a leecher with a magnet and no peer hint. The DHT finds the seed
 * by the v2 hash (v2-only and hybrid) and by the v1 hash (hybrid).
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "mbt/dht.h"
#include "mbt/event.h"
#include "mbt/metainfo.h"
#include "mbt/peer_source.h"
#include "mbt/session.h"
#include "mbt/storage.h"
#include "mbt/torrent.h"
#include "test_util.h"

#define BIG_LEN 1500000
#define SMALL_LEN 4000
#define SMALL_OFF 1572864       /* big, padded to six pieces of 256 KiB */
#define WAIT_SEC 30

static struct mbt_ev *ev;
static struct mbt_dht *hub;
static char tmpdir[] = "/tmp/mbt_dhtv2_XXXXXX";
static uint8_t big[BIG_LEN], small[SMALL_LEN];

static void
put(const char *rel, const void *data, size_t len)
{
	char p[300];
	FILE *fp;

	snprintf(p, sizeof(p), "%s/%s", tmpdir, rel);
	assert((fp = fopen(p, "wb")) != NULL);
	assert(fwrite(data, 1, len, fp) == len);
	fclose(fp);
}

static struct mbt_session *
new_session(struct mbt_storage *st)
{
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1, .dht_no_bootstrap = 1,
	    .default_storage = st, .dht = {.send_rate = 1000},
	    .timers = {.maintain_interval_ms = 1000, .dht_retry_ms = 1000}};
	struct mbt_session *s;

	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_lsd(s);
	assert(mbt_session_enable_dht_local(s) == 0);
	assert(mbt_session_dht_bootstrap(s, "127.0.0.1", mbt_dht_port(hub)) == 0);
	return s;
}

/* A seed of the folder, and a leecher with only the magnet uri. */
static void
run(int v2_only, const char *which)
{
	struct mbt_storage *fs = mbt_storage_file_new(tmpdir);
	struct mbt_storage_memory *lm = mbt_storage_memory_new();
	struct mbt_source_bytes by[MBT_SOURCE_COUNT];
	struct mbt_session *seed, *leech;
	struct mbt_torrent *st, *lt;
	struct mbt_metainfo *mi;
	unsigned char *enc;
	size_t enc_len;
	char path[300], uri[200];
	struct mbt_dht_config hcfg = {.ev = ev, .send_rate = 1000};
	time_t end;

	/* A new hub, so no lookup waits on nodes of a past run. */
	assert(mbt_dht_new(&hub, &hcfg) == 0);
	snprintf(path, sizeof(path), "%s/d", tmpdir);
	assert(mbt_metainfo_new(&mi) == 0);
	assert((v2_only ? mbt_metainfo_set_content_v2(mi, path)
	                : mbt_metainfo_set_content_hybrid(mi, path)) == 0);
	assert(mbt_metainfo_encode(mi, &enc, &enc_len) == 0);
	if (strcmp(which, "v1") == 0)
		snprintf(uri, sizeof(uri), "magnet:?xt=urn:btih:%s", mbt_metainfo_infohash_hex(mi));
	else
		snprintf(uri, sizeof(uri), "magnet:?xt=urn:btmh:1220%s",
		         mbt_metainfo_infohash_v2_hex(mi));
	mbt_metainfo_free(mi);

	seed = new_session(fs);
	mbt_storage_unref(fs);
	assert(mbt_session_add_torrent_buf(seed, enc, enc_len, NULL, &st) == 0);
	test_wait_verified(ev, st);
	assert(mbt_torrent_complete(st));

	leech = new_session(mbt_storage_memory_storage(lm));
	assert(mbt_session_add_magnet(leech, uri, NULL, &lt) == 0);
	end = time(NULL) + WAIT_SEC;
	while (!mbt_torrent_complete(lt) && time(NULL) < end)
		mbt_ev_step(ev, 10);
	printf("dht_v2: %s %s: have %u of %u\n", v2_only ? "v2-only" : "hybrid", which,
	       mbt_torrent_have_count(lt), mbt_torrent_piece_count(lt));
	assert(mbt_torrent_complete(lt));
	assert(memcmp(mbt_storage_memory_data(lm), big, BIG_LEN) == 0);
	assert(memcmp(mbt_storage_memory_data(lm) + SMALL_OFF, small, SMALL_LEN) == 0);
	/* Every byte came from a peer that the DHT found. */
	mbt_torrent_bytes_by_source(lt, by);
	assert(by[MBT_SOURCE_DHT].downloaded >= BIG_LEN + SMALL_LEN);
	assert(by[MBT_SOURCE_DHT].downloaded == mbt_torrent_bytes_downloaded(lt));

	mbt_session_free(leech);
	mbt_session_free(seed);
	mbt_dht_free(hub);
	mbt_storage_memory_destroy(lm);
	free(enc);
}

int
main(void)
{
	char p[300];

	setvbuf(stdout, NULL, _IONBF, 0);
	for (size_t i = 0; i < BIG_LEN; i++)
		big[i] = (uint8_t)(i * 7 + i / 999);
	for (size_t i = 0; i < SMALL_LEN; i++)
		small[i] = (uint8_t)(i * 3 + 1);
	assert(mkdtemp(tmpdir));
	snprintf(p, sizeof(p), "%s/d", tmpdir);
	assert(mkdir(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/d/sub", tmpdir);
	assert(mkdir(p, 0755) == 0);
	put("d/big", big, BIG_LEN);
	put("d/sub/small", small, SMALL_LEN);

	assert(mbt_ev_new_default(&ev) == 0);

	run(1, "v2");       /* v2-only: one swarm, the v2 hash */
	run(0, "v2");       /* hybrid, found by its v2 hash */
	run(0, "v1");       /* hybrid, found by its v1 hash */

	mbt_ev_destroy(ev);
	snprintf(p, sizeof(p), "rm -rf %s", tmpdir);
	assert(system(p) == 0);
	puts("dht_v2: ok");
	return 0;
}
