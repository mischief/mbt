// SPDX-License-Identifier: ISC
#ifndef MBT_SESSION_H
#define MBT_SESSION_H

#include "dht.h"
#include "export.h"

#include <stdint.h>
#include <stddef.h>
#include <time.h>

#include "peer_source.h"
#include "storage.h"
#include "picker.h"
#include "tracker.h"
#include "webseed.h"

struct mbt_session;
struct mbt_ev;
struct mbt_torrent;
struct mbt_infohash;
struct mbt_state_ops;

#include "timers.h"

/* Session configuration — caller's policy choices */
struct mbt_add_torrent_cfg {
	struct mbt_storage *storage; /* torrent takes a reference; NULL = use default_storage */
	int no_storage;             /* add with no storage; see mbt_torrent_set_storage */
	const char *data_dir;       /* passed to mbt_torrent_data_dir(); NULL = unknown */
	struct mbt_webseed_policy webseed; /* mode DEFAULT = session policy */
	int no_upload;              /* send no pieces; see mbt_torrent_set_no_upload */
	/* The data is whole: no verify at start, and each piece is hashed at its
	 * first upload. A piece that does not match stops the torrent with EIO. */
	int seed;
	/* Session DHT lookups and announces for it: 0 = session default, 1 = on,
	 * -1 = off. Off leaves mbt_session_dht for the caller to use. */
	int dht;
	const void *resume;         /* from mbt_torrent_resume_data; copied */
	size_t resume_len;
};

/* MSE/PE policy for peer connections. */
enum mbt_encryption {
	MBT_ENCRYPTION_PREFER = 0, /* dial with MSE, then plaintext if that fails; accept both */
	MBT_ENCRYPTION_REQUIRE,    /* RC4 only, in both directions */
	MBT_ENCRYPTION_DISABLE,    /* plaintext only, in both directions */
};

struct mbt_session_config {
	struct mbt_ev *ev;

	/* default storage inherited by all torrents; override per-torrent via mbt_add_torrent_cfg */
	struct mbt_storage *default_storage; /* session takes a reference */
	const char *default_data_dir; /* passed to mbt_torrent_data_dir() for all torrents */

	/* optional persistence layer */
	const struct mbt_state_ops *state_ops;
	void *state_ctx;

	mbt_picker_fn picker;
	void *picker_ctx;

	uint16_t listen_port;  /* 0 = bind a free port; see mbt_session_listen_port */
	int disable_tcp;       /* don't accept/dial TCP peers */
	int disable_utp;       /* don't start uTP context, don't dial uTP peers */
	int max_peers;         /* max peers per torrent (0 = default 30) */
	int max_connections;   /* peers, dials and accepts in all torrents; 0 = no limit */
	int max_pieces_per_peer; /* active pieces per peer (0 = default 4) */
	int min_peers_before_download; /* hold off requesting until this many peers connected (0 = off) */
	int reqq;              /* max outstanding requests we accept (0 = don't advertise) */
	int max_pipeline;      /* max in-flight requests per peer (0 = default 512) */
	int mbt_lsd_announce;      /* if nonzero, periodically multicast our infohashes via LSD */
	int enable_pcp;        /* if nonzero, map listen_port via PCP (RFC 6887), announce the map */
	const char *pcp_gateway; /* NULL = auto-detect */
	mbt_http_fn http;      /* HTTP callback for HTTP/HTTPS trackers (NULL = disabled) */
	void *http_arg;
	/* Runs first in mbt_session_free, with http_arg. May be NULL. It must fail pending requests. */
	void (*http_free)(void *arg);
	int announce_rate;     /* torrents announced per second, to all their trackers; 0 = 20 */
	struct mbt_dht_config dht;  /* for mbt_session_enable_dht; ev and port are ignored */
	int dht_no_bootstrap;       /* no default node; use mbt_session_dht_bootstrap */
	int dht_no_torrents;        /* no DHT lookups for torrents unless an add sets dht */
	int dht_session_lookups;    /* lookups the session runs at once; 0 = 6 */

	struct mbt_timers timers;  /* 0-initialized = all defaults */

	uint64_t upload_rate;    /* bytes/sec, 0 = unlimited */
	uint64_t download_rate;  /* bytes/sec, 0 = unlimited */

	/* uTP in-flight window in packets (0 = library default 32). Clamped to
	 * [8, 1024] and rounded up to a power of two. The single uTP
	 * memory-vs-throughput knob. */
	uint32_t utp_window_pkts;

	enum mbt_encryption encryption;

