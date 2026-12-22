/* Monocypher (third_party/monocypher), compiled as one unit with one function
 * added: the exact Ed25519 verification equation.
 *
 * crypto_eddsa_check_equation() checks [8](sB - hA - R) = 0, the cofactored
 * equation of RFC 8032 5.1.7. WebCrypto's Ed25519 ("Secure Curves", verify)
 * wants sB - hA to encode to the very bytes of R. The two answer differently
 * when the owner of a key adds a point of small order to A or R, and a
 * signature must get one answer in a venue, in serve and in a browser. RFC
 * 8032 allows the exact equation too: it is sufficient, though not required. */
#include "monocypher.c"

#include "pqc.h"

int ab_ed25519_check_exact(const uint8_t sig[64], const uint8_t pk[32], const uint8_t h[32]) {
    ge sum, p, minusA;
    ge_cached cachedA;
    fe t1, t2;
    u8 encoded[32];
    int i;
    /* Refuses S >= L and points that are not on the curve. */
    if (crypto_eddsa_check_equation(sig, pk, h) != 0) return -1;
    if (ge_frombytes_neg_vartime(&minusA, pk) != 0) return -1;
    ge_cache(&cachedA, &minusA);
    /* sum = sB - hA by plain double and add; both scalars are below 2^253.
     * b_window[0] is the base point. Nothing here is secret. */
    ge_zero(&sum);
    for (i = 252; i >= 0; i--) {
        ge_double(&sum, &sum, &p);
        if (scalar_bit(h, i)) ge_add(&sum, &sum, &cachedA);
        if (scalar_bit(sig + 32, i)) ge_madd(&sum, &sum, &b_window[0], t1, t2);
    }
    ge_tobytes(encoded, &sum);
    return crypto_verify32(encoded, sig);
}
