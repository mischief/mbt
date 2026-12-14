// SPDX-License-Identifier: ISC
/*
 * test/metainfo_test.c — unit test for mbt_metainfo API
 */
#include <assert.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdint.h>

#include "mbt/infohash.h"
#include "mbt/metainfo.h"

static void
test_create_single_file(void)
{
	/* Create a temp file */
	char path[] = "/tmp/mbt_mi_test_XXXXXX";
	int fd = mkstemp(path);
	assert(fd >= 0);
	uint8_t data[65536];
	for (int i = 0; i < (int)sizeof(data); i++) data[i] = i & 0xff;
	assert(write(fd, data, sizeof(data)) == (ssize_t)sizeof(data));
	close(fd);

	struct mbt_metainfo *mi;
	assert(mbt_metainfo_new(&mi) == 0);
	assert(mbt_metainfo_set_content(mi, path, 16384) == 0);

	assert(mbt_metainfo_piece_count(mi) == 4);
	assert(mbt_metainfo_piece_length(mi) == 16384);
	assert(mbt_metainfo_total_length(mi) == 65536);
	assert(mbt_metainfo_file_count(mi) == 1);
	assert(mbt_metainfo_name(mi) != NULL);

	/* Encode */
	unsigned char *buf; size_t len;
	assert(mbt_metainfo_encode(mi, &buf, &len) == 0);
	assert(len > 0);
	assert(mbt_metainfo_infohash(mi) != NULL);
	assert(strlen(mbt_metainfo_infohash_hex(mi)) == 40);

	/* Round-trip: parse the encoded output */
	struct mbt_metainfo *mi2;
	assert(mbt_metainfo_parse(&mi2, buf, len) == 0);
	assert(mbt_metainfo_piece_count(mi2) == 4);
	assert(mbt_metainfo_piece_length(mi2) == 16384);
	assert(mbt_metainfo_total_length(mi2) == 65536);
	assert(mbt_metainfo_file_count(mi2) == 1);
	assert(strcmp(mbt_metainfo_name(mi2), mbt_metainfo_name(mi)) == 0);
	assert(strcmp(mbt_metainfo_infohash_hex(mi), mbt_metainfo_infohash_hex(mi2)) == 0);

	free(buf);
	mbt_metainfo_free(mi);
	mbt_metainfo_free(mi2);
	unlink(path);
}

static void
test_trackers(void)
{
	struct mbt_metainfo *mi;
	mbt_metainfo_new(&mi);

	mbt_metainfo_add_tracker(mi, "udp://tracker1:6969");
	mbt_metainfo_add_tracker(mi, "http://tracker2/announce");
	assert(mbt_metainfo_tracker_count(mi) == 2);
	assert(strcmp(mbt_metainfo_tracker(mi, 0), "udp://tracker1:6969") == 0);
	assert(strcmp(mbt_metainfo_tracker(mi, 1), "http://tracker2/announce") == 0);

	mbt_metainfo_free(mi);
}

