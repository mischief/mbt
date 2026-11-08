// SPDX-License-Identifier: ISC
/* The version string, its parts and the peer id prefix agree. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "mbt/mbt.h"
#include "version.h"

int
main(void)
{
	char want[32], prefix[16];

	assert(strcmp(mbt_version(), MBT_VERSION) == 0);
	snprintf(want, sizeof(want), "%d.%d.%d", MBT_VERSION_MAJOR, MBT_VERSION_MINOR,
	         MBT_VERSION_PATCH);
	assert(strcmp(want, MBT_VERSION) == 0);
	snprintf(prefix, sizeof(prefix), "-MB%d%d%02d-", MBT_VERSION_MAJOR, MBT_VERSION_MINOR,
	         MBT_VERSION_PATCH);
	assert(strlen(MBT_PEER_ID_PREFIX) == 8);
	assert(strcmp(prefix, MBT_PEER_ID_PREFIX) == 0);
	puts("version: ok");
	return 0;
}
