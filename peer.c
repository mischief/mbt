// SPDX-License-Identifier: ISC
#include "mbt/compat.h"
#include <sys/socket.h>
#include <arpa/inet.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <netinet/in.h>
#include <sys/types.h>

#include "mbt/peer_source.h"
#include "mbt/log.h"
#include "mbt/event.h"
#include "mbt/conn.h"
#include "mbt/infohash.h"
#include "mbt/pack.h"
#include "mbt/peer.h"
#include "mbt/bitmap.h"
#include "mbt/be.h"
#include "mbt/holepunch.h"
#include "mbt/mse.h"
#include "internal.h"
#include "version.h"
#include "banned.h"

struct mbt_bitmap;
struct mbt_ev_timer;

/* Protocol constants */
enum {
	HANDSHAKE_SIZE = 1 + 19 + 8 + 20 + 20, /* 68 */
	METADATA_BLOCKSIZE = 1 << 14,
};

/* Our BEP 10 extended message ids: what we advertise in "m" and what peers
 * put in the header of extended messages they send us. */
enum {
	EXT_ID_UT_METADATA  = 3,
	EXT_ID_UT_PEX       = 4,
	EXT_ID_UT_HOLEPUNCH = 5,
};

/* Handshake reserved byte flags */

struct mbt_peer {
	uint64_t keepalive_us;  /* the first keepalive after this, then each half */
	enum mbt_peer_state state;
	struct mbt_ev *ev;
	struct mbt_conn *conn;
	struct mbt_ev_timer *timer;
	struct mbt_ev_timer *defer;

	struct mbt_infohash *ih;
	struct mbt_infohash *ih_alt;  /* BEP 52 hybrid: the other swarm hash, or NULL */
	uint8_t our_id[20];
	uint8_t their_id[20];
	uint8_t ext[8];
	uint32_t flags;
	char addr[INET6_ADDRSTRLEN];
	uint16_t conn_port;    /* ephemeral TCP source port, for logging */
	uint16_t listen_port;  /* peer's listen port from BEP 10 "p", 0 if unknown */
	uint16_t our_listen_port; /* our listen port to advertise in extension handshake */
	enum mbt_peer_source source;  /* mbt_peer_source flags */

	struct mbt_peer_callbacks cb;
	void *cb_arg;
	void *user; /* torrent.c stashes torrent_peer* here */

	/* choke/interest state */
	int peer_choking;   /* they are choking us */
	int peer_interested;
	int am_interested;
	int am_choking;

	/* extension protocol */
	char client_version[20]; /* BEP 10 "v" string, empty if unknown */
	uint8_t ut_metadata_id; /* their msg id for ut_metadata, 0=unsupported */
	uint8_t ut_pex_id;     /* their msg id for ut_pex, 0=unsupported */
	uint8_t ut_holepunch_id; /* their msg id for ut_holepunch (BEP 55), 0=unsupported */
	char yourip[INET6_ADDRSTRLEN]; /* BEP 10 "yourip": our address as they see it, "" if not sent */
	uint8_t have_all;      /* BEP 6: peer sent HAVE_ALL (deferred until piece_count known) */
	size_t metadata_size;
	int reqq;              /* peer's max outstanding requests (0=unknown) */

	/* bitfield */
	struct mbt_bitmap *bitfield;
	uint32_t piece_count;
	size_t our_metadata_size; /* metadata we can serve (0 = unknown) */
	int our_reqq;            /* max requests we accept (0 = don't advertise) */

	/* message framing */
	size_t msglen;
};

/* --- Internal helpers --- */

static ssize_t
peer_write(struct mbt_peer *p, const void *buf, size_t len)
{
	return mbt_conn_write(p->conn, buf, len);
}

static ssize_t
peer_write_msg(struct mbt_peer *p, const void *buf, size_t len)
{
	uint8_t prefix[4];
	struct mbt_packer pk;
	size_t used;
	mbt_pack_init(&pk, prefix, sizeof(prefix));
	mbt_pack_u32(&pk, (uint32_t)len);
	int prv = mbt_pack_end(&pk, &used);
	if (prv < 0)
		return prv;

	struct iovec iov[2] = {
		{ .iov_base = (void *)prefix,    .iov_len = sizeof(prefix) },
		{ .iov_base = (void *)buf,       .iov_len = len },
	};
	ssize_t rv = mbt_conn_writev(p->conn, iov, 2);
	return rv < 0 ? rv : 0;
}

/* Read up to three big-endian fields from a received header. */
static int
peer_unpack_u32s(const void *buf, size_t len, uint32_t *a, uint32_t *b, uint32_t *c)
{
	struct mbt_unpacker pk;
	size_t used;

	mbt_unpack_init(&pk, buf, len);
	*a = mbt_unpack_u32(&pk);
	if (b)
		*b = mbt_unpack_u32(&pk);
	if (c)
		*c = mbt_unpack_u32(&pk);
	return mbt_unpack_end(&pk, &used);
}

/* Send a packed message. A pack error returns here, in place of the write. */
static int
peer_write_packed(struct mbt_peer *p, struct mbt_packer *pk)
{
	size_t used;
	int rv = mbt_pack_end(pk, &used);

	if (rv < 0)
		return rv;
	return peer_write_msg(p, pk->start, used) < 0 ? -EIO : 0;
}

/* BEP 3: a bitfield has ceil(count/8) bytes, and its spare bits are zero. */
static int
bitfield_fits(const uint8_t *buf, size_t len, uint32_t count)
{
	if (len != ((size_t)count + 7) / 8)
		return 0;
	return count % 8 == 0 || (buf[len - 1] & (0xff >> (count % 8))) == 0;
}

static void
peer_error(struct mbt_peer *p, int err)
{
	if (p->state == MBT_PEER_CLOSED)
		return;
	mbt_log_debug(MBT_LOG_PEER, "%s:%hu: %s", p->addr, p->conn_port,
	             err == 0 ? "EOF" : strerror(-err));
	p->state = MBT_PEER_CLOSED;
	if (p->cb.on_error)
		p->cb.on_error(p, err, p->cb_arg);
}

/* --- Keepalive timer --- */

#define KEEPALIVE_US (120 * 1000000ULL)

static void
peer_keepalive_cb(struct mbt_ev_timer *timer, void *v)
{
	struct mbt_peer *p = v;
	mbt_ev_timer_mod(timer, p->keepalive_us / 2);
	peer_write(p, "\0\0\0\0", 4);
}

/* --- Handshake --- */

static int
peer_send_handshake(struct mbt_peer *p)
{
	unsigned char buf[HANDSHAKE_SIZE];
	unsigned char ext[8] = {0};

	/* BEP 10 */
	ext[5] |= RESERVED_EXTENSION;
	/* BEP 6 Fast Extension */
	ext[7] |= RESERVED_FAST;
	/* BEP 52: a hybrid torrent; the peer can answer with the v2 hash */
	if (p->ih_alt)
		ext[7] |= RESERVED_V2;

	struct mbt_packer pk;
	mbt_pack_init(&pk, buf, sizeof(buf));
	mbt_pack_u8(&pk, 19);
	mbt_pack_mem(&pk, "BitTorrent protocol", 19);
	mbt_pack_mem(&pk, ext, 8);
	mbt_pack_mem(&pk, p->ih->hash_sha1, 20);
	mbt_pack_mem(&pk, p->our_id, 20);
	size_t o;
	int prv = mbt_pack_end(&pk, &o);
	if (prv < 0)
		return prv;

	if (peer_write(p, buf, o) < 0)
		return -EIO;

	return 0;
}