static void
test_webseeds(void)
{
	static const char list[] = "8:url-listl9:ftp://x/ai5e10:http://x/b12:HTTPS://y/c/ee";
	static const char one[] = "8:url-list10:http://x/ae";
	struct mbt_metainfo *mi, *in;
	char path[] = "/tmp/mbt_ws_XXXXXX";
	unsigned char *enc, *base;
	size_t enc_len, base_len;
	char buf[4096];
	int fd = mkstemp(path);

	assert(fd >= 0);
	assert(write(fd, "hello", 5) == 5);
	close(fd);
	assert(mbt_metainfo_new(&mi) == 0);
	assert(mbt_metainfo_set_content(mi, path, 16384) == 0);
	assert(mbt_metainfo_encode(mi, &base, &base_len) == 0);
	assert(base_len + sizeof(list) < sizeof(buf));

	assert(mbt_metainfo_add_webseed(mi, "ftp://x/a") == -EINVAL);
	assert(mbt_metainfo_add_webseed(mi, "http://") == -EINVAL);
	assert(mbt_metainfo_add_webseed(mi, "http://x/a") == 0);
	assert(mbt_metainfo_add_webseed(mi, "https://y/") == 0);
	for (int i = 0; i < 14; i++)
		assert(mbt_metainfo_add_webseed(mi, "http://z/") == 0);
	assert(mbt_metainfo_add_webseed(mi, "http://z/") == -ENOSPC);
	assert(mbt_metainfo_webseed(mi, 16) == NULL);

	/* Encode writes the URLs. They are not part of the infohash. */
	assert(mbt_metainfo_encode(mi, &enc, &enc_len) == 0);
	assert(mbt_metainfo_parse(&in, enc, enc_len) == 0);
	assert(mbt_metainfo_webseed_count(in) == 16);
	assert(strcmp(mbt_metainfo_webseed(in, 1), "https://y/") == 0);
	assert(mbt_infohash_cmp(mbt_metainfo_infohash(in), mbt_metainfo_infohash(mi)) == 0);
	mbt_metainfo_free(in);
	free(enc);

	memcpy(buf, base, base_len - 1);
	memcpy(buf + base_len - 1, one, sizeof(one) - 1);
	assert(mbt_metainfo_parse(&in, buf, base_len - 1 + sizeof(one) - 1) == 0);
	assert(mbt_metainfo_webseed_count(in) == 1);
	assert(strcmp(mbt_metainfo_webseed(in, 0), "http://x/a") == 0);
	mbt_metainfo_free(in);

	memcpy(buf + base_len - 1, list, sizeof(list) - 1);
	assert(mbt_metainfo_parse(&in, buf, base_len - 1 + sizeof(list) - 1) == 0);
	assert(mbt_metainfo_webseed_count(in) == 2);
	assert(strcmp(mbt_metainfo_webseed(in, 0), "http://x/b") == 0);
	assert(strcmp(mbt_metainfo_webseed(in, 1), "HTTPS://y/c/") == 0);
	mbt_metainfo_free(in);

	free(base);
	mbt_metainfo_free(mi);
	unlink(path);
}

static void
test_private(void)
{
	struct mbt_metainfo *mi;
	mbt_metainfo_new(&mi);
	assert(mbt_metainfo_is_private(mi) == 0);
	mbt_metainfo_set_private(mi, 1);
	assert(mbt_metainfo_is_private(mi) == 1);
	mbt_metainfo_free(mi);
}

static void
test_auto_piece_length(void)
{
	/* Create a small file, pass piece_length=0 → auto-select */
	char path[] = "/tmp/mbt_mi_auto_XXXXXX";
	int fd = mkstemp(path);
	uint8_t data[1024];
	memset(data, 'A', sizeof(data));
	assert(write(fd, data, sizeof(data)) == (ssize_t)sizeof(data));
	close(fd);

	struct mbt_metainfo *mi;
	mbt_metainfo_new(&mi);
	mbt_metainfo_set_content(mi, path, 0);
	/* 1KB file → should auto-select 16KB pieces */
	assert(mbt_metainfo_piece_length(mi) == 16384);
	assert(mbt_metainfo_piece_count(mi) == 1);

	mbt_metainfo_free(mi);
	unlink(path);
}

static void
test_parse_real_torrent(void)
{
	/* Parse ubuntu torrent from repo test corpus */
	FILE *fp = fopen("../fuzz/corpus/ubuntu-24.04.2-desktop-amd64.iso.torrent", "rb");
	if (!fp) fp = fopen("fuzz/corpus/ubuntu-24.04.2-desktop-amd64.iso.torrent", "rb");
	if (!fp) return; /* skip if not found (e.g. out-of-tree build) */

	unsigned char *buf = malloc(4 * 1024 * 1024);
	size_t len = fread(buf, 1, 4 * 1024 * 1024, fp);
	fclose(fp);

	struct mbt_metainfo *mi;
	assert(mbt_metainfo_parse(&mi, buf, len) == 0);
	assert(strcmp(mbt_metainfo_name(mi), "ubuntu-24.04.2-desktop-amd64.iso") == 0);
	assert(mbt_metainfo_piece_length(mi) == 262144);
	assert(mbt_metainfo_tracker_count(mi) >= 1);
	assert(strlen(mbt_metainfo_infohash_hex(mi)) == 40);

	free(buf);
	mbt_metainfo_free(mi);
}

