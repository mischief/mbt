// SPDX-License-Identifier: ISC
/*
 * A BEP 52 v2-only torrent: no v1 pieces. Each file with data starts on a
 * piece edge, every piece is checked with its v2 hash, and the swarm uses the
 * first 20 bytes of the SHA-256 infohash.
 */
#include <arpa/inet.h>
#include <assert.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include <sha2.h>

#include "mbt/be.h"
#include "mbt/event.h"
#include "mbt/infohash.h"
#include "mbt/metainfo.h"
#include "mbt/session.h"
#include "mbt/storage.h"
#include "mbt/torrent.h"
#include "test_util.h"

#define PLEN 32768
#define BLOCK 16384
#define BIG_LEN 70000           /* three pieces; the layer is padded to four */
#define SMALL_LEN 5000          /* one block: its root is the block hash */
#define SMALL_OFF (3 * PLEN)    /* after big, on the next piece edge */
#define TOTAL (SMALL_OFF + SMALL_LEN)
#define PIECES 4
#define WAIT_STEPS 2000         /* 20 seconds at 10 ms */

static struct mbt_ev *ev;
static uint8_t big[BIG_LEN], small[SMALL_LEN];
static uint8_t v2[32];
/* From make_torrent: big's piece layer with its pad, level 1, and roots. */
static uint8_t g_layer[4 * 32], g_l1[2 * 32], g_big_root[32], g_small_root[32];

static void
sha256(const void *a, size_t alen, const void *b, size_t blen, uint8_t out[32])
{
	SHA2_CTX ctx;

	SHA256Init(&ctx);
	SHA256Update(&ctx, a, alen);
	if (b)
		SHA256Update(&ctx, b, blen);
	SHA256Final(out, &ctx);
}

static struct mbt_be_value *
leaf_dict(int64_t len, const uint8_t *root)
{
	struct mbt_be_value *file, *d;

	assert(mbt_be_dict_new(&d) == 0);
	assert(mbt_be_dict_append_number(d, "length", len) == 0);
	if (root)
		assert(mbt_be_dict_append_string(d, "pieces root", root, 32) == 0);
	assert(mbt_be_dict_new(&file) == 0);
	assert(mbt_be_dict_append_key(file, "", 0, d) == 0);
	mbt_be_unref(d);
	return file;
}

