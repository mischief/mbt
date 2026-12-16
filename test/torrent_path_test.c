// SPDX-License-Identifier: ISC
/* File paths from a torrent are cleaned and made unique, not refused. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "mbt/be.h"
#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/metainfo.h"
#include "mbt/storage.h"
#include "mbt/torrent.h"

#define PIECE_LEN 16384
#define FILE_LEN  100
#define MAXF      8

/* A path of up to 4 parts. A NULL part ends it. */
struct spec {
	const char *p[4];
	const char *u[4];       /* path.utf-8, when u[0] is set */
};

static struct mbt_be_value *
str(const char *s)
{
	struct mbt_be_value *v;

	assert(mbt_be_string_new(&v, s, strlen(s)) == 0);
	return v;
}

static struct mbt_be_value *
path_list(const char *const *parts)
{
	struct mbt_be_value *l, *c;

	assert(mbt_be_list_new(&l) == 0);
	for (int i = 0; i < 4 && parts[i]; i++) {
		c = str(parts[i]);
		mbt_be_list_append(l, c);
		mbt_be_unref(c);
	}
	return l;
}

/* The info dict of a v1 torrent. files is NULL for a single file. */
static struct mbt_be_value *
info_v1(const char *name, const char *name_utf8, const struct spec *files, int n)
{
	static const uint8_t hashes[20 * MAXF];
	struct mbt_be_value *info, *fl, *f, *l;
	int total = files ? n * FILE_LEN : FILE_LEN;

	assert(mbt_be_dict_new(&info) == 0);
	if (name)
		assert(mbt_be_dict_append_string(info, "name", name, strlen(name)) == 0);
	if (name_utf8)
		assert(mbt_be_dict_append_string(info, "name.utf-8", name_utf8,
		                                 strlen(name_utf8)) == 0);
	assert(mbt_be_dict_append_number(info, "piece length", PIECE_LEN) == 0);
	assert(mbt_be_dict_append_string(info, "pieces", hashes,
	                                 20 * ((total - 1) / PIECE_LEN + 1)) == 0);
	if (!files) {
		assert(mbt_be_dict_append_number(info, "length", FILE_LEN) == 0);
		return info;
	}
	assert(mbt_be_list_new(&fl) == 0);
	for (int i = 0; i < n; i++) {
		assert(mbt_be_dict_new(&f) == 0);
		assert(mbt_be_dict_append_number(f, "length", FILE_LEN) == 0);
		l = path_list(files[i].p);
		assert(mbt_be_dict_append(f, "path", l) == 0);
		mbt_be_unref(l);
		if (files[i].u[0]) {
			l = path_list(files[i].u);
			assert(mbt_be_dict_append(f, "path.utf-8", l) == 0);
			mbt_be_unref(l);
		}
		mbt_be_list_append(fl, f);
		mbt_be_unref(f);
	}
	assert(mbt_be_dict_append(info, "files", fl) == 0);
	mbt_be_unref(fl);
	return info;
}

static struct mbt_metainfo *
parse(struct mbt_be_value *info)
{
	struct mbt_be_value *top;
	struct mbt_metainfo *mi = NULL;
	unsigned char *enc;
	size_t len;

	assert(mbt_be_dict_new(&top) == 0);
	assert(mbt_be_dict_append(top, "info", info) == 0);
	mbt_be_unref(info);
	assert(mbt_be_value_encode(top, &enc, &len) == 0);
	mbt_be_unref(top);
	assert(mbt_metainfo_parse(&mi, enc, len) == 0);
	free(enc);
	return mi;
}

/* Each file of the torrent gets the path in want. */
static void
check(struct mbt_be_value *info, const char *const *want, int n)
{
	struct mbt_metainfo *mi = parse(info);

	assert(mbt_metainfo_file_count(mi) == n);
	for (int i = 0; i < n; i++) {
		const char *got = mbt_metainfo_file_path(mi, i);

		if (strcmp(got, want[i]) != 0) {
			fprintf(stderr, "file %d: got \"%s\", want \"%s\"\n", i, got, want[i]);
			assert(0);
		}
	}
	mbt_metainfo_free(mi);
}

static void
check1(const struct spec *s, const char *want)
{
	check(info_v1("t", NULL, s, 1), &want, 1);
}

