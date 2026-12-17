// SPDX-License-Identifier: ISC
/*
 * Ed25519 (RFC 8032) and SHA-512, for BEP 44 signatures. The code comes
 * from the TweetNaCl-shaped C in lua ssh. It uses no libc, no 64-bit
 * division and no byte-order assumption, so it builds for small targets.
 */
#include <stddef.h>
#include <stdint.h>

#include "mbt/ed25519.h"

#define ROTR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
#define ROTR64(x, n) (((x) >> (n)) | ((x) << (64 - (n))))

static uint32_t
u32be(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void
p32be(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)(v);
}

static uint64_t
u64be(const uint8_t *p)
{
	return ((uint64_t)u32be(p) << 32) | (uint64_t)u32be(p + 4);
}

static void
p64be(uint8_t *p, uint64_t v)
{
	p32be(p, (uint32_t)(v >> 32));
	p32be(p + 4, (uint32_t)v);
}


static const uint64_t SHA512_K[80] = {
	0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL,
	0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
	0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL,
	0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
	0xd807aa98a3030242ULL, 0x12835b0145706fbeULL,
	0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
	0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL,
	0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
	0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL,
	0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
	0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL,
	0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
	0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL,
	0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
	0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
	0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
	0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL,
	0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
	0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL,
	0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
	0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL,
	0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
	0xd192e819d6ef5218ULL, 0xd69906245565a910ULL,
	0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
	0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL,
	0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
	0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL,
	0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
	0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL,
	0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
	0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL,
	0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
	0xca273eceea26619cULL, 0xd186b8c721c0c207ULL,
	0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
	0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL,
	0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
	0x28db77f523047d84ULL, 0x32caab7b40c72493ULL,
	0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
	0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL,
	0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL
};

static void
sha512_blocks(uint8_t state[64], const uint8_t *p, size_t nblocks)
{
	uint64_t h[8], w[80], a, b, c, d, e, f, g, hh, t1, t2, s0, s1;
	size_t n;
	int i;

	for (i = 0; i < 8; i++)
		h[i] = u64be(state + 8 * i);

	for (n = 0; n < nblocks; n++, p += 128) {
		for (i = 0; i < 16; i++)
			w[i] = u64be(p + 8 * i);
		for (i = 16; i < 80; i++) {
			s0 = ROTR64(w[i - 15], 1) ^ ROTR64(w[i - 15], 8) ^
			     (w[i - 15] >> 7);
			s1 = ROTR64(w[i - 2], 19) ^ ROTR64(w[i - 2], 61) ^
			     (w[i - 2] >> 6);
			w[i] = w[i - 16] + s0 + w[i - 7] + s1;
		}

		a = h[0]; b = h[1]; c = h[2]; d = h[3];
		e = h[4]; f = h[5]; g = h[6]; hh = h[7];

		for (i = 0; i < 80; i++) {
			s1 = ROTR64(e, 14) ^ ROTR64(e, 18) ^ ROTR64(e, 41);
			t1 = hh + s1 + ((e & f) ^ (~e & g)) + SHA512_K[i] + w[i];
			s0 = ROTR64(a, 28) ^ ROTR64(a, 34) ^ ROTR64(a, 39);
			t2 = s0 + ((a & b) ^ (a & c) ^ (b & c));
			hh = g; g = f; f = e; e = d + t1;
			d = c; c = b; b = a; a = t1 + t2;
		}

		h[0] += a; h[1] += b; h[2] += c; h[3] += d;
		h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
	}

	for (i = 0; i < 8; i++)
		p64be(state + 8 * i, h[i]);
}

typedef int32_t gf[10];

/* bit width of limb i */
#define FW(i) (((i) & 1) ? 25 : 26)

static const gf gf0;
static const gf gf1 = { 1 };
static const gf D = { -10913629, 13857413, -15372611, 6949391, 114729,
	-8787816, -6275908, -3247719, -18696448, 21499316 };
static const gf D2 = { -21827239, -5839606, -30745221, 13898782, 229458,
	15978800, -12551817, -6495438, 29715968, 9444199 };
