// SPDX-License-Identifier: ISC
/*
 * metainfo.c — .torrent file parsing, creation, and serialization
 */
#include <sys/stat.h>
#include <dirent.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sha1.h>
#include <stdint.h>
#include <sys/queue.h>
#include <sys/types.h>

#include "mbt/metainfo.h"
#include "mbt/infohash.h"
#include "mbt/be.h"
#include "mbt/hex.h"
#include "cleanup.h"
#include "mbt/useful.h"
#include "mbt/torrent.h"
#include "info.h"
#include "hybrid.h"
#include "banned.h"

#define MAX_TRACKERS 16
#define MAX_WEBSEEDS 16
#define MAX_URL_LEN 2048
#define MAX_FILES 4096
#define DEFAULT_PIECE_LEN 262144

struct mbt_metainfo {
	char *name;
	char *comment;
	uint32_t piece_length;
	uint64_t total_length;
	uint8_t *pieces;        /* concatenated SHA1 hashes */
	uint32_t piece_count;
	int is_private;

	struct mbt_file *files;
	int file_count;

	char *trackers[MAX_TRACKERS];
	int tracker_count;
	char *webseeds[MAX_WEBSEEDS];
	int webseed_count;

	struct { char host[64]; uint16_t port; } nodes[MAX_TRACKERS];
	int node_count;

	/* Raw info dict (for infohash + BEP 9) */
	uint8_t *raw_info;
	size_t raw_info_len;

	struct mbt_infohash *ih;
	char infohash_hex[41];

	/* BEP 52 */
	int meta_version;
	int v2_only;
	struct mbt_infohash *ih_v2;
	char infohash_v2_hex[65];
	uint8_t *piece_layers;  /* the encoded "piece layers" value, kept for encode */
	size_t piece_layers_len;
};

/* --- Lifecycle --- */

int
mbt_metainfo_new(struct mbt_metainfo **out)
{
	ASSERT_RETURN(out, -EINVAL);
	struct mbt_metainfo *mi = calloc(1, sizeof(*mi));
	if (!mi) return -ENOMEM;
	mi->piece_length = DEFAULT_PIECE_LEN;
	*out = mi;
	return 0;
}

void
mbt_metainfo_free(struct mbt_metainfo *mi)
{
	if (!mi) return;
	free(mi->name);
	free(mi->comment);
	free(mi->pieces);
	free(mi->raw_info);
	for (int i = 0; i < mi->file_count; i++)
		free(mi->files[i].path);
	free(mi->files);
	for (int i = 0; i < mi->tracker_count; i++)
		free(mi->trackers[i]);
	for (int i = 0; i < mi->webseed_count; i++)
		free(mi->webseeds[i]);
	if (mi->ih) mbt_infohash_unref(mi->ih);
	if (mi->ih_v2) mbt_infohash_unref(mi->ih_v2);
	free(mi->piece_layers);
	free(mi);
}

/* --- Parse --- */

static void
compute_infohash(struct mbt_metainfo *mi)
{
	if (!mi->raw_info || mi->raw_info_len == 0) return;
	SHA1_CTX ctx;
	uint8_t digest[20];
	SHA1Init(&ctx);
	SHA1Update(&ctx, mi->raw_info, mi->raw_info_len);
	SHA1Final(digest, &ctx);
	mbt_hex_encode(digest, 20, mi->infohash_hex, sizeof(mi->infohash_hex));
	if (mi->ih) mbt_infohash_unref(mi->ih);
	mbt_infohash_new(&mi->ih, MBT_INFOHASH_SHA1, mi->infohash_hex);
}

/* Keep an http or https URL. A torrent can list any bytes here. */
static int
webseed_add(struct mbt_metainfo *mi, const char *url, size_t len)
{
	char *copy;

	if (len == 0 || len > MAX_URL_LEN || memchr(url, '\0', len))
		return -EINVAL;
	if (!((len > 7 && strncasecmp(url, "http://", 7) == 0) ||
	      (len > 8 && strncasecmp(url, "https://", 8) == 0)))
		return -EINVAL;
	if (mi->webseed_count >= MAX_WEBSEEDS)
		return -ENOSPC;
	if ((copy = strndup(url, len)) == NULL)
		return -ENOMEM;
	mi->webseeds[mi->webseed_count++] = copy;
	return 0;
}

