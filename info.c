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

/* Peers supply these paths. Refuse any that can leave the data directory. */
int
info_path_ok(const char *path)
{
	const char *p = path;

	if (!p || *p == '\0' || *p == '/')
		return 0;
	for (;;) {
		size_t n = strcspn(p, "/");

		if (n == 0 || (n == 1 && p[0] == '.') ||
		    (n == 2 && p[0] == '.' && p[1] == '.'))
			return 0;
		if (p[n] == '\0')
			return 1;
		p += n + 1;
	}
}

/* Join the components of a path list with '/'. NULL if malformed or too long. */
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
		if (comp->type != BE_STRING || memchr(comp->string.buf, '\0', comp->string.len))
			return NULL;
		if (n + comp->string.len + 2 > sizeof(path))
			return NULL;
		if (n > 0)
			path[n++] = '/';
		memcpy(path + n, comp->string.buf, comp->string.len);
		n += comp->string.len;
		path[n] = '\0';
	}
	return strdup(path);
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
		file->path = join_path(mbt_be_find(f, "path"));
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

			if (e->type != BE_DICTIONARY || plen == 0 || !len ||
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
			if ((f->path = strndup(path, plen)) == NULL)
				return -ENOMEM;
			f->length = (uint64_t)len->integer;
			f->root = len->integer > 0 ? root : NULL;
			out->n++;
			continue;
		}
		size_t n = plen + (plen > 0) + e->key_len;
		int rv;

		if (n + 1 > PATH_LEN_MAX || memchr(e->key, '\0', e->key_len) || memchr(e->key, '/', e->key_len))
			return -EINVAL;
		if (plen > 0)
			path[plen] = '/';
		memcpy(path + plen + (plen > 0), e->key, e->key_len);
		if ((rv = tree_walk(e, path, n, depth + 1, out)) < 0)
			return rv;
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

int
info_parse(struct mbt_info *in, const void *buf, size_t len)
{
	_cleanup_be_ struct mbt_be_value *be = NULL;
	struct mbt_be_value *v;
	int rv;

	memset(in, 0, sizeof(*in));
	if (mbt_be_value_parse(buf, len, &be) <= 0 || be->type != BE_DICTIONARY)
		return -EINVAL;

	v = mbt_be_find(be, "name");
	if (v && v->type == BE_STRING && v->string.len > 0) {
		if (memchr(v->string.buf, '\0', v->string.len))
			return -EINVAL;
		if ((in->name = strndup((const char *)v->string.buf, v->string.len)) == NULL)
			return -ENOMEM;
	}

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
	if (in->name && !info_path_ok(in->name))
		goto unsafe;
	for (int i = 0; i < in->file_count; i++)
		if (!info_path_ok(in->files[i].path))
			goto unsafe;

	if (in->v2_only) {
		SHA2_CTX ctx;

		if ((in->total_length - 1) / in->piece_length + 1 > UINT32_MAX)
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
	return 0;

unsafe:
	mbt_log_warn(MBT_LOG_TORRENT, "rejecting metadata: unsafe file path");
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