/* BEP 47: a file with 'p' in attr is padding, and encode keeps the attr. */
static void
test_pad(void)
{
	static const char tor[] =
	    "d4:infod5:filesld6:lengthi3e4:pathl1:aeed4:attr1:p6:lengthi13e"
	    "4:pathl4:.pad2:13eed6:lengthi2e4:pathl1:beee4:name1:t"
	    "12:piece lengthi16e6:pieces40:"
	    "0123456789abcdef01230123456789abcdef0123ee";
	struct mbt_metainfo *mi, *mi2;
	unsigned char *buf;
	size_t len;

	assert(mbt_metainfo_parse(&mi, tor, sizeof(tor) - 1) == 0);
	assert(mbt_metainfo_file_count(mi) == 3);
	assert(!mbt_metainfo_file_pad(mi, 0));
	assert(mbt_metainfo_file_pad(mi, 1));
	assert(!mbt_metainfo_file_pad(mi, 2));
	assert(!mbt_metainfo_file_pad(mi, 3));
	assert(mbt_metainfo_total_length(mi) == 18);
	assert(mbt_metainfo_data_length(mi) == 5);
	assert(mbt_metainfo_encode(mi, &buf, &len) == 0);
	assert(memmem(buf, len, "d4:attr1:p6:lengthi13e", 22) != NULL);
	assert(mbt_metainfo_parse(&mi2, buf, len) == 0);
	assert(mbt_metainfo_file_pad(mi2, 1));
	free(buf);
	mbt_metainfo_free(mi2);
	mbt_metainfo_free(mi);
}

/* Encode keeps the info bytes of a parsed torrent, with keys it does not know. */
static void
test_encode_keeps_info(void)
{
	static const char tor[] =
	    "d4:infod6:lengthi18e4:name1:t12:piece lengthi16e6:source3:abc"
	    "6:pieces40:0123456789abcdef01230123456789abcdef0123ee";
	struct mbt_metainfo *mi, *mi2;
	unsigned char *buf;
	size_t len;

	assert(mbt_metainfo_parse(&mi, tor, sizeof(tor) - 1) == 0);
	assert(mbt_metainfo_add_webseed(mi, "http://x/t") == 0);
	assert(mbt_metainfo_add_tracker(mi, "udp://a:1") == 0);
	assert(mbt_metainfo_encode(mi, &buf, &len) == 0);
	assert(memmem(buf, len, "6:source3:abc", 13) != NULL);
	assert(mbt_metainfo_parse(&mi2, buf, len) == 0);
	assert(strcmp(mbt_metainfo_infohash_hex(mi), mbt_metainfo_infohash_hex(mi2)) == 0);
	assert(mbt_metainfo_webseed_count(mi2) == 1);
	assert(strcmp(mbt_metainfo_tracker(mi2, 0), "udp://a:1") == 0);
	free(buf);
	mbt_metainfo_free(mi2);
	mbt_metainfo_free(mi);
}

/* The checks of the download path apply here too. */
static void
test_parse_rejects(void)
{
	static const char *bad[] = {
		/* a path that leaves the directory */
		"d4:infod5:filesld6:lengthi18e4:pathl2:..1:xeee4:name1:t"
		"12:piece lengthi16e6:pieces40:0123456789abcdef01230123456789abcdef0123ee",
		/* an unsafe name */
		"d4:infod6:lengthi18e4:name2:..12:piece lengthi16e"
		"6:pieces40:0123456789abcdef01230123456789abcdef0123ee",
		/* one piece hash for two pieces */
		"d4:infod6:lengthi18e4:name1:t12:piece lengthi16e"
		"6:pieces20:0123456789abcdef0123ee",
		/* no piece hashes */
		"d4:infod6:lengthi18e4:name1:t12:piece lengthi16eee",
	};
	struct mbt_metainfo *mi;

	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
		assert(mbt_metainfo_parse(&mi, bad[i], strlen(bad[i])) == -EINVAL);
}

int main(void)
{
	test_create_single_file();
	test_trackers();
	test_webseeds();
	test_private();
	test_auto_piece_length();
	test_parse_real_torrent();
	test_pad();
	test_encode_keeps_info();
	test_parse_rejects();
	fprintf(stderr, "metainfo_test: PASS\n");
	return 0;
}