static int
peer_recv_handshake(struct mbt_peer *p)
{
	unsigned char buf[HANDSHAKE_SIZE];
	unsigned char proto[19], hash[20];

	if (mbt_conn_read(p->conn, buf, HANDSHAKE_SIZE) != HANDSHAKE_SIZE)
		return -ENOMSG;

	struct mbt_unpacker pk;
	mbt_unpack_init(&pk, buf, sizeof(buf));
	uint8_t pstrlen = mbt_unpack_u8(&pk);
	mbt_unpack_mem(&pk, proto, 19);

	if (pstrlen != 19 || memcmp(proto, "BitTorrent protocol", 19) != 0)
		return -ENOMSG;

	mbt_unpack_mem(&pk, p->ext, 8);

	/* Parse reserved byte flags */
	p->flags = 0;
	if (p->ext[7] & RESERVED_DHT) p->flags |= MBT_PEER_FLAG_DHT;
	if (p->ext[7] & RESERVED_FAST) p->flags |= MBT_PEER_FLAG_FAST;
	if (p->ext[5] & RESERVED_EXTENSION) p->flags |= MBT_PEER_FLAG_EXTENSION;

	mbt_unpack_mem(&pk, hash, 20);

	/* A hybrid peer can answer with the other swarm hash: use it from now on. */
	if (memcmp(hash, p->ih->hash_sha1, 20) != 0) {
		struct mbt_infohash *t;

		if (!p->ih_alt || memcmp(hash, p->ih_alt->hash_sha1, 20) != 0)
			return -ENOMSG;
		t = p->ih;
		p->ih = p->ih_alt;
		p->ih_alt = t;
		mbt_log_debug(MBT_LOG_PEER, "%s:%hu: answered with the other swarm hash",
		              p->addr, p->conn_port);
	}

	mbt_unpack_mem(&pk, p->their_id, 20);
	size_t used;
	if (mbt_unpack_end(&pk, &used) < 0)
		return -ENOMSG;

	/* We dialed ourselves (our own external address, through a NAT that
	 * hairpins). The owner learns the address from this error. */
	if (memcmp(p->their_id, p->our_id, 20) == 0)
		return -ELOOP;

	return 0;
}

static int
peer_send_extension_handshake(struct mbt_peer *p)
{
	_cleanup_be_ struct mbt_be_value *be = NULL;
	unsigned char *encoded = NULL;
	size_t sz;
	int rv;

	_cleanup_be_ struct mbt_be_value *m = NULL;
	if (mbt_be_dict_new(&be) < 0) return -ENOMEM;
	if (mbt_be_dict_new(&m) < 0) return -ENOMEM;
	if (mbt_be_dict_append_number(m, "ut_holepunch", EXT_ID_UT_HOLEPUNCH) < 0) return -ENOMEM;
	if (mbt_be_dict_append_number(m, "ut_metadata", EXT_ID_UT_METADATA) < 0) return -ENOMEM;
	if (mbt_be_dict_append_number(m, "ut_pex", EXT_ID_UT_PEX) < 0) return -ENOMEM;
	if (mbt_be_dict_append(be, "m", m) < 0) return -ENOMEM;
	if (p->our_listen_port > 0)
		if (mbt_be_dict_append_number(be, "p", p->our_listen_port) < 0) return -ENOMEM;
	if (p->our_metadata_size > 0)
		if (mbt_be_dict_append_number(be, "metadata_size", (int64_t)p->our_metadata_size) < 0) return -ENOMEM;
	if (p->our_reqq > 0)
		if (mbt_be_dict_append_number(be, "reqq", p->our_reqq) < 0) return -ENOMEM;
	if (mbt_be_dict_append_string(be, "v", "mbt " MBT_VERSION, strlen("mbt " MBT_VERSION)) < 0) return -ENOMEM;
	/* BEP 10 "yourip": tell the peer its address as we see it, so it
	 * can learn its external address (and skip dialing itself). */
	{
		unsigned char ipbuf[16];
		if (inet_pton(AF_INET, p->addr, ipbuf) == 1) {
			if (mbt_be_dict_append_string(be, "yourip", ipbuf, 4) < 0) return -ENOMEM;
		} else if (inet_pton(AF_INET6, p->addr, ipbuf) == 1) {
			if (mbt_be_dict_append_string(be, "yourip", ipbuf, 16) < 0) return -ENOMEM;
		}
	}

	rv = mbt_be_value_encode(be, &encoded, &sz);
	if (rv < 0)
		return rv;

	unsigned char *packed = malloc(2 + sz);
	if (!packed) { free(encoded); return -ENOMEM; }
	struct mbt_packer pk;
	mbt_pack_init(&pk, packed, 2 + sz);
	mbt_pack_u8(&pk, BT_EXTENSION);
	mbt_pack_u8(&pk, 0);
	mbt_pack_mem(&pk, encoded, sz);
	free(encoded);

	int wr = peer_write_packed(p, &pk);
	free(packed);
	return wr;
}

static int
peer_parse_extension_handshake(struct mbt_peer *p, const unsigned char *buf,
                               size_t len)
{
	_cleanup_be_ struct mbt_be_value *be = NULL;
	struct mbt_be_value *tmp;
	int rv;

	if (len == 0)
		return -ENOMSG;

	rv = mbt_be_value_parse(buf, len, &be);
	if (rv < 0)
		return rv;

	tmp = mbt_be_find(be, "m");
	if (tmp) {
		struct mbt_be_value *utm = mbt_be_find(tmp, "ut_metadata");
		if (utm && utm->type == BE_INTEGER)
			p->ut_metadata_id = (uint8_t)utm->integer;

		struct mbt_be_value *utp = mbt_be_find(tmp, "ut_pex");
		if (utp && utp->type == BE_INTEGER)
			p->ut_pex_id = (uint8_t)utp->integer;

		/* BEP 10: an id of 0 in a later handshake disables the
		 * extension; out-of-range ids are treated the same way. */
		struct mbt_be_value *uth = mbt_be_find(tmp, "ut_holepunch");
		if (uth && uth->type == BE_INTEGER)
			p->ut_holepunch_id = (uth->integer > 0 && uth->integer < 256)
			                     ? (uint8_t)uth->integer : 0;
	}

	tmp = mbt_be_find(be, "p");
	if (tmp && tmp->type == BE_INTEGER && tmp->integer > 0 && tmp->integer < 65536)
		p->listen_port = (uint16_t)tmp->integer;

	tmp = mbt_be_find(be, "metadata_size");
	if (tmp && tmp->type == BE_INTEGER && tmp->integer > 0)
		p->metadata_size = (size_t)tmp->integer;

	tmp = mbt_be_find(be, "reqq");
	if (tmp && tmp->type == BE_INTEGER && tmp->integer > 0)
		p->reqq = (int)tmp->integer;

	tmp = mbt_be_find(be, "v");
	if (tmp && tmp->type == BE_STRING && tmp->string.len > 0) {
		size_t n = MIN(tmp->string.len, sizeof(p->client_version) - 1);
		const unsigned char *src = (const unsigned char *)tmp->string.buf;
		for (size_t i = 0; i < n; i++)
			p->client_version[i] = (src[i] >= 0x20 && src[i] != 0x7f) ? (char)src[i] : '?';
		p->client_version[n] = '\0';
	}

	/* BEP 10 "yourip": compact address (4 or 16 bytes) the peer sees us at */
	tmp = mbt_be_find(be, "yourip");
	if (tmp && tmp->type == BE_STRING &&
	    (tmp->string.len == 4 || tmp->string.len == 16)) {
		int af = tmp->string.len == 4 ? AF_INET : AF_INET6;
		if (!inet_ntop(af, tmp->string.buf, p->yourip, sizeof(p->yourip)))
			p->yourip[0] = '\0';
	}

	return 0;
}