static void
test_clean(void)
{
	check1(&(struct spec){.p = {"..", "..", "evil"}}, "evil");
	check1(&(struct spec){.p = {"a/../../evil"}}, "a_.._.._evil");
	check1(&(struct spec){.p = {"/tmp/evil"}}, "_tmp_evil");
	check1(&(struct spec){.p = {".", "evil"}}, "evil");
	check1(&(struct spec){.p = {""}}, "_");
	check1(&(struct spec){.p = {".."}}, "_");
	check1(&(struct spec){.p = {"a", "..", "evil"}}, "a/evil");
	check1(&(struct spec){.p = {"a\\b"}}, "a_b");
	check1(&(struct spec){.p = {"a\x01" "b\x7f"}}, "a_b_");
	check1(&(struct spec){.p = {"dir", "file..name"}}, "dir/file..name");
	/* Bytes that are not UTF-8: bad lead, overlong, surrogate, cut short. */
	check1(&(struct spec){.p = {"\xff\xfeok", "caf\xc3\xa9"}}, "__ok/caf\xc3\xa9");
	check1(&(struct spec){.p = {"\xc0\xaf"}}, "__");
	check1(&(struct spec){.p = {"\xed\xa0\x80"}}, "___");
	check1(&(struct spec){.p = {"x\xe2\x82"}}, "x__");
	check1(&(struct spec){.p = {"\xf0\x9f\x98\x80"}}, "\xf0\x9f\x98\x80");
}

static void
test_name(void)
{
	struct mbt_metainfo *mi;

	mi = parse(info_v1("..", NULL, NULL, 0));
	assert(strcmp(mbt_metainfo_name(mi), "_") == 0);
	assert(strcmp(mbt_metainfo_file_path(mi, 0), "_") == 0);
	mbt_metainfo_free(mi);

	mi = parse(info_v1("a/b", NULL, NULL, 0));
	assert(strcmp(mbt_metainfo_name(mi), "a_b") == 0);
	mbt_metainfo_free(mi);

	/* name.utf-8 wins in a v1 torrent. */
	mi = parse(info_v1("old\xff", "new", NULL, 0));
	assert(strcmp(mbt_metainfo_name(mi), "new") == 0);
	assert(strcmp(mbt_metainfo_file_path(mi, 0), "new") == 0);
	mbt_metainfo_free(mi);
}

static void
test_utf8_path(void)
{
	static const char *const want[] = {"new/f\xc3\xa9", "old_"};
	struct spec s[] = {
		{.p = {"old\xff"}, .u = {"new", "f\xc3\xa9"}},
		{.p = {"old\xff"}},
	};

	check(info_v1("t", NULL, s, 2), want, 2);
}

static void
test_long(void)
{
	char a[400], want[300], e[500];
	size_t n;

	memset(a, 'a', 300);
	strcpy(a + 300, ".txt");
	memset(want, 'a', 251);
	strcpy(want + 251, ".txt");
	check1(&(struct spec){.p = {a}}, want);

	memset(a, 'b', 300);
	a[300] = '\0';
	memset(want, 'b', 255);
	want[255] = '\0';
	check1(&(struct spec){.p = {a}}, want);

	/* An extension over 64 bytes is not kept. */
	a[0] = 'x';
	a[1] = '.';
	memset(want, 'b', 255);
	want[0] = 'x';
	want[1] = '.';
	check1(&(struct spec){.p = {a}}, want);

	/* A cut does not split a UTF-8 sequence: 125 two-byte characters fit. */
	for (n = 0; n < 200; n++)
		memcpy(e + 2 * n, "\xc3\xa9", 2);
	strcpy(e + 400, ".mkv");
	for (n = 0; n < 125; n++)
		memcpy(want + 2 * n, "\xc3\xa9", 2);
	strcpy(want + 250, ".mkv");
	check1(&(struct spec){.p = {e}}, want);
}

static void
test_dup(void)
{
	static const char *const want[] = {
		"a.txt", "a.1.txt", "a.1.1.txt", "noext", "noext.1", ".hidden", ".hidden.1",
	};
	struct spec s[] = {
		{.p = {"a.txt"}}, {.p = {"a.txt"}}, {.p = {"a.1.txt"}}, {.p = {"noext"}}, {.p = {"noext"}},
		{.p = {".hidden"}}, {.p = {".hidden"}},
	};
	/* A file and a directory with one name. */
	static const char *const want2[] = {"x", "x.1/y", "x.1/z", "d/f", "d.1", "a/b", "a/b.1"};
	struct spec s2[] = {
		{.p = {"x"}}, {.p = {"x", "y"}}, {.p = {"x", "z"}}, {.p = {"d", "f"}}, {.p = {"d"}},
		{.p = {"a", "..", "b"}}, {.p = {"a", "b"}},
	};

	check(info_v1("t", NULL, s, 7), want, 7);
	check(info_v1("t", NULL, s2, 7), want2, 7);
}

