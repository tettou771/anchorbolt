#include "E2E.h"
#include "E2ETest.h"

#include <psa/crypto.h>
#include <mbedtls/platform_util.h>   // mbedtls_platform_zeroize
#include "monocypher.h"
#include "monocypher-ed25519.h"
#include "pqc/pqc.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <mutex>
#include <utility>

using namespace std;

namespace e2e {

// ---------------------------------------------------------------------------
// basics

Secret32::~Secret32() { wipe(b.data(), b.size()); }

void wipe(void* p, size_t n) {
    if (p && n) mbedtls_platform_zeroize(p, n);
}

bool ctEqual(const uint8_t* a, const uint8_t* b, size_t n) {
    volatile uint8_t acc = 0;
    for (size_t i = 0; i < n; i++) acc = acc | (uint8_t)(a[i] ^ b[i]);
    return acc == 0;
}
bool ctEqual(const Bytes& a, const Bytes& b) {
    return a.size() == b.size() && ctEqual(a.data(), b.data(), a.size());
}

namespace {

// PSA Crypto in TF-PSA-Crypto is built without MBEDTLS_THREADING_C (there is
// no portable threading backend for Windows), so its key store and RNG are
// not thread-safe: every PSA call runs under this lock.
mutex g_psa;

bool g_initOk = false;
once_flag g_initOnce;

const size_t Nh = 32;   // HKDF-SHA256 output
const size_t Nn = 12;   // AES-GCM nonce
const size_t Nt = 16;   // AES-GCM tag

Bytes str(const char* s) { return Bytes(s, s + strlen(s)); }
void put(Bytes& out, const Bytes& b) { out.insert(out.end(), b.begin(), b.end()); }
void put(Bytes& out, const uint8_t* p, size_t n) { out.insert(out.end(), p, p + n); }
void put(Bytes& out, const char* s) { out.insert(out.end(), s, s + strlen(s)); }
void putU8(Bytes& out, uint8_t v) { out.push_back(v); }
void putBE(Bytes& out, uint64_t v, int n) {
    for (int i = n - 1; i >= 0; i--) out.push_back((uint8_t)(v >> (8 * i)));
}
bool putStr16(Bytes& out, const uint8_t* p, size_t n) {
    if (n > 0xffff) return false;
    putBE(out, n, 2);
    put(out, p, n);
    return true;
}
bool putStr16(Bytes& out, const Bytes& b) { return putStr16(out, b.data(), b.size()); }

// Well-formed UTF-8 (RFC 3629 section 4): no overlong form, no surrogate,
// nothing above U+10FFFF. What the browser's fatal TextDecoder accepts.
bool validUtf8(const uint8_t* p, size_t n) {
    size_t i = 0;
    while (i < n) {
        const uint8_t c = p[i++];
        if (c < 0x80) continue;
        int more;
        uint8_t lo = 0x80, hi = 0xbf;   // range of the second byte
        if (c >= 0xc2 && c <= 0xdf) more = 1;
        else if (c >= 0xe0 && c <= 0xef) {
            more = 2;
            if (c == 0xe0) lo = 0xa0;
            if (c == 0xed) hi = 0x9f;
        } else if (c >= 0xf0 && c <= 0xf4) {
            more = 3;
            if (c == 0xf0) lo = 0x90;
            if (c == 0xf4) hi = 0x8f;
        } else return false;
        for (; more > 0; more--) {
            if (i == n || p[i] < lo || p[i] > hi) return false;
            i++;
            lo = 0x80;
            hi = 0xbf;
        }
    }
    return true;
}
// A UTF-8 name as str16. Only app_id may be empty.
bool putName(Bytes& out, const string& s, bool allowEmpty = false) {
    const uint8_t* p = (const uint8_t*)s.data();
    return (allowEmpty || !s.empty()) && validUtf8(p, s.size()) && putStr16(out, p, s.size());
}

// Bounds-checked reader for the strict decoders.
struct Reader {
    const Bytes& b;
    size_t pos = 0;
    bool ok = true;
    explicit Reader(const Bytes& in) : b(in) {}
    bool need(size_t n) {
        if (!ok || b.size() - pos < n) ok = false;
        return ok;
    }
    uint64_t be(int n) {
        if (!need((size_t)n)) return 0;
        uint64_t v = 0;
        for (int i = 0; i < n; i++) v = (v << 8) | b[pos++];
        return v;
    }
    void raw(uint8_t* out, size_t n) {
        if (!need(n)) return;
        memcpy(out, b.data() + pos, n);
        pos += n;
    }
    Bytes bytes(size_t n) {
        if (!need(n)) return {};
        Bytes r(b.begin() + pos, b.begin() + pos + n);
        pos += n;
        return r;
    }
    Bytes str16() { size_t n = (size_t)be(2); return bytes(n); }
    string name() {
        Bytes n = str16();
        if (n.empty() || !validUtf8(n.data(), n.size())) ok = false;
        return string(n.begin(), n.end());
    }
    bool done() const { return ok && pos == b.size(); }
};

// --- PSA helpers (callers hold g_psa) ---

Bytes hmacSha256Locked(const Bytes& key, const Bytes& msg) {
    // HMAC pads a short key with zeros, so an empty key is the same as Nh zero
    // bytes; PSA refuses zero-length keys, hence the substitution.
    Bytes k;
    if (key.size() > 64) {
        // HMAC hashes keys longer than its block size. Normalise here so
        // PSA's key import size limit does not limit an HKDF salt or PRK.
        k.resize(Nh);
        size_t len = 0;
        if (psa_hash_compute(PSA_ALG_SHA_256, key.data(), key.size(), k.data(), k.size(), &len) != PSA_SUCCESS || len != Nh) {
            wipe(k);
            return {};
        }
    } else k = key.empty() ? Bytes(Nh, 0) : key;
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_key_id_t id = 0;
    psa_status_t st = psa_import_key(&attr, k.data(), k.size(), &id);
    wipe(k);
    if (st != PSA_SUCCESS) return {};
    Bytes out(Nh);
    size_t len = 0;
    st = psa_mac_compute(id, PSA_ALG_HMAC(PSA_ALG_SHA_256), msg.data(), msg.size(), out.data(),
                         out.size(), &len);
    psa_destroy_key(id);
    if (st != PSA_SUCCESS || len != Nh) { wipe(out); return {}; }
    return out;
}

Bytes hmacSha256(const Bytes& key, const Bytes& msg) {
    if (!init()) return {};
    lock_guard<mutex> lk(g_psa);
    return hmacSha256Locked(key, msg);
}

bool aesGcm(bool encrypt, const Bytes& key, const uint8_t* nonce, const Bytes& aad,
            const Bytes& in, Bytes& out) {
    if (!init()) return false;
    if (key.size() != 16 && key.size() != 32) return false;
    lock_guard<mutex> lk(g_psa);
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, key.size() * 8);
    psa_set_key_usage_flags(&attr, encrypt ? PSA_KEY_USAGE_ENCRYPT : PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_GCM);
    psa_key_id_t id = 0;
    if (psa_import_key(&attr, key.data(), key.size(), &id) != PSA_SUCCESS) return false;
    size_t len = 0;
    psa_status_t st;
    if (encrypt) {
        out.assign(in.size() + Nt, 0);
        st = psa_aead_encrypt(id, PSA_ALG_GCM, nonce, Nn, aad.data(), aad.size(), in.data(),
                              in.size(), out.data(), out.size(), &len);
    } else {
        if (in.size() < Nt) { psa_destroy_key(id); return false; }
        out.assign(in.size() - Nt, 0);
        st = psa_aead_decrypt(id, PSA_ALG_GCM, nonce, Nn, aad.data(), aad.size(), in.data(),
                              in.size(), out.data(), out.size(), &len);
    }
    psa_destroy_key(id);
    if (st != PSA_SUCCESS) { wipe(out); out.clear(); return false; }
    out.resize(len);
    return true;
}

// --- HKDF (RFC 5869) and the RFC 9180 labeled variants ---

Bytes labeledExtract(const Bytes& suite, const Bytes& salt, const char* label, const Bytes& ikm) {
    Bytes in = str("HPKE-v1");
    put(in, suite);
    put(in, label);
    put(in, ikm);
    Bytes r = hmacSha256(salt, in);
    wipe(in);
    return r;
}
Bytes labeledExpand(const Bytes& suite, const Bytes& prk, const char* label, const Bytes& info,
                    size_t L) {
    Bytes in;
    putBE(in, L, 2);
    put(in, "HPKE-v1");
    put(in, suite);
    put(in, label);
    put(in, info);
    return hkdfExpand(prk, in, L);
}

Bytes hpkeSuite(uint16_t kem, uint16_t aead) {
    Bytes s = str("HPKE");
    putBE(s, kem, 2);
    putBE(s, kKdfHkdfSha256, 2);
    putBE(s, aead, 2);
    return s;
}

// X25519 with the all-zero check of RFC 9180 7.1.4: Monocypher returns the
// zero output of a low-order public key instead of failing.
bool dh(const uint8_t sk[32], const uint8_t pk[32], uint8_t out[32]) {
    crypto_x25519(out, sk, pk);
    volatile uint8_t acc = 0;
    for (int i = 0; i < 32; i++) acc = acc | out[i];
    return acc != 0;
}

const size_t kMlkemPk = AB_MLKEM768_PK, kMlkemCt = AB_MLKEM768_CT;
const size_t kMldsaPk = AB_MLDSA44_PK, kMldsaSig = AB_MLDSA44_SIG;
static_assert(kKemPublicLen == AB_MLKEM768_PK + 32 && kKemEncLen == AB_MLKEM768_CT + 32 &&
                  kSigPublicLen == AB_MLDSA44_PK + 32 && kSignatureLen == AB_MLDSA44_SIG + 64,
              "hybrid sizes");

// The private halves of a KEM key, wiped when destroyed.
struct KemExpanded {
    uint8_t mlkem[AB_MLKEM768_SK] = {};
    uint8_t x[32] = {};
    ~KemExpanded() { wipe(mlkem, sizeof mlkem); wipe(x, sizeof x); }
};

// X-Wing draft-11 5.2, expandDecapsulationKey: SHAKE256(seed, 96) is the
// ML-KEM d | z | the X25519 private key.
bool kemExpand(const Secret32& seed, KemExpanded& sk, KemPublic& pk) {
    uint8_t e[96];
    ab_shake256(e, sizeof e, seed.data(), 32);
    bool ok = ab_mlkem768_keypair(pk.data(), sk.mlkem, e) == 0;
    memcpy(sk.x, e + 64, 32);
    wipe(e, sizeof e);
    crypto_x25519_public_key(pk.data() + kMlkemPk, sk.x);
    return ok;
}

// X-Wing draft-11 5.3, Combiner: SHA3-256(ss_M | ss_X | ct_X | pk_X | label).
void kemCombine(const uint8_t ssM[32], const uint8_t ssX[32], const uint8_t ctX[32],
                const uint8_t pkX[32], Secret32& out) {
    static const uint8_t label[6] = {0x5c, 0x2e, 0x2f, 0x2f, 0x5e, 0x5c};   // the draft's ASCII art
    uint8_t in[32 * 4 + sizeof label];
    memcpy(in, ssM, 32);
    memcpy(in + 32, ssX, 32);
    memcpy(in + 64, ctX, 32);
    memcpy(in + 96, pkX, 32);
    memcpy(in + 128, label, sizeof label);
    ab_sha3_256(out.data(), in, sizeof in);
    wipe(in, sizeof in);
}

// RFC 10073 2.2: M' = Prefix | Label | len(ctx) | ctx | SHA-512(M). The label
// is also the ML-DSA context, so the ML-DSA half verifies nowhere else.
const char kCompositePrefix[] = "CompositeAlgorithmSignatures2025";
const char kCompositeLabel[] = "COMPSIG-MLDSA44-Ed25519-SHA512";

Bytes compositeMessage(const Bytes& msg, const Bytes& ctx) {
    if (ctx.size() > 255) return {};
    Bytes m = str(kCompositePrefix);
    put(m, kCompositeLabel);
    putU8(m, (uint8_t)ctx.size());
    put(m, ctx);
    uint8_t ph[64];
    crypto_sha512(ph, msg.data(), msg.size());
    put(m, ph, sizeof ph);
    return m;
}

// "keys" of the formats: both public keys, each behind its suite number.
void putKeys(Bytes& out, const KemPublic& kem, const SigPublic& sig) {
    putBE(out, kKemMlkem768X25519, 2);
    put(out, kem.data(), kem.size());
    putBE(out, kSigMldsa44Ed25519, 2);
    put(out, sig.data(), sig.size());
}
bool readKeys(Reader& r, KemPublic& kem, SigPublic& sig) {
    bool ok = r.be(2) == kKemMlkem768X25519;
    r.raw(kem.data(), kem.size());
    ok = r.be(2) == kSigMldsa44Ed25519 && ok;
    r.raw(sig.data(), sig.size());
    return ok && r.ok;
}

} // namespace

