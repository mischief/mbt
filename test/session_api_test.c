// SPDX-License-Identifier: ISC
/*
 * Session calls with bad or edge arguments: rate limits, a bad magnet, a
 * tracker index out of range, a torrent from another session, and the
 * removal of a torrent the session does not have.
 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/session.h"
#include "mbt/torrent.h"

#define HASH "abababababababababababababababababababab"

int
main(void)
{
	struct mbt_session_config cfg = {.disable_utp = 1, .download_rate = 5000};
	struct mbt_session *s, *other;
	struct mbt_tracker_status ts;
	struct mbt_torrent *t, *ot;
	struct mbt_infohash *ih;
	struct mbt_ev *ev;

	assert(mbt_ev_new_default(&ev) == 0);
	cfg.ev = ev;
	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_dht(s);
	mbt_session_disable_lsd(s);

	/* Rates: from the config, then set, changed and cleared. */
	assert(mbt_session_download_rate(s) == 5000 && mbt_session_upload_rate(s) == 0);
	mbt_session_set_upload_rate(s, 1000);
	mbt_session_set_download_rate(s, 0);
	assert(mbt_session_upload_rate(s) == 1000 && mbt_session_download_rate(s) == 0);
	mbt_session_set_upload_rate(s, 2000);
	mbt_session_set_download_rate(s, 3000);
	assert(mbt_session_upload_rate(s) == 2000 && mbt_session_download_rate(s) == 3000);
	mbt_session_set_upload_rate(s, 0);
	assert(mbt_session_upload_rate(s) == 0);

	/* A bad magnet adds nothing. */
	assert(mbt_session_add_magnet(s, "magnet:?xt=urn:btih:xyz", NULL, &t) < 0);
	assert(mbt_session_torrent_count(s) == 0);

	/* Tracker status: an index past the list, and a torrent not here. */
	assert(mbt_session_add_magnet(s, "magnet:?xt=urn:btih:" HASH
	    "&tr=http%3A%2F%2Ft.invalid%2Fannounce", NULL, &t) == 0);
	assert(mbt_session_torrent_tracker_status(s, t, 0, &ts) == 0);
	assert(strcmp(ts.url, "http://t.invalid/announce") == 0);
	assert(mbt_session_torrent_tracker_status(s, t, 1, &ts) == -ENOENT);
	assert(mbt_session_torrent_tracker_status(s, t, -1, &ts) == -ENOENT);
	assert(mbt_session_new(&other, &cfg) == 0);
	assert(mbt_infohash_new(&ih, MBT_INFOHASH_SHA1, HASH) == 0);
	assert(mbt_session_add_infohash(other, ih, NULL, &ot) == 0);
	assert(mbt_session_torrent_tracker_status(s, ot, 0, &ts) == -ENOENT);
	mbt_session_free(other);

	/* The same magnet again is the same torrent. */
	struct mbt_torrent *again;
	assert(mbt_session_add_magnet(s, "magnet:?xt=urn:btih:" HASH, NULL, &again) == 0);
	assert(again == t && mbt_session_torrent_count(s) == 1);

	/* Remove: once, then it is gone. */
	assert(mbt_session_remove_torrent(s, ih) == 0);
	assert(mbt_session_remove_torrent(s, ih) == -ENOENT);
	mbt_infohash_unref(ih);

	mbt_session_free(s);
	mbt_ev_destroy(ev);
	puts("session_api: ok");
	return 0;
}
