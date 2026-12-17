// SPDX-License-Identifier: ISC
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>

#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/http_curl.h"
#include "mbt/session.h"
#include "mbt/torrent.h"
#include "mbt/tracker.h"
#include "mbt/log.h"
#include "mbt/picker.h"
#include "mbt/storage.h"
#include "tools/args.h"
#include "banned.h"

struct mbt_torrent;

#define STOP_WAIT_STEPS 30 /* 3 seconds at 100 ms */

static struct mbt_session *session;
static int seed_mode;
static int no_progress;
static const char *meta_dir; /* -m: write the .torrent here, then stop */
static int meta_dfd = -1;
static int meta_failed = 1;

/* --- Callbacks --- */

#define RATE_SLOTS 10  /* 1 slot per second, 10s window */

static uint64_t rate_slots[RATE_SLOTS];
static int rate_idx;
static uint64_t rate_last_sec;
static uint64_t start_ms;   /* a short fetch fills less than the window */
static uint64_t got_bytes;

static uint64_t
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static float
rate_kbps(uint64_t now)
{
	uint64_t total = 0, span = now - start_ms;

	for (int i = 0; i < RATE_SLOTS; i++)
		total += rate_slots[i];
	if (span > RATE_SLOTS * 1000)
		span = RATE_SLOTS * 1000;
	if (span < 100)
		span = 100;
	return (float)total * 1000.0f / (float)span / 1024.0f; /* KB/s */
}

static void
on_piece(struct mbt_torrent *t, uint32_t piece, void *arg)
{
	(void)arg;

	/* Padding is not data, so it counts toward neither the rate nor the total. */
	uint64_t plen = mbt_torrent_piece_data_length(t, piece);
	uint64_t now = now_ms();
	uint64_t sec = now / 1000;

	/* Advance slots if time moved forward */
	while (rate_last_sec && sec > rate_last_sec) {
		rate_last_sec++;
		rate_idx = (rate_idx + 1) % RATE_SLOTS;
		rate_slots[rate_idx] = 0;
	}
	if (!rate_last_sec)
		rate_last_sec = sec;
	rate_slots[rate_idx] += plen;
	got_bytes += plen;

	if (!no_progress)
		fprintf(stderr, "\r%.1f%% [%u/%u pieces, %d peers] %.0f KB/s   ",
		        mbt_torrent_progress(t) * 100.0f,
		        mbt_torrent_have_count(t),
		        mbt_torrent_piece_count(t),
		        mbt_torrent_peer_count(t),
		        rate_kbps(now));
}

static void
on_verify_progress(struct mbt_torrent *t, uint32_t piece, int have, void *arg)
{
	(void)arg; (void)piece; (void)have;
	if (!no_progress)
		fprintf(stderr, "\rverifying: %u/%u pieces (%.1f%%)   ",
		        mbt_torrent_have_count(t),
		        mbt_torrent_piece_count(t),
		        mbt_torrent_progress(t) * 100.0f);
}

static void
on_verify_complete(struct mbt_torrent *t, void *arg)
{
	(void)arg;
	if (no_progress) return;
	if (mbt_torrent_complete(t))
		fprintf(stderr, "\rresume complete: %s (%u pieces)\n",
		        mbt_torrent_name(t), mbt_torrent_have_count(t));
	else
		fprintf(stderr, "\rresumed %u/%u pieces, downloading remainder\n",
		        mbt_torrent_have_count(t), mbt_torrent_piece_count(t));
}

static void
on_complete(struct mbt_torrent *t, void *arg)
{
	(void)arg;
	double secs = (double)(now_ms() - start_ms) / 1000.0;

	fprintf(stderr, "\ndownload complete: %s, %llu KB in %.2f s, %.0f KB/s\n",
	        mbt_torrent_name(t), (unsigned long long)(got_bytes / 1024), secs,
	        secs > 0 ? (double)got_bytes / 1024.0 / secs : 0.0);
	if (!seed_mode)
		mbt_session_stop(session);
	else
		fprintf(stderr, "seeding...\n");
}

