// SPDX-License-Identifier: ISC
/*
 * Fuzz target: the .resume file of the file state backend. The harness reads
 * each field as the session does, and gives the have data to a torrent on
 * memory storage. No path or host from the input is used. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#include <mbt/event.h>
#include <mbt/infohash.h>
#include <mbt/metainfo.h>
#include <mbt/state.h>
#include <mbt/storage.h>
#include <mbt/torrent.h>

#ifndef __AFL_FUZZ_TESTCASE_LEN
  ssize_t fuzz_len;
  #define __AFL_FUZZ_TESTCASE_LEN fuzz_len
  unsigned char fuzz_buf[1024000];
  #define __AFL_FUZZ_TESTCASE_BUF fuzz_buf
  #define __AFL_FUZZ_INIT() void sync(void);
  #define __AFL_LOOP(x) ((fuzz_len = read(0, fuzz_buf, sizeof(fuzz_buf))) > 0 ? 1 : 0)
  #define __AFL_INIT() sync()
#endif

__AFL_FUZZ_INIT()

/* One file of 40000 bytes in three pieces. */
static const char torrent[] =
    "d4:infod6:lengthi40000e4:name1:f12:piece lengthi16384e6:pieces60:"
    "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxee";

static struct mbt_ev *ev;
static struct mbt_infohash *ih;
static const void *info;
static size_t info_len;
static size_t seen;

static int
write_file(const char *path, const void *data, size_t len)
{
	FILE *fp = fopen(path, "wb");

	if (!fp)
		return -1;
	if (fwrite(data, 1, len, fp) != len) {
		fclose(fp);
		return -1;
	}
	return fclose(fp);
}

static int
on_entry(const struct mbt_state_entry *e, void *arg)
{
	static const uint8_t peer_id[20];
	struct mbt_storage_memory *mem;
	struct mbt_torrent *t = NULL;

	(void)arg;
	if (e->data_dir)
		seen += strlen(e->data_dir);
	for (int i = 0; i < e->tracker_count; i++)
		seen += strlen(e->trackers[i]);
	for (int i = 0; i < e->webseed_count; i++)
		seen += strlen(e->webseeds[i]);
	seen += (size_t)e->added;

	if ((mem = mbt_storage_memory_new()) == NULL)
		return 0;
	struct mbt_torrent_config cfg = {
		.ev = ev, .ih = ih, .peer_id = peer_id,
		.storage = mbt_storage_memory_storage(mem),
		.resume = e->resume, .resume_len = e->resume_len,
	};
	if (mbt_torrent_new(&t, &cfg) == 0) {
		mbt_torrent_set_metadata(t, info, info_len);
		for (int k = 0; k < 4; k++)
			mbt_ev_step(ev, 0);
		mbt_torrent_free(t);
	}
	mbt_storage_memory_destroy(mem);
	return 0;
}

int
main(void)
{
	char dir[64], tpath[96], rpath[96];
	struct mbt_metainfo *mi = NULL;

	snprintf(dir, sizeof(dir), "/dev/shm/mbt-fuzz-state-XXXXXX");
	if (!mkdtemp(dir)) {
		snprintf(dir, sizeof(dir), "/tmp/mbt-fuzz-state-XXXXXX");
		if (!mkdtemp(dir))
			return 1;
	}
	snprintf(tpath, sizeof(tpath), "%s/f.torrent", dir);
	snprintf(rpath, sizeof(rpath), "%s/f.resume", dir);
	if (write_file(tpath, torrent, sizeof(torrent) - 1) < 0 ||
	    mbt_metainfo_parse(&mi, torrent, sizeof(torrent) - 1) < 0)
		return 1;
	ih = mbt_infohash_ref(mbt_metainfo_infohash(mi));
	info = mbt_metainfo_raw_info(mi, &info_len);

#ifdef __AFL_HAVE_MANUAL_CONTROL
	__AFL_INIT();
#endif
	/* After the fork: sd-event does not work in a child of its creator. */
	if (mbt_ev_new_pollable(&ev) < 0)
		return 1;
	unsigned char *buf = __AFL_FUZZ_TESTCASE_BUF;

	while (__AFL_LOOP(10000)) {
		size_t len = (size_t)__AFL_FUZZ_TESTCASE_LEN;
		struct mbt_state *st = NULL;

		if (len < 1 || write_file(rpath, buf, len) < 0)
			continue;
		if (mbt_state_open(&st, dir) < 0)
			continue;
		mbt_state_file_ops()->enumerate(st, on_entry, NULL);
		mbt_state_close(st);
	}
	mbt_ev_destroy(ev);
	mbt_infohash_unref(ih);
	mbt_metainfo_free(mi);
	unlink(tpath);
	unlink(rpath);
	rmdir(dir);
	return 0;
}
