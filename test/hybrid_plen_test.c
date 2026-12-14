// SPDX-License-Identifier: ISC
/* The piece length table of the pirateface packing standard, at its edges. */
#include <assert.h>
#include <stdio.h>

#include "hybrid.h"

int
main(void)
{
	static const struct { unsigned long long total; unsigned plen; } t[] = {
		{0, 1u << 18},
		{524288000ULL, 1u << 18},
		{524288001ULL, 1u << 19},
		{1048576000ULL, 1u << 19},
		{1048576001ULL, 1u << 20},
		{67108864000ULL, 1u << 25},
		{67108864001ULL, 1u << 26},
		{3825205248000ULL, 1u << 26},
		{3825205248001ULL, 1u << 27},
		{7650410496000ULL, 1u << 27},
		{7650410496001ULL, 1u << 28},
		{1ULL << 50, 1u << 28},
	};

	for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		if (hybrid_piece_length(t[i].total) != t[i].plen)
			printf("total %llu: got %u, want %u\n", t[i].total,
			       hybrid_piece_length(t[i].total), t[i].plen);
		assert(hybrid_piece_length(t[i].total) == t[i].plen);
	}
	puts("hybrid_plen: ok");
	return 0;
}
