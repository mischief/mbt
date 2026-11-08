// SPDX-License-Identifier: ISC
#ifndef MBT_ED25519_H
#define MBT_ED25519_H

#include "export.h"

#include <stddef.h>
#include <stdint.h>

#define MBT_ED25519_KEY_LEN 32
#define MBT_ED25519_SIG_LEN 64

/* Ed25519 as in RFC 8032. seed is the 32-byte private key. */
MBT_API void mbt_ed25519_public_key(uint8_t pk[MBT_ED25519_KEY_LEN],
                                    const uint8_t seed[MBT_ED25519_KEY_LEN]);
MBT_API void mbt_ed25519_sign(uint8_t sig[MBT_ED25519_SIG_LEN],
                              const uint8_t seed[MBT_ED25519_KEY_LEN],
                              const void *msg, size_t len);
/* Returns 1 for a good signature, else 0. A non-canonical S is bad. */
MBT_API int mbt_ed25519_verify(const uint8_t pk[MBT_ED25519_KEY_LEN],
                               const uint8_t sig[MBT_ED25519_SIG_LEN],
                               const void *msg, size_t len);

#endif