static int peer_take_rest(struct mbt_peer *p, unsigned char **out, size_t *len);

/* Read the rest of the current message as an extension handshake. The whole
 * dictionary is read whatever its size (the old fixed 1024-byte buffer left
 * the tail of a larger handshake in the stream). A malformed handshake is
 * logged and ignored; the message is consumed either way. */
static int
peer_recv_extension_handshake(struct mbt_peer *p)
{
	unsigned char *buf;
	size_t len;
	int rv;

	rv = peer_take_rest(p, &buf, &len);
	if (rv < 0)
		return rv;
	rv = peer_parse_extension_handshake(p, buf, len);
	if (rv < 0)
		mbt_log_debug(MBT_LOG_PEER, "%s:%hu: bad extension handshake (%zu bytes)",
		              p->addr, p->conn_port, len);
	free(buf);
	return 0;
}

/* --- Message dispatch (ACTIVE state) --- */

/*
 * Message body accounting. p->msglen is the number of bytes of the current
 * message not yet consumed; the read watermark guarantees all of them are
 * buffered. Every read of a message body goes through peer_take(), and
 * peer_skip() discards whatever a handler left over, so a message that is
 * longer than its handler expects can never leave bytes behind to be parsed
 * as the next length prefix.
 */
static int
peer_take(struct mbt_peer *p, void *buf, size_t n)
{
	if (n > p->msglen)
		return -EPROTO;
	if (mbt_conn_read(p->conn, buf, n) != (ssize_t)n)
		return -EIO;
	p->msglen -= n;
	return 0;
}

static void
peer_skip(struct mbt_peer *p)
{
	unsigned char discard[1024];

	while (p->msglen > 0) {
		size_t chunk = MIN(p->msglen, sizeof(discard));
		ssize_t n = mbt_conn_read(p->conn, discard, chunk);
		if (n <= 0)
			break;
		p->msglen -= (size_t)n;
	}
	p->msglen = 0;
}

/* Read the rest of the message into a fresh buffer (*out, *len). An empty
 * remainder yields *out == NULL and *len == 0. */
static int
peer_take_rest(struct mbt_peer *p, unsigned char **out, size_t *len)
{
	size_t n = p->msglen;
	int rv;

	*out = NULL;
	*len = 0;
	if (n == 0)
		return 0;
	unsigned char *buf = malloc(n);
	if (!buf)
		return -ENOMEM;
	rv = peer_take(p, buf, n);
	if (rv < 0) {
		free(buf);
		return rv;
	}
	*out = buf;
	*len = n;
	return 0;
}

static int peer_rx_body(struct mbt_peer *p, uint8_t cmd);

static int
peer_rx_message(struct mbt_peer *p)
{
	uint8_t cmd;
	ssize_t sz;
	uint32_t length;
	unsigned char lenbuf[4];
	int rv;

	if (!p->msglen) {
		sz = mbt_conn_read(p->conn, lenbuf, 4);
		if (sz != 4)
			return -EIO;
		if ((rv = peer_unpack_u32s(lenbuf, 4, &length, NULL, NULL)) < 0)
			return rv;

		if (length == 0)
			return 0; /* keepalive */

		if (length > (1 << 18)) {
			mbt_log_debug(MBT_LOG_PEER, "%s:%hu: msg too large: %u (raw: %02x%02x%02x%02x)",
			             p->addr, p->conn_port, length,
			             lenbuf[0], lenbuf[1], lenbuf[2], lenbuf[3]);
			/* Peek at next bytes for debugging */
			unsigned char peek[8] = {0};
			mbt_conn_read(p->conn, peek, sizeof(peek));
			mbt_log_debug(MBT_LOG_PEER, "%s:%hu: next 8 bytes: %02x %02x %02x %02x %02x %02x %02x %02x",
			             p->addr, p->conn_port, peek[0], peek[1], peek[2], peek[3],
			             peek[4], peek[5], peek[6], peek[7]);
			return -ENOMSG;
		}

		p->msglen = length;
		mbt_conn_set_watermark(p->conn, p->msglen);
		return 0;
	}

	rv = peer_take(p, &cmd, 1);
	if (rv < 0)
		return rv;
	return peer_rx_body(p, cmd);
}

/* BEP 52: hash request, hashes and hash reject share a 48-byte header. */
static int
peer_rx_hash(struct mbt_peer *p, uint8_t cmd)
{
	unsigned char hdr[48];
	struct mbt_hash_req req;
	unsigned char *rest;
	size_t n;
	int rv;

	if ((rv = peer_take(p, hdr, sizeof(hdr))) < 0)
		return rv;
	memcpy(req.root, hdr, 32);
	if ((rv = peer_unpack_u32s(hdr + 32, 12, &req.base, &req.index, &req.length)) < 0 ||
	    (rv = peer_unpack_u32s(hdr + 44, 4, &req.proof, NULL, NULL)) < 0)
		return rv;
	if (cmd == BT_HASH_REQUEST) {
		if (p->cb.on_hash_request)
			p->cb.on_hash_request(p, &req, p->cb_arg);
		else
			mbt_peer_send_hash_reject(p, &req);
	} else if (cmd == BT_HASH_REJECT) {
		if (p->cb.on_hash_reject)
			p->cb.on_hash_reject(p, &req, p->cb_arg);
	} else {
		if ((rv = peer_take_rest(p, &rest, &n)) < 0)
			return rv;
		if (n % 32 != 0) {
			free(rest);
			return -EPROTO;
		}
		if (p->cb.on_hashes)
			p->cb.on_hashes(p, &req, rest, n / 32, p->cb_arg);
		free(rest);
	}
	return 0;
}