int
mbt_metainfo_parse(struct mbt_metainfo **out, const void *data, size_t len)
{
	ASSERT_RETURN(out, -EINVAL);
	ASSERT_RETURN(data, -EINVAL);
	struct mbt_metainfo *mi;
	int rv = mbt_metainfo_new(&mi);
	if (rv < 0) return rv;

	const unsigned char *buf = data;

	/* Parse bencode */
	struct mbt_be_value *be = NULL;
	rv = mbt_be_value_parse(buf, len, &be);
	if (rv <= 0) { mbt_metainfo_free(mi); return -EINVAL; }

	struct mbt_be_value *info = mbt_be_find(be, "info");
	if (!info || info->type != BE_DICTIONARY) {
		mbt_be_unref(be);
		mbt_metainfo_free(mi);
		return -EINVAL;
	}

	/* The infohash covers the original bytes. The parse tree sorts keys. */
	mi->raw_info = malloc(info->src_len);
	if (!mi->raw_info) { mbt_be_unref(be); mbt_metainfo_free(mi); return -ENOMEM; }
	memcpy(mi->raw_info, buf + info->src_off, info->src_len);
	mi->raw_info_len = info->src_len;
	compute_infohash(mi);

	struct mbt_info in;

	if ((rv = info_parse(&in, mi->raw_info, mi->raw_info_len)) < 0) {
		mbt_be_unref(be);
		mbt_metainfo_free(mi);
		return rv;
	}
	/* A v2-only torrent has no v1 piece hashes. */
	if (!in.v2_only) {
		mi->pieces = malloc((size_t)in.piece_count * 20);
		if (!mi->pieces) {
			info_clear(&in);
			mbt_be_unref(be);
			mbt_metainfo_free(mi);
			return -ENOMEM;
		}
		memcpy(mi->pieces, mi->raw_info + in.pieces_off, (size_t)in.piece_count * 20);
	}
	mi->name = in.name;
	mi->piece_length = in.piece_length;
	mi->piece_count = in.piece_count;
	mi->total_length = in.total_length;
	mi->is_private = in.is_private;
	mi->files = in.files;
	mi->file_count = in.file_count;
	mi->meta_version = in.meta_version;
	if (in.meta_version == 2) {
		mbt_hex_encode(in.sha256, 32, mi->infohash_v2_hex, sizeof(mi->infohash_v2_hex));
		if ((rv = mbt_infohash_new(&mi->ih_v2, MBT_INFOHASH_SHA256, mi->infohash_v2_hex)) < 0) {
			mbt_be_unref(be);
			mbt_metainfo_free(mi);
			return rv;
		}
	}
	/* A v2-only swarm goes by the first 20 bytes of the v2 hash. */
	if (in.v2_only) {
		memcpy(mi->infohash_hex, mi->infohash_v2_hex, 40);
		mi->infohash_hex[40] = '\0';
		mbt_infohash_unref(mi->ih);
		if ((rv = mbt_infohash_new(&mi->ih, MBT_INFOHASH_SHA1, mi->infohash_hex)) < 0) {
			mi->ih = NULL;
			mbt_be_unref(be);
			mbt_metainfo_free(mi);
			return rv;
		}
		mi->v2_only = 1;
	}

	/* BEP 52: kept as bytes, so encode writes them back. */
	struct mbt_be_value *pl = mbt_be_find(be, "piece layers");
	if (pl && pl->type == BE_DICTIONARY) {
		if ((mi->piece_layers = malloc(pl->src_len)) == NULL) {
			mbt_be_unref(be);
			mbt_metainfo_free(mi);
			return -ENOMEM;
		}
		memcpy(mi->piece_layers, buf + pl->src_off, pl->src_len);
		mi->piece_layers_len = pl->src_len;
	}

	/* Trackers */
	struct mbt_be_value *al = mbt_be_find(be, "announce-list");
	if (al && al->type == BE_LIST) {
		struct mbt_be_value *tier;
		TAILQ_FOREACH(tier, &al->listhead, next) {
			if (tier->type != BE_LIST) continue;
			struct mbt_be_value *url;
			TAILQ_FOREACH(url, &tier->listhead, next) {
				if (url->type == BE_STRING && mi->tracker_count < MAX_TRACKERS)
					mi->trackers[mi->tracker_count++] = strndup((char *)url->string.buf, url->string.len);
			}
		}
	}
	if (mi->tracker_count == 0) {
		struct mbt_be_value *ann = mbt_be_find(be, "announce");
		if (ann && ann->type == BE_STRING)
			mi->trackers[mi->tracker_count++] = strndup((char *)ann->string.buf, ann->string.len);
	}

	/* BEP 19: a string or a list of strings. */
	struct mbt_be_value *ul = mbt_be_find(be, "url-list");
	if (ul && ul->type == BE_STRING) {
		webseed_add(mi, (char *)ul->string.buf, ul->string.len);
	} else if (ul && ul->type == BE_LIST) {
		struct mbt_be_value *url;
		TAILQ_FOREACH(url, &ul->listhead, next)
			if (url->type == BE_STRING)
				webseed_add(mi, (char *)url->string.buf, url->string.len);
	}

	/* Comment */
	struct mbt_be_value *v = mbt_be_find(be, "comment");
	if (v && v->type == BE_STRING)
		mi->comment = strndup((char *)v->string.buf, v->string.len);

	/* DHT bootstrap nodes: "nodes" = [["host", port], ...] */
	struct mbt_be_value *nodes = mbt_be_find(be, "nodes");
	if (nodes && nodes->type == BE_LIST) {
		struct mbt_be_value *pair;
		TAILQ_FOREACH(pair, &nodes->listhead, next) {
			if (pair->type != BE_LIST) continue;
			struct mbt_be_value *host = TAILQ_FIRST(&pair->listhead);
			if (!host || host->type != BE_STRING) continue;
			struct mbt_be_value *port = TAILQ_NEXT(host, next);
			if (!port || port->type != BE_INTEGER) continue;
			if (mi->node_count >= MAX_TRACKERS) break;
			snprintf(mi->nodes[mi->node_count].host,
			         sizeof(mi->nodes[0].host), "%.*s",
			         (int)host->string.len, (char *)host->string.buf);
			mi->nodes[mi->node_count].port = (uint16_t)port->integer;
			mi->node_count++;
		}
	}

	mbt_be_unref(be);
	*out = mi;
	return 0;
}