bool init() {
    call_once(g_initOnce, [] {
        lock_guard<mutex> lk(g_psa);
        g_initOk = psa_crypto_init() == PSA_SUCCESS;
    });
    return g_initOk;
}

bool randomBytes(uint8_t* out, size_t n) {
    if (!init()) return false;
    lock_guard<mutex> lk(g_psa);
    return psa_generate_random(out, n) == PSA_SUCCESS;
}

bool sha256(const uint8_t* p, size_t n, Key32& out) {
    out.fill(0);
    if (!init()) return false;
    lock_guard<mutex> lk(g_psa);
    size_t len = 0;
    if (psa_hash_compute(PSA_ALG_SHA_256, p, n, out.data(), out.size(), &len) != PSA_SUCCESS ||
        len != out.size()) {
        out.fill(0);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// HKDF

Bytes hkdfExtract(const Bytes& salt, const Bytes& ikm) {
    return hmacSha256(salt, ikm);
}

Bytes hkdfExpand(const Bytes& prk, const Bytes& info, size_t L) {
    if (prk.size() < Nh || L == 0 || L > 255 * Nh) return {};
    Bytes out, t;
    out.reserve(L);
    for (uint8_t i = 1; out.size() < L; i++) {
        Bytes block;
        block.reserve(Nh + info.size() + 1);
        put(block, t);
        put(block, info);
        block.push_back(i);
        wipe(t);
        t = hmacSha256(prk, block);
        wipe(block);
        if (t.empty()) { wipe(out); return {}; }
        size_t n = L - out.size();
        put(out, t.data(), n < Nh ? n : Nh);
    }
    wipe(t);
    return out;
}

Bytes hkdf(const Bytes& ikm, const Bytes& salt, const Bytes& info, size_t L) {
    if (L == 0 || L > 255 * Nh) return {};
    Bytes prk = hkdfExtract(salt, ikm);
    Bytes out = hkdfExpand(prk, info, L);
    wipe(prk);
    return out;
}

// ---------------------------------------------------------------------------
// keys

optional<KemPair> kemFromSeed(const Secret32& seed) {
    KemPair kp;
    kp.seed = seed;
    KemExpanded sk;
    if (!kemExpand(seed, sk, kp.pk)) return nullopt;
    return kp;
}

optional<KemPair> kemGenerate() {
    Secret32 seed;
    if (!randomBytes(seed.data(), 32)) return nullopt;
    return kemFromSeed(seed);
}

bool kemPublicValid(const KemPublic& pk) {
    // Any clamped scalar is a multiple of the cofactor, so a low-order point
    // gives zero; this one (2^254 + 8) is no multiple of either prime order.
    uint8_t scalar[32] = {8}, out[32];
    scalar[31] = 0x40;
    return ab_mlkem768_check_pk(pk.data()) == 0 && dh(scalar, pk.data() + kMlkemPk, out);
}

bool kemEncap(const KemPublic& pk, KemEnc& enc, Secret32& ss, const Bytes* eseed) {
    Secret32 m, skE, ssM, ssX;
    if (eseed) {
        if (eseed->size() != 64) return false;
        memcpy(m.data(), eseed->data(), 32);
        memcpy(skE.data(), eseed->data() + 32, 32);
    } else if (!randomBytes(m.data(), 32) || !randomBytes(skE.data(), 32)) {
        return false;
    }
    const uint8_t* pkX = pk.data() + kMlkemPk;
    if (ab_mlkem768_encaps(enc.data(), ssM.data(), pk.data(), m.data()) != 0) return false;
    crypto_x25519_public_key(enc.data() + kMlkemCt, skE.data());
    if (!dh(skE.data(), pkX, ssX.data())) return false;
    kemCombine(ssM.data(), ssX.data(), enc.data() + kMlkemCt, pkX, ss);
    return true;
}

static atomic<uint64_t> g_decaps{0};
uint64_t kemDecapCount() { return g_decaps; }

bool kemDecap(const Secret32& seed, const KemEnc& enc, Secret32& ss) {
    g_decaps++;
    KemExpanded sk;
    KemPublic pk;
    Secret32 ssM, ssX;
    if (!kemExpand(seed, sk, pk)) return false;
    if (ab_mlkem768_decaps(ssM.data(), enc.data(), sk.mlkem) != 0) return false;
    if (!dh(sk.x, enc.data() + kMlkemCt, ssX.data())) return false;
    kemCombine(ssM.data(), ssX.data(), enc.data() + kMlkemCt, pk.data() + kMlkemPk, ss);
    return true;
}

optional<SigPair> sigFromSeeds(const Secret32& mldsaSeed, const Secret32& edSeed) {
    SigPair kp;
    kp.mldsaSeed = mldsaSeed;
    kp.edSeed = edSeed;
    uint8_t sk[AB_MLDSA44_SK];
    bool ok = ab_mldsa44_keypair(kp.pk.data(), sk, mldsaSeed.data()) == 0;
    wipe(sk, sizeof sk);
    if (!ok) return nullopt;
    Ed25519Pair ed = ed25519FromSeed(edSeed);
    memcpy(kp.pk.data() + kMldsaPk, ed.pk.data(), 32);
    return kp;
}

optional<SigPair> sigGenerate() {
    Secret32 m, ed;
    if (!randomBytes(m.data(), 32) || !randomBytes(ed.data(), 32)) return nullopt;
    return sigFromSeeds(m, ed);
}

bool sigSign(const SigPair& key, const Bytes& msg, Signature& sig, const Bytes& ctx) {
    sig.fill(0);
    Bytes m = compositeMessage(msg, ctx);
    Secret32 rnd;
    if (m.empty() || !randomBytes(rnd.data(), 32)) return false;
    uint8_t sk[AB_MLDSA44_SK], pk[AB_MLDSA44_PK];
    bool ok = ab_mldsa44_keypair(pk, sk, key.mldsaSeed.data()) == 0 &&
              ab_mldsa44_sign(sig.data(), m.data(), m.size(), (const uint8_t*)kCompositeLabel,
                              strlen(kCompositeLabel), rnd.data(), sk) == 0;
    wipe(sk, sizeof sk);
    if (!ok) { sig.fill(0); return false; }
    Sig64 ed = ed25519Sign(key.edSeed, m.data(), m.size());
    memcpy(sig.data() + kMldsaSig, ed.data(), 64);
    return true;
}

bool sigVerify(const SigPublic& pk, const Bytes& msg, const Signature& sig, const Bytes& ctx) {
    Bytes m = compositeMessage(msg, ctx);
    if (m.empty()) return false;
    bool pq = ab_mldsa44_verify(sig.data(), m.data(), m.size(), (const uint8_t*)kCompositeLabel,
                                strlen(kCompositeLabel), pk.data()) == 0;
    Key32 edPk;
    Sig64 edSig;
    memcpy(edPk.data(), pk.data() + kMldsaPk, 32);
    memcpy(edSig.data(), sig.data() + kMldsaSig, 64);
    bool ed = ed25519Verify(edPk, m.data(), m.size(), edSig);
    return pq && ed;
}

Ed25519Pair ed25519FromSeed(const Secret32& seed) {
    Ed25519Pair kp;
    kp.seed = seed;
    uint8_t sk[64];
    Secret32 s = seed;   // crypto_ed25519_key_pair wipes its seed argument
    crypto_ed25519_key_pair(sk, kp.pk.data(), s.data());
    crypto_wipe(sk, sizeof sk);
    return kp;
}

Sig64 ed25519Sign(const Secret32& seed, const uint8_t* msg, size_t len) {
    uint8_t sk[64], pk[32];
    Secret32 s = seed;
    crypto_ed25519_key_pair(sk, pk, s.data());
    Sig64 sig{};
    crypto_ed25519_sign(sig.data(), sk, msg, len);
    crypto_wipe(sk, sizeof sk);
    return sig;
}

// A point of an Ed25519 key or signature (A or R) that is refused whatever is
// signed: y not reduced below p (RFC 8032 5.1.3), or one of the eight points
// of small order. With such a key one signature holds for many messages.
// Monocypher takes all of them, and WebCrypto engines differ: Chrome takes a
// small-order A or R when sB - hA = R holds, Node refuses it. e2e.js refuses
// the same points, so that C++ and every engine agree. A byte comparison
// only: points of mixed order are not found this way, and on those the two
// ends differ (see "Limit" in docs/ARCHITECTURE.md).
static bool edPointRefused(const uint8_t p[32]) {
    // y without the sign of x, little-endian
    static const uint8_t kSmallOrder[5][32] = {
        {0x01},   // order 1
        {0xec, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,   // p-1: order 2
         0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
         0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f},
        {0x00},   // order 4
        {0x26, 0xe8, 0x95, 0x8f, 0xc2, 0xb2, 0x27, 0xb0, 0x45, 0xc3, 0xf4,   // order 8
         0x89, 0xf2, 0xef, 0x98, 0xf0, 0xd5, 0xdf, 0xac, 0x05, 0xd3, 0xc6,
         0x33, 0x39, 0xb1, 0x38, 0x02, 0x88, 0x6d, 0x53, 0xfc, 0x05},
        {0xc7, 0x17, 0x6a, 0x70, 0x3d, 0x4d, 0xd8, 0x4f, 0xba, 0x3c, 0x0b,   // order 8
         0x76, 0x0d, 0x10, 0x67, 0x0f, 0x2a, 0x20, 0x53, 0xfa, 0x2c, 0x39,
         0xcc, 0xc6, 0x4e, 0xc7, 0xfd, 0x77, 0x92, 0xac, 0x03, 0x7a},
    };
    uint8_t y[32];
    memcpy(y, p, 32);
    y[31] &= 0x7f;
    for (auto& s : kSmallOrder)
        if (memcmp(y, s, 32) == 0) return true;
    // y >= p = 2^255 - 19
    if (y[31] != 0x7f || y[0] < 0xed) return false;
    for (int i = 1; i < 31; i++)
        if (y[i] != 0xff) return false;
    return true;
}

bool sigPublicValid(const SigPublic& pk) { return !edPointRefused(pk.data() + kMldsaPk); }

bool ed25519PublicValid(const Key32& pk) { return !edPointRefused(pk.data()); }

bool ed25519Verify(const Key32& pk, const uint8_t* msg, size_t len, const Sig64& sig) {
    if (edPointRefused(pk.data()) || edPointRefused(sig.data())) return false;
    // RFC 8032 5.1.7 with the cofactored equation, [8](sB - hA - R) = 0
    return crypto_ed25519_check(sig.data(), pk.data(), msg, len) == 0;
}

// ---------------------------------------------------------------------------
// HPKE

namespace hpke {

Context::~Context() {
    wipe(key);
    wipe(baseNonce);
    wipe(exporterSecret);
}

static void computeNonce(const Bytes& base, uint64_t seq, uint8_t out[12]) {
    memcpy(out, base.data(), Nn);
    for (int i = 0; i < 8; i++) out[Nn - 1 - i] ^= (uint8_t)(seq >> (8 * i));
}

optional<Bytes> Context::seal(const Bytes& aad, const Bytes& pt) {
    if (baseNonce.size() != Nn) return nullopt;
    uint8_t nonce[Nn];
    {
        // Taken before anything is encrypted and never given back: a nonce
        // is used at most once, also by two threads and after a failure.
        lock_guard<mutex> lk(m_);
        // RFC 9180 5.2: the sequence number must not wrap.
        if (seq == UINT64_MAX) return nullopt;
        computeNonce(baseNonce, seq++, nonce);
    }
    Bytes ct;
    if (!aesGcm(true, key, nonce, aad, pt, ct)) return nullopt;
    return ct;
}

optional<Bytes> Context::open(const Bytes& aad, const Bytes& ct) {
    lock_guard<mutex> lk(m_);
    if (seq == UINT64_MAX || baseNonce.size() != Nn) return nullopt;
    uint8_t nonce[Nn];
    computeNonce(baseNonce, seq, nonce);
    Bytes pt;
    if (!aesGcm(false, key, nonce, aad, ct, pt)) return nullopt;
    seq++;
    return pt;
}

Bytes Context::exportSecret(const Bytes& exporterContext, size_t len) const {
    if (exporterSecret.size() != Nh) return {};
    return labeledExpand(hpkeSuite(kem, aead), exporterSecret, "sec", exporterContext, len);
}

bool keySchedule(uint16_t kem, uint16_t aead, const Bytes& sharedSecret, const Bytes& info,
                 Context& ctx) {
    const uint8_t modeBase = 0x00;
    const size_t Nk = aead == kAeadAes128Gcm ? 16 : 32;
    Bytes suite = hpkeSuite(kem, aead);
    Bytes pskIdHash = labeledExtract(suite, {}, "psk_id_hash", {});
    Bytes infoHash = labeledExtract(suite, {}, "info_hash", info);
    if (pskIdHash.empty() || infoHash.empty()) return false;
    Bytes ksc{modeBase};
    put(ksc, pskIdHash);
    put(ksc, infoHash);
    Bytes secret = labeledExtract(suite, sharedSecret, "secret", {});
    if (secret.empty()) return false;
    ctx.kem = kem;
    ctx.aead = aead;
    ctx.key = labeledExpand(suite, secret, "key", ksc, Nk);
    ctx.baseNonce = labeledExpand(suite, secret, "base_nonce", ksc, Nn);
    ctx.exporterSecret = labeledExpand(suite, secret, "exp", ksc, Nh);
    ctx.seq = 0;
    wipe(secret);
    return ctx.key.size() == Nk && ctx.baseNonce.size() == Nn && ctx.exporterSecret.size() == Nh;
}

// The KEM's 32-byte output is the shared secret as it is: only the DHKEMs of
// RFC 9180 add ExtractAndExpand.
static bool scheduleFrom(const Secret32& ss, const Bytes& info, Context& ctx) {
    Bytes s(ss.b.begin(), ss.b.end());
    bool ok = keySchedule(kKemMlkem768X25519, kAeadAes256Gcm, s, info, ctx);
    wipe(s);
    return ok;
}

bool setupBaseS(const KemPublic& pkR, const Bytes& info, KemEnc& enc, Context& ctx,
                const Bytes* eseed) {
    Secret32 ss;
    return init() && kemEncap(pkR, enc, ss, eseed) && scheduleFrom(ss, info, ctx);
}

bool setupBaseR(const KemEnc& enc, const Secret32& seedR, const Bytes& info, Context& ctx) {
    Secret32 ss;
    return init() && kemDecap(seedR, enc, ss) && scheduleFrom(ss, info, ctx);
}

} // namespace hpke

// ---------------------------------------------------------------------------
// formats

const char* kindName(Kind k) {
    switch (k) {
    case Kind::Log: return "log";
    case Kind::Thumb: return "thumb";
    case Kind::Screenshot: return "screenshot";
    case Kind::Heartbeat: return "heartbeat";
    case Kind::Health: return "health";
    case Kind::Event: return "event";
    case Kind::Meta: return "meta";
    case Kind::Live: return "live";
    case Kind::Key: return "key";
    }
    return nullptr;
}

optional<Kind> kindFromByte(uint8_t b) {
    if (!kindName((Kind)b)) return nullopt;
    return (Kind)b;
}

Bytes infoFor(Kind k) {
    const char* n = kindName(k);
    if (!n) return {};
    Bytes b = str("anchorbolt/e2e/v2/");
    put(b, n);
    return b;
}

Bytes buildAad(const Meta& m, const Bytes& kid) {
    if (!kindName(m.kind)) return {};
    Bytes a;
    putU8(a, kAadVersion);
    if (!putName(a, m.tenantId) || !putName(a, m.appId, true)) return {};
    putU8(a, (uint8_t)m.kind);
    putBE(a, m.seq, 8);
    putBE(a, (uint64_t)m.timeMs, 8);
    if (!putStr16(a, kid)) return {};
    return a;
}

Bytes encodeKeys(const TenantPublic& t) {
    Bytes out;
    putKeys(out, t.kem, t.sig);
    return out;
}

optional<TenantPublic> decodeKeys(const string& tenantId, const Bytes& keys) {
    Bytes name;
    if (!putName(name, tenantId)) return nullopt;
    Reader r(keys);
    TenantPublic t;
    t.tenantId = tenantId;
    if (!readKeys(r, t.kem, t.sig) || !r.done() ||
        !kemPublicValid(t.kem) || !sigPublicValid(t.sig)) return nullopt;
    return t;
}

optional<Key32> tenantKeyHash(const TenantPublic& t) {
    Bytes m = str("anchorbolt/tenant-key/v1");
    if (!putName(m, t.tenantId)) return nullopt;
    putKeys(m, t.kem, t.sig);
    Key32 h{};
    if (!sha256(m.data(), m.size(), h)) return nullopt;
    return h;
}

Bytes keyId(const TenantPublic& t) {
    auto h = tenantKeyHash(t);
    if (!h) return {};
    return Bytes(h->begin(), h->begin() + kKeyIdLen);
}

string pairingCode(const TenantPublic& t) {
    auto h = tenantKeyHash(t);
    if (!h) return {};
    return base32(h->data(), kPairingHashBytes);
}

bool pairingCodeMatches(const TenantPublic& t, const string& code) {
    if (!init() || !sigPublicValid(t.sig)) return false;
    string norm;
    for (char c : code) {
        if (c == '-' || c == ' ') continue;
        norm += (char)toupper((unsigned char)c);
    }
    string want = pairingCode(t);
    return !want.empty() && norm.size() == want.size() &&
           ctEqual((const uint8_t*)norm.data(), (const uint8_t*)want.data(), want.size());
}

// ---------------------------------------------------------------------------
// user key

optional<Secret32> userKeyGenerate() {
    Secret32 s;
    if (!randomBytes(s.data(), s.b.size())) return nullopt;
    return s;
}

optional<UserKeySeeds> userKeySeeds(const Secret32& s, const string& tenantId) {
    Bytes salt = str(kUserKeyTag);
    if (!putName(salt, tenantId)) return nullopt;
    Bytes ikm(s.b.begin(), s.b.end());
    UserKeySeeds seeds;
    auto derive = [&](const char* info, Secret32& seed) {
        Bytes out = hkdf(ikm, salt, str(info), 32);
        bool ok = out.size() == seed.b.size();
        if (ok) memcpy(seed.data(), out.data(), seed.b.size());
        wipe(out);
        return ok;
    };
    bool ok = derive("kem", seeds.kem) && derive("mldsa", seeds.mldsa) && derive("ed25519", seeds.ed);
    wipe(ikm);
    if (!ok) return nullopt;
    return seeds;
}

optional<TenantSecret> userKeySecret(const Secret32& s, const string& tenantId) {
    auto seeds = userKeySeeds(s, tenantId);
    if (!seeds) return nullopt;
    auto kem = kemFromSeed(seeds->kem);
    auto sig = sigFromSeeds(seeds->mldsa, seeds->ed);
    if (!kem || !sig) return nullopt;
    return TenantSecret{TenantPublic{tenantId, kem->pk, sig->pk}, seeds->kem};
}

optional<TenantPublic> userKeyPublic(const Secret32& s, const string& tenantId) {
    auto t = userKeySecret(s, tenantId);
    if (!t) return nullopt;
    return t->pub;
}

optional<TenantSigningKey> signingKeyFromUserKey(const Secret32& s, const string& tenantId) {
    auto seeds = userKeySeeds(s, tenantId);
    auto sig = seeds ? sigFromSeeds(seeds->mldsa, seeds->ed) : nullopt;
    auto kem = seeds ? kemFromSeed(seeds->kem) : nullopt;
    if (!kem || !sig) return nullopt;
    return TenantSigningKey{TenantPublic{tenantId, kem->pk, sig->pk}, *sig};
}

static bool userKeyCheck(const Secret32& s, Key32& check) {
    Bytes in;
    in.reserve(sizeof kUserKeyCheckTag - 1 + s.b.size());
    put(in, kUserKeyCheckTag);
    put(in, s.data(), s.b.size());
    bool ok = sha256(in.data(), in.size(), check);
    wipe(in);
    return ok;
}

string userKeyText(const Secret32& s) {
    Key32 check{};
    if (!userKeyCheck(s, check)) return {};
    Bytes raw;
    raw.reserve(36);
    put(raw, s.data(), s.b.size());
    put(raw, check.data(), 4);
    string encoded = base32(raw.data(), raw.size());
    wipe(raw);
    string out;
    out.reserve(77);
    out += kUserKeyTextPrefix;
    for (size_t i = 0; i < encoded.size(); i++) {
        if (i && i % 4 == 0) out += '-';
        out += encoded[i];
    }
    wipe(&encoded[0], encoded.size());
    return out;
}

// Strict base32 for the 36-byte user key and check, after the ABK1 prefix.
static optional<Bytes> userKeyBase32(const string& norm) {
    if (norm.size() != 4 + 58) return nullopt;
    Bytes out;
    out.reserve(36);
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 4; i < norm.size(); i++) {
        char c = norm[i];
        int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= '2' && c <= '7' ? c - '2' + 26 : -1;
        if (v < 0) { wipe(out); return nullopt; }
        acc = (acc << 5) | (uint32_t)v;
        bits += 5;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((uint8_t)(acc >> bits));
            acc &= (1u << bits) - 1;
        }
    }
    if (acc != 0 || out.size() != 36) { wipe(out); return nullopt; }
    return out;
}