/* Handle a message whose command byte is read. */
static int
peer_rx_body(struct mbt_peer *p, uint8_t cmd)
{
	ssize_t sz;
	uint32_t piece, offset, req_len;
	unsigned char buf[16];
	int rv;

	/*
	 * Each case reads its fixed fields with peer_take(), which fails with
	 * -EPROTO on a message too short for them (rather than reading into the
	 * next message). Trailing bytes a case does not use are discarded by
	 * peer_skip() after the switch.
	 */
	switch (cmd) {
	case BT_CHOKE:
		p->peer_choking = 1;
		if (p->cb.on_choke)
			p->cb.on_choke(p, 1, p->cb_arg);
		break;

	case BT_UNCHOKE:
		p->peer_choking = 0;
		if (p->cb.on_choke)
			p->cb.on_choke(p, 0, p->cb_arg);
		break;

	case BT_INTERESTED:
		p->peer_interested = 1;
		if (p->cb.on_interest)
			p->cb.on_interest(p, 1, p->cb_arg);
		break;

	case BT_NOT_INTERESTED:
		p->peer_interested = 0;
		if (p->cb.on_interest)
			p->cb.on_interest(p, 0, p->cb_arg);
		break;

	case BT_HAVE:
		if ((rv = peer_take(p, buf, 4)) < 0)
			return rv;
		if ((rv = peer_unpack_u32s(buf, 4, &piece, NULL, NULL)) < 0)
			return rv;
		if (!p->bitfield && p->piece_count > 0)
			mbt_bitmap_new_bits(&p->bitfield, p->piece_count);
		if (p->bitfield)
			mbt_bitmap_set(p->bitfield, piece);
		if (p->cb.on_have)
			p->cb.on_have(p, piece, p->cb_arg);
		break;

	case BT_BITFIELD:
		{
		unsigned char *bfbuf;
		size_t bflen;
		if ((rv = peer_take_rest(p, &bfbuf, &bflen)) < 0)
			return rv;
		/* Without metadata the count is not known: check it later. */
		if (p->piece_count > 0 &&
		    !bitfield_fits(bfbuf, bflen, p->piece_count)) {
			mbt_log_debug(MBT_LOG_PEER, "%s:%hu: bad bitfield (%zu bytes)",
			              p->addr, p->conn_port, bflen);
			free(bfbuf);
			return -EPROTO;
		}
		mbt_bitmap_unref(p->bitfield);
		p->bitfield = NULL;
		mbt_bitmap_fromarray(&p->bitfield, bfbuf, bflen, p->piece_count);
		free(bfbuf);
		if (p->cb.on_bitfield)
			p->cb.on_bitfield(p, p->bitfield, p->cb_arg);
		break;
		}

	case BT_REQUEST:
		if ((rv = peer_take(p, buf, 12)) < 0)
			return rv;
		if ((rv = peer_unpack_u32s(buf, 12, &piece, &offset, &req_len)) < 0)
			return rv;
		if (p->cb.on_request)
			p->cb.on_request(p, piece, offset, req_len, p->cb_arg);
		break;

	case BT_PIECE: {
		unsigned char hdr[8];
		if ((rv = peer_take(p, hdr, 8)) < 0)
			return rv;
		if ((rv = peer_unpack_u32s(hdr, 8, &piece, &offset, NULL)) < 0)
			return rv;
		unsigned char *data;
		size_t data_len;
		if ((rv = peer_take_rest(p, &data, &data_len)) < 0)
			return rv;
		if (data_len > 0 && p->cb.on_piece)
			p->cb.on_piece(p, piece, offset, data, data_len, p->cb_arg);
		free(data);
		break;
	}

	case BT_EXTENSION: {
		uint8_t extcmd;
		if ((rv = peer_take(p, &extcmd, 1)) < 0)
			return rv;

		if (extcmd == 0) {
			/* extension handshake (can arrive again) */
			if ((rv = peer_recv_extension_handshake(p)) < 0)
				return rv;
		} else if (p->ut_metadata_id && extcmd == EXT_ID_UT_METADATA) {
			/* ut_metadata message */
			unsigned char *mbuf;
			size_t mlen;
			if ((rv = peer_take_rest(p, &mbuf, &mlen)) < 0)
				return rv;
			sz = (ssize_t)mlen;

			_cleanup_be_ struct mbt_be_value *be = NULL;
			rv = mbt_be_value_parse(mbuf, sz, &be);
			if (rv > 0) {
				struct mbt_be_value *mt = mbt_be_find(be, "msg_type");
				struct mbt_be_value *pt = mbt_be_find(be, "piece");
				if (mt && mt->type == BE_INTEGER && pt && pt->type == BE_INTEGER) {
					if (mt->integer == 0) {
						/* Request — fire on_metadata_request */
						if (p->cb.on_metadata_request)
							p->cb.on_metadata_request(p, (int)pt->integer, p->cb_arg);
					} else if (mt->integer == 1) {
						/* Data response */
						size_t data_off = rv;
						if (p->cb.on_metadata)
							p->cb.on_metadata(p, (int)pt->integer,
							                  mbuf + data_off, sz - data_off, p->cb_arg);
					}
				}
			}
			free(mbuf);
		} else if (extcmd == EXT_ID_UT_PEX) {
			/* ut_pex: peer exchange */
			unsigned char *pbuf;
			size_t plen;
			if ((rv = peer_take_rest(p, &pbuf, &plen)) < 0)
				return rv;
			sz = (ssize_t)plen;

			_cleanup_be_ struct mbt_be_value *be = NULL;
			rv = mbt_be_value_parse(pbuf, sz, &be);
			if (rv > 0) {
				struct mbt_be_value *added = mbt_be_find(be, "added");
				struct mbt_be_value *added_f = mbt_be_find(be, "added.f");
				const uint8_t *flags_buf = NULL;
				size_t flags_len = 0;
				if (added_f && added_f->type == BE_STRING) {
					flags_buf = (const uint8_t *)added_f->string.buf;
					flags_len = added_f->string.len;
				}
				if (added && added->type == BE_STRING && added->string.len >= 6) {
					int count = (int)(added->string.len / 6);
					uint8_t *d = (uint8_t *)added->string.buf;
					for (int i = 0; i < count; i++) {
						char addr[INET_ADDRSTRLEN];
						uint16_t port;
						inet_ntop(AF_INET, d + i * 6, addr, sizeof(addr));
						memcpy(&port, d + i * 6 + 4, 2);
						port = ntohs(port);
						uint8_t pf = (flags_buf && (size_t)i < flags_len)
						             ? flags_buf[i] : 0;
						if (p->cb.on_pex)
							p->cb.on_pex(p, addr, port, pf, p->cb_arg);
					}
				}
			}
			free(pbuf);
		} else if (extcmd == EXT_ID_UT_HOLEPUNCH) {
			/* BEP 55. Messages from a peer that did not advertise
			 * ut_holepunch MUST be ignored silently, as must
			 * malformed ones. */
			unsigned char hbuf[MBT_HP_MSG_MAX_LEN];
			size_t hlen = p->msglen;
			struct mbt_hp_msg hm;

			if (!p->ut_holepunch_id || hlen > sizeof(hbuf))
				break;
			if ((rv = peer_take(p, hbuf, hlen)) < 0)
				return rv;
			if (mbt_hp_decode(hbuf, hlen, &hm) < 0) {
				mbt_log_debug(MBT_LOG_PEER, "%s:%hu: bad ut_holepunch message (%zu bytes)",
				              p->addr, p->conn_port, hlen);
				break;
			}
			if (p->cb.on_holepunch)
				p->cb.on_holepunch(p, &hm, p->cb_arg);
		}
		/* unknown extension: peer_skip() below discards it */
		break;
	}


	default:
		/* BEP 5: PORT message — peer's DHT port */
		if (cmd == BT_PORT && p->msglen >= 2) {
			uint8_t portbuf[2];
			if ((rv = peer_take(p, portbuf, 2)) < 0)
				return rv;
			uint16_t dht_port = (portbuf[0] << 8) | portbuf[1];
			if (p->cb.on_port)
				p->cb.on_port(p, dht_port, p->cb_arg);
			break;
		}
		/* BEP 6 Fast Extension messages */
		if (cmd == BT_HAVE_ALL && (p->flags & MBT_PEER_FLAG_FAST)) {
			/* HAVE_ALL — peer has everything */
			if (p->piece_count == 0) {
				mbt_log_debug(MBT_LOG_PEER, "%s:%hu: HAVE_ALL (deferred, piece_count unknown)",
				              p->addr, p->conn_port);
				p->have_all = 1; /* deferred until piece_count known */
				break;
			}
			mbt_log_debug(MBT_LOG_PEER, "%s:%hu: HAVE_ALL (%u pieces)",
			              p->addr, p->conn_port, p->piece_count);
			if (p->bitfield)
				mbt_bitmap_unref(p->bitfield);
			mbt_bitmap_new_bits(&p->bitfield, p->piece_count);
			for (uint32_t i = 0; i < p->piece_count; i++)
				mbt_bitmap_set(p->bitfield, i);
			if (p->cb.on_bitfield)
				p->cb.on_bitfield(p, p->bitfield, p->cb_arg);
			break;
		}
		if (cmd == BT_HAVE_NONE && (p->flags & MBT_PEER_FLAG_FAST)) {
			/* HAVE_NONE — peer has nothing */
			mbt_log_debug(MBT_LOG_PEER, "%s:%hu: HAVE_NONE",
			              p->addr, p->conn_port);
			if (p->piece_count == 0) break;
			if (p->bitfield)
				mbt_bitmap_unref(p->bitfield);
			mbt_bitmap_new_bits(&p->bitfield, p->piece_count);
			if (p->cb.on_bitfield)
				p->cb.on_bitfield(p, p->bitfield, p->cb_arg);
			break;
		}
		if (cmd == BT_REJECT && (p->flags & MBT_PEER_FLAG_FAST) && p->msglen >= 12) {
			/* REJECT_REQUEST — peer won't serve this block */
			unsigned char rj[12];
			if ((rv = peer_take(p, rj, 12)) < 0)
				return rv;
			uint32_t rpiece, roffset, rlen;
			if ((rv = peer_unpack_u32s(rj, 12, &rpiece, &roffset, &rlen)) < 0)
				return rv;
			if (p->cb.on_reject)
				p->cb.on_reject(p, rpiece, roffset, rlen, p->cb_arg);
			break;
		}
		if (cmd == BT_ALLOWED_FAST && (p->flags & MBT_PEER_FLAG_FAST) && p->msglen >= 4) {
			/* ALLOWED_FAST — piece we can request while choked */
			unsigned char af[4];
			if ((rv = peer_take(p, af, 4)) < 0)
				return rv;
			/* Store or just log — for now ignore (we still request normally) */
			break;
		}

		if (cmd == BT_HASH_REQUEST || cmd == BT_HASHES || cmd == BT_HASH_REJECT) {
			if ((rv = peer_rx_hash(p, cmd)) < 0)
				return rv;
			break;
		}

		/* unknown message: peer_skip() below discards the payload */
		break;
	}

	peer_skip(p);
	mbt_conn_set_watermark(p->conn, 4);
	return 0;
}

