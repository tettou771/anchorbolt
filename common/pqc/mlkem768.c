/* ML-KEM-768, SHAKE256 and SHA3-256 from mlkem-native, one compilation unit.
 * Portable C: the library's assembly backends are not vendored. */
#define MLK_CONFIG_PARAMETER_SET 768
#define MLK_CONFIG_NO_RANDOMIZED_API
#define MLK_CONFIG_EXTERNAL_API_QUALIFIER static
#define MLK_CONFIG_INTERNAL_API_QUALIFIER static
#define MLK_CONFIG_MONOBUILD_KEEP_SHARED_HEADERS /* mlk_shake256, mlk_sha3_256 */
#include "mlkem_native.c"

#include "pqc.h"

#define MLKEM(f) PQCP_MLKEM_NATIVE_MLKEM768_##f
/* mlk_shake256 and mlk_sha3_256 are macros over this one, which
 * mlkem_native.c undefines at its end. */
#undef MLK_NAMESPACE
#define MLK_NAMESPACE(f) MLKEM(f)

int ab_mlkem768_keypair(uint8_t pk[AB_MLKEM768_PK], uint8_t sk[AB_MLKEM768_SK],
                        const uint8_t coins[64]) {
    return MLKEM(keypair_derand)(pk, sk, coins);
}

int ab_mlkem768_check_pk(const uint8_t pk[AB_MLKEM768_PK]) { return MLKEM(check_pk)(pk); }

int ab_mlkem768_encaps(uint8_t ct[AB_MLKEM768_CT], uint8_t ss[32],
                       const uint8_t pk[AB_MLKEM768_PK], const uint8_t m[32]) {
    return MLKEM(enc_derand)(ct, ss, pk, m);
}

int ab_mlkem768_decaps(uint8_t ss[32], const uint8_t ct[AB_MLKEM768_CT],
                       const uint8_t sk[AB_MLKEM768_SK]) {
    return MLKEM(dec)(ss, ct, sk);
}

void ab_shake256(uint8_t* out, size_t outlen, const uint8_t* in, size_t inlen) {
    mlk_shake256(out, outlen, in, inlen);
}

void ab_sha3_256(uint8_t out[32], const uint8_t* in, size_t inlen) {
    mlk_sha3_256(out, in, inlen);
}