/* --- Builder --- */

static int
collect_files(const char *base, const char *rel, struct mbt_metainfo *mi)
{
	char fullpath[4096];
	struct stat st;

	snprintf(fullpath, sizeof(fullpath), "%s/%s", base, rel);
	if (stat(fullpath, &st) < 0) return -errno;

	if (S_ISREG(st.st_mode)) {
		mi->files = realloc(mi->files, (mi->file_count + 1) * sizeof(*mi->files));
		mi->files[mi->file_count].path = strdup(rel);
		mi->files[mi->file_count].length = st.st_size;
		mi->total_length += st.st_size;
		mi->file_count++;
		return 0;
	}

	if (S_ISDIR(st.st_mode)) {
		DIR *d = opendir(fullpath);
		if (!d) return -errno;
		struct dirent *ent;
		while ((ent = readdir(d))) {
			if (ent->d_name[0] == '.') continue;
			/* The heap: this recurses once per directory level. */
			size_t n = strlen(rel) + strlen(ent->d_name) + 2;
			autofree char *subrel = malloc(n);

			if (!subrel)
				break;
			if (rel[0])
				snprintf(subrel, n, "%s/%s", rel, ent->d_name);
			else
				snprintf(subrel, n, "%s", ent->d_name);
			collect_files(base, subrel, mi);
		}
		closedir(d);
	}
	return 0;
}

#define SWAP(a, b) do { __typeof__(a) tmp_ = (a); (a) = (b); (b) = tmp_; } while (0)

/*
 * Build a hybrid torrent, then parse it like any .torrent file, so the same
 * checks apply. Trackers, web seeds, nodes and the comment stay.
 */
static int set_content_v2(struct mbt_metainfo *mi, const char *path, int v2_only);

int
mbt_metainfo_set_content_hybrid(struct mbt_metainfo *mi, const char *path)
{
	return set_content_v2(mi, path, 0);
}

int
mbt_metainfo_set_content_v2(struct mbt_metainfo *mi, const char *path)
{
	return set_content_v2(mi, path, 1);
}