optional<Secret32> userKeyFromText(const string& text) {
    string norm;
    norm.reserve(text.size());
    for (char c : text) {
        if (c == '-' || c == ' ') continue;
        norm += c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c;
    }
    auto raw = norm.compare(0, 4, "ABK1") == 0 ? userKeyBase32(norm) : nullopt;
    if (!norm.empty()) wipe(&norm[0], norm.size());
    if (!raw) return nullopt;
    Secret32 s;
    memcpy(s.data(), raw->data(), s.b.size());
    Key32 check{};
    bool ok = userKeyCheck(s, check) && ctEqual(check.data(), raw->data() + 32, 4);
    wipe(*raw);
    if (!ok) return nullopt;
    return s;
}

const char* exportLabel(Export e) {
    switch (e) {
    case Export::ChunkKey: return "chunk-key";
    case Export::LiveKey: return "live-key";
    case Export::None: break;
    }
    return "";
}

// ---------------------------------------------------------------------------
// unsigned envelopes and epochs

Bytes encodeEnvelope(const Envelope& e) {
    if (e.keyId.size() != kKeyIdLen || e.ct.size() > UINT32_MAX) return {};
    Bytes out;
    putU8(out, e.ver);
    putBE(out, e.kemId, 2);
    putBE(out, e.kdfId, 2);
    putBE(out, e.aeadId, 2);
    putStr16(out, e.keyId);
    put(out, e.enc.data(), e.enc.size());
    putBE(out, e.ct.size(), 4);
    put(out, e.ct);
    return out;
}

