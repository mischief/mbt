// SPDX-License-Identifier: ISC
#include "mbt/event.h"

int
mbt_ev_new_default(struct mbt_ev **out)
{
#if defined(HAVE_SD_EVENT)
	return mbt_ev_sd_new(out);
#elif defined(HAVE_LIBEVENT)
	return mbt_ev_libevent_new(out);
#else
	return mbt_ev_new_pollable(out);
#endif
}
