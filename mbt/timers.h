// SPDX-License-Identifier: ISC
#ifndef MBT_TIMERS_H
#define MBT_TIMERS_H

/* Timer configuration — all values in seconds, 0 = use default */
struct mbt_timers {
	int maintain_interval;   /* default 5 */
	int choke_interval;      /* default 10 */
	int pex_interval;        /* default 60 */
	int request_timeout;     /* default 15 */
	int keepalive_interval;  /* default 120 */
	int snub_timeout;        /* default 60 — no data from peer = snubbed */
	int dht_refresh;         /* default 900 (15 min) */
	int lsd_interval;        /* LSD, each torrent; default 300 (5 min), 5 packets each */
	int tracker_interval;    /* default 1800 (30 min) */
	int connect_timeout;     /* default 10 */
	int accept_timeout;      /* default 30: accepted peer must send a BT handshake */
	int announce_retry;      /* default 5: first retry of a failed announce, doubles to 300 */
	int dht_retry;           /* default 10: DHT lookup again for a download with under 5 peers */
	int tracker_min_interval; /* default 5: the shortest tracker interval to obey */
};

#endif
