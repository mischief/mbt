// SPDX-License-Identifier: ISC
/* mbt_session_free closes the event loop that mbt_session_default made. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "mbt/session.h"

/* The lowest free descriptor. It rises when a descriptor leaks. */
static int
next_fd(void)
{
	int fd = dup(0);

	assert(fd >= 0);
	close(fd);
	return fd;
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
		mbt_session_free(s);
		assert(next_fd() == first);
	}
	rmdir(dir);
	printf("PASS\n");
	return 0;
}