static const gf X = { -14297830, -7645148, 16144683, -16471763, 27570974,
	-2696100, -26142465, 8378389, 20764389, 8758491 };
static const gf Y = { -26843560, -6710886, 13421773, -13421773, 26843546,
	6710886, -13421773, 13421773, -26843546, 26843546 };
static const gf I = { -32595792, -7943725, 9377950, 3500415, 12389472,
	-272473, -25146209, -2005654, 326686, 11406482 };

/* order of the base point, little-endian */
static const int64_t Lorder[32] = {
	0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58,
	0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10
};

static void
fset(gf r, const gf a)
{
	int i;

	for (i = 0; i < 10; i++)
		r[i] = a[i];
}

static void
fA(gf o, const gf a, const gf b)
{
	int i;

	for (i = 0; i < 10; i++)
		o[i] = a[i] + b[i];
}

static void
fZ(gf o, const gf a, const gf b)
{
	int i;

	for (i = 0; i < 10; i++)
		o[i] = a[i] - b[i];
}

/*
 * The order in which limbs are carried. One carry reduces a limb to its
 * own width by a rounding shift, so the carry out is the nearest
 * multiple rather than the floor and the remainder stays balanced around
 * zero. The carry out of limb 9 re-enters at limb 0 multiplied by 19,
 * which is the whole of the reduction: 2^255 = 19 mod p.
 *
 * Two sequential passes over all ten limbs would also work and would
 * need twenty-one carries. This needs twelve. It works because each
 * carry roughly halves the excess width of the limb it lands on, so a
 * limb only has to be revisited if something wide reached it: the even
 * and odd halves interleave, limbs 4 and 8 receive a second carry once
 * the limbs below them have settled, and limb 0 receives one after the
 * wrap from limb 9. The rest are done after a single visit.
 *
 * The chain assumes its input is a product of two field elements whose
 * limbs are within the stated 1.65*2^26. It leaves |limb| <= 2^25.5.
 */
static const uint8_t FCARRY[12] = { 0, 4, 1, 5, 2, 6, 3, 7, 4, 8, 9, 0 };

/*
 * x << n for a signed 64-bit x. A left shift of a negative value is
 * undefined in C, so the shift is done on the unsigned bits.
 */
#define SHL(x, n) ((int64_t)((uint64_t)(x) << (n)))

/*
 * 19 * x, as shifts and adds.
 *
 * x is 64 bits here, and a 32-bit target has no 64-bit multiply: the
 * compiler answers `19 * x` with a call to libgcc's __muldi3. Three
 * shifts and two adds are inline everywhere, and 19 is 16 + 2 + 1.
 */
#define MUL19(x) (SHL((x), 4) + SHL((x), 1) + (x))

static void
fcarry(int64_t h[10])
{
	int64_t c;
	int i, k;

	for (i = 0; i < 12; i++) {
		k = FCARRY[i];

		/* The width is 26 for an even limb and 25 for an odd one,
		 * and the two are written out rather than indexed. A shift
		 * by a variable amount is another libgcc call on a 32-bit
		 * target -- __ashrdi3 and __ashldi3 -- and there are two of
		 * them per step here, twelve steps per field multiply.
		 */
		if (k & 1) {
			c = (h[k] + ((int64_t)1 << 24)) >> 25;
			h[k] -= SHL(c, 25);
		} else {
			c = (h[k] + ((int64_t)1 << 25)) >> 26;
			h[k] -= SHL(c, 26);
		}

		if (k == 9)
			h[0] += MUL19(c);
		else
			h[k + 1] += c;
	}
}

static void
fstore(gf o, int64_t h[10])
{
	int i;

	fcarry(h);
	for (i = 0; i < 10; i++)
		o[i] = (int32_t)h[i];
}

