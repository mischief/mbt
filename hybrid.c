// SPDX-License-Identifier: ISC
/*
 * A BEP 52 hybrid torrent by the pirateface packing standard: tools that
 * follow it make the same info dict, and so the same infohash, from a folder.
 */
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sha1.h>
#include <sha2.h>

#include "mbt/be.h"
#include "cleanup.h"
#include "hybrid.h"
#include "merkle.h"
#include "banned.h"

#define WALK_DEPTH_MAX 64
#define HYBRID_PATH_MAX 4096

struct hfile {
	char *rel;              /* path in the torrent, parts joined with '/' */
	uint64_t size;
	uint8_t root[32];
	uint8_t *layer;         /* piece hashes, for a file of more than one piece */
	uint32_t count;
};

struct hlist {
	struct hfile *f;
	int n, cap;
};

/* The standard's piece length: about 2000 pieces, at most 57000. */
uint32_t
hybrid_piece_length(uint64_t total)
{
	int exp = 18;

	while (exp < 26 && total > (2000ULL << exp))
		exp++;
	while (total > (57000ULL << exp) && exp < 28)
		exp++;
	return (uint32_t)1 << exp;
}

static int
cmp_name(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

static int
hlist_add(struct hlist *l, const char *rel, uint64_t size)
{
	if (l->n == l->cap) {
		int cap = l->cap ? l->cap * 2 : 16;
		struct hfile *nf = realloc(l->f, (size_t)cap * sizeof(*nf));

		if (!nf)
			return -ENOMEM;
		l->f = nf;
		l->cap = cap;
	}
	memset(&l->f[l->n], 0, sizeof(l->f[0]));
	if ((l->f[l->n].rel = strdup(rel)) == NULL)
		return -ENOMEM;
	l->f[l->n++].size = size;
	return 0;
}

/*
 * Each directory in byte order of its names gives the order of path parts.
 * Symlinks count as what they point to. A top-level .pad directory is left out.
 */
static int
walk(const char *dir, const char *rel, int depth, struct hlist *l)
{
	char **names = NULL;
	size_t n = 0, cap = 0;
	struct dirent *e;
	DIR *d;
	int rv = 0;

	if (depth > WALK_DEPTH_MAX)
		return -ELOOP;
	if ((d = opendir(dir)) == NULL)
		return -errno;
	while ((e = readdir(d)) != NULL) {
		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
			continue;
		if (n == cap) {
			char **nn = realloc(names, (cap = cap ? cap * 2 : 32) * sizeof(*nn));

			if (!nn) {
				rv = -ENOMEM;
				goto out;
			}
			names = nn;
		}
		if ((names[n] = strdup(e->d_name)) == NULL) {
			rv = -ENOMEM;
			goto out;
		}
		n++;
	}
	qsort(names, n, sizeof(*names), cmp_name);
	char *full = malloc(HYBRID_PATH_MAX), *sub = malloc(HYBRID_PATH_MAX);

	if (!full || !sub)
		rv = -ENOMEM;
	for (size_t i = 0; i < n && rv == 0; i++) {
		struct stat st;

		if (snprintf(full, HYBRID_PATH_MAX, "%s/%s", dir, names[i]) >= HYBRID_PATH_MAX ||
		    snprintf(sub, HYBRID_PATH_MAX, "%s%s%s", rel, *rel ? "/" : "", names[i]) >=
		    HYBRID_PATH_MAX) {
			rv = -ENAMETOOLONG;
			break;
		}
		if (stat(full, &st) < 0) {
			rv = -errno;
			break;
		}
		if (S_ISDIR(st.st_mode)) {
			if (depth == 0 && strcmp(names[i], ".pad") == 0)
				continue;
			rv = walk(full, sub, depth + 1, l);
		} else if (S_ISREG(st.st_mode)) {
			rv = hlist_add(l, sub, (uint64_t)st.st_size);
		}
	}
	free(full);
	free(sub);
out:
	for (size_t i = 0; i < n; i++)
		free(names[i]);
	free(names);
	closedir(d);
	return rv;
}

/* The v1 stream: files and padding, hashed in pieces. */
struct v1 {
	SHA1_CTX ctx;
	uint32_t plen, in_piece;
	uint8_t *pieces;
	size_t npieces, cap;
};

static int
v1_end_piece(struct v1 *v)
{
	if (v->npieces == v->cap) {
		size_t cap = v->cap ? v->cap * 2 : 256;
		uint8_t *np = realloc(v->pieces, cap * 20);

		if (!np)
			return -ENOMEM;
		v->pieces = np;
		v->cap = cap;
	}
	SHA1Final(v->pieces + v->npieces++ * 20, &v->ctx);
	SHA1Init(&v->ctx);
	v->in_piece = 0;
	return 0;
}

static int
v1_feed(struct v1 *v, const uint8_t *p, uint64_t len)
{
	static const uint8_t zero[MERKLE_BLOCK];

	while (len > 0) {
		uint64_t n = v->plen - v->in_piece;
		const uint8_t *src = p ? p : zero;
		int rv;

		if (n > len)
			n = len;
		if (!p && n > sizeof(zero))
			n = sizeof(zero);
		SHA1Update(&v->ctx, src, (size_t)n);
		v->in_piece += (uint32_t)n;
		len -= n;
		if (p)
			p += n;
		if (v->in_piece == v->plen && (rv = v1_end_piece(v)) < 0)
			return rv;
	}
	return 0;
}

/* Read a file once: v1 stream, 16 KiB leaves, piece roots and file root. */
static int
hash_file(const char *full, struct hfile *f, uint32_t plen, struct v1 *v)
{
	static const uint8_t zero[32];
	size_t per_piece = plen / MERKLE_BLOCK, nleaf = 0;
	uint64_t done = 0;
	uint8_t *leaves, *buf, pad[32];
	FILE *fp;
	int rv = 0;

	if (f->size == 0)
		return 0;
	f->count = (uint32_t)((f->size + plen - 1) / plen);
	/* A file of one piece keeps all its leaves for its root. */
	if ((leaves = malloc(per_piece * 32 + MERKLE_BLOCK)) == NULL)
		return -ENOMEM;
	buf = leaves + per_piece * 32;
	if (f->count > 1 && (f->layer = malloc((size_t)f->count * 32)) == NULL) {
		free(leaves);
		return -ENOMEM;
	}
	if ((fp = fopen(full, "rb")) == NULL) {
		free(leaves);
		return -errno;
	}
	while (done < f->size) {
		size_t want = f->size - done < MERKLE_BLOCK ? (size_t)(f->size - done) : MERKLE_BLOCK;
		SHA2_CTX ctx;

		if (fread(buf, 1, want, fp) != want) {
			rv = -EIO;
			break;
		}
		if ((rv = v1_feed(v, buf, want)) < 0)
			break;
		SHA256Init(&ctx);
		SHA256Update(&ctx, buf, want);
		SHA256Final(leaves + nleaf++ * 32, &ctx);
		done += want;
		if (f->count > 1 && (nleaf == per_piece || done == f->size)) {
			uint32_t piece = (uint32_t)((done - 1) / plen);

			if ((rv = merkle_root(leaves, nleaf, per_piece, zero, f->layer + piece * 32)) < 0)
				break;
			nleaf = 0;
		}
	}
	fclose(fp);
	if (rv == 0 && f->count > 1) {
		merkle_pad(per_piece, pad);
		rv = merkle_root(f->layer, f->count, merkle_width(f->count), pad, f->root);
	} else if (rv == 0) {
		rv = merkle_root(leaves, nleaf, merkle_width(nleaf), zero, f->root);
	}
	free(leaves);
	return rv;
}

static struct mbt_be_value *
path_list(const char *rel, const char *last)
{
	struct mbt_be_value *list, *c;
	char *copy, *tok, *save;

	if (mbt_be_list_new(&list) < 0 || (copy = strdup(rel)) == NULL)
		return NULL;
	for (tok = strtok_r(copy, "/", &save); tok; tok = strtok_r(NULL, "/", &save)) {
		if (mbt_be_string_new(&c, tok, strlen(tok)) < 0)
			break;
		mbt_be_list_append(list, c);
		mbt_be_unref(c);
	}
	free(copy);
	if (last && mbt_be_string_new(&c, last, strlen(last)) == 0) {
		mbt_be_list_append(list, c);
		mbt_be_unref(c);
	}
	return list;
}

/* Put a file's leaf in the file tree, making the directory dicts on its path. */
static int
tree_add(struct mbt_be_value *tree, const struct hfile *f)
{
	struct mbt_be_value *dir = tree, *leaf;
	char *copy = strdup(f->rel), *tok, *save;

	if (!copy)
		return -ENOMEM;
	for (tok = strtok_r(copy, "/", &save); tok; tok = strtok_r(NULL, "/", &save)) {
		struct mbt_be_value *next = mbt_be_find(dir, tok);

		if (!next) {
			if (mbt_be_dict_new(&next) < 0 || mbt_be_dict_append(dir, tok, next) < 0) {
				free(copy);
				return -ENOMEM;
			}
			mbt_be_unref(next);
		}
		dir = next;
	}
	free(copy);
	if (mbt_be_dict_new(&leaf) < 0 ||
	    mbt_be_dict_append_number(leaf, "length", (int64_t)f->size) < 0 ||
	    (f->size > 0 && mbt_be_dict_append_string(leaf, "pieces root", f->root, 32) < 0))
		return -ENOMEM;
	mbt_be_dict_append_key(dir, "", 0, leaf);
	mbt_be_unref(leaf);
	return 0;
}

static int
layers_has(struct mbt_be_value *layers, const uint8_t root[32])
{
	struct mbt_be_value *e;

	TAILQ_FOREACH(e, &layers->listhead, next)
		if (e->key_len == 32 && memcmp(e->key, root, 32) == 0)
			return 1;
	return 0;
}

int
hybrid_build(const char *path, int v2_only, struct hybrid_out *out)
{
	_cleanup_be_ struct mbt_be_value *info = NULL, *tree = NULL, *files = NULL, *layers = NULL;
	struct hlist l = {0};
	struct v1 v = {0};
	const char *name;
	char *base = NULL, *full = NULL;
	uint64_t total = 0;
	struct stat st;
	size_t blen;
	int rv;

	memset(out, 0, sizeof(*out));
	if ((blen = strlen(path)) == 0 || blen >= HYBRID_PATH_MAX)
		return -EINVAL;
	if ((base = strdup(path)) == NULL || (full = malloc(HYBRID_PATH_MAX)) == NULL) {
		rv = -ENOMEM;
		goto out;
	}
	while (blen > 1 && base[blen - 1] == '/')
		base[--blen] = '\0';
	name = strrchr(base, '/');
	name = name ? name + 1 : base;
	if (stat(base, &st) < 0) {
		rv = -errno;
		goto out;
	}
	if (S_ISDIR(st.st_mode))
		rv = walk(base, "", 0, &l);
	else
		rv = S_ISREG(st.st_mode) ? hlist_add(&l, name, (uint64_t)st.st_size) : -EINVAL;
	if (rv == 0 && l.n == 0)
		rv = -ENOENT;
	if (rv < 0)
		goto out;

	for (int i = 0; i < l.n; i++)
		total += l.f[i].size;
	v.plen = hybrid_piece_length(total);
	SHA1Init(&v.ctx);
	if (mbt_be_dict_new(&tree) < 0 || mbt_be_list_new(&files) < 0 ||
	    mbt_be_dict_new(&layers) < 0) {
		rv = -ENOMEM;
		goto out;
	}
	for (int i = 0; i < l.n; i++) {
		struct hfile *f = &l.f[i];
		uint64_t pad = l.n > 1 && !v2_only ? (v.plen - f->size % v.plen) % v.plen : 0;
		struct mbt_be_value *d, *p;
		char padname[48];

		if (S_ISDIR(st.st_mode))
			snprintf(full, HYBRID_PATH_MAX, "%s/%s", base, f->rel);
		else
			snprintf(full, HYBRID_PATH_MAX, "%s", base);
		if ((rv = hash_file(full, f, v.plen, &v)) < 0 || (rv = tree_add(tree, f)) < 0)
			goto out;
		rv = -ENOMEM;
		if (mbt_be_dict_new(&d) < 0)
			goto out;
		if (mbt_be_dict_append_number(d, "length", (int64_t)f->size) < 0 ||
		    (p = path_list(f->rel, NULL)) == NULL) {
			mbt_be_unref(d);
			goto out;
		}
		mbt_be_dict_append(d, "path", p);
		mbt_be_unref(p);
		mbt_be_list_append(files, d);
		mbt_be_unref(d);
		if (pad > 0) {
			if ((rv = v1_feed(&v, NULL, pad)) < 0)
				goto out;
			rv = -ENOMEM;
			snprintf(padname, sizeof(padname), "%d-%llu", i + 1, (unsigned long long)pad);
			if (mbt_be_dict_new(&d) < 0)
				goto out;
			mbt_be_dict_append_string(d, "attr", "p", 1);
			mbt_be_dict_append_number(d, "length", (int64_t)pad);
			if ((p = path_list(".pad", padname)) == NULL) {
				mbt_be_unref(d);
				goto out;
			}
			mbt_be_dict_append(d, "path", p);
			mbt_be_unref(p);
			mbt_be_list_append(files, d);
			mbt_be_unref(d);
		}
		if (f->layer && !layers_has(layers, f->root)) {
			struct mbt_be_value *s;

			if (mbt_be_string_new(&s, f->layer, (size_t)f->count * 32) < 0)
				goto out;
			mbt_be_dict_append_key(layers, f->root, 32, s);
			mbt_be_unref(s);
		}
	}
	if (v.in_piece > 0 && (rv = v1_end_piece(&v)) < 0)
		goto out;

	rv = -ENOMEM;
	if (mbt_be_dict_new(&info) < 0 ||
	    mbt_be_dict_append(info, "file tree", tree) < 0 ||
	    (!v2_only && mbt_be_dict_append(info, "files", files) < 0) ||
	    mbt_be_dict_append_number(info, "meta version", 2) < 0 ||
	    mbt_be_dict_append_string(info, "name", name, strlen(name)) < 0 ||
	    mbt_be_dict_append_number(info, "piece length", v.plen) < 0 ||
	    (!v2_only && mbt_be_dict_append_string(info, "pieces", v.pieces, v.npieces * 20) < 0))
		goto out;
	if ((rv = mbt_be_value_encode(info, &out->info, &out->info_len)) < 0)
		goto out;
	if (!TAILQ_EMPTY(&layers->listhead) &&
	    (rv = mbt_be_value_encode(layers, &out->layers, &out->layers_len)) < 0)
		goto out;
	rv = 0;
out:
	for (int i = 0; i < l.n; i++) {
		free(l.f[i].rel);
		free(l.f[i].layer);
	}
	free(l.f);
	free(v.pieces);
	free(base);
	free(full);
	if (rv < 0) {
		free(out->info);
		free(out->layers);
		memset(out, 0, sizeof(*out));
	}
	return rv;
}