/* --- Connection callbacks --- */

static void
peer_on_read(struct mbt_conn *c, void *v)
{
	struct mbt_peer *p = v;
	int rv;

	(void)c;


	if (p->state == MBT_PEER_CLOSED)
		return;

	switch (p->state) {
	case MBT_PEER_HANDSHAKE:
		rv = peer_recv_handshake(p);
		if (rv < 0) {
			mbt_log_debug(MBT_LOG_PEER, "%s:%hu: handshake failed: %s",
			              p->addr, p->conn_port, strerror(-rv));
			peer_error(p, rv);
			return;
		}

		mbt_log_debug(MBT_LOG_PEER, "%s:%hu: handshake OK, flags=%s%s%s",
		              p->addr, p->conn_port,
		              (p->flags & MBT_PEER_FLAG_DHT) ? "DHT " : "",
		              (p->flags & MBT_PEER_FLAG_FAST) ? "FAST " : "",
		              (p->flags & MBT_PEER_FLAG_EXTENSION) ? "EXT" : "");

		if (p->ext[5] & RESERVED_EXTENSION) {
			p->state = MBT_PEER_EXTENSION;
			peer_send_extension_handshake(p);
			mbt_conn_set_watermark(p->conn, 4);
		} else {
			p->state = MBT_PEER_ACTIVE;
			mbt_conn_set_watermark(p->conn, 4);
			if (p->cb.on_active)
				p->cb.on_active(p, p->cb_arg);
		}
		break;

	case MBT_PEER_EXTENSION: {
		/* Read the message, check if it's extension handshake */
		uint32_t length;
		uint8_t cmd, extcmd;
		unsigned char lenbuf[4];
		ssize_t sz;

		if (!p->msglen) {
			/* First pass: read length, set watermark for full message */
			sz = mbt_conn_read(p->conn, lenbuf, 4);
			if (sz != 4) { peer_error(p, -EIO); return; }
			if ((rv = peer_unpack_u32s(lenbuf, 4, &length, NULL, NULL)) < 0) {
				peer_error(p, rv);
				return;
			}

			if (length == 0) break; /* keepalive */

			/* Same cap as the ACTIVE path: we wait for the whole message
			 * to be buffered, so an unbounded length would let the peer
			 * make us buffer without limit. */
			if (length > (1 << 18)) {
				mbt_log_debug(MBT_LOG_PEER, "%s:%hu: msg too large: %u",
				             p->addr, p->conn_port, length);
				peer_error(p, -ENOMSG);
				return;
			}

			p->msglen = length;
			mbt_conn_set_watermark(p->conn, length);
			return; /* wait for full message */
		}

		/*
		 * Second pass: the whole message is here. BEP 10 does not put the
		 * extension handshake first, so any other message makes the peer
		 * active, then goes to the normal handler.
		 */
		if ((rv = peer_take(p, &cmd, 1)) < 0) { peer_error(p, rv); return; }
		if (cmd == BT_EXTENSION) {
			if ((rv = peer_take(p, &extcmd, 1)) < 0) { peer_error(p, rv); return; }
			if (extcmd == 0 &&
			    (rv = peer_recv_extension_handshake(p)) < 0) {
				peer_error(p, rv);
				return;
			}
			peer_skip(p);
		}

		p->state = MBT_PEER_ACTIVE;
		mbt_log_debug(MBT_LOG_PEER, "%s:%hu: ACTIVE (metadata_size=%zu reqq=%d)",
		              p->addr, p->conn_port, p->metadata_size, p->reqq);
		mbt_conn_set_watermark(p->conn, 4);
		if (p->cb.on_active)
			p->cb.on_active(p, p->cb_arg);
		if (cmd != BT_EXTENSION && p->state == MBT_PEER_ACTIVE &&
		    (rv = peer_rx_body(p, cmd)) < 0)
			peer_error(p, rv);
		break;
	}

	case MBT_PEER_ACTIVE:
		rv = peer_rx_message(p);
		if (rv < 0) {
			peer_error(p, rv);
			return;
		}
		break;

	default:
		break;
	}
}

static void
peer_on_event(struct mbt_conn *c, int err, void *v)
{
	struct mbt_peer *p = v;
	(void)c;
	peer_error(p, err);
}

/* --- Public API --- */

int
mbt_peer_new(struct mbt_peer **out, struct mbt_ev *ev, struct mbt_conn *conn,
             struct mbt_infohash *ih, const uint8_t peer_id[20],
             uint32_t piece_count, enum mbt_peer_source source,
             struct mbt_peer_callbacks *cb, void *arg)
{
	return peer_new_alt(out, ev, conn, ih, NULL, peer_id, piece_count, source, cb, arg);
}