/* Files "big", "empty" and "small" in a v2-only torrent "m". */
static void
make_torrent(int layers_too, unsigned char **out, size_t *out_len)
{
	struct mbt_be_value *root, *info, *tree, *f, *layers, *v;
	uint8_t layer[4 * 32], leaf[2][32], l1[2][32], big_root[32], small_root[32];
	uint8_t zero[32] = {0};
	unsigned char *enc;
	size_t enc_len;

	for (int p = 0; p < 3; p++) {
		for (int b = 0; b < 2; b++) {
			size_t off = (size_t)p * PLEN + (size_t)b * BLOCK;

			if (off >= BIG_LEN)
				memset(leaf[b], 0, 32);
			else
				sha256(big + off, BIG_LEN - off < BLOCK ? BIG_LEN - off : BLOCK,
				       NULL, 0, leaf[b]);
		}
		sha256(leaf[0], 32, leaf[1], 32, layer + p * 32);
	}
	sha256(zero, 32, zero, 32, layer + 96);       /* the pad piece */
	sha256(layer, 32, layer + 32, 32, l1[0]);
	sha256(layer + 64, 32, layer + 96, 32, l1[1]);
	sha256(l1[0], 32, l1[1], 32, big_root);
	sha256(small, SMALL_LEN, NULL, 0, small_root);
	memcpy(g_layer, layer, sizeof(g_layer));
	memcpy(g_l1, l1, sizeof(g_l1));
	memcpy(g_big_root, big_root, 32);
	memcpy(g_small_root, small_root, 32);

	assert(mbt_be_dict_new(&tree) == 0);
	f = leaf_dict(BIG_LEN, big_root);
	assert(mbt_be_dict_append(tree, "big", f) == 0);
	mbt_be_unref(f);
	f = leaf_dict(0, NULL);
	assert(mbt_be_dict_append(tree, "empty", f) == 0);
	mbt_be_unref(f);
	f = leaf_dict(SMALL_LEN, small_root);
	assert(mbt_be_dict_append(tree, "small", f) == 0);
	mbt_be_unref(f);

	assert(mbt_be_dict_new(&info) == 0);
	assert(mbt_be_dict_append(info, "file tree", tree) == 0);
	assert(mbt_be_dict_append_number(info, "meta version", 2) == 0);
	assert(mbt_be_dict_append_string(info, "name", "m", 1) == 0);
	assert(mbt_be_dict_append_number(info, "piece length", PLEN) == 0);
	assert(mbt_be_value_encode(info, &enc, &enc_len) == 0);
	sha256(enc, enc_len, NULL, 0, v2);
	free(enc);

	assert(mbt_be_dict_new(&root) == 0);
	assert(mbt_be_dict_append(root, "info", info) == 0);
	if (layers_too) {
		assert(mbt_be_dict_new(&layers) == 0);
		assert(mbt_be_string_new(&v, layer, 3 * 32) == 0);
		assert(mbt_be_dict_append_key(layers, big_root, 32, v) == 0);
		assert(mbt_be_dict_append(root, "piece layers", layers) == 0);
		mbt_be_unref(v);
		mbt_be_unref(layers);
	}
	assert(mbt_be_value_encode(root, out, out_len) == 0);
	mbt_be_unref(tree);
	mbt_be_unref(info);
	mbt_be_unref(root);
}

static struct mbt_session *
new_session(struct mbt_storage_memory *m)
{
	struct mbt_session_config cfg = {.ev = ev, .disable_utp = 1,
	    .default_storage = mbt_storage_memory_storage(m)};
	struct mbt_session *s;

	assert(mbt_session_new(&s, &cfg) == 0);
	mbt_session_disable_lsd(s);
	return s;
}

/* --- A raw peer that speaks the wire protocol --- */

#define BT_HAVE 4
#define BT_BITFIELD 5
#define BT_UNCHOKE 1
#define BT_REQUEST 6
#define BT_HASH_REQUEST 21
#define BT_HASHES 22
#define BT_HASH_REJECT 23

struct raw {
	int fd;
	uint8_t in[1 << 17];
	size_t len;                     /* bytes in in, after the handshake */
	size_t hs_left;
};

static void
put32(uint8_t *p, uint32_t v)
{
	p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}

static uint32_t
get32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void
raw_send(struct raw *r, uint8_t id, const void *body, size_t blen)
{
	uint8_t hdr[5];

	put32(hdr, (uint32_t)(1 + blen));
	hdr[4] = id;
	assert(write(r->fd, hdr, 5) == 5);
	if (blen)
		assert(write(r->fd, body, blen) == (ssize_t)blen);
}

/* Connect to port, and send our handshake for the swarm hash. */
static void
raw_open(struct raw *r, uint16_t port)
{
	struct sockaddr_in sa = {.sin_family = AF_INET};
	uint8_t hs[68] = {19};

	memset(r, 0, sizeof(*r));
	r->hs_left = 68;
	sa.sin_port = htons(port);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert((r->fd = test_connect(ev, &sa)) >= 0);
	assert(fcntl(r->fd, F_SETFL, O_NONBLOCK) == 0);
	memcpy(hs + 1, "BitTorrent protocol", 19);
	memcpy(hs + 28, v2, 20);
	memcpy(hs + 48, "-XX0000-rawpeerxxxxx", 20);
	assert(write(r->fd, hs, sizeof(hs)) == (ssize_t)sizeof(hs));
}

