// SPDX-License-Identifier: ISC
#ifndef MBT_PEER_SOURCE_H
#define MBT_PEER_SOURCE_H

#include <stdint.h>

enum mbt_peer_source {
	MBT_SOURCE_TRACKER,
	MBT_SOURCE_DHT,
	MBT_SOURCE_PEX,
	MBT_SOURCE_LSD,
	MBT_SOURCE_INCOMING,
	MBT_SOURCE_MANUAL,
	MBT_SOURCE_MAGNET,
};

#define MBT_SOURCE_COUNT (MBT_SOURCE_MAGNET + 1)

/* Bytes of piece data for one source. Peers that left stay in the totals. */
struct mbt_source_bytes {
	uint64_t downloaded;
	uint64_t uploaded;
};

#endif