/* With alt, a BEP 52 hybrid: the handshake offers v2, and either hash can come back. */
int
peer_new_alt(struct mbt_peer **out, struct mbt_ev *ev, struct mbt_conn *conn,
             struct mbt_infohash *ih, struct mbt_infohash *alt, const uint8_t peer_id[20],
             uint32_t piece_count, enum mbt_peer_source source,
             struct mbt_peer_callbacks *cb, void *arg)
{
	struct mbt_peer *p;
	int rv;

	p = calloc(1, sizeof(*p));
	if (!p)
		return -ENOMEM;

	p->ev = ev;
	p->conn = conn;
	p->ih = mbt_infohash_ref(ih);
	p->ih_alt = alt ? mbt_infohash_ref(alt) : NULL;
	memcpy(p->our_id, peer_id, 20);
	p->cb = *cb;
	p->cb_arg = arg;
	p->source = source;
	p->peer_choking = 1;
	p->am_choking = 1;
	p->piece_count = piece_count;
	p->state = MBT_PEER_HANDSHAKE;

	mbt_conn_peer_addr(conn, p->addr, sizeof(p->addr), &p->conn_port);

	/* Point conn callbacks to this peer */
	mbt_conn_set_callbacks(p->conn, peer_on_read, peer_on_event, p);
	mbt_conn_set_watermark(p->conn, HANDSHAKE_SIZE);

	mbt_log_debug(MBT_LOG_PEER, "%s:%hu: sending handshake", p->addr, p->conn_port);

	rv = peer_send_handshake(p);
	if (rv < 0) {
		free(p);
		return rv;
	}

	/* Keepalive timer */
	p->keepalive_us = KEEPALIVE_US;
	rv = mbt_ev_timer_new(ev, &p->timer, p->keepalive_us, peer_keepalive_cb, p);
	if (rv < 0) {
		free(p);
		return rv;
	}

	*out = p;
	return 0;
}

int
mbt_peer_new_incoming(struct mbt_peer **out, struct mbt_ev *ev, struct mbt_conn *conn,
                      struct mbt_infohash *ih, const uint8_t peer_id[20],
                      uint32_t piece_count, enum mbt_peer_source source, const uint8_t ext[8], const uint8_t their_id[20],
                      size_t metadata_size, uint16_t our_listen_port,
                      struct mbt_peer_callbacks *cb, void *arg)
{
	struct mbt_peer *p;
	int rv;

	p = calloc(1, sizeof(*p));
	if (!p)
		return -ENOMEM;

	p->ev = ev;
	p->conn = conn;
	p->ih = mbt_infohash_ref(ih);
	memcpy(p->our_id, peer_id, 20);
	p->cb = *cb;
	p->cb_arg = arg;
	p->source = source;

	p->peer_choking = 1;
	p->am_choking = 1;
	p->piece_count = piece_count;

	memcpy(p->ext, ext, 8);
	memcpy(p->their_id, their_id, 20);
	p->flags = 0;
	if (ext[7] & 0x01) p->flags |= MBT_PEER_FLAG_DHT;
	if (ext[7] & 0x04) p->flags |= MBT_PEER_FLAG_FAST;
	if (ext[5] & 0x10) p->flags |= MBT_PEER_FLAG_EXTENSION;

	mbt_conn_peer_addr(conn, p->addr, sizeof(p->addr), &p->conn_port);
	mbt_log_debug(MBT_LOG_PEER, "%s:%hu: incoming peer from %s", p->addr, p->conn_port,
	              mbt_peer_source_str(source));
	mbt_conn_set_callbacks(p->conn, peer_on_read, peer_on_event, p);

	/* Set metadata size and listen port so extension handshake includes them */
	p->our_metadata_size = metadata_size;
	p->our_listen_port = our_listen_port;

	/* Send our handshake as response */
	rv = peer_send_handshake(p);
	if (rv < 0) { free(p); return rv; }

	/* Already past handshake — go to extension or active */
	if (p->flags & MBT_PEER_FLAG_EXTENSION) {
		p->state = MBT_PEER_EXTENSION;
		peer_send_extension_handshake(p);
		mbt_conn_set_watermark(p->conn, 4);
	} else {
		/* The caller has no pointer to p yet. It sees this in mbt_peer_flags. */
		p->state = MBT_PEER_ACTIVE;
		mbt_conn_set_watermark(p->conn, 4);
	}

	p->keepalive_us = KEEPALIVE_US;
	rv = mbt_ev_timer_new(ev, &p->timer, p->keepalive_us, peer_keepalive_cb, p);
	if (rv < 0) { free(p); return rv; }

	*out = p;
	return 0;
}

void
mbt_peer_set_our_metadata_size(struct mbt_peer *p, size_t sz)
{
	p->our_metadata_size = sz;
}

void
mbt_peer_set_our_reqq(struct mbt_peer *p, int reqq)
{
	p->our_reqq = reqq;
}

int
mbt_peer_set_piece_count(struct mbt_peer *p, uint32_t count)
{
	uint32_t old = p->piece_count;

	p->piece_count = count;
	/* Check a bitfield that came before the metadata. */
	if (old == 0 && count > 0 && p->bitfield && !p->have_all) {
		struct mbt_bitmap *bf = p->bitfield;
		size_t len = mbt_bitmap_bytes(bf);
		uint8_t *raw = malloc(len ? len : 1);
		int ok;

		if (!raw)
			return -ENOMEM;
		mbt_bitmap_raw(bf, raw, len);
		ok = bitfield_fits(raw, len, count);
		p->bitfield = NULL;
		if (ok)
			mbt_bitmap_fromarray(&p->bitfield, raw, len, count);
		free(raw);
		mbt_bitmap_unref(bf);
		if (!ok) {
			mbt_log_debug(MBT_LOG_PEER, "%s:%hu: bad bitfield (%zu bytes)",
			              p->addr, p->conn_port, len);
			return -EPROTO;
		}
		if (p->bitfield && p->cb.on_bitfield)
			p->cb.on_bitfield(p, p->bitfield, p->cb_arg);
		return 0;
	}
	/* Apply deferred HAVE_ALL */
	if (p->have_all && count > 0) {
		p->have_all = 0;
		if (p->bitfield)
			mbt_bitmap_unref(p->bitfield);
		mbt_bitmap_new_bits(&p->bitfield, count);
		for (uint32_t i = 0; i < count; i++)
			mbt_bitmap_set(p->bitfield, i);
		if (p->cb.on_bitfield)
			p->cb.on_bitfield(p, p->bitfield, p->cb_arg);
	}
	return 0;
}

void
mbt_peer_disconnect(struct mbt_peer *p)
{
	if (p && p->state != MBT_PEER_CLOSED)
		peer_error(p, -ECONNABORTED);
}

uint8_t
mbt_peer_ut_pex_id(struct mbt_peer *p)
{
	return p->ut_pex_id;
}

int
mbt_peer_supports_holepunch(struct mbt_peer *p)
{
	return p->ut_holepunch_id != 0;
}