static void
raw_pump(struct raw *r, int steps)
{
	for (int i = 0; i < steps; i++) {
		uint8_t buf[4096];
		ssize_t n;

		mbt_ev_step(ev, 10);
		while ((n = recv(r->fd, buf, sizeof(buf), 0)) > 0) {
			size_t off = 0;

			if (r->hs_left) {
				off = (size_t)n < r->hs_left ? (size_t)n : r->hs_left;
				r->hs_left -= off;
			}
			if (r->len + (size_t)n - off <= sizeof(r->in)) {
				memcpy(r->in + r->len, buf + off, (size_t)n - off);
				r->len += (size_t)n - off;
			}
		}
	}
}

/* The nth message with this id, its body and body length; NULL if none. */
static const uint8_t *
raw_msg(const struct raw *r, uint8_t id, int nth, size_t *blen)
{
	for (size_t off = 0; off + 4 <= r->len; ) {
		uint32_t ml = get32(r->in + off);

		if (off + 4 + ml > r->len)
			break;
		if (ml > 0 && r->in[off + 4] == id && nth-- == 0) {
			*blen = ml - 1;
			return r->in + off + 5;
		}
		off += 4 + ml;
	}
	return NULL;
}

static int
raw_count(const struct raw *r, uint8_t id)
{
	size_t bl;
	int n = 0;

	while (raw_msg(r, id, n, &bl))
		n++;
	return n;
}

/* Requests for the pieces of big, which need its layer. */
static int
big_requests(const struct raw *r)
{
	const uint8_t *m;
	size_t bl;
	int n = 0;

	for (int i = 0; (m = raw_msg(r, BT_REQUEST, i, &bl)) != NULL; i++)
		n += bl == 12 && get32(m) < 3;
	return n;
}

/* A hash request or reply header: root, base, index, length, proof. */
static void
hash_hdr(uint8_t out[48], const uint8_t *root, uint32_t base, uint32_t index,
         uint32_t length, uint32_t proof)
{
	memcpy(out, root, 32);
	put32(out + 32, base);
	put32(out + 36, index);
	put32(out + 40, length);
	put32(out + 44, proof);
}

/*
 * A seed answers hash requests for big's layer, with the pad piece and the
 * uncle hashes, and rejects each bad one. The base layer is 1: two blocks
 * per piece.
 */