optional<Envelope> decodeEnvelope(const Bytes& b) {
    Reader r(b);
    Envelope e;
    e.ver = (uint8_t)r.be(1);
    e.kemId = (uint16_t)r.be(2);
    e.kdfId = (uint16_t)r.be(2);
    e.aeadId = (uint16_t)r.be(2);
    e.keyId = r.str16();
    if (!r.ok || e.ver != kEnvelopeVersion || e.kemId != kKemMlkem768X25519 ||
        e.kdfId != kKdfHkdfSha256 || e.aeadId != kAeadAes256Gcm || e.keyId.size() != kKeyIdLen)
        return nullopt;
    r.raw(e.enc.data(), e.enc.size());
    size_t len = (size_t)r.be(4);
    if (len < Nt) return nullopt;
    e.ct = r.bytes(len);
    if (!r.done()) return nullopt;
    return e;
}

static bool envelopeExport(const hpke::Context& ctx, Export exp, Secret32& out) {
    if (exp == Export::None) return true;
    const char* label = exportLabel(exp);
    if (!*label) return false;
    Bytes key = ctx.exportSecret(str(label), out.b.size());
    bool ok = key.size() == out.b.size();
    if (ok) memcpy(out.data(), key.data(), out.b.size());
    wipe(key);
    return ok;
}