static void
fM(gf o, const gf a, const gf b)
{
	int64_t t[19];
	int i, j;

	int32_t b2[10];

	for (i = 0; i < 19; i++)
		t[i] = 0;

	/* Two odd limbs each carry half a bit more weight than their
	 * index suggests, and the product lands on an even index that
	 * carries neither, so it is doubled. The doubling is hoisted out
	 * of the inner loop: b2 is the odd limbs of b, doubled, and which
	 * of the two arrays the inner loop reads depends only on i.
	 */
	for (j = 0; j < 10; j++)
		b2[j] = (j & 1) ? 2 * b[j] : b[j];

	/* no skip on a zero limb, however tempting: these limbs are
	 * secret and the branch would be a timing signal.
	 */
	for (i = 0; i < 10; i++) {
		const int32_t *row = (i & 1) ? b2 : b;
		int32_t ai = a[i];

		for (j = 0; j < 10; j++)
			t[i + j] += (int64_t)ai * row[j];
	}
	/* limb i + 10 sits 255 bits above limb i */
	for (i = 0; i < 9; i++)
		t[i] += MUL19(t[i + 10]);
	fstore(o, t);
}

/*
 * Squaring. Every off-diagonal product appears twice in fM, so this
 * forms each one once and doubles it: 55 multiplies rather than 100.
 * The doubling for two odd limbs is the same half-bit correction fM
 * makes, and the two doublings compose.
 */
static void
fS(gf o, const gf a)
{
	int64_t t[19], p;
	int i, j;

	for (i = 0; i < 19; i++)
		t[i] = 0;
	for (i = 0; i < 10; i++) {
		for (j = i; j < 10; j++) {
			p = (int64_t)a[i] * a[j];
			if ((i & 1) && (j & 1))
				p *= 2;
			if (i != j)
				p *= 2;
			t[i + j] += p;
		}
	}
	for (i = 0; i < 9; i++)
		t[i] += MUL19(t[i + 10]);
	fstore(o, t);
}

/* constant-time conditional swap; b is 0 or 1 */
static void
sel25519(gf p, gf q, int64_t b)
{
	int32_t t, c = -(int32_t)b;
	int i;

	for (i = 0; i < 10; i++) {
		t = c & (p[i] ^ q[i]);
		p[i] ^= t;
		q[i] ^= t;
	}
}

/*
 * The canonical little-endian encoding. The input is congruent to the
 * value mod p but need not be the least such, so this subtracts the one
 * multiple of p that brings it into range. q is that multiple, found by
 * running the carry chain that the addition of 19 would produce and
 * keeping only whether it overflowed 2^255.
 */
static void
pack25519(uint8_t *o, const gf n)
{
	int64_t h[10], q;
	int i, off;

	for (i = 0; i < 10; i++)
		h[i] = n[i];
	fcarry(h);
	fcarry(h);

	q = (MUL19(h[9]) + (1 << 24)) >> 25;
	for (i = 0; i < 10; i++)
		q = (i & 1) ? ((h[i] + q) >> 25) : ((h[i] + q) >> 26);
	h[0] += MUL19(q);

	/* unsigned carry, so every limb is now its own bit field and the
	 * borrow out of limb 9 is the 2^255 that q already removed
	 */
	for (i = 0; i < 9; i++) {
		if (i & 1) {
			h[i + 1] += h[i] >> 25;
			h[i] -= SHL(h[i] >> 25, 25);
		} else {
			h[i + 1] += h[i] >> 26;
			h[i] -= SHL(h[i] >> 26, 26);
		}
	}
	h[9] &= ((int64_t)1 << 25) - 1;

	for (i = 0; i < 32; i++)
		o[i] = 0;
	for (i = 0, off = 0; i < 10; i++) {
		o[off >> 3] |= (uint8_t)(h[i] << (off & 7));
		o[(off >> 3) + 1] |= (uint8_t)(h[i] >> (8 - (off & 7)));
		o[(off >> 3) + 2] |= (uint8_t)(h[i] >> (16 - (off & 7)));
		o[(off >> 3) + 3] |= (uint8_t)(h[i] >> (24 - (off & 7)));
		off += FW(i);
	}
}

/*
 * The inverse. Limb i starts at bit offset sum(FW(0..i-1)), which is
 * never more than bit 230, so a four-byte window at that offset always
 * lies inside the 32 bytes. The top bit of the last byte is not part of
 * the value.
 */
