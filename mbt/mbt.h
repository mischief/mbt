// SPDX-License-Identifier: ISC
/* libmbt — BitTorrent toolkit library */
#ifndef MBT_H
#define MBT_H

#include <mbt/event.h>
#include <mbt/conn.h>
#include <mbt/session.h>
#include <mbt/torrent.h>
#include <mbt/storage.h>
#include <mbt/log.h>
#include <mbt/export.h>

/* The library version, such as "0.2.0". MBT_VERSION in mbt/version.h is the
 * version a program was built against. */
MBT_API const char *mbt_version(void);

#endif