Bytes sealEnvelope(const TenantPublic& to, const Meta& m, const Bytes& pt, Export exp,
                   Secret32* exported, const Bytes* eseed) {
    if (m.tenantId != to.tenantId || pt.size() > UINT32_MAX - Nt) return {};
    Envelope e;
    e.keyId = keyId(to);
    if (e.keyId.size() != kKeyIdLen) return {};
    Bytes aad = buildAad(m, e.keyId), info = infoFor(m.kind);
    if (aad.empty() || info.empty()) return {};
    hpke::Context ctx;
    if (!hpke::setupBaseS(to.kem, info, e.enc, ctx, eseed)) return {};
    auto ct = ctx.seal(aad, pt);
    if (!ct) return {};
    e.ct = std::move(*ct);
    Secret32 key;
    if (!envelopeExport(ctx, exp, key)) return {};
    Bytes out = encodeEnvelope(e);
    if (out.empty()) return {};
    if (exp != Export::None && exported) *exported = key;
    return out;
}

optional<Bytes> openEnvelope(const TenantSecret& me, const Meta& m, const Bytes& envelope,
                              Export exp, Secret32* exported) {
    auto e = decodeEnvelope(envelope);
    if (!e || !ctEqual(e->keyId, keyId(me.pub))) return nullopt;
    if (m.tenantId != me.pub.tenantId) return nullopt;
    Bytes aad = buildAad(m, e->keyId), info = infoFor(m.kind);
    if (aad.empty() || info.empty()) return nullopt;
    hpke::Context ctx;
    if (!hpke::setupBaseR(e->enc, me.kemSeed, info, ctx)) return nullopt;
    auto pt = ctx.open(aad, e->ct);
    if (!pt) return nullopt;
    Secret32 key;
    if (!envelopeExport(ctx, exp, key)) { wipe(*pt); return nullopt; }
    if (exp != Export::None && exported) *exported = key;
    return pt;
}

