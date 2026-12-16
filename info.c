// SPDX-License-Identifier: ISC
/*
 * The info dict of a torrent (BEP 3, BEP 27, BEP 47). Both a .torrent file
 * and a BEP 9 metadata fetch give these bytes, so one parser reads them.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/queue.h>
#include <sys/types.h>
#include <sha2.h>

#include "mbt/be.h"
#include "mbt/log.h"
#include "mbt/torrent.h"
#include "cleanup.h"
#include "info.h"
#include "banned.h"

#define PATH_LEN_MAX 1024
/*
 * Most pieces in one torrent. A v2-only info dict has no piece hashes, so a
 * few bytes can name a huge count, and each piece costs memory.
 */
#define PIECES_MAX (1u << 22)

#define PART_MAX 255           /* bytes in one file name */
#define EXT_MAX  64            /* longest extension kept when a name is cut */

/* Length of the UTF-8 sequence at s, or 0 if it is not valid. */
static size_t
utf8_len(const uint8_t *s, size_t n)
{
	uint32_t c;
	size_t len;

	if (s[0] < 0x80)
		return 1;
	if (s[0] >= 0xc2 && s[0] <= 0xdf)
		len = 2, c = s[0] & 0x1f;
	else if (s[0] >= 0xe0 && s[0] <= 0xef)
		len = 3, c = s[0] & 0x0f;
	else if (s[0] >= 0xf0 && s[0] <= 0xf4)
		len = 4, c = s[0] & 0x07;
	else
		return 0;
	if (len > n)
		return 0;
	for (size_t i = 1; i < len; i++) {
		if ((s[i] & 0xc0) != 0x80)
			return 0;
		c = c << 6 | (s[i] & 0x3f);
	}
	if ((len == 3 && c < 0x800) || (len == 4 && (c < 0x10000 || c > 0x10ffff)) ||
	    (c >= 0xd800 && c <= 0xdfff))
		return 0;
	return len;
}

/* Cut s[0..n) to at most max bytes, not inside a UTF-8 sequence. */
static size_t
utf8_cut(const char *s, size_t n, size_t max)
{
	if (n <= max)
		return n;
	while (max > 0 && ((uint8_t)s[max] & 0xc0) == 0x80)
		max--;
	return max;
}

/*
 * Write name, with suffix (or "") before its extension, to out, in at most
 * PART_MAX bytes. The base is cut to fit. Returns the length.
 */
static size_t
part_fit(const char *name, size_t n, const char *suffix, char *out)
{
	const char *dot = NULL;
	size_t slen = strlen(suffix), ext = 0, base;

	for (size_t i = n; i > 1; i--)
		if (name[i - 1] == '.') {
			dot = name + i - 1;
			break;
		}
	if (dot && (size_t)(name + n - dot) <= EXT_MAX)
		ext = (size_t)(name + n - dot);
	base = utf8_cut(name, n - ext, PART_MAX - slen - ext);
	memcpy(out, name, base);
	memcpy(out + base, suffix, slen);
	memcpy(out + base + slen, name + n - ext, ext);
	return base + slen + ext;
}

/*
 * Clean one path part from a torrent into out, which holds PART_MAX + 1
 * bytes. '/', '\', control characters and bytes that are not UTF-8 become
 * '_'. Returns the length, 0 for a part to drop: "", "." or "..".
 */
static ssize_t
part_clean(const uint8_t *s, size_t n, char *out)
{
	char *tmp;
	size_t w = 0;

	if (n == 0 || (n == 1 && s[0] == '.') || (n == 2 && s[0] == '.' && s[1] == '.'))
		return 0;
	if ((tmp = malloc(n)) == NULL)
		return -ENOMEM;
	for (size_t i = 0; i < n;) {
		size_t len = utf8_len(s + i, n - i);

		if (len == 0 || s[i] < 0x20 || s[i] == 0x7f || s[i] == '/' || s[i] == '\\') {
			tmp[w++] = '_';
			i++;
			continue;
		}
		memcpy(tmp + w, s + i, len);
		w += len;
		i += len;
	}
	w = part_fit(tmp, w, "", out);
	free(tmp);
	out[w] = '\0';
	return (ssize_t)w;
}

char *
info_clean_name(const void *buf, size_t len)
{
	char part[PART_MAX + 1];
	ssize_t n = part_clean(buf, len, part);

	if (n < 0)
		return NULL;
	return n ? strndup(part, (size_t)n) : strdup("_");
}