static int
set_content_v2(struct mbt_metainfo *mi, const char *path, int v2_only)
{
	static const char pl[] = "12:piece layers";
	struct hybrid_out h;
	struct mbt_metainfo *n;
	unsigned char *t;
	size_t len;
	int rv;

	ASSERT_RETURN(mi && path, -EINVAL);
	if ((rv = hybrid_build(path, v2_only, &h)) < 0)
		return rv;
	len = 7 + h.info_len + (h.layers ? sizeof(pl) - 1 + h.layers_len : 0) + 1;
	if ((t = malloc(len)) == NULL) {
		free(h.info);
		free(h.layers);
		return -ENOMEM;
	}
	memcpy(t, "d4:info", 7);
	memcpy(t + 7, h.info, h.info_len);
	if (h.layers) {
		memcpy(t + 7 + h.info_len, pl, sizeof(pl) - 1);
		memcpy(t + 7 + h.info_len + sizeof(pl) - 1, h.layers, h.layers_len);
	}
	t[len - 1] = 'e';
	free(h.info);
	free(h.layers);
	rv = mbt_metainfo_parse(&n, t, len);
	free(t);
	if (rv < 0)
		return rv;
	SWAP(mi->name, n->name);
	SWAP(mi->pieces, n->pieces);
	SWAP(mi->files, n->files);
	SWAP(mi->file_count, n->file_count);
	SWAP(mi->raw_info, n->raw_info);
	SWAP(mi->raw_info_len, n->raw_info_len);
	SWAP(mi->ih, n->ih);
	SWAP(mi->ih_v2, n->ih_v2);
	SWAP(mi->piece_layers, n->piece_layers);
	SWAP(mi->piece_layers_len, n->piece_layers_len);
	mi->piece_length = n->piece_length;
	mi->piece_count = n->piece_count;
	mi->total_length = n->total_length;
	mi->is_private = 0;
	mi->meta_version = n->meta_version;
	mi->v2_only = n->v2_only;
	memcpy(mi->infohash_hex, n->infohash_hex, sizeof(mi->infohash_hex));
	memcpy(mi->infohash_v2_hex, n->infohash_v2_hex, sizeof(mi->infohash_v2_hex));
	mbt_metainfo_free(n);
	return 0;
}

int
mbt_metainfo_set_content(struct mbt_metainfo *mi, const char *path, uint32_t piece_length)
{
	struct stat st;
	if (stat(path, &st) < 0) return -errno;

	/* New content: drop the info bytes and files of a parse or an earlier call. */
	free(mi->raw_info);
	mi->raw_info = NULL;
	mi->raw_info_len = 0;
	free(mi->piece_layers);
	mi->piece_layers = NULL;
	mi->piece_layers_len = 0;
	mbt_infohash_unrefp(&mi->ih_v2);
	mi->ih_v2 = NULL;
	mi->infohash_v2_hex[0] = '\0';
	mi->meta_version = 1;
	mi->v2_only = 0;
	free(mi->pieces);
	mi->pieces = NULL;
	for (int i = 0; i < mi->file_count; i++)
		free(mi->files[i].path);
	free(mi->files);
	mi->files = NULL;
	mi->file_count = 0;

	if (piece_length > 0) {
		/* Validate: must be power of 2, 16KB–16MB */
		if (piece_length < 16384) piece_length = 16384;
		if (piece_length > 16 * 1024 * 1024) piece_length = 16 * 1024 * 1024;
		/* Round up to next power of 2 */
		uint32_t p = 1;
		while (p < piece_length) p <<= 1;
		mi->piece_length = p;
	} else {
		/* Auto-select based on total size (after scanning files) */
	}
	int single = S_ISREG(st.st_mode);

	const char *name = strrchr(path, '/');
	name = name ? name + 1 : path;
	free(mi->name);
	mi->name = strdup(name);

	/* Collect files */
	mi->total_length = 0;
	if (single) {
		mi->files = calloc(1, sizeof(*mi->files));
		mi->files[0].path = strdup(name);
		mi->files[0].length = st.st_size;
		mi->total_length = st.st_size;
		mi->file_count = 1;
	} else {
		collect_files(path, "", mi);
	}

	/* Auto-select piece length if not specified */
	if (piece_length == 0) {
		if (mi->total_length < 256 * 1024)         mi->piece_length = 16384;
		else if (mi->total_length < 4 * 1024 * 1024)   mi->piece_length = 65536;
		else if (mi->total_length < 64 * 1024 * 1024)  mi->piece_length = 262144;
		else if (mi->total_length < 512 * 1024 * 1024) mi->piece_length = 524288;
		else if (mi->total_length < (uint64_t)2 * 1024 * 1024 * 1024) mi->piece_length = 1048576;
		else mi->piece_length = 2097152;
	}

	/* Compute piece hashes */
	mi->piece_count = (mi->total_length + mi->piece_length - 1) / mi->piece_length;
	mi->pieces = malloc(mi->piece_count * 20);
	uint8_t *piecebuf = malloc(mi->piece_length);
	if (!mi->pieces || !piecebuf) { free(piecebuf); return -ENOMEM; }

	int piece_idx = 0, piece_off = 0;
	SHA1_CTX ctx;
	SHA1Init(&ctx);

	for (int i = 0; i < mi->file_count; i++) {
		char fullpath[4096];
		if (single)
			snprintf(fullpath, sizeof(fullpath), "%s", path);
		else
			snprintf(fullpath, sizeof(fullpath), "%s/%s", path, mi->files[i].path);

		int fd = open(fullpath, O_RDONLY);
		if (fd < 0) { free(piecebuf); return -errno; }

		int64_t remain = mi->files[i].length;
		while (remain > 0) {
			int want = mi->piece_length - piece_off;
			if (want > remain) want = remain;
			ssize_t n = read(fd, piecebuf + piece_off, want);
			if (n <= 0) { close(fd); free(piecebuf); return -EIO; }
			SHA1Update(&ctx, piecebuf + piece_off, n);
			piece_off += n;
			remain -= n;

			if ((uint32_t)piece_off == mi->piece_length) {
				SHA1Final(mi->pieces + piece_idx * 20, &ctx);
				piece_idx++;
				piece_off = 0;
				SHA1Init(&ctx);
			}
		}
		close(fd);
	}
	if (piece_off > 0) {
		SHA1Final(mi->pieces + piece_idx * 20, &ctx);
		piece_idx++;
	}

	free(piecebuf);
	return 0;
}