int
mbt_peer_send_holepunch(struct mbt_peer *p, const struct mbt_hp_msg *msg)
{
	uint8_t buf[2 + MBT_HP_MSG_MAX_LEN];
	int n;

	if (!p->ut_holepunch_id)
		return -ENOTSUP;
	if (p->state != MBT_PEER_ACTIVE)
		return -ENOTCONN;
	n = mbt_hp_encode(msg, buf + 2, sizeof(buf) - 2);
	if (n < 0)
		return n;
	buf[0] = BT_EXTENSION;
	buf[1] = p->ut_holepunch_id;
	return (int)peer_write_msg(p, buf, 2 + (size_t)n);
}
void
mbt_peer_free(struct mbt_peer *p)
{
	if (!p)
		return;

	if (p->timer)
		mbt_ev_timer_free(p->timer);
	if (p->defer)
		mbt_ev_timer_free(p->defer);
	if (p->conn)
		mbt_conn_free(p->conn);

	mbt_infohash_unref(p->ih);
	mbt_infohash_unrefp(&p->ih_alt);
	mbt_bitmap_unref(p->bitfield);
	free(p);
}

enum mbt_peer_state
mbt_peer_state(struct mbt_peer *p)
{
	return p->state;
}

int
mbt_peer_choked(struct mbt_peer *p)
{
	return p->peer_choking;
}

int
mbt_peer_interested(struct mbt_peer *p)
{
	return p->am_interested;
}

struct mbt_bitmap *
mbt_peer_bitfield(struct mbt_peer *p)
{
	return p->bitfield;
}

int
mbt_peer_has_extension(struct mbt_peer *p)
{
	return p->flags & MBT_PEER_FLAG_EXTENSION;
}

struct mbt_infohash *
mbt_peer_infohash(struct mbt_peer *p)
{
	return p->ih;
}

unsigned
mbt_peer_encryption(struct mbt_peer *p)
{
	return mbt_mse_selected(p->conn);
}

int
mbt_peer_mse_incomplete(struct mbt_peer *p)
{
	return mbt_mse_incomplete(p->conn);
}

uint32_t
mbt_peer_flags(struct mbt_peer *p)
{
	return p->flags;
}

size_t
mbt_peer_metadata_size(struct mbt_peer *p)
{
	return p->metadata_size;
}

int
mbt_peer_reqq(struct mbt_peer *p)
{
	return p->reqq;
}

void *
mbt_peer_user(struct mbt_peer *p)
{
	return p->user;
}

void
mbt_peer_set_user(struct mbt_peer *p, void *user)
{
	p->user = user;
}

const char *
mbt_peer_addr(struct mbt_peer *p)
{
	return p->addr;
}

const uint8_t *
mbt_peer_id(struct mbt_peer *p)
{
	return p->their_id;
}
enum mbt_peer_source
mbt_peer_source(struct mbt_peer *p)
{
	return p->source;
}
const char *
mbt_peer_source_str(enum mbt_peer_source source)
{
	switch (source) {
	case MBT_SOURCE_TRACKER: return "tracker";
	case MBT_SOURCE_DHT: return "dht";
	case MBT_SOURCE_PEX: return "pex";
	case MBT_SOURCE_LSD: return "lsd";
	case MBT_SOURCE_INCOMING: return "incoming";
	case MBT_SOURCE_MANUAL: return "manual";
	case MBT_SOURCE_MAGNET: return "magnet";
	default: return "unknown";
	}
}
uint16_t
mbt_peer_port(struct mbt_peer *p)
{
	return p->listen_port;
}

uint16_t
mbt_peer_conn_port(struct mbt_peer *p)
{
	return p->conn_port;
}

const char *
mbt_peer_transport_name(struct mbt_peer *p)
{
	return p && p->conn ? mbt_conn_transport_name(p->conn) : "?";
}

void
mbt_peer_set_writecb(struct mbt_peer *p, mbt_conn_write_cb cb, void *arg)
{
	mbt_conn_set_writecb(p->conn, cb, arg);
}

const char *
mbt_peer_version(struct mbt_peer *p)
{
	return p->client_version[0] ? p->client_version : NULL;
}

const char *
mbt_peer_yourip(struct mbt_peer *p)
{
	return p->yourip[0] ? p->yourip : NULL;
}

void
mbt_peer_set_our_listen_port(struct mbt_peer *p, uint16_t port)
{
	p->our_listen_port = port;
}

/* --- Send commands --- */

int
mbt_peer_send_interested(struct mbt_peer *p, int interested)
{
	if (p->state != MBT_PEER_ACTIVE) return -ENOTCONN;
	uint8_t msg = interested ? 2 : 3;
	int rv;
	unsigned char buf[5];
	struct mbt_packer pk;
	mbt_pack_init(&pk, buf, sizeof(buf));
	mbt_pack_u32(&pk, 1);
	mbt_pack_u8(&pk, msg);
	size_t used;
	rv = mbt_pack_end(&pk, &used);
	if (rv < 0)
		return rv;
	p->am_interested = interested;
	return peer_write(p, buf, used) < 0 ? -EIO : 0;
}

int
mbt_peer_send_choke(struct mbt_peer *p, int choke)
{
	if (p->state != MBT_PEER_ACTIVE) return -ENOTCONN;
	uint8_t msg = choke ? 0 : 1;
	int rv;
	unsigned char buf[5];
	struct mbt_packer pk;
	mbt_pack_init(&pk, buf, sizeof(buf));
	mbt_pack_u32(&pk, 1);
	mbt_pack_u8(&pk, msg);
	size_t used;
	rv = mbt_pack_end(&pk, &used);
	if (rv < 0)
		return rv;
	p->am_choking = choke;
	return peer_write(p, buf, used) < 0 ? -EIO : 0;
}

int
mbt_peer_send_request(struct mbt_peer *p, uint32_t piece, uint32_t offset, uint32_t length)
{
	if (p->state != MBT_PEER_ACTIVE) return -ENOTCONN;
	unsigned char buf[1 + 4 + 4 + 4];
	struct mbt_packer pk;
	mbt_pack_init(&pk, buf, sizeof(buf));
	mbt_pack_u8(&pk, BT_REQUEST);
	mbt_pack_u32(&pk, piece);
	mbt_pack_u32(&pk, offset);
	mbt_pack_u32(&pk, length);
	return peer_write_packed(p, &pk);
}

int
mbt_peer_send_cancel(struct mbt_peer *p, uint32_t piece, uint32_t offset, uint32_t length)
{
	if (p->state != MBT_PEER_ACTIVE) return -ENOTCONN;
	unsigned char buf[1 + 4 + 4 + 4];
	struct mbt_packer pk;
	mbt_pack_init(&pk, buf, sizeof(buf));
	mbt_pack_u8(&pk, BT_CANCEL);
	mbt_pack_u32(&pk, piece);
	mbt_pack_u32(&pk, offset);
	mbt_pack_u32(&pk, length);
	return peer_write_packed(p, &pk);
}

int
mbt_peer_send_reject(struct mbt_peer *p, uint32_t piece, uint32_t offset, uint32_t length)
{
	if (p->state != MBT_PEER_ACTIVE) return -ENOTCONN;
	if (!(p->flags & MBT_PEER_FLAG_FAST)) return 0;
	unsigned char buf[1 + 4 + 4 + 4];
	struct mbt_packer pk;
	mbt_pack_init(&pk, buf, sizeof(buf));
	mbt_pack_u8(&pk, BT_REJECT);
	mbt_pack_u32(&pk, piece);
	mbt_pack_u32(&pk, offset);
	mbt_pack_u32(&pk, length);
	return peer_write_packed(p, &pk);
}

