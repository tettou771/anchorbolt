/* ML-DSA-44 from mldsa-native, one compilation unit. Portable C: the
 * library's assembly backends are not vendored. */
#define MLD_CONFIG_PARAMETER_SET 44
#define MLD_CONFIG_NO_RANDOMIZED_API
#define MLD_CONFIG_EXTERNAL_API_QUALIFIER static
#define MLD_CONFIG_INTERNAL_API_QUALIFIER static
#include "mldsa_native.c"

#include "pqc.h"

#include <string.h>

#define MLDSA(f) PQCP_MLDSA_NATIVE_MLDSA44_##f

int ab_mldsa44_keypair(uint8_t pk[AB_MLDSA44_PK], uint8_t sk[AB_MLDSA44_SK],
                       const uint8_t seed[32]) {
    return MLDSA(keypair_internal)(pk, sk, seed);
}

int ab_mldsa44_sign(uint8_t sig[AB_MLDSA44_SIG], const uint8_t* m, size_t mlen,
                    const uint8_t* ctx, size_t ctxlen, const uint8_t rnd[32],
                    const uint8_t sk[AB_MLDSA44_SK]) {
    /* FIPS 204 Algorithm 2, line 10: 0x00 | len(ctx) | ctx, before the message. */
    uint8_t pre[2 + 255];
    if (ctxlen > 255) return -1;
    pre[0] = 0;
    pre[1] = (uint8_t)ctxlen;
    if (ctxlen) memcpy(pre + 2, ctx, ctxlen);
    return MLDSA(signature_internal)(sig, m, mlen, pre, 2 + ctxlen, rnd, sk, 0);
}

int ab_mldsa44_verify(const uint8_t sig[AB_MLDSA44_SIG], const uint8_t* m, size_t mlen,
                      const uint8_t* ctx, size_t ctxlen, const uint8_t pk[AB_MLDSA44_PK]) {
    if (ctxlen > 255) return -1;
    return MLDSA(verify)(sig, m, mlen, ctx, ctxlen, pk);
}
