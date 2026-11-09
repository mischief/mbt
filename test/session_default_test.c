// SPDX-License-Identifier: ISC
/*
 * mbt_session_free closes the event loop that mbt_session_default made.
 * A torrent in a default session uses the rarest-first picker.
 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "mbt/infohash.h"
#include "mbt/picker.h"
#include "mbt/session.h"
#include "mbt/torrent.h"

/* The lowest free descriptor. It rises when a descriptor leaks. */
static int
next_fd(void)
{
	int fd = dup(0);

	assert(fd >= 0);
	close(fd);
	return fd;
}

static void
check_picker(struct mbt_session *s)
{
	struct mbt_infohash *ih;
	struct mbt_torrent *t;

	assert(mbt_infohash_new(&ih, MBT_INFOHASH_SHA1,
	    "6f4370df4304609a8793ce2b59178dcc8febf5e2") == 0);
	assert(mbt_session_add_infohash(s, ih, NULL, NULL) == 0);
	t = mbt_session_find_torrent(s, ih);
	assert(t != NULL);
	assert(mbt_torrent_picker(t) == mbt_picker_rarest);
	mbt_infohash_unref(ih);
}

int
main(void)
{
	char dir[] = "/tmp/mbt-default-XXXXXX";
	int first = next_fd();

	assert(mkdtemp(dir) != NULL);
	for (int i = 0; i < 4; i++) {
		struct mbt_session *s;
		int rv = mbt_session_default(&s, dir);

		if (rv == -EADDRINUSE) {
			printf("SKIP: port 6881 busy\n");
			rmdir(dir);
			return 77;
		}
		assert(rv == 0);
		if (i == 0)
			check_picker(s);
		mbt_session_free(s);
		assert(next_fd() == first);
	}
	rmdir(dir);
	printf("PASS\n");
	return 0;
}