static void
test_hash_requests(struct mbt_storage_memory *sm, const unsigned char *full, size_t len)
{
	static const uint8_t zero[32];
	static const struct {
		int root;                       /* 0 big, 1 small, 2 none */
		uint32_t base, index, length, proof;
	} bad[] = {
		{2, 1, 0, 2, 0}, {1, 1, 0, 2, 0}, {0, 0, 0, 2, 0}, {0, 1, 0, 1, 0},
		{0, 1, 0, 3, 0}, {0, 1, 1, 2, 0}, {0, 1, 0, 8, 0}, {0, 1, 4, 2, 0},
	};
	const uint8_t *roots[] = {g_big_root, g_small_root, zero};
	struct mbt_session *seed;
	struct mbt_torrent *st;
	struct raw r;
	uint8_t req[48], pad[32];
	const uint8_t *m;
	size_t bl;

	seed = new_session(sm);
	assert(mbt_session_add_torrent_buf(seed, full, len, NULL, &st) == 0);
	test_wait_verified(ev, st);
	raw_open(&r, mbt_session_listen_port(seed));
	raw_pump(&r, 5);
	assert(r.hs_left == 0);

	hash_hdr(req, g_big_root, 1, 0, 2, 0);          /* pieces 0 and 1 */
	raw_send(&r, BT_HASH_REQUEST, req, 48);
	hash_hdr(req, g_big_root, 1, 2, 2, 1);          /* 2, the pad, an uncle */
	raw_send(&r, BT_HASH_REQUEST, req, 48);
	hash_hdr(req, g_big_root, 1, 0, 2, 9);          /* more proof than the tree */
	raw_send(&r, BT_HASH_REQUEST, req, 48);
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		hash_hdr(req, roots[bad[i].root], bad[i].base, bad[i].index, bad[i].length,
		         bad[i].proof);
		raw_send(&r, BT_HASH_REQUEST, req, 48);
	}
	for (int i = 0; i < 50 && raw_count(&r, BT_HASH_REJECT) < (int)(sizeof(bad) / sizeof(bad[0])); i++)
		raw_pump(&r, 1);
	printf("v2_only: hash replies %d, rejects %d\n", raw_count(&r, BT_HASHES),
	       raw_count(&r, BT_HASH_REJECT));
	assert(raw_count(&r, BT_HASHES) == 3);
	assert(raw_count(&r, BT_HASH_REJECT) == (int)(sizeof(bad) / sizeof(bad[0])));

	assert((m = raw_msg(&r, BT_HASHES, 0, &bl)) && bl == 48 + 2 * 32);
	assert(memcmp(m + 48, g_layer, 64) == 0);
	assert((m = raw_msg(&r, BT_HASHES, 1, &bl)) && bl == 48 + 3 * 32);
	sha256(zero, 32, zero, 32, pad);
	assert(memcmp(m + 48, g_layer + 64, 32) == 0 && memcmp(m + 80, pad, 32) == 0);
	assert(memcmp(m + 112, g_l1, 32) == 0);
	assert((m = raw_msg(&r, BT_HASHES, 2, &bl)) && bl == 48 + 3 * 32);
	assert(memcmp(m + 112, g_l1 + 32, 32) == 0);
	close(r.fd);
	mbt_session_free(seed);
}

/*
 * A leecher with no layers asks a peer for them. A reject and then bad
 * hashes each make it ask again; the right hashes let it ask for pieces.
 */
static void
test_layer_fetch(const unsigned char *enc, size_t len)
{
	struct mbt_storage_memory *lm = mbt_storage_memory_new();
	struct mbt_session *leech;
	struct mbt_torrent *lt;
	uint8_t bf = 0xf0, have[4], msg[48 + 4 * 32];
	const uint8_t *m;
	struct raw r;
	size_t bl;

	leech = new_session(lm);
	assert(mbt_session_add_torrent_buf(leech, enc, len, NULL, &lt) == 0);
	test_wait_verified(ev, lt);
	raw_open(&r, mbt_session_listen_port(leech));
	raw_pump(&r, 5);
	raw_send(&r, BT_BITFIELD, &bf, 1);
	raw_send(&r, BT_UNCHOKE, NULL, 0);
	for (int i = 0; i < 100 && raw_count(&r, BT_HASH_REQUEST) < 1; i++)
		raw_pump(&r, 1);
	assert((m = raw_msg(&r, BT_HASH_REQUEST, 0, &bl)) && bl == 48);
	assert(memcmp(m, g_big_root, 32) == 0 && get32(m + 40) == 4);

	/* A reject: it asks again at the next have. */
	raw_send(&r, BT_HASH_REJECT, m, 48);
	put32(have, 0);
	raw_send(&r, BT_HAVE, have, 4);
	for (int i = 0; i < 100 && raw_count(&r, BT_HASH_REQUEST) < 2; i++)
		raw_pump(&r, 1);
	assert(raw_count(&r, BT_HASH_REQUEST) == 2);

	/* Hashes that do not lead to the root. */
	memcpy(msg, m, 48);
	memset(msg + 48, 0x5a, 4 * 32);
	raw_send(&r, BT_HASHES, msg, sizeof(msg));
	raw_send(&r, BT_HAVE, have, 4);
	for (int i = 0; i < 100 && raw_count(&r, BT_HASH_REQUEST) < 3; i++)
		raw_pump(&r, 1);
	assert(raw_count(&r, BT_HASH_REQUEST) == 3);
	assert(big_requests(&r) == 0);

	/* The layer: the pieces of big are wanted now. */
	memcpy(msg + 48, g_layer, 4 * 32);
	raw_send(&r, BT_HASHES, msg, sizeof(msg));
	for (int i = 0; i < 200 && big_requests(&r) == 0; i++)
		raw_pump(&r, 1);
	assert(big_requests(&r) > 0);
	close(r.fd);
	mbt_session_free(leech);
	mbt_storage_memory_destroy(lm);
}