optional<Secret32> openKeyRecord(const TenantSecret& me, const Meta& m, const Bytes& envelope,
                                 const EpochId& ek) {
    if (m.kind != Kind::Key) return nullopt;
    Secret32 key;
    auto pt = openEnvelope(me, m, envelope, Export::ChunkKey, &key);
    if (!pt) return nullopt;
    bool ok = pt->size() == ek.size() && ctEqual(pt->data(), ek.data(), ek.size());
    wipe(*pt);
    if (!ok) return nullopt;
    return key;
}

Bytes recordHeader(const RecordHeader& h) {
    if (h.kind == Kind::Key || !kindName(h.kind)) return {};
    Bytes out;
    putU8(out, kRecordHeaderVersion);
    if (!putName(out, h.tenantId) || !putName(out, h.appId, true)) return {};
    putU8(out, (uint8_t)h.kind);
    putBE(out, h.seq, 8);
    putBE(out, (uint64_t)h.atMs, 8);
    put(out, h.ek.data(), h.ek.size());
    return out;
}

optional<Bytes> sealEpochRecord(const Secret32& dataKey, const RecordHeader& h, const Bytes& pt) {
    Bytes header = recordHeader(h);
    if (header.empty()) return nullopt;
    return recordSeal(dataKey, h.kind, h.seq, header, pt);
}

optional<Bytes> openEpochRecord(const Secret32& dataKey, const RecordHeader& h, const Bytes& ct) {
    Bytes header = recordHeader(h);
    if (header.empty()) return nullopt;
    return recordOpen(dataKey, h.kind, h.seq, header, ct);
}

EpochSealer::EpochSealer(const TenantPublic& pin, string appId, unsigned maxEpochs, int64_t windowMs,
                         function<int64_t()> nowMs)
    : pin_(pin), appId_(std::move(appId)), maxEpochs_(maxEpochs), windowMs_(windowMs),
      nowMs_(std::move(nowMs)) {
    if (!nowMs_) nowMs_ = [] {
        return chrono::duration_cast<chrono::milliseconds>(chrono::steady_clock::now().time_since_epoch()).count();
    };
    Bytes header = recordHeader(RecordHeader{pin_.tenantId, appId_, Kind::Log, 0, 0, {}});
    failed_ = header.empty() || header.size() > UINT16_MAX || maxEpochs_ == 0 || windowMs_ <= 0;
}

bool EpochSealer::failed() const {
    lock_guard<mutex> lk(m_);
    return failed_;
}

