#pragma once

/* The post-quantum parts of the E2E core, and one Ed25519 check that Monocypher
 * does not have (ed25519.c, see there), as plain C functions over the
 * vendored mlkem-native and mldsa-native (third_party/). Each library is
 * compiled as one C file (mlkem768.c, mldsa44.c) with all of its own symbols
 * static, so these functions are all the archive defines.
 *
 * Nothing here draws randomness: callers pass it in (E2E.cpp takes it from
 * PSA). Every function returning int returns 0 on success. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ML-KEM-768 (FIPS 203) */
#define AB_MLKEM768_PK 1184
#define AB_MLKEM768_SK 2400 /* expanded decapsulation key */
#define AB_MLKEM768_CT 1088
/* coins = d | z */
int ab_mlkem768_keypair(uint8_t pk[AB_MLKEM768_PK], uint8_t sk[AB_MLKEM768_SK],
                        const uint8_t coins[64]);
/* The FIPS 203 7.2 modulus check of an encapsulation key. */
int ab_mlkem768_check_pk(const uint8_t pk[AB_MLKEM768_PK]);
/* Runs that check first: fails on a malformed key. */
int ab_mlkem768_encaps(uint8_t ct[AB_MLKEM768_CT], uint8_t ss[32],
                       const uint8_t pk[AB_MLKEM768_PK], const uint8_t m[32]);
/* A changed ciphertext gives another secret (implicit rejection), not an error. */
int ab_mlkem768_decaps(uint8_t ss[32], const uint8_t ct[AB_MLKEM768_CT],
                       const uint8_t sk[AB_MLKEM768_SK]);

/* FIPS 202, as X-Wing needs them. */
void ab_shake256(uint8_t* out, size_t outlen, const uint8_t* in, size_t inlen);
void ab_sha3_256(uint8_t out[32], const uint8_t* in, size_t inlen);

/* ML-DSA-44 (FIPS 204), pure, with a context string of at most 255 bytes */
#define AB_MLDSA44_PK 1312
#define AB_MLDSA44_SK 2560 /* expanded signing key */
#define AB_MLDSA44_SIG 2420
int ab_mldsa44_keypair(uint8_t pk[AB_MLDSA44_PK], uint8_t sk[AB_MLDSA44_SK],
                       const uint8_t seed[32]);
/* rnd: 32 fresh random bytes (hedged signing); zeros = deterministic. */
int ab_mldsa44_sign(uint8_t sig[AB_MLDSA44_SIG], const uint8_t* m, size_t mlen,
                    const uint8_t* ctx, size_t ctxlen, const uint8_t rnd[32],
                    const uint8_t sk[AB_MLDSA44_SK]);
int ab_mldsa44_verify(const uint8_t sig[AB_MLDSA44_SIG], const uint8_t* m, size_t mlen,
                      const uint8_t* ctx, size_t ctxlen, const uint8_t pk[AB_MLDSA44_PK]);

/* Ed25519 verification (RFC 8032 5.1.7) with the exact equation: sB - hA must
 * encode to the bytes of R. h = SHA-512(R | A | M) mod L. */
int ab_ed25519_check_exact(const uint8_t sig[64], const uint8_t pk[32], const uint8_t h[32]);

#ifdef __cplusplus
}
#endif