	/* Web seeds need both hooks. http_free must fail pending ranges. */
	mbt_http_range_fn http_range;
	mbt_http_range_cancel_fn http_range_cancel;
	void *http_range_arg;
	struct mbt_webseed_policy webseed; /* see mbt_webseed(3) */
	int webseed_max_requests;          /* in the session at once (0 = default 16) */
};

/* Session lifecycle */
MBT_API int mbt_session_new(struct mbt_session **out, struct mbt_session_config *cfg);
MBT_API void mbt_session_free(struct mbt_session *s);

/*
 * Sensible defaults: platform event backend, file storage at `path`,
 * rarest-first piece picker, listen on port 6881.
 */
MBT_API int mbt_session_default(struct mbt_session **out, const char *path);

/* Event loop — only needed if caller doesn't run their own */
MBT_API int mbt_session_run(struct mbt_session *s);
MBT_API void mbt_session_stop(struct mbt_session *s);

/*
 * Add torrents. cfg may be NULL for defaults. out may be NULL; on success it
 * gets the torrent. The session owns the torrent. Adding a torrent the session
 * has returns that torrent, and cfg has no effect.
 */
MBT_API int mbt_session_add_torrent_file(struct mbt_session *s, const char *path,
                                          struct mbt_add_torrent_cfg *cfg,
                                          struct mbt_torrent **out);
MBT_API int mbt_session_add_torrent_buf(struct mbt_session *s, const void *data, size_t len,
                                         struct mbt_add_torrent_cfg *cfg,
                                         struct mbt_torrent **out);
MBT_API int mbt_session_add_magnet(struct mbt_session *s, const char *uri,
                                    struct mbt_add_torrent_cfg *cfg,
                                    struct mbt_torrent **out);
MBT_API int mbt_session_add_infohash(struct mbt_session *s, struct mbt_infohash *ih,
                                      struct mbt_add_torrent_cfg *cfg,
                                      struct mbt_torrent **out);

/* Remove/query */
MBT_API int mbt_session_remove_torrent(struct mbt_session *s, struct mbt_infohash *ih);
MBT_API struct mbt_torrent *mbt_session_find_torrent(struct mbt_session *s, struct mbt_infohash *ih);
MBT_API int mbt_session_torrent_count(struct mbt_session *s);
MBT_API struct mbt_torrent *mbt_session_torrent_first(struct mbt_session *s);
MBT_API struct mbt_torrent *mbt_session_torrent_next(struct mbt_session *s, struct mbt_torrent *after);
MBT_API int mbt_session_torrent_tracker_count(struct mbt_session *s, struct mbt_torrent *t);
MBT_API const char *mbt_session_torrent_tracker(struct mbt_session *s, struct mbt_torrent *t, int idx);
MBT_API int mbt_session_add_tracker(struct mbt_session *s, struct mbt_torrent *t, const char *url);

/* The state of one tracker of a torrent. Times are time(NULL) values, 0 for never. */
struct mbt_tracker_status {
	const char *url;        /* valid while the torrent is in the session */
	time_t last_announce;   /* last announce sent, not counting stopped and completed */
	time_t last_reply;      /* last answer, good or bad */
	int error;              /* 0, or the -errno of the last answer */
	int failures;           /* bad answers since the last good one */
	int interval;           /* seconds, from the last good answer */
	int peers;              /* peers in the last good answer */
	int pending;            /* an announce waits for an answer */
};
/* -ENOENT for an unknown torrent or a bad idx. */
MBT_API int mbt_session_torrent_tracker_status(struct mbt_session *s, struct mbt_torrent *t,
                                               int idx, struct mbt_tracker_status *out);
MBT_API void mbt_session_add_tracker_fallbacks(struct mbt_session *s, struct mbt_torrent *t);

/* Peer discovery — enable/disable sources */
MBT_API int mbt_session_enable_lsd(struct mbt_session *s);
MBT_API void mbt_session_disable_lsd(struct mbt_session *s);
MBT_API int mbt_session_enable_dht(struct mbt_session *s);
MBT_API int mbt_session_enable_dht_local(struct mbt_session *s);
MBT_API void mbt_session_disable_dht(struct mbt_session *s);
/*
 * Send event=stopped for all torrents, and stop announcing. Returns the
 * replies to wait for. Run the event loop until mbt_session_stops_pending is
 * 0, or a short time, before mbt_session_free: free drops what is in flight.
 * Removing a torrent sends its event=stopped too.
 */
MBT_API int mbt_session_stop_announce(struct mbt_session *s);
MBT_API int mbt_session_stops_pending(struct mbt_session *s);