/* Append a cleaned part to path, which holds PATH_LEN_MAX bytes. */
static int
path_add(char *path, size_t *plen, const uint8_t *s, size_t n)
{
	char part[PART_MAX + 1];
	ssize_t r = part_clean(s, n, part);
	size_t w = (size_t)r;

	if (r <= 0)
		return (int)r;
	if (*plen + (*plen > 0) + w + 1 > PATH_LEN_MAX)
		return -EINVAL;
	if (*plen > 0)
		path[(*plen)++] = '/';
	memcpy(path + *plen, part, w);
	*plen += w;
	path[*plen] = '\0';
	return 0;
}

/* Join the cleaned parts of a path list with '/'. NULL if malformed or too long. */
static char *
join_path(const struct mbt_be_value *list)
{
	char path[PATH_LEN_MAX];
	size_t n = 0;
	struct mbt_be_value *comp;

	if (list == NULL || list->type != BE_LIST)
		return NULL;
	path[0] = '\0';
	TAILQ_FOREACH(comp, &list->listhead, next) {
		if (comp->type != BE_STRING ||
		    path_add(path, &n, comp->string.buf, comp->string.len) < 0)
			return NULL;
	}
	return strdup(n ? path : "_");
}

static int
info_files(struct mbt_info *in, struct mbt_be_value *be)
{
	struct mbt_be_value *v = mbt_be_find(be, "length"), *f;
	uint64_t offset = 0;
	int count = 0;

	if (v != NULL && v->type == BE_INTEGER) {
		if (v->integer <= 0)
			return -EINVAL;
		if ((in->files = calloc(1, sizeof(*in->files))) == NULL)
			return -ENOMEM;
		in->file_count = 1;
		in->files[0].path = strdup(in->name ? in->name : "download");
		if (in->files[0].path == NULL)
			return -ENOMEM;
		in->files[0].length = (uint64_t)v->integer;
		in->total_length = (uint64_t)v->integer;
		return 0;
	}

	v = mbt_be_find(be, "files");
	if (v == NULL || v->type != BE_LIST)
		return -EINVAL;
	TAILQ_FOREACH(f, &v->listhead, next)
		count++;
	if (count == 0)
		return -EINVAL;
	if ((in->files = calloc((size_t)count, sizeof(*in->files))) == NULL)
		return -ENOMEM;
	TAILQ_FOREACH(f, &v->listhead, next) {
		struct mbt_file *file = &in->files[in->file_count++];
		struct mbt_be_value *len = mbt_be_find(f, "length");
		struct mbt_be_value *attr = mbt_be_find(f, "attr");

		if (f->type != BE_DICTIONARY || len == NULL || len->type != BE_INTEGER ||
		    len->integer < 0 || (uint64_t)len->integer > UINT64_MAX - offset)
			return -EINVAL;
		file->offset = offset;
		file->length = (uint64_t)len->integer;
		offset += file->length;
		file->path = NULL;
		if (in->meta_version == 1)
			file->path = join_path(mbt_be_find(f, "path.utf-8"));
		if (!file->path && !(file->path = join_path(mbt_be_find(f, "path"))))
			return -EINVAL;
		if (attr && attr->type == BE_STRING &&
		    memchr(attr->string.buf, 'p', attr->string.len)) {
			file->pad = 1;
			in->has_pad = 1;
		}
	}
	in->total_length = offset;
	return offset > 0 ? 0 : -EINVAL;
}

/* One file of a BEP 52 file tree, in tree order. */
struct v2_file {
	char *path;
	uint64_t length;
	const struct mbt_be_value *root;
};

struct v2_list {
	struct v2_file *f;
	int n, cap;
};

#define TREE_DEPTH_MAX 64