static void
test_metainfo(const unsigned char *enc, size_t len)
{
	struct mbt_metainfo *mi;
	char hex[65];

	assert(mbt_metainfo_parse(&mi, enc, len) == 0);
	assert(mbt_metainfo_v2_only(mi) && mbt_metainfo_meta_version(mi) == 2);
	assert(mbt_metainfo_piece_count(mi) == PIECES);
	assert(mbt_metainfo_total_length(mi) == TOTAL);
	/* big, empty, a pad, small */
	assert(mbt_metainfo_file_count(mi) == 4);
	assert(strcmp(mbt_metainfo_file_path(mi, 1), "empty") == 0);
	assert(mbt_metainfo_file_pad(mi, 2));
	assert(mbt_metainfo_file_length(mi, 2) == SMALL_OFF - BIG_LEN);
	assert(strcmp(mbt_metainfo_file_path(mi, 3), "small") == 0);
	/* The v1 calls give the swarm hash: the first 20 bytes of the v2 hash. */
	assert(mbt_infohash_string(mbt_metainfo_infohash_v2(mi), hex, sizeof(hex)) == 0);
	assert(strncmp(mbt_metainfo_infohash_hex(mi), hex, 40) == 0);
	assert(memcmp(mbt_metainfo_infohash(mi)->hash_sha1, v2, 20) == 0);
	mbt_metainfo_free(mi);
}