int mbt_metainfo_add_webseed(struct mbt_metainfo *mi, const char *url)
{
	if (!mi || !url)
		return -EINVAL;
	return webseed_add(mi, url, strlen(url));
}

int mbt_metainfo_webseed_count(struct mbt_metainfo *mi) { return mi->webseed_count; }

const char *
mbt_metainfo_webseed(struct mbt_metainfo *mi, int idx)
{
	return idx >= 0 && idx < mi->webseed_count ? mi->webseeds[idx] : NULL;
}

int mbt_metainfo_add_tracker(struct mbt_metainfo *mi, const char *url)
{
	if (mi->tracker_count >= MAX_TRACKERS) return -ENOSPC;
	mi->trackers[mi->tracker_count++] = strdup(url);
	return 0;
}

void mbt_metainfo_set_comment(struct mbt_metainfo *mi, const char *comment)
{
	free(mi->comment);
	mi->comment = comment ? strdup(comment) : NULL;
}

void mbt_metainfo_set_private(struct mbt_metainfo *mi, int priv)
{
	mi->is_private = priv;
}

/* --- Accessors --- */

const char *mbt_metainfo_name(struct mbt_metainfo *mi) { return mi->name; }
struct mbt_infohash *mbt_metainfo_infohash(struct mbt_metainfo *mi) { return mi->ih; }
uint32_t mbt_metainfo_piece_count(struct mbt_metainfo *mi) { return mi->piece_count; }
uint32_t mbt_metainfo_piece_length(struct mbt_metainfo *mi) { return mi->piece_length; }
uint64_t mbt_metainfo_total_length(struct mbt_metainfo *mi) { return mi->total_length; }

uint64_t
mbt_metainfo_data_length(struct mbt_metainfo *mi)
{
	uint64_t n = 0;

	for (int i = 0; i < mi->file_count; i++)
		if (!mi->files[i].pad)
			n += mi->files[i].length;
	return n;
}
int mbt_metainfo_file_count(struct mbt_metainfo *mi) { return mi->file_count; }
const char *mbt_metainfo_file_path(struct mbt_metainfo *mi, int idx) { return (idx < mi->file_count) ? mi->files[idx].path : NULL; }
uint64_t mbt_metainfo_file_length(struct mbt_metainfo *mi, int idx) { return (idx < mi->file_count) ? mi->files[idx].length : 0; }
int mbt_metainfo_file_pad(struct mbt_metainfo *mi, int idx) { return idx >= 0 && idx < mi->file_count && mi->files[idx].pad; }
int mbt_metainfo_tracker_count(struct mbt_metainfo *mi) { return mi->tracker_count; }
const char *mbt_metainfo_tracker(struct mbt_metainfo *mi, int idx) { return (idx < mi->tracker_count) ? mi->trackers[idx] : NULL; }
int mbt_metainfo_is_private(struct mbt_metainfo *mi) { return mi->is_private; }
const char *mbt_metainfo_comment(struct mbt_metainfo *mi) { return mi->comment; }

