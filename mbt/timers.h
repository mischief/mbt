// SPDX-License-Identifier: ISC
#ifndef MBT_TIMERS_H
#define MBT_TIMERS_H

/* Timer configuration in milliseconds; 0 = the default. */
struct mbt_timers {
	int maintain_interval_ms;   /* default 5000 */
	int choke_interval_ms;      /* default 10000 */
	int pex_interval_ms;        /* default 60000 */
	int request_timeout_ms;     /* default 15000 */
	int keepalive_interval_ms;  /* default 120000 */
	int snub_timeout_ms;        /* default 60000: no data from a peer, so it is snubbed; whole seconds */
	int dht_refresh_ms;         /* default 900000 (15 min) */
	int lsd_interval_ms;        /* LSD, each torrent; default 300000 (5 min), 5 packets each */
	int tracker_interval_ms;    /* default 1800000 (30 min) */
	int connect_timeout_ms;     /* default 10000 */
	int accept_timeout_ms;      /* default 30000: an accepted peer must send a BT handshake */
	int announce_retry_ms;      /* default 5000: first retry of a failed announce, doubles to 300 s */
	int dht_retry_ms;           /* default 10000: DHT lookup again for a download with under 5 peers */
	int tracker_min_interval_ms; /* default 5000: the shortest tracker interval to obey */
};

#endif