/* Walk a file tree dict. Keys are path parts; a "" key holds a file. */
static int
tree_walk(const struct mbt_be_value *dir, char *path, size_t plen, int depth, struct v2_list *out)
{
	struct mbt_be_value *e;

	if (dir->type != BE_DICTIONARY || depth > TREE_DEPTH_MAX)
		return -EINVAL;
	TAILQ_FOREACH(e, &dir->listhead, next) {
		if (e->key_len == 0) {
			struct mbt_be_value *len = mbt_be_find(e, "length");
			struct mbt_be_value *root = mbt_be_find(e, "pieces root");
			struct v2_file *f;

			if (e->type != BE_DICTIONARY || !len ||
			    len->type != BE_INTEGER || len->integer < 0)
				return -EINVAL;
			if (len->integer > 0 &&
			    (!root || root->type != BE_STRING || root->string.len != 32))
				return -EINVAL;
			if (out->n == out->cap) {
				int cap = out->cap ? out->cap * 2 : 16;
				struct v2_file *nf = realloc(out->f, (size_t)cap * sizeof(*nf));

				if (!nf)
					return -ENOMEM;
				out->f = nf;
				out->cap = cap;
			}
			f = &out->f[out->n];
			if ((f->path = plen ? strndup(path, plen) : strdup("_")) == NULL)
				return -ENOMEM;
			f->length = (uint64_t)len->integer;
			f->root = len->integer > 0 ? root : NULL;
			out->n++;
			continue;
		}
		size_t n = plen;
		int rv;

		if ((rv = path_add(path, &n, (const uint8_t *)e->key, e->key_len)) < 0 ||
		    (rv = tree_walk(e, path, n, depth + 1, out)) < 0)
			return rv;
		path[plen] = '\0';
	}
	return 0;
}

/*
 * BEP 52 hybrid: the file tree lists the same files as the v1 list, in the
 * same order, without padding. Each file with data starts on a piece edge.
 * Copy each pieces root into the v1 file table.
 */
static int
info_v2(struct mbt_info *in, struct mbt_be_value *be)
{
	struct mbt_be_value *tree = mbt_be_find(be, "file tree");
	struct v2_list list = {0};
	char path[PATH_LEN_MAX];
	int rv, j = 0;

	if ((in->piece_length & (in->piece_length - 1)) != 0 || in->piece_length < 16384)
		return -EINVAL;
	if (!tree || (rv = tree_walk(tree, path, 0, 0, &list)) < 0 || list.n == 0) {
		rv = tree ? rv : -EINVAL;
		goto out;
	}
	rv = -EINVAL;
	for (int i = 0; i < in->file_count; i++) {
		struct mbt_file *f = &in->files[i];

		if (f->pad)
			continue;
		if (j == list.n || f->length != list.f[j].length ||
		    strcmp(f->path, list.f[j].path) != 0 ||
		    (f->length > 0 && f->offset % in->piece_length != 0))
			goto out;
		if (list.f[j].root) {
			memcpy(f->pieces_root, list.f[j].root->string.buf, 32);
			f->has_root = 1;
		}
		j++;
	}
	if (j == list.n)
		rv = 0;
out:
	if (rv == -EINVAL)
		mbt_log_warn(MBT_LOG_TORRENT, "rejecting metadata: bad BEP 52 file tree");
	for (int i = 0; i < list.n; i++)
		free(list.f[i].path);
	free(list.f);
	return rv;
}

/*
 * A v2-only torrent: the file table comes from the file tree. Each file with
 * data starts on a piece edge, so a pad entry fills the gap before it.
 */
static int
info_v2_files(struct mbt_info *in, struct mbt_be_value *be)
{
	struct mbt_be_value *tree = mbt_be_find(be, "file tree");
	struct v2_list list = {0};
	char path[PATH_LEN_MAX];
	uint64_t pos = 0;
	int rv;

	if ((in->piece_length & (in->piece_length - 1)) != 0 || in->piece_length < 16384)
		return -EINVAL;
	if (!tree || (rv = tree_walk(tree, path, 0, 0, &list)) < 0 || list.n == 0) {
		rv = tree ? rv : -EINVAL;
		goto out;
	}
	rv = -ENOMEM;
	if ((in->files = calloc((size_t)list.n * 2, sizeof(*in->files))) == NULL)
		goto out;
	for (int i = 0; i < list.n; i++) {
		struct v2_file *v = &list.f[i];
		struct mbt_file *f;
		uint64_t gap = v->length ? (in->piece_length - pos % in->piece_length) % in->piece_length : 0;

		rv = -EINVAL;
		if (v->length > UINT64_MAX - pos - gap - in->piece_length)
			goto out;
		if (gap) {
			char name[32];

			snprintf(name, sizeof(name), ".pad/%llu", (unsigned long long)gap);
			f = &in->files[in->file_count++];
			if ((f->path = strdup(name)) == NULL) {
				rv = -ENOMEM;
				goto out;
			}
			f->offset = pos;
			f->length = gap;
			f->pad = 1;
			in->has_pad = 1;
			pos += gap;
		}
		f = &in->files[in->file_count++];
		f->path = v->path;
		v->path = NULL;
		f->offset = pos;
		f->length = v->length;
		if (v->root) {
			memcpy(f->pieces_root, v->root->string.buf, 32);
			f->has_root = 1;
		}
		pos += v->length;
	}
	in->total_length = pos;
	rv = pos > 0 ? 0 : -EINVAL;
out:
	if (rv == -EINVAL)
		mbt_log_warn(MBT_LOG_TORRENT, "rejecting metadata: bad BEP 52 file tree");
	for (int i = 0; i < list.n; i++)
		free(list.f[i].path);
	free(list.f);
	return rv;
}