/* -m: write d4:info...e to <infohash>.torrent, then stop. */
static void
on_metadata(struct mbt_torrent *t, void *arg)
{
	char hex[65], name[80];
	const void *info;
	size_t len;
	FILE *fp = NULL;
	int fd;

	(void)arg;
	info = mbt_torrent_metadata(t, &len);
	mbt_infohash_string(mbt_torrent_infohash(t), hex, sizeof(hex));
	snprintf(name, sizeof(name), "%s.torrent", hex);
	fd = openat(meta_dfd, name, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0 && (fp = fdopen(fd, "wb")) == NULL)
		close(fd);
	if (fp == NULL) {
		warn("%s/%s", meta_dir, name);
	} else {
		fputs("d4:info", fp);
		fwrite(info, 1, len, fp);
		fputs("e", fp);
		if (fclose(fp) != 0) {
			warn("%s/%s", meta_dir, name);
		} else {
			printf("%s/%s\n", meta_dir, name);
			meta_failed = 0;
		}
	}
	mbt_session_stop(session);
}

static void
on_signal(int sig)
{
	(void)sig;
	fprintf(stderr, "\ninterrupted, shutting down...\n");
	mbt_session_stop(session);
}

static void
usage(const char *prog)
{
	fprintf(stderr, "usage: %s [-dFmRqDPSLTU] [-b host:port] [-e mode] [-l port] [-o dir] [-p max_peers] [-r KB/s] [-s strategy] [-w url] [-W pkts] <file.torrent | magnet:?... | infohash>\n", prog);
	fprintf(stderr, "  -d            enable debug logging\n");
	fprintf(stderr, "  -R            enable trace logging (all components, very verbose)\n");
	fprintf(stderr, "  -q            suppress progress output\n");
	fprintf(stderr, "  -D            enable DHT\n");
	fprintf(stderr, "  -b host:port  DHT bootstrap node, in place of the default; implies -D\n");
	fprintf(stderr, "  -F            no fallback public trackers\n");
	fprintf(stderr, "  -L            disable LSD (Local Service Discovery)\n");
	fprintf(stderr, "  -m            fetch only the metadata: write <infohash>.torrent to dir\n");
	fprintf(stderr, "  -P            enable PCP port mapping\n");
	fprintf(stderr, "  -S            seed after download completes\n");
	fprintf(stderr, "  -T            disable TCP (uTP only)\n");
	fprintf(stderr, "  -U            disable uTP (TCP only)\n");
	fprintf(stderr, "  -e mode       MSE encryption: prefer (default), require or disable\n");
	fprintf(stderr, "  -l port       listen port (default: random)\n");
	fprintf(stderr, "  -o dir        download directory (default: .)\n");
	fprintf(stderr, "  -p N          max peers per torrent (default: 30)\n");
	fprintf(stderr, "  -r KB/s       download rate limit (default: unlimited)\n");
	fprintf(stderr, "  -s strategy   piece picker: rarest (default), sequential or random\n");
	fprintf(stderr, "  -w url        add a web seed; repeat for more\n");
	fprintf(stderr, "  -W pkts       uTP window size in packets (default: 32)\n");
	exit(1);
}

