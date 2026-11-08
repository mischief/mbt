// SPDX-License-Identifier: ISC
/* Ed25519 against RFC 8032 section 7.1 and the BEP 44 mutable vectors. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "mbt/ed25519.h"
#include "mbt/hex.h"

static const struct {
	const char *seed, *pk, *msg, *sig;
} rfc[] = {
	{"9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
	 "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", "",
	 "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"},
	{"4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
	 "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", "72",
	 "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"},
	{"c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7",
	 "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", "af82",
	 "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a"},
};

/* BEP 44 gives the public key and signatures, not the seed. */
#define BEP44_PK "77ff84905a91936367c01360803104f92432fcd904a43511876df5cdf3e7e548"
#define BEP44_SIG "305ac8aeb6c9c151fa120f120ea2cfb923564e11552d06a5d856091e5e853cff1260d3f39e4999684aa92eb73ffd136e6f4f3ecbfda0ce53a1608ecd7ae21f01"
#define BEP44_SALT_SIG "6834284b6b24c3204eb2fea824d82f88883a3d95e8b4a21b8c0ded553d17d17ddf9a8a7104b1258f30bed3787e6cb896fca78c58f8e03b5f18f14951a87d9a08"

static void
hex(unsigned char *out, size_t len, const char *s)
{
	assert(strlen(s) == len * 2);
	assert(mbt_hex_decode(out, len, s) >= 0);
}

int
main(void)
{
	uint8_t seed[32], pk[32], want[64], sig[64], msg[8], got[32];

	for (size_t i = 0; i < sizeof(rfc) / sizeof(rfc[0]); i++) {
		size_t mlen = strlen(rfc[i].msg) / 2;

		hex(seed, 32, rfc[i].seed);
		hex(pk, 32, rfc[i].pk);
		hex(want, 64, rfc[i].sig);
		if (mlen > 0)
			hex(msg, mlen, rfc[i].msg);
		mbt_ed25519_public_key(got, seed);
		assert(memcmp(got, pk, 32) == 0);
		mbt_ed25519_sign(sig, seed, msg, mlen);
		assert(memcmp(sig, want, 64) == 0);
		assert(mbt_ed25519_verify(pk, sig, msg, mlen) == 1);

		/* A changed message, R or S fails. */
		if (mlen > 0) {
			msg[0] ^= 1;
			assert(mbt_ed25519_verify(pk, sig, msg, mlen) == 0);
			msg[0] ^= 1;
		}
		sig[0] ^= 1;
		assert(mbt_ed25519_verify(pk, sig, msg, mlen) == 0);
		sig[0] ^= 1;
		sig[40] ^= 1;
		assert(mbt_ed25519_verify(pk, sig, msg, mlen) == 0);
	}

	/* S + L is the same point but not canonical, so it is refused. */
	{
		static const uint8_t L[32] = {
		    0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2,
		    0xde, 0xf9, 0xde, 0x14, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10};
		unsigned carry = 0;

		hex(pk, 32, rfc[0].pk);
		hex(sig, 64, rfc[0].sig);
		for (int i = 0; i < 32; i++) {
			unsigned v = sig[32 + i] + L[i] + carry;

			sig[32 + i] = (uint8_t)v;
			carry = v >> 8;
		}
		assert(mbt_ed25519_verify(pk, sig, "", 0) == 0);
	}

	/* BEP 44 signs the bencoded salt, seq and v, with no outer dict. */
	{
		const char *plain = "3:seqi1e1:v12:Hello World!";
		const char *salted = "4:salt6:foobar3:seqi1e1:v12:Hello World!";

		hex(pk, 32, BEP44_PK);
		hex(sig, 64, BEP44_SIG);
		assert(mbt_ed25519_verify(pk, sig, plain, strlen(plain)) == 1);
		assert(mbt_ed25519_verify(pk, sig, salted, strlen(salted)) == 0);
		hex(sig, 64, BEP44_SALT_SIG);
		assert(mbt_ed25519_verify(pk, sig, salted, strlen(salted)) == 1);
	}
	puts("ed25519: ok");
	return 0;
}