static void
unpack25519(gf o, const uint8_t *n)
{
	uint8_t s[32];
	int64_t h[10], v;
	int i, j, off, w;

	for (i = 0; i < 32; i++)
		s[i] = n[i];
	s[31] &= 0x7f;

	for (i = 0, off = 0; i < 10; i++) {
		w = FW(i);
		v = 0;
		for (j = 0; j < 4; j++)
			v |= (int64_t)s[(off >> 3) + j] << (8 * j);
		v >>= off & 7;
		h[i] = v & (((int64_t)1 << w) - 1);
		off += w;
	}
	fstore(o, h);
}

static int
neq25519(const gf a, const gf b)
{
	uint8_t c[32], d[32];
	int i, diff = 0;

	pack25519(c, a);
	pack25519(d, b);
	for (i = 0; i < 32; i++)
		diff |= c[i] ^ d[i];
	return diff != 0;
}

static uint8_t
par25519(const gf a)
{
	uint8_t d[32];

	pack25519(d, a);
	return d[0] & 1;
}

static void
inv25519(gf o, const gf i)
{
	gf c;
	int a;

	fset(c, i);
	for (a = 253; a >= 0; a--) {
		fS(c, c);
		if (a != 2 && a != 4)
			fM(c, c, i);
	}
	fset(o, c);
}

/* x^((p-5)/8), the square root Ed25519 decompression needs */
static void
pow2523(gf o, const gf i)
{
	gf c;
	int a;

	fset(c, i);
	for (a = 250; a >= 0; a--) {
		fS(c, c);
		if (a != 1)
			fM(c, c, i);
	}
	fset(o, c);
}

/* ---- Ed25519, RFC 8032 ---- */

/* sha512 of up to three pieces, so signing hashes prefix||message and
 * R||A||message without joining them first.
 */
static void
sha512_3(uint8_t out[64], const uint8_t *a, size_t alen,
    const uint8_t *b, size_t blen, const uint8_t *c, size_t clen)
{
	static const uint8_t iv[64] = {
		0x6a, 0x09, 0xe6, 0x67, 0xf3, 0xbc, 0xc9, 0x08,
		0xbb, 0x67, 0xae, 0x85, 0x84, 0xca, 0xa7, 0x3b,
		0x3c, 0x6e, 0xf3, 0x72, 0xfe, 0x94, 0xf8, 0x2b,
		0xa5, 0x4f, 0xf5, 0x3a, 0x5f, 0x1d, 0x36, 0xf1,
		0x51, 0x0e, 0x52, 0x7f, 0xad, 0xe6, 0x82, 0xd1,
		0x9b, 0x05, 0x68, 0x8c, 0x2b, 0x3e, 0x6c, 0x1f,
		0x1f, 0x83, 0xd9, 0xab, 0xfb, 0x41, 0xbd, 0x6b,
		0x5b, 0xe0, 0xcd, 0x19, 0x13, 0x7e, 0x21, 0x79
	};
	const uint8_t *piece[3];
	size_t plen[3];
	uint8_t buf[256];
	uint64_t total = 0;
	size_t n = 0, i, k;
	int j;

	piece[0] = a;
	plen[0] = alen;
	piece[1] = b;
	plen[1] = blen;
	piece[2] = c;
	plen[2] = clen;

	for (i = 0; i < 64; i++)
		out[i] = iv[i];

	for (j = 0; j < 3; j++) {
		for (k = 0; k < plen[j]; k++) {
			buf[n++] = piece[j][k];
			total++;
			if (n == 128) {
				sha512_blocks(out, buf, 1);
				n = 0;
			}
		}
	}

	/* the tail: 0x80, zeros, then the length in bits as a 128-bit
	 * big-endian count. Two blocks where the padding does not fit in
	 * one, which is the only reason buf is 256 bytes.
	 */
	buf[n++] = 0x80;
	while (n % 128 != 112) {
		buf[n++] = 0;
		if (n == 256)
			break;
	}
	for (i = 0; i < 8; i++)
		buf[n++] = 0;
	total <<= 3;
	for (i = 0; i < 8; i++)
		buf[n++] = (uint8_t)((total >> (56 - 8 * i)) & 0xff);
	sha512_blocks(out, buf, n / 128);
}