/* Paths on disk so far: files, and the directories that hold them. */
struct seen_ent {
	struct seen_ent *next;
	int is_file;
	size_t len;
	char s[];
};

struct seen {
	struct seen_ent **b;
	size_t mask;
};

static size_t
seen_hash(const char *s, size_t n)
{
	uint64_t h = 14695981039346656037ULL;

	for (size_t i = 0; i < n; i++)
		h = (h ^ (uint8_t)s[i]) * 1099511628211ULL;
	return (size_t)h;
}

static struct seen_ent *
seen_find(struct seen *t, const char *s, size_t n)
{
	struct seen_ent *e;

	for (e = t->b[seen_hash(s, n) & t->mask]; e; e = e->next)
		if (e->len == n && memcmp(e->s, s, n) == 0)
			return e;
	return NULL;
}

static int
seen_add(struct seen *t, const char *s, size_t n, int is_file)
{
	struct seen_ent *e;
	size_t h;

	if (seen_find(t, s, n))
		return 0;
	if ((e = malloc(sizeof(*e) + n)) == NULL)
		return -ENOMEM;
	h = seen_hash(s, n) & t->mask;
	e->is_file = is_file;
	e->len = n;
	memcpy(e->s, s, n);
	e->next = t->b[h];
	t->b[h] = e;
	return 0;
}

/*
 * Find a part of path that clashes with an earlier file: a directory that is
 * a file, or the whole path that exists. Returns 1 and sets [*ps, *pe).
 */
static int
path_clash(struct seen *t, const char *path, size_t *ps, size_t *pe)
{
	size_t len = strlen(path), start = 0;
	struct seen_ent *e;

	for (size_t i = 0; i < len; i++) {
		if (path[i] != '/')
			continue;
		if ((e = seen_find(t, path, i)) && e->is_file) {
			*ps = start;
			*pe = i;
			return 1;
		}
		start = i + 1;
	}
	*ps = start;
	*pe = len;
	return seen_find(t, path, len) != NULL;
}

/* Give the part [ps, pe) of *path the first free ".N" suffix. */
static int
path_rename(struct seen *t, char **path, size_t ps, size_t pe)
{
	size_t len = strlen(*path);
	char *np = malloc(len + PART_MAX + 2);

	if (!np)
		return -ENOMEM;
	for (unsigned k = 1;; k++) {
		char suffix[16];
		size_t w;
		struct seen_ent *e;

		snprintf(suffix, sizeof(suffix), ".%u", k);
		memcpy(np, *path, ps);
		w = ps + part_fit(*path + ps, pe - ps, suffix, np + ps);
		e = seen_find(t, np, w);
		if (e && (pe == len || e->is_file))
			continue;
		memcpy(np + w, *path + pe, len - pe + 1);
		free(*path);
		*path = np;
		return 0;
	}
}

/*
 * Two files must not share a path, and a file must not be the directory of
 * another. Rename a later file that clashes: "a.txt" becomes "a.1.txt".
 */