static int
peer_send_hash_msg(struct mbt_peer *p, uint8_t cmd, const struct mbt_hash_req *req,
                   const uint8_t *hashes, size_t n)
{
	size_t len = 1 + 48 + n * 32;
	unsigned char *buf;
	struct mbt_packer pk;
	int rv;

	if (p->state != MBT_PEER_ACTIVE)
		return -ENOTCONN;
	if (n > 1024 || (buf = malloc(len)) == NULL)
		return -ENOMEM;
	mbt_pack_init(&pk, buf, len);
	mbt_pack_u8(&pk, cmd);
	mbt_pack_mem(&pk, req->root, 32);
	mbt_pack_u32(&pk, req->base);
	mbt_pack_u32(&pk, req->index);
	mbt_pack_u32(&pk, req->length);
	mbt_pack_u32(&pk, req->proof);
	if (n > 0)
		mbt_pack_mem(&pk, hashes, n * 32);
	rv = peer_write_packed(p, &pk);
	free(buf);
	return rv;
}

int
mbt_peer_send_hash_request(struct mbt_peer *p, const struct mbt_hash_req *req)
{
	return peer_send_hash_msg(p, BT_HASH_REQUEST, req, NULL, 0);
}

int
mbt_peer_send_hashes(struct mbt_peer *p, const struct mbt_hash_req *req,
                     const uint8_t *hashes, size_t n)
{
	return peer_send_hash_msg(p, BT_HASHES, req, hashes, n);
}

int
mbt_peer_send_hash_reject(struct mbt_peer *p, const struct mbt_hash_req *req)
{
	return peer_send_hash_msg(p, BT_HASH_REJECT, req, NULL, 0);
}

int
mbt_peer_send_have(struct mbt_peer *p, uint32_t piece)
{
	if (p->state != MBT_PEER_ACTIVE) return -ENOTCONN;
	unsigned char buf[1 + 4];
	struct mbt_packer pk;
	mbt_pack_init(&pk, buf, sizeof(buf));
	mbt_pack_u8(&pk, BT_HAVE);
	mbt_pack_u32(&pk, piece);
	return peer_write_packed(p, &pk);
}

int
mbt_peer_send_port(struct mbt_peer *p, uint16_t port)
{
	if (p->state != MBT_PEER_ACTIVE) return -ENOTCONN;
	unsigned char buf[3];
	buf[0] = BT_PORT;
	buf[1] = port >> 8;
	buf[2] = port & 0xff;
	return peer_write_msg(p, buf, 3);
}

int
mbt_peer_send_bitfield(struct mbt_peer *p, struct mbt_bitmap *bm)
{
	if (p->state != MBT_PEER_ACTIVE) return -ENOTCONN;
	size_t bytes = mbt_bitmap_bytes(bm);
	unsigned char *buf = malloc(1 + bytes);
	if (!buf) return -ENOMEM;
	buf[0] = BT_BITFIELD;
	mbt_bitmap_raw(bm, buf + 1, bytes);
	int rv = peer_write_msg(p, buf, 1 + bytes);
	free(buf);
	return rv;
}

int
mbt_peer_send_msg(struct mbt_peer *p, const void *buf, size_t len)
{
	return peer_write_msg(p, buf, len);
}

int
mbt_peer_send_piece(struct mbt_peer *p, uint32_t piece, uint32_t offset,
                    const void *data, size_t len)
{
	if (p->state != MBT_PEER_ACTIVE) return -ENOTCONN;
	/* Gather-write the framing header and payload so the conn_write is
	 * atomic without concatenating them into a heap buffer. */
	uint8_t hdr[4 + 1 + 4 + 4];
	struct mbt_packer pk;
	mbt_pack_init(&pk, hdr, sizeof(hdr));
	mbt_pack_u32(&pk, (uint32_t)(1 + 4 + 4 + len));
	mbt_pack_u8(&pk, BT_PIECE);
	mbt_pack_u32(&pk, piece);
	mbt_pack_u32(&pk, offset);
	size_t used;
	int prv = mbt_pack_end(&pk, &used);
	if (prv < 0)
		return prv;

	struct iovec iov[2] = {
		{ .iov_base = (void *)hdr,  .iov_len = used },
		{ .iov_base = (void *)data, .iov_len = len },
	};
	ssize_t rv = mbt_conn_writev(p->conn, iov, 2);
	if (rv == -ENOBUFS)
		return -ENOBUFS;
	return rv < 0 ? (int)rv : 0;
}

int
mbt_peer_send_metadata_request(struct mbt_peer *p, int piece)
{
	_cleanup_be_ struct mbt_be_value *v = NULL;
	unsigned char *encoded;
	unsigned char packed[64];
	size_t sz;
	int rv;

	if (!p->ut_metadata_id)
		return -ENOTSUP;

	if (mbt_be_dict_new(&v) < 0) return -ENOMEM;
	if (mbt_be_dict_append_number(v, "msg_type", 0) < 0) return -ENOMEM;
	if (mbt_be_dict_append_number(v, "piece", piece) < 0) return -ENOMEM;

	rv = mbt_be_value_encode(v, &encoded, &sz);
	if (rv < 0)
		return rv;

	struct mbt_packer pk;
	mbt_pack_init(&pk, packed, 2 + sz);
	mbt_pack_u8(&pk, BT_EXTENSION);
	mbt_pack_u8(&pk, (uint8_t)p->ut_metadata_id);
	mbt_pack_mem(&pk, encoded, sz);
	free(encoded);

	return peer_write_packed(p, &pk);
}

int
mbt_peer_send_metadata_data(struct mbt_peer *p, int piece, size_t total_size,
                            const void *data, size_t len)
{
	_cleanup_be_ struct mbt_be_value *v = NULL;
	unsigned char *encoded;
	size_t sz;
	int rv;

	if (!p->ut_metadata_id)
		return -ENOTSUP;

	if (mbt_be_dict_new(&v) < 0) return -ENOMEM;
	if (mbt_be_dict_append_number(v, "msg_type", 1) < 0) return -ENOMEM;
	if (mbt_be_dict_append_number(v, "piece", piece) < 0) return -ENOMEM;
	if (mbt_be_dict_append_number(v, "total_size", (int64_t)total_size) < 0) return -ENOMEM;

	rv = mbt_be_value_encode(v, &encoded, &sz);
	if (rv < 0)
		return rv;

	/* Message: ext_id(1) + ut_metadata_id(1) + bencode + raw data */
	size_t msglen = 2 + sz + len;
	unsigned char *msg = malloc(msglen);
	if (!msg) { free(encoded); return -ENOMEM; }
	msg[0] = BT_EXTENSION;
	msg[1] = p->ut_metadata_id;
	memcpy(msg + 2, encoded, sz);
	memcpy(msg + 2 + sz, data, len);
	free(encoded);

	rv = peer_write_msg(p, msg, msglen);
	free(msg);
	return rv;
}

void
mbt_peer_set_keepalive(struct mbt_peer *p, int sec)
{
	if (!p || sec <= 0)
		return;
	p->keepalive_us = (uint64_t)sec * 1000000ULL;
	if (p->timer)
		mbt_ev_timer_mod(p->timer, p->keepalive_us);
}