/* Totals for this run, from peers. They include removed torrents. */
MBT_API uint64_t mbt_session_bytes_downloaded(struct mbt_session *s);
MBT_API uint64_t mbt_session_bytes_uploaded(struct mbt_session *s);

struct mbt_session_stats {
	int torrents;
	int dht_nodes;            /* -1 when DHT is off */
	uint64_t lsd_announces;   /* LSD packets from other clients */
	uint64_t lsd_peers;       /* peers in them for our torrents */
	uint64_t bytes_downloaded;
	uint64_t bytes_uploaded;
	int connections;          /* peers, dials and accepts now */
	int webseed_requests;     /* web seed requests now */
	int webseed_waiting;      /* torrents that wait for a web seed request slot */
	uint64_t webseed_waits;   /* asks for a web seed slot that found none */
	uint64_t dials_capped;    /* dials not made at max_connections */
	uint64_t accepts_capped;  /* accepts closed at max_connections */
	uint64_t same_nat_skipped; /* dials not made to our public address */
	int hairpin;              /* our NAT hairpins: 1 yes, 0 no, -1 not known */
};
MBT_API void mbt_session_stats(struct mbt_session *s, struct mbt_session_stats *out);
/* Fill out[MBT_SOURCE_COUNT], indexed by enum mbt_peer_source. */
MBT_API void mbt_session_bytes_by_source(struct mbt_session *s, struct mbt_source_bytes *out);
MBT_API int mbt_session_dht_bootstrap(struct mbt_session *s, const char *addr, uint16_t port);
MBT_API void mbt_session_dht_get_peers(struct mbt_session *s, struct mbt_infohash *ih);
MBT_API uint16_t mbt_session_dht_port(struct mbt_session *s);
/*
 * The session's DHT node, or NULL when DHT is off. It stays valid until
 * mbt_session_disable_dht or mbt_session_free. Do not free it. Its pending
 * searches and publishes then end with -ECANCELED.
 */
MBT_API struct mbt_dht *mbt_session_dht(struct mbt_session *s);
MBT_API uint16_t mbt_session_listen_port(struct mbt_session *s);
/*
 * State our public address, and our mapped port there or 0. A dial to that
 * address and port is a dial to us. See mbt_session(3) for hairpin NAT.
 */
MBT_API int mbt_session_set_external_addr(struct mbt_session *s, const char *addr,
                                          uint16_t port);
/* flags: bit 0x04 = peer supports uTP (from PEX added.f) */
MBT_API int mbt_session_add_peer(struct mbt_session *s, struct mbt_infohash *ih,
                         const char *addr, uint16_t port, enum mbt_peer_source source,
                         uint8_t flags);

/* Manually trigger re-announce to all trackers (or specific torrent if ih != NULL) */
MBT_API int mbt_session_reannounce(struct mbt_session *s, struct mbt_infohash *ih);

/* Callbacks for session-level events (optional) */
struct mbt_session_callbacks {
	void (*on_torrent_complete)(struct mbt_session *s, struct mbt_torrent *t, void *arg);
	void (*on_torrent_error)(struct mbt_session *s, struct mbt_torrent *t, int err, void *arg);
	void (*on_torrent_metadata)(struct mbt_session *s, struct mbt_torrent *t, void *arg);
	/* LSD: called for each discovered infohash. Return 1 to add torrent + connect, 0 to ignore. */
	int (*on_lsd_announce)(struct mbt_session *s, struct mbt_infohash *ih,
	                       const char *addr, uint16_t port, void *arg);
	void *arg;
};

MBT_API int mbt_session_set_callbacks(struct mbt_session *s, struct mbt_session_callbacks *cb);

/* Rate limiting — 0 = unlimited, adjustable at runtime */
/* PCP port map state. */
struct mbt_pcp_status {
	int enabled;              /* enable_pcp was set and the session listens */
	char gateway[46];         /* the gateway in use, "" when none was found */
	int error;                /* -errno from the last gateway search, or 0 */
	int result;               /* PCP result of the last reply, -1 before one */
	char external_addr[46];   /* "" until a map works */
	uint16_t external_port;
};

MBT_API int mbt_session_pcp_status(struct mbt_session *s, struct mbt_pcp_status *out);

MBT_API void mbt_session_set_upload_rate(struct mbt_session *s, uint64_t bytes_per_sec);
MBT_API void mbt_session_set_download_rate(struct mbt_session *s, uint64_t bytes_per_sec);
MBT_API uint64_t mbt_session_upload_rate(struct mbt_session *s);
MBT_API uint64_t mbt_session_download_rate(struct mbt_session *s);

#endif