/* a point in extended coordinates: x, y, z, t */
static void
ed_add(gf p[4], const gf q[4])
{
	gf a, b, c, d, t, e, f, g, h;

	fZ(a, p[1], p[0]);
	fZ(t, q[1], q[0]);
	fM(a, a, t);
	fA(b, p[0], p[1]);
	fA(t, q[0], q[1]);
	fM(b, b, t);
	fM(c, p[3], q[3]);
	fM(c, c, D2);
	fM(d, p[2], q[2]);
	fA(d, d, d);
	fZ(e, b, a);
	fZ(f, d, c);
	fA(g, d, c);
	fA(h, b, a);

	fM(p[0], e, f);
	fM(p[1], h, g);
	fM(p[2], g, f);
	fM(p[3], e, h);
}

static void
ed_cswap(gf p[4], gf q[4], uint8_t b)
{
	int i;

	for (i = 0; i < 4; i++)
		sel25519(p[i], q[i], b);
}

static void
ed_pack(uint8_t *r, const gf p[4])
{
	gf tx, ty, zi;

	inv25519(zi, p[2]);
	fM(tx, p[0], zi);
	fM(ty, p[1], zi);
	pack25519(r, ty);
	r[31] ^= par25519(tx) << 7;
}

static void
ed_scalarmult(gf p[4], gf q[4], const uint8_t *s)
{
	int i;
	uint8_t b;

	fset(p[0], gf0);
	fset(p[1], gf1);
	fset(p[2], gf1);
	fset(p[3], gf0);
	for (i = 255; i >= 0; i--) {
		b = (s[i >> 3] >> (i & 7)) & 1;
		ed_cswap(p, q, b);
		ed_add(q, (const gf *)p);
		ed_add(p, (const gf *)p);
		ed_cswap(p, q, b);
	}
}

static void
ed_scalarbase(gf p[4], const uint8_t *s)
{
	gf q[4];

	fset(q[0], X);
	fset(q[1], Y);
	fset(q[2], gf1);
	fM(q[3], X, Y);
	ed_scalarmult(p, q, s);
}

/* x mod L, over a 64-limb little-endian value */
static void
modL(uint8_t *r, int64_t x[64])
{
	int64_t carry;
	int i, j;

	for (i = 63; i >= 32; i--) {
		carry = 0;
		for (j = i - 32; j < i - 12; j++) {
			x[j] += carry - 16 * x[i] * Lorder[j - (i - 32)];
			carry = (x[j] + 128) >> 8;
			x[j] -= SHL(carry, 8);
		}
		x[j] += carry;
		x[i] = 0;
	}
	carry = 0;
	for (j = 0; j < 32; j++) {
		x[j] += carry - (x[31] >> 4) * Lorder[j];
		carry = x[j] >> 8;
		x[j] &= 255;
	}
	for (j = 0; j < 32; j++)
		x[j] -= carry * Lorder[j];
	for (i = 0; i < 32; i++) {
		x[i + 1] += x[i] >> 8;
		r[i] = (uint8_t)(x[i] & 255);
	}
}

static void
reduce(uint8_t *r)
{
	int64_t x[64];
	int i;

	for (i = 0; i < 64; i++)
		x[i] = r[i];
	for (i = 0; i < 64; i++)
		r[i] = 0;
	modL(r, x);
}