/* A v2 file tree: keys are cleaned the same way. */
static void
test_v2(void)
{
	static const uint8_t root[32] = {1};
	struct mbt_be_value *info, *tree, *dir, *leaf, *file;
	struct mbt_metainfo *mi;
	char keys[][4] = {"..", "a/b", "a_b"};

	assert(mbt_be_dict_new(&info) == 0);
	assert(mbt_be_dict_new(&tree) == 0);
	for (int i = 0; i < 3; i++) {
		assert(mbt_be_dict_new(&file) == 0);
		assert(mbt_be_dict_append_number(file, "length", PIECE_LEN) == 0);
		assert(mbt_be_dict_append_string(file, "pieces root", root, 32) == 0);
		assert(mbt_be_dict_new(&leaf) == 0);
		assert(mbt_be_dict_append(leaf, "", file) == 0);
		mbt_be_unref(file);
		if (i == 0) {
			/* "../evil" */
			assert(mbt_be_dict_new(&dir) == 0);
			assert(mbt_be_dict_append(dir, "evil", leaf) == 0);
			mbt_be_unref(leaf);
			leaf = dir;
		}
		assert(mbt_be_dict_append(tree, keys[i], leaf) == 0);
		mbt_be_unref(leaf);
	}
	assert(mbt_be_dict_append(info, "file tree", tree) == 0);
	mbt_be_unref(tree);
	assert(mbt_be_dict_append_number(info, "meta version", 2) == 0);
	assert(mbt_be_dict_append_string(info, "name", "v2", 2) == 0);
	assert(mbt_be_dict_append_number(info, "piece length", PIECE_LEN) == 0);
	mi = parse(info);
	assert(mbt_metainfo_file_count(mi) == 3);
	assert(strcmp(mbt_metainfo_file_path(mi, 0), "evil") == 0);
	assert(strcmp(mbt_metainfo_file_path(mi, 1), "a_b") == 0);
	assert(strcmp(mbt_metainfo_file_path(mi, 2), "a_b.1") == 0);
	mbt_metainfo_free(mi);
}

/* Metadata from a peer: the files go inside the data directory. */
static void
test_disk(void)
{
	static const uint8_t peer_id[20];
	char tmpdir[] = "/tmp/mbt_path_XXXXXX", p[300], cmd[300];
	struct spec s[] = {{.p = {"..", "..", "evil"}}, {.p = {"evil"}}};
	struct mbt_be_value *info = info_v1("../top", NULL, s, 2);
	struct mbt_infohash *ih = NULL;
	struct mbt_torrent *t = NULL;
	struct mbt_storage *storage;
	struct mbt_ev *ev;
	unsigned char *enc;
	size_t len;

	assert(mkdtemp(tmpdir));
	assert(mbt_ev_new_default(&ev) == 0);
	assert((storage = mbt_storage_file_new(tmpdir)) != NULL);
	assert(mbt_be_value_encode(info, &enc, &len) == 0);
	mbt_be_unref(info);
	assert(mbt_infohash_new(&ih, MBT_INFOHASH_SHA1,
	    "ABABABABABABABABABABABABABABABABABABABAB") == 0);
	struct mbt_torrent_config cfg = {
		.ev = ev, .ih = ih, .peer_id = peer_id, .storage = storage,
	};
	assert(mbt_torrent_new(&t, &cfg) == 0);
	assert(mbt_torrent_set_metadata(t, enc, len) == 0);
	assert(mbt_torrent_has_metadata(t));
	assert(strcmp(mbt_torrent_name(t), ".._top") == 0);
	assert(mbt_torrent_file_count(t) == 2);
	assert(strcmp(mbt_torrent_file(t, 0)->path, "evil") == 0);
	assert(strcmp(mbt_torrent_file(t, 1)->path, "evil.1") == 0);
	snprintf(p, sizeof(p), "%s/.._top/evil.1", tmpdir);
	assert(access(p, F_OK) == 0);

	mbt_torrent_free(t);
	mbt_infohash_unref(ih);
	free(enc);
	mbt_storage_unref(storage);
	mbt_ev_destroy(ev);
	snprintf(cmd, sizeof(cmd), "rm -rf %s", tmpdir);
	assert(system(cmd) == 0);
}

int
main(void)
{
	test_clean();
	test_name();
	test_utf8_path();
	test_long();
	test_dup();
	test_v2();
	test_disk();
	fprintf(stderr, "torrent_path_test: PASS\n");
	return 0;
}