int
main(void)
{
	struct mbt_storage_memory *sm, *lm;
	struct mbt_session *seed, *leech;
	struct mbt_torrent *st, *lt;
	unsigned char *enc;
	size_t enc_len;

	for (size_t i = 0; i < sizeof(big); i++)
		big[i] = (uint8_t)(i * 11 + i / 513);
	for (size_t i = 0; i < sizeof(small); i++)
		small[i] = (uint8_t)(i * 3 + 1);
	assert(mbt_ev_new_default(&ev) == 0);
	make_torrent(1, &enc, &enc_len);
	test_metainfo(enc, enc_len);

	sm = mbt_storage_memory_new();
	lm = mbt_storage_memory_new();
	assert(mbt_storage_memory_put_file(sm, 0, big, BIG_LEN) == 0);
	assert(mbt_storage_memory_put_file(sm, SMALL_OFF, small, SMALL_LEN) == 0);
	seed = new_session(sm);
	leech = new_session(lm);
	assert(mbt_session_add_torrent_buf(seed, enc, enc_len, NULL, &st) == 0);
	test_wait_verified(ev, st);
	assert(mbt_torrent_complete(st));
	assert(memcmp(mbt_torrent_infohash(st)->hash_sha1, v2, 20) == 0);
	assert(memcmp(mbt_torrent_infohash_v2(st)->hash_sha256, v2, 32) == 0);

	assert(mbt_session_add_torrent_buf(leech, enc, enc_len, NULL, &lt) == 0);
	test_wait_verified(ev, lt);
	assert(mbt_session_add_peer(leech, mbt_torrent_infohash(lt), "127.0.0.1",
	                            mbt_session_listen_port(seed), MBT_SOURCE_MANUAL, 0) == 0);
	for (int i = 0; i < WAIT_STEPS && !mbt_torrent_complete(lt); i++)
		mbt_ev_step(ev, 10);
	assert(mbt_torrent_complete(lt));
	assert(memcmp(mbt_storage_memory_data(lm), big, BIG_LEN) == 0);
	assert(memcmp(mbt_storage_memory_data(lm) + SMALL_OFF, small, SMALL_LEN) == 0);
	mbt_session_free(leech);
	mbt_session_free(seed);
	mbt_storage_memory_destroy(lm);
	free(enc);

	/*
	 * With no piece layers, only the small file's piece has a hash to match.
	 * A leecher with such a file asks a seed that has the layers for them.
	 */
	{
		unsigned char *full;
		size_t full_len;

		make_torrent(1, &full, &full_len);
		make_torrent(0, &enc, &enc_len);
		seed = new_session(sm);
		assert(mbt_session_add_torrent_buf(seed, enc, enc_len, NULL, &st) == 0);
		test_wait_verified(ev, st);
		printf("v2_only: no layers: have %u of %u\n", mbt_torrent_have_count(st), PIECES);
		assert(mbt_torrent_have_count(st) == 1 && mbt_torrent_has_piece(st, PIECES - 1));
		mbt_session_free(seed);

		lm = mbt_storage_memory_new();
		seed = new_session(sm);
		leech = new_session(lm);
		assert(mbt_session_add_torrent_buf(seed, full, full_len, NULL, &st) == 0);
		test_wait_verified(ev, st);
		assert(mbt_session_add_torrent_buf(leech, enc, enc_len, NULL, &lt) == 0);
		test_wait_verified(ev, lt);
		assert(mbt_session_add_peer(leech, mbt_torrent_infohash(lt), "127.0.0.1",
		                            mbt_session_listen_port(seed), MBT_SOURCE_MANUAL, 0) == 0);
		for (int i = 0; i < WAIT_STEPS && !mbt_torrent_complete(lt); i++)
			mbt_ev_step(ev, 10);
		assert(mbt_torrent_complete(lt));
		assert(memcmp(mbt_storage_memory_data(lm), big, BIG_LEN) == 0);
		mbt_session_free(leech);
		mbt_session_free(seed);
		mbt_storage_memory_destroy(lm);

		/*
		 * The data is there, but not the layers: once a peer sends the
		 * layers, the pieces are read again, not fetched.
		 */
		lm = mbt_storage_memory_new();
		assert(mbt_storage_memory_put_file(lm, 0, big, BIG_LEN) == 0);
		assert(mbt_storage_memory_put_file(lm, SMALL_OFF, small, SMALL_LEN) == 0);
		seed = new_session(sm);
		leech = new_session(lm);
		assert(mbt_session_add_torrent_buf(seed, full, full_len, NULL, &st) == 0);
		test_wait_verified(ev, st);
		assert(mbt_session_add_torrent_buf(leech, enc, enc_len, NULL, &lt) == 0);
		test_wait_verified(ev, lt);
		assert(mbt_torrent_have_count(lt) == 1);
		assert(mbt_session_add_peer(leech, mbt_torrent_infohash(lt), "127.0.0.1",
		                            mbt_session_listen_port(seed), MBT_SOURCE_MANUAL, 0) == 0);
		for (int i = 0; i < WAIT_STEPS && !mbt_torrent_complete(lt); i++)
			mbt_ev_step(ev, 10);
		printf("v2_only: recheck: have %u of %u, downloaded %llu\n",
		       mbt_torrent_have_count(lt), PIECES,
		       (unsigned long long)mbt_torrent_bytes_downloaded(lt));
		assert(mbt_torrent_complete(lt));
		assert(mbt_torrent_bytes_downloaded(lt) == 0);
		mbt_session_free(leech);
		mbt_session_free(seed);
		mbt_storage_memory_destroy(lm);
		test_hash_requests(sm, full, full_len);
		test_layer_fetch(enc, enc_len);
		free(full);
	}
	mbt_storage_memory_destroy(sm);
	free(enc);

	mbt_ev_destroy(ev);
	puts("v2_only: ok");
	return 0;
}