int mbt_metainfo_add_node(struct mbt_metainfo *mi, const char *host, uint16_t port)
{
	if (mi->node_count >= MAX_TRACKERS) return -1;
	snprintf(mi->nodes[mi->node_count].host, sizeof(mi->nodes[0].host), "%s", host);
	mi->nodes[mi->node_count].port = port;
	mi->node_count++;
	return 0;
}
int mbt_metainfo_node_count(struct mbt_metainfo *mi) { return mi->node_count; }
const char *mbt_metainfo_node_host(struct mbt_metainfo *mi, int idx) {
	if (idx < 0 || idx >= mi->node_count) return NULL;
	return mi->nodes[idx].host;
}
uint16_t mbt_metainfo_node_port(struct mbt_metainfo *mi, int idx) {
	if (idx < 0 || idx >= mi->node_count) return 0;
	return mi->nodes[idx].port;
}
const void *mbt_metainfo_raw_info(struct mbt_metainfo *mi, size_t *len) { if (len) *len = mi->raw_info_len; return mi->raw_info; }
const char *mbt_metainfo_infohash_hex(struct mbt_metainfo *mi) { return mi->infohash_hex; }
int mbt_metainfo_meta_version(struct mbt_metainfo *mi) { return mi->meta_version == 2 ? 2 : 1; }
int mbt_metainfo_v2_only(struct mbt_metainfo *mi) { return mi->v2_only; }
const void *mbt_metainfo_piece_layers(struct mbt_metainfo *mi, size_t *len) { *len = mi->piece_layers_len; return mi->piece_layers; }
struct mbt_infohash *mbt_metainfo_infohash_v2(struct mbt_metainfo *mi) { return mi->ih_v2; }
const char *mbt_metainfo_infohash_v2_hex(struct mbt_metainfo *mi) { return mi->ih_v2 ? mi->infohash_v2_hex : NULL; }
const uint8_t *
mbt_metainfo_file_pieces_root(struct mbt_metainfo *mi, int idx)
{
	if (idx < 0 || idx >= mi->file_count || !mi->files[idx].has_root)
		return NULL;
	return mi->files[idx].pieces_root;
}

/* --- Encode --- */

/* Encode the info dict of a metainfo made by mbt_metainfo_set_content. */
static int
info_build(struct mbt_metainfo *mi)
{
	_cleanup_be_ struct mbt_be_value *info = NULL;
	int rv;

	if (!mi->name || !mi->pieces || mi->file_count == 0)
		return -EINVAL;
	if (mbt_be_dict_new(&info) < 0) return -ENOMEM;
	if (mi->file_count == 1) {
		if (mbt_be_dict_append_number(info, "length", mi->total_length) < 0) return -ENOMEM;
	} else {
		_cleanup_be_ struct mbt_be_value *flist = NULL;
		if (mbt_be_list_new(&flist) < 0) return -ENOMEM;
		for (int i = 0; i < mi->file_count; i++) {
			_cleanup_be_ struct mbt_be_value *fd = NULL, *plist = NULL;
			if (mbt_be_dict_new(&fd) < 0) return -ENOMEM;
			if (mi->files[i].pad &&
			    mbt_be_dict_append_string(fd, "attr", "p", 1) < 0) return -ENOMEM;
			if (mbt_be_dict_append_number(fd, "length", mi->files[i].length) < 0) return -ENOMEM;
			if (mbt_be_list_new(&plist) < 0) return -ENOMEM;
			char *p = strdup(mi->files[i].path);
			if (!p) return -ENOMEM;
			char *tok, *saveptr;
			for (tok = strtok_r(p, "/", &saveptr); tok; tok = strtok_r(NULL, "/", &saveptr)) {
				_cleanup_be_ struct mbt_be_value *comp = NULL;
				if (mbt_be_string_new(&comp, tok, strlen(tok)) < 0) { free(p); return -ENOMEM; }
				mbt_be_list_append(plist, comp);
			}
			free(p);
			if (mbt_be_dict_append(fd, "path", plist) < 0) return -ENOMEM;
			mbt_be_list_append(flist, fd);
		}
		if (mbt_be_dict_append(info, "files", flist) < 0) return -ENOMEM;
	}

	if (mbt_be_dict_append_string(info, "name", mi->name, strlen(mi->name)) < 0) return -ENOMEM;
	if (mbt_be_dict_append_number(info, "piece length", mi->piece_length) < 0) return -ENOMEM;
	if (mbt_be_dict_append_string(info, "pieces", mi->pieces, mi->piece_count * 20) < 0) return -ENOMEM;
	if (mi->is_private)
		if (mbt_be_dict_append_number(info, "private", 1) < 0) return -ENOMEM;

	if ((rv = mbt_be_value_encode(info, &mi->raw_info, &mi->raw_info_len)) < 0)
		return rv;
	compute_infohash(mi);
	return 0;
}