/* decompress a public key to -P, so verification is one addition */
static int
unpackneg(gf r[4], const uint8_t *pk)
{
	gf t, chk, num, den, den2, den4, den6;

	fset(r[2], gf1);
	unpack25519(r[1], pk);
	fS(num, r[1]);
	fM(den, num, D);
	fZ(num, num, r[2]);
	fA(den, r[2], den);

	fS(den2, den);
	fS(den4, den2);
	fM(den6, den4, den2);
	fM(t, den6, num);
	fM(t, t, den);

	pow2523(t, t);
	fM(t, t, num);
	fM(t, t, den);
	fM(t, t, den);
	fM(r[0], t, den);

	fS(chk, r[0]);
	fM(chk, chk, den);
	if (neq25519(chk, num))
		fM(r[0], r[0], I);

	fS(chk, r[0]);
	fM(chk, chk, den);
	if (neq25519(chk, num))
		return 0;

	if (par25519(r[0]) == (pk[31] >> 7))
		fZ(r[0], gf0, r[0]);

	fM(r[3], r[0], r[1]);
	return 1;
}

/* the clamped scalar and the prefix, from a 32-byte seed */
static void
ed_expand(uint8_t d[64], const uint8_t *seed)
{
	sha512_3(d, seed, 32, 0, 0, 0, 0);
	d[0] &= 248;
	d[31] &= 127;
	d[31] |= 64;
}

static void
ed_publickey(uint8_t pk[32], const uint8_t *seed)
{
	uint8_t d[64];
	gf p[4];

	ed_expand(d, seed);
	ed_scalarbase(p, d);
	ed_pack(pk, (const gf *)p);
}

static void
ed_sign(uint8_t sig[64], const uint8_t *seed, const uint8_t *msg,
    size_t mlen)
{
	uint8_t d[64], pk[32], h[64], r[64];
	int64_t x[64];
	gf p[4];
	int i, j;

	ed_expand(d, seed);
	ed_publickey(pk, seed);

	/* the nonce is the hash of the key's second half with the
	 * message, so signing needs no randomness at all.
	 */
	sha512_3(r, d + 32, 32, msg, mlen, 0, 0);
	reduce(r);
	ed_scalarbase(p, r);
	ed_pack(sig, (const gf *)p);

	sha512_3(h, sig, 32, pk, 32, msg, mlen);
	reduce(h);

	for (i = 0; i < 64; i++)
		x[i] = 0;
	for (i = 0; i < 32; i++)
		x[i] = r[i];
	for (i = 0; i < 32; i++)
		for (j = 0; j < 32; j++)
			x[i + j] += (int64_t)h[i] * (int64_t)d[j];
	modL(sig + 32, x);
}

static int
ed_verify(const uint8_t *pk, const uint8_t *msg, size_t mlen,
    const uint8_t *sig)
{
	uint8_t h[64], t[32], s[32];
	gf q[4], p[4], q2[4];
	int i, diff = 0;

	if (!unpackneg(q, pk))
		return 0;

	/* S must be canonical. A non-reduced scalar makes a signature
	 * malleable, which ssh does not care about and a caller might.
	 */
	for (i = 0; i < 32; i++)
		s[i] = sig[32 + i];
	for (i = 31; i >= 0; i--) {
		if (s[i] > Lorder[i])
			return 0;
		if (s[i] < Lorder[i])
			break;
		if (i == 0)
			return 0;
	}

	sha512_3(h, sig, 32, pk, 32, msg, mlen);
	reduce(h);

	ed_scalarmult(p, q, h);
	ed_scalarbase(q2, s);
	ed_add(p, (const gf *)q2);
	ed_pack(t, (const gf *)p);

	for (i = 0; i < 32; i++)
		diff |= sig[i] ^ t[i];
	return diff == 0;
}

void
mbt_ed25519_public_key(uint8_t pk[MBT_ED25519_KEY_LEN], const uint8_t seed[MBT_ED25519_KEY_LEN])
{
	ed_publickey(pk, seed);
}

void
mbt_ed25519_sign(uint8_t sig[MBT_ED25519_SIG_LEN], const uint8_t seed[MBT_ED25519_KEY_LEN],
                 const void *msg, size_t len)
{
	ed_sign(sig, seed, msg, len);
}

int
mbt_ed25519_verify(const uint8_t pk[MBT_ED25519_KEY_LEN], const uint8_t sig[MBT_ED25519_SIG_LEN],
                   const void *msg, size_t len)
{
	return ed_verify(pk, msg, len, sig);
}