optional<EpochSealer::Sealed> EpochSealer::seal(Kind kind, uint64_t seq, int64_t atMs, const Bytes& pt) {
    lock_guard<mutex> lk(m_);
    if (failed_) return nullopt;
    RecordHeader h{pin_.tenantId, appId_, kind, seq, atMs, ek_};
    Bytes header = recordHeader(h);
    if (header.empty() || header.size() > UINT16_MAX) return nullopt;
    Sealed out;
    if (!haveKey_ || seq <= last_) {
        wipe(key_.data(), key_.b.size());
        haveKey_ = false;
        int64_t now = nowMs_();
        // Unsigned subtraction avoids overflow at the ends of the clock's
        // range. A clock moving back conservatively keeps recent epochs.
        while (!starts_.empty() && now >= starts_.front() &&
               (uint64_t)now - (uint64_t)starts_.front() >= (uint64_t)windowMs_)
            starts_.pop_front();
        if (starts_.size() >= maxEpochs_) { failed_ = true; return nullopt; }
        starts_.push_back(now);
        if (!randomBytes(ek_.data(), ek_.size())) { failed_ = true; return nullopt; }
        KeyRecord kr{ek_, Meta{pin_.tenantId, appId_, Kind::Key, seq, atMs}, {}};
        Bytes epoch(ek_.begin(), ek_.end());
        kr.envelope = sealEnvelope(pin_, kr.meta, epoch, Export::ChunkKey, &key_);
        wipe(epoch);
        if (kr.envelope.empty()) { failed_ = true; return nullopt; }
        haveKey_ = true;
        out.keyRecord = std::move(kr);
    }
    last_ = seq;   // taken even when encryption fails
    h.ek = ek_;
    auto ct = sealEpochRecord(key_, h, pt);
    if (!ct) {
        // A newly created key record was not returned; the next successful
        // record must carry a usable key record of its own.
        wipe(key_.data(), key_.b.size());
        haveKey_ = false;
        return nullopt;
    }
    out.ek = ek_;
    out.ct = std::move(*ct);
    return out;
}

// ---------------------------------------------------------------------------
// records

Bytes recordAad(Kind kind, uint64_t counter, const Bytes& header) {
    if (!kindName(kind)) return {};
    Bytes a;
    putU8(a, kRecordAadVersion);
    putU8(a, (uint8_t)kind);
    putBE(a, counter, 8);
    if (!putStr16(a, header)) return {};
    return a;
}

static void recordNonce(uint64_t counter, uint8_t out[12]) {
    memset(out, 0, 4);
    for (int i = 0; i < 8; i++) out[11 - i] = (uint8_t)(counter >> (8 * i));
}

optional<Bytes> recordSeal(const Secret32& key, Kind kind, uint64_t counter, const Bytes& header,
                           const Bytes& pt) {
    if (counter == UINT64_MAX || !kindName(kind)) return nullopt;
    Bytes aad = recordAad(kind, counter, header);
    if (aad.empty()) return nullopt;
    uint8_t nonce[Nn];
    recordNonce(counter, nonce);
    Bytes k(key.b.begin(), key.b.end());
    Bytes ct;
    bool ok = aesGcm(true, k, nonce, aad, pt, ct);
    wipe(k);
    if (!ok) return nullopt;
    return ct;
}

optional<Bytes> recordOpen(const Secret32& key, Kind kind, uint64_t counter, const Bytes& header,
                           const Bytes& ct) {
    if (counter == UINT64_MAX || !kindName(kind)) return nullopt;
    Bytes aad = recordAad(kind, counter, header);
    if (aad.empty()) return nullopt;
    uint8_t nonce[Nn];
    recordNonce(counter, nonce);
    Bytes k(key.b.begin(), key.b.end());
    Bytes pt;
    bool ok = aesGcm(false, k, nonce, aad, ct, pt);
    wipe(k);
    if (!ok) return nullopt;
    return pt;
}

optional<uint64_t> RecordSealer::seal(const Bytes& header, const Bytes& pt, Bytes& ct) {
    uint64_t counter;
    {
        // Taken before anything is encrypted and never given back.
        lock_guard<mutex> lk(m_);
        if (next_ == UINT64_MAX) return nullopt;
        counter = next_++;
    }
    auto c = recordSeal(key_, kind_, counter, header, pt);
    if (!c) return nullopt;
    ct = std::move(*c);
    return counter;
}

optional<Bytes> RecordOpener::open(uint64_t counter, const Bytes& header, const Bytes& ct) {
    // Check, decrypt and advance as one step, or two threads could both open
    // the same record.
    lock_guard<mutex> lk(m_);
    if (any_ && counter <= last_) return nullopt;
    auto pt = recordOpen(key_, kind_, counter, header, ct);
    if (!pt) return nullopt;
    any_ = true;
    last_ = counter;
    return pt;
}

// ---------------------------------------------------------------------------
// rotation and off statements

// What a statement is signed over, from the bytes that
// arrived: the tag and everything before the signature.
static Bytes receivedSigInput(const char* tag, const Bytes& b) {
    Bytes m = str(tag);
    put(m, b.data(), b.size() - kSignatureLen);   // the decoder has checked the length
    return m;
}

static bool encodeRotationBody(const Rotation& r, Bytes& out) {
    putU8(out, r.ver);
    putBE(out, r.sigId, 2);
    if (!putName(out, r.tenantId)) return false;
    put(out, r.fromHash.data(), r.fromHash.size());
    putBE(out, r.generation, 8);
    putKeys(out, r.newKem, r.newSig);
    putBE(out, (uint64_t)r.timeMs, 8);
    return true;
}

Bytes encodeRotation(const Rotation& r) {
    Bytes out;
    if (!encodeRotationBody(r, out)) return {};
    put(out, r.sig.data(), r.sig.size());
    return out;
}

optional<Rotation> decodeRotation(const Bytes& b) {
    Reader rd(b);
    Rotation r;
    r.ver = (uint8_t)rd.be(1);
    r.sigId = (uint16_t)rd.be(2);
    r.tenantId = rd.name();
    rd.raw(r.fromHash.data(), r.fromHash.size());
    r.generation = rd.be(8);
    bool suites = readKeys(rd, r.newKem, r.newSig);
    r.timeMs = (int64_t)rd.be(8);
    rd.raw(r.sig.data(), r.sig.size());
    if (!rd.done() || !suites) return nullopt;
    return r;
}

Bytes rotationSigInput(const Rotation& r) {
    Bytes m = str(kRotateTag);
    if (!encodeRotationBody(r, m)) return {};
    return m;
}

Bytes signRotation(Rotation r, const TenantSigningKey& key) {
    const TenantPublic& from = key.pub();
    // Every holder refuses generation 0, so it is never signed.
    if (r.generation == 0 || r.tenantId != from.tenantId)
        return {};
    if (r.newKem == from.kem && r.newSig == from.sig) return {};   // replaces nothing
    auto h = tenantKeyHash(from);
    if (!h) return {};
    r.ver = kRotationVersion;
    r.sigId = kSigMldsa44Ed25519;
    r.fromHash = *h;
    Bytes in = rotationSigInput(r);
    if (in.empty() || !sigSign(key.key_, in, r.sig)) return {};
    return encodeRotation(r);
}