static int
info_dedup(struct mbt_info *in)
{
	struct seen t = {0};
	size_t count = 1, nb = 16;
	int rv = 0;

	for (int i = 0; i < in->file_count; i++)
		for (const char *c = in->files[i].path; *c; c++)
			count += *c == '/';
	count += (size_t)in->file_count;
	while (nb < count * 2)
		nb *= 2;
	if ((t.b = calloc(nb, sizeof(*t.b))) == NULL)
		return -ENOMEM;
	t.mask = nb - 1;
	for (int i = 0; i < in->file_count && rv == 0; i++) {
		struct mbt_file *f = &in->files[i];
		size_t ps, pe;

		if (f->pad)
			continue;
		while (rv == 0 && path_clash(&t, f->path, &ps, &pe))
			rv = path_rename(&t, &f->path, ps, pe);
		for (size_t j = 0; rv == 0 && f->path[j]; j++)
			if (f->path[j] == '/')
				rv = seen_add(&t, f->path, j, 0);
		if (rv == 0)
			rv = seen_add(&t, f->path, strlen(f->path), 1);
	}
	for (size_t i = 0; i < nb; i++)
		while (t.b[i]) {
			struct seen_ent *e = t.b[i];

			t.b[i] = e->next;
			free(e);
		}
	free(t.b);
	return rv;
}

int
info_parse(struct mbt_info *in, const void *buf, size_t len)
{
	_cleanup_be_ struct mbt_be_value *be = NULL;
	struct mbt_be_value *v;
	int rv;

	memset(in, 0, sizeof(*in));
	if (mbt_be_value_parse(buf, len, &be) <= 0 || be->type != BE_DICTIONARY)
		return -EINVAL;

	/* Old clients put UTF-8 in name.utf-8 and path.utf-8. BEP 52 names are UTF-8. */
	v = mbt_be_find(be, "meta version") ? NULL : mbt_be_find(be, "name.utf-8");
	if (!v || v->type != BE_STRING || v->string.len == 0)
		v = mbt_be_find(be, "name");
	if (v && v->type == BE_STRING && v->string.len > 0 &&
	    (in->name = info_clean_name(v->string.buf, v->string.len)) == NULL)
		return -ENOMEM;

	v = mbt_be_find(be, "piece length");
	if (!v || v->type != BE_INTEGER || v->integer <= 0 || v->integer > UINT32_MAX) {
		rv = -EINVAL;
		goto fail;
	}
	in->piece_length = (uint32_t)v->integer;

	v = mbt_be_find(be, "private");
	in->is_private = v && v->type == BE_INTEGER && v->integer == 1;

	in->meta_version = 1;
	v = mbt_be_find(be, "meta version");
	if (v && (v->type != BE_INTEGER || v->integer != 2)) {
		rv = -ENOTSUP;
		goto fail;
	}
	if (v)
		in->meta_version = 2;
	/* A v2-only torrent has no v1 file list or pieces. */
	in->v2_only = v && !mbt_be_find(be, "pieces");

	if ((rv = in->v2_only ? info_v2_files(in, be) : info_files(in, be)) < 0)
		goto fail;

	rv = -EINVAL;
	if ((in->total_length - 1) / in->piece_length + 1 > PIECES_MAX) {
		mbt_log_warn(MBT_LOG_TORRENT, "rejecting metadata: more than %u pieces", PIECES_MAX);
		goto fail;
	}
	if (in->v2_only) {
		SHA2_CTX ctx;

		if ((rv = info_dedup(in)) < 0)
			goto fail;
		in->piece_count = (uint32_t)((in->total_length - 1) / in->piece_length + 1);
		SHA256Init(&ctx);
		SHA256Update(&ctx, buf, len);
		SHA256Final(in->sha256, &ctx);
		return 0;
	}

	v = mbt_be_find(be, "pieces");
	if (!v || v->type != BE_STRING || v->string.len == 0 || v->string.len % 20 != 0)
		goto fail;
	if (v->string.len / 20 != (in->total_length - 1) / in->piece_length + 1) {
		mbt_log_warn(MBT_LOG_TORRENT, "rejecting metadata: piece count does not match length");
		goto fail;
	}
	in->piece_count = (uint32_t)(v->string.len / 20);
	in->pieces_off = v->src_off + v->src_len - v->string.len;

	if (in->meta_version == 2) {
		SHA2_CTX ctx;

		if ((rv = info_v2(in, be)) < 0)
			goto fail;
		SHA256Init(&ctx);
		SHA256Update(&ctx, buf, len);
		SHA256Final(in->sha256, &ctx);
	}
	/* After the hybrid check: the file tree has the names before a rename. */
	if ((rv = info_dedup(in)) < 0)
		goto fail;
	return 0;

fail:
	info_clear(in);
	return rv;
}

void
info_clear(struct mbt_info *in)
{
	for (int i = 0; in->files && i < in->file_count; i++)
		free(in->files[i].path);
	free(in->files);
	free(in->name);
	memset(in, 0, sizeof(*in));
}