/*
 * The info dict goes out as the bytes it came in as, so a parsed torrent keeps
 * its infohash and any key this file does not know.
 */
int
mbt_metainfo_encode(struct mbt_metainfo *mi, unsigned char **out, size_t *len)
{
	ASSERT_RETURN(mi && out && len, -EINVAL);
	struct mbt_bew w;
	unsigned char *buf;
	size_t cap;
	int rv;

	if (!mi->raw_info && (rv = info_build(mi)) < 0)
		return rv;
	cap = mi->raw_info_len + mi->piece_layers_len + 96;
	for (int i = 0; i < mi->tracker_count; i++)
		cap += 2 * (strlen(mi->trackers[i]) + 24);
	for (int i = 0; i < mi->webseed_count; i++)
		cap += strlen(mi->webseeds[i]) + 24;
	for (int i = 0; i < mi->node_count; i++)
		cap += strlen(mi->nodes[i].host) + 32;
	if (mi->comment)
		cap += strlen(mi->comment) + 32;
	if ((buf = malloc(cap)) == NULL)
		return -ENOMEM;

	mbt_bew_init(&w, buf, cap);
	mbt_bew_dict(&w);
	if (mi->tracker_count > 0) {
		mbt_bew_key(&w, "announce");
		mbt_bew_str(&w, mi->trackers[0], strlen(mi->trackers[0]));
	}
	if (mi->tracker_count > 1) {
		mbt_bew_key(&w, "announce-list");
		mbt_bew_list(&w);
		mbt_bew_list(&w);
		for (int i = 0; i < mi->tracker_count; i++)
			mbt_bew_str(&w, mi->trackers[i], strlen(mi->trackers[i]));
		mbt_bew_end(&w);
		mbt_bew_end(&w);
	}
	if (mi->comment) {
		mbt_bew_key(&w, "comment");
		mbt_bew_str(&w, mi->comment, strlen(mi->comment));
	}
	mbt_bew_key(&w, "info");
	mbt_bew_raw(&w, mi->raw_info, mi->raw_info_len);
	if (mi->node_count > 0) {
		mbt_bew_key(&w, "nodes");
		mbt_bew_list(&w);
		for (int i = 0; i < mi->node_count; i++) {
			mbt_bew_list(&w);
			mbt_bew_str(&w, mi->nodes[i].host, strlen(mi->nodes[i].host));
			mbt_bew_int(&w, mi->nodes[i].port);
			mbt_bew_end(&w);
		}
		mbt_bew_end(&w);
	}
	if (mi->piece_layers) {
		mbt_bew_key(&w, "piece layers");
		mbt_bew_raw(&w, mi->piece_layers, mi->piece_layers_len);
	}
	if (mi->webseed_count > 0) {
		mbt_bew_key(&w, "url-list");
		mbt_bew_list(&w);
		for (int i = 0; i < mi->webseed_count; i++)
			mbt_bew_str(&w, mi->webseeds[i], strlen(mi->webseeds[i]));
		mbt_bew_end(&w);
	}
	mbt_bew_end(&w);
	if ((rv = mbt_bew_finish(&w, len)) < 0) {
		free(buf);
		return rv;
	}
	*out = buf;
	return 0;
}