int
main(int argc, char *argv[])
{
	int rv, ch;
	struct mbt_http_curl *http = NULL;
	const char *download_dir = ".";
	int debug = 0;
	int trace = 0;
	int disable_tcp = 0;
	int disable_utp = 0;
	int no_lsd = 0;
	int no_fallback = 0;
	int use_dht = 0;
	char *boot_host = NULL;
	uint16_t boot_port = 0;
	int use_pcp = 0;
	int max_peers = 0;
	int utp_window = 0;
	enum mbt_encryption encryption = MBT_ENCRYPTION_PREFER;
	int listen_port = 0;
	uint64_t dl_rate = 0;
	mbt_picker_fn picker = mbt_picker_rarest;
	const char *webseeds[16];
	int nwebseeds = 0;

	while ((ch = getopt(argc, argv, "dhmqDFPSLRTUb:e:l:o:p:r:s:w:W:")) != -1) {
		switch (ch) {
		case 'w':
			if (nwebseeds == 16)
				errx(1, "too many web seeds");
			webseeds[nwebseeds++] = optarg;
			break;
		case 'd':
			debug = 1;
			break;
		case 'R':
			trace = 1;
			break;
		case 'T':
			disable_tcp = 1;
			break;
		case 'U':
			disable_utp = 1;
			break;
		case 'q':
			no_progress = 1;
			break;
		case 'S':
			seed_mode = 1;
			break;
		case 'L':
			no_lsd = 1;
			break;
		case 'D':
			use_dht = 1;
			break;
		case 'b': {
			char *colon = strrchr(optarg, ':');

			if (!colon || colon == optarg)
				errx(1, "-b wants host:port");
			*colon = '\0';
			boot_host = optarg;
			boot_port = (uint16_t)mbt_arg_int(colon + 1, 1, 65535);
			use_dht = 1;
			break;
		}
		case 'F':
			no_fallback = 1;
			break;
		case 'm':
			meta_dir = "";
			break;
		case 'P':
			use_pcp = 1;
			break;
		case 'e':
			if (strcmp(optarg, "prefer") == 0)
				encryption = MBT_ENCRYPTION_PREFER;
			else if (strcmp(optarg, "require") == 0)
				encryption = MBT_ENCRYPTION_REQUIRE;
			else if (strcmp(optarg, "disable") == 0)
				encryption = MBT_ENCRYPTION_DISABLE;
			else {
				fprintf(stderr, "unknown encryption: %s (use prefer, require or disable)\n", optarg);
				return 1;
			}
			break;
		case 'l':
			listen_port = mbt_arg_int(optarg, 0, UINT16_MAX);
			break;
		case 'o':
			download_dir = optarg;
			break;
		case 'p':
			max_peers = mbt_arg_int(optarg, 0, 1 << 16);
			break;
		case 'W':
			utp_window = mbt_arg_int(optarg, 0, 1024);
			break;
		case 'r':
			dl_rate = (uint64_t)mbt_arg_int(optarg, 0, INT32_MAX) * 1024;
			break;
		case 's':
			if (strcmp(optarg, "rarest") == 0)
				picker = mbt_picker_rarest;
			else if (strcmp(optarg, "random") == 0)
				picker = mbt_picker_random;
			else if (strcmp(optarg, "sequential") == 0)
				picker = mbt_picker_sequential;
			else {
				fprintf(stderr, "unknown picker: %s (use rarest, sequential or random)\n", optarg);
				return 1;
			}
			break;
		case 'h':
		default:
			usage(argv[0]);
		}
	}

	argc -= optind;
	argv += optind;

	if (argc < 1)
		usage(argv[-optind]);
	if (meta_dir) {
		meta_dir = download_dir;
		meta_dfd = open(meta_dir, O_RDONLY | O_DIRECTORY);
		if (meta_dfd < 0)
			err(1, "%s", meta_dir);
	}

	signal(SIGPIPE, SIG_IGN);
	start_ms = now_ms();
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	mbt_log_set(mbt_log_stderr, NULL);
	if (debug)
		mbt_log_set_debug(MBT_LOG_SESSION | MBT_LOG_TORRENT | MBT_LOG_PEER | MBT_LOG_DHT);
	if (trace)
		mbt_log_set_trace(MBT_LOG_ALL);

	struct mbt_session_config cfg = {0};
	rv = mbt_ev_new_default(&cfg.ev);
	if (rv < 0)
		errx(1, "event: %s", strerror(-rv));

	cfg.default_storage = mbt_storage_file_new(download_dir);
	cfg.picker = picker;
	cfg.listen_port = listen_port;
	rv = mbt_http_curl_new(&http, cfg.ev);
	if (rv < 0)
		errx(1, "http: %s", strerror(-rv));
	cfg.http = mbt_http_curl_fn;
	cfg.http_arg = http;
	cfg.http_range = mbt_http_curl_range_fn;
	cfg.http_range_cancel = mbt_http_curl_range_cancel;
	cfg.http_range_arg = http;
	cfg.http_free = mbt_http_curl_free;
	cfg.enable_pcp = use_pcp;
	cfg.download_rate = dl_rate;
	cfg.disable_tcp = disable_tcp;
	cfg.disable_utp = disable_utp;
	cfg.encryption = encryption;
	if (max_peers)
		cfg.max_peers = max_peers;
	if (utp_window)
		cfg.utp.window_pkts = utp_window;

	cfg.dht_no_bootstrap = boot_host != NULL;
	rv = mbt_session_new(&session, &cfg);
	if (rv < 0)
		errx(1, "session: %s", strerror(-rv));
	/* the session holds its own reference */
	mbt_storage_unref(cfg.default_storage);

	if (!no_lsd)
		mbt_session_enable_lsd(session);
	if (use_dht)
		mbt_session_enable_dht(session);
	if (boot_host && (rv = mbt_session_dht_bootstrap(session, boot_host, boot_port)) < 0)
		errx(1, "bootstrap %s:%u: %s", boot_host, boot_port, strerror(-rv));

	/* Add torrent or magnet */
	struct mbt_add_torrent_cfg add = {.no_storage = meta_dir != NULL};
	if (strncmp(argv[0], "magnet:", 7) == 0) {
		rv = mbt_session_add_magnet(session, argv[0], &add, NULL);
		if (rv < 0)
			errx(1, "add_magnet: %s", strerror(-rv));
	} else {
		rv = meta_dir ? -EINVAL : mbt_session_add_torrent_file(session, argv[0], NULL, NULL);
		if (rv < 0 && strlen(argv[0]) == 40) {
			/* Try as raw SHA1 infohash hex */
			char mag[64];
			snprintf(mag, sizeof(mag), "magnet:?xt=urn:btih:%.40s", argv[0]);
			rv = mbt_session_add_magnet(session, mag, &add, NULL);
		}
		if (rv < 0 && meta_dir)
			errx(1, "-m takes a magnet or an infohash");
		if (rv < 0)
			errx(1, "add_torrent: %s", strerror(-rv));
	}

	/* Inject fallback public trackers */
	struct mbt_torrent *t = mbt_session_torrent_first(session);
	if (t && !no_fallback)
		mbt_session_add_tracker_fallbacks(session, t);
	for (int i = 0; t && i < nwebseeds; i++) {
		rv = mbt_torrent_add_webseed(t, webseeds[i]);
		if (rv < 0)
			errx(1, "web seed %s: %s", webseeds[i], strerror(-rv));
	}

	/* Set callbacks on the torrent */
	if (t) {
		struct mbt_torrent_callbacks cb = {
			.on_piece_complete = on_piece,
			.on_complete = on_complete,
			.on_verify_progress = on_verify_progress,
			.on_verify_complete = on_verify_complete,
		};
		struct mbt_torrent_callbacks meta_cb = {.on_metadata = on_metadata};
		mbt_torrent_set_callbacks(t, meta_dir ? &meta_cb : &cb, NULL);
		fprintf(stderr, "%s: %s\n", meta_dir ? "fetching metadata" : "downloading",
		        mbt_torrent_name(t) ? mbt_torrent_name(t) : "(metadata pending)");
	}

	rv = mbt_session_run(session);

	mbt_session_stop_announce(session);
	for (int i = 0; i < STOP_WAIT_STEPS && mbt_session_stops_pending(session) > 0; i++)
		mbt_ev_step(cfg.ev, 100);
	mbt_session_free(session);
	mbt_ev_destroy(cfg.ev);
	if (meta_dfd >= 0)
		close(meta_dfd);
	return rv < 0 || (meta_dir && meta_failed) ? 1 : 0;
}