optional<Rotation> verifyRotation(const Bytes& stmt, const TenantPublic& current,
                                  const Holder& h) {
    auto r = decodeRotation(stmt);
    if (!r || r->ver != kRotationVersion || r->sigId != kSigMldsa44Ed25519 ||
        r->tenantId != current.tenantId || r->generation <= h.generation ||
        r->generation - h.generation > h.maxGenerationStep)
        return nullopt;
    // It must rotate from exactly the key held now, not from an earlier one
    // with the same signing key.
    auto hash = tenantKeyHash(current);
    if (!hash || !ctEqual(r->fromHash.data(), hash->data(), hash->size())) return nullopt;
    if (!sigVerify(current.sig, receivedSigInput(kRotateTag, stmt), r->sig)) return nullopt;
    if (!kemPublicValid(r->newKem) || !sigPublicValid(r->newSig)) return nullopt;
    if (r->newKem == current.kem && r->newSig == current.sig) return nullopt;
    auto next = tenantKeyHash(TenantPublic{r->tenantId, r->newKem, r->newSig});
    if (!next) return nullopt;
    for (const auto& seen : h.seenKeys)
        if (ctEqual(next->data(), seen.data(), seen.size())) return nullopt;
    return r;
}

static bool encodeOffBody(const Off& o, Bytes& out) {
    putU8(out, o.ver);
    putBE(out, o.sigId, 2);
    if (!putName(out, o.tenantId)) return false;
    put(out, o.fromHash.data(), o.fromHash.size());
    putBE(out, o.generation, 8);
    putU8(out, o.mode);
    putBE(out, (uint64_t)o.timeMs, 8);
    putBE(out, (uint64_t)o.expiresMs, 8);
    return true;
}

Bytes encodeOff(const Off& o) {
    Bytes out;
    if (!encodeOffBody(o, out)) return {};
    put(out, o.sig.data(), o.sig.size());
    return out;
}

optional<Off> decodeOff(const Bytes& b) {
    Reader rd(b);
    Off o;
    o.ver = (uint8_t)rd.be(1);
    o.sigId = (uint16_t)rd.be(2);
    o.tenantId = rd.name();
    rd.raw(o.fromHash.data(), o.fromHash.size());
    o.generation = rd.be(8);
    o.mode = (uint8_t)rd.be(1);
    o.timeMs = (int64_t)rd.be(8);
    o.expiresMs = (int64_t)rd.be(8);
    rd.raw(o.sig.data(), o.sig.size());
    if (!rd.done()) return nullopt;
    return o;
}

Bytes offSigInput(const Off& o) {
    Bytes m = str(kOffTag);
    if (!encodeOffBody(o, m)) return {};
    return m;
}

static bool offLifetimeValid(const Off& o) {
    return o.mode == kOffModeKeepKey && o.timeMs > 0 && o.expiresMs > o.timeMs &&
           (uint64_t)o.expiresMs - (uint64_t)o.timeMs <= (uint64_t)kOffMaxLifetimeMs;
}

Bytes signOff(Off o, const TenantSigningKey& key) {
    const TenantPublic& from = key.pub();
    if (o.generation == 0 || !offLifetimeValid(o) || o.tenantId != from.tenantId) return {};
    auto hash = tenantKeyHash(from);
    if (!hash) return {};
    o.ver = kOffVersion;
    o.sigId = kSigMldsa44Ed25519;
    o.fromHash = *hash;
    Bytes in = offSigInput(o);
    if (in.empty() || !sigSign(key.key_, in, o.sig)) return {};
    return encodeOff(o);
}

optional<Off> verifyOff(const Bytes& stmt, const TenantPublic& current, const Holder& h) {
    auto o = decodeOff(stmt);
    if (!o || o->ver != kOffVersion || o->sigId != kSigMldsa44Ed25519 ||
        o->tenantId != current.tenantId || o->generation <= h.generation ||
        o->generation - h.generation > h.maxGenerationStep) return nullopt;
    auto hash = tenantKeyHash(current);
    if (!hash || !ctEqual(o->fromHash.data(), hash->data(), hash->size())) return nullopt;
    if (!offLifetimeValid(*o)) return nullopt;
    if (o->timeMs > h.nowMs && (uint64_t)o->timeMs - (uint64_t)h.nowMs > (uint64_t)kOffMaxAheadMs)
        return nullopt;
    if (h.nowMs >= o->expiresMs) return nullopt;
    if (!sigVerify(current.sig, receivedSigInput(kOffTag, stmt), o->sig)) return nullopt;
    return o;
}

// ---------------------------------------------------------------------------
// encodings

static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

string base64url(const uint8_t* p, size_t n) {
    string out;
    out.reserve((n * 4 + 2) / 3);
    size_t i = 0;
    for (; i + 3 <= n; i += 3) {
        uint32_t v = (uint32_t)p[i] << 16 | (uint32_t)p[i + 1] << 8 | p[i + 2];
        out += kB64[v >> 18];
        out += kB64[(v >> 12) & 63];
        out += kB64[(v >> 6) & 63];
        out += kB64[v & 63];
    }
    if (n - i == 1) {
        uint32_t v = (uint32_t)p[i] << 16;
        out += kB64[v >> 18];
        out += kB64[(v >> 12) & 63];
    } else if (n - i == 2) {
        uint32_t v = (uint32_t)p[i] << 16 | (uint32_t)p[i + 1] << 8;
        out += kB64[v >> 18];
        out += kB64[(v >> 12) & 63];
        out += kB64[(v >> 6) & 63];
    }
    return out;
}

optional<Bytes> base64urlDecode(const string& s) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '-') return 62;
        if (c == '_') return 63;
        return -1;
    };
    if (s.size() % 4 == 1) return nullopt;
    Bytes out;
    out.reserve(s.size() * 3 / 4);
    uint32_t acc = 0;
    int bits = 0;
    for (char c : s) {
        int v = val(c);
        if (v < 0) return nullopt;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((uint8_t)(acc >> bits));
            acc &= (1u << bits) - 1;
        }
    }
    if (acc != 0) return nullopt;   // non-canonical trailing bits
    return out;
}

string base32(const uint8_t* p, size_t n) {
    static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
    string out;
    out.reserve((n * 8 + 4) / 5);
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < n; i++) {
        acc = (acc << 8) | p[i];
        bits += 8;
        while (bits >= 5) {
            bits -= 5;
            out += a[(acc >> bits) & 31];
        }
        acc &= (1u << bits) - 1;
    }
    if (bits > 0) out += a[(acc << (5 - bits)) & 31];
    return out;
}

string hex(const uint8_t* p, size_t n) {
    static const char d[] = "0123456789abcdef";
    string s;
    s.reserve(n * 2);
    for (size_t i = 0; i < n; i++) {
        s += d[p[i] >> 4];
        s += d[p[i] & 15];
    }
    return s;
}

optional<Bytes> fromHex(const string& h) {
    if (h.size() % 2) return nullopt;
    auto v = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    Bytes b;
    b.reserve(h.size() / 2);
    for (size_t i = 0; i < h.size(); i += 2) {
        int hi = v(h[i]), lo = v(h[i + 1]);
        if (hi < 0 || lo < 0) return nullopt;
        b.push_back((uint8_t)(hi << 4 | lo));
    }
    return b;
}

} // namespace e2e
