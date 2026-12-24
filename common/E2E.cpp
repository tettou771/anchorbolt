#include "E2E.h"
#include "DataDir.h"
#include "FileUtil.h"

#include <TrussC.h>   // tc::Json

#include <psa/crypto.h>
#include <mbedtls/platform_util.h>   // mbedtls_platform_zeroize
#include "monocypher.h"
#include "monocypher-ed25519.h"
#include "pqc/pqc.h"

#include <atomic>
#include <cstring>
#include <mutex>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace std;
namespace fs = std::filesystem;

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
// A name (tenant_id, app_id): str16, and only when it is valid UTF-8.
bool putName(Bytes& out, const string& s) {
    const uint8_t* p = (const uint8_t*)s.data();
    return validUtf8(p, s.size()) && putStr16(out, p, s.size());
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
        if (!validUtf8(n.data(), n.size())) ok = false;
        return string(n.begin(), n.end());
    }
    bool done() const { return ok && pos == b.size(); }
};

// --- PSA helpers (callers hold g_psa) ---

Bytes hmacSha256Locked(const Bytes& key, const Bytes& msg) {
    // HMAC pads a short key with zeros, so an empty key is the same as Nh zero
    // bytes; PSA refuses zero-length keys, hence the substitution.
    Bytes k = key.empty() ? Bytes(Nh, 0) : key;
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

Bytes hkdfExpand(const Bytes& prk, const Bytes& info, size_t L) {
    if (L > 255 * Nh) return {};
    Bytes out, t;
    for (uint8_t i = 1; out.size() < L; i++) {
        Bytes block = t;
        put(block, info);
        block.push_back(i);
        wipe(t);
        t = hmacSha256(prk, block);
        wipe(block);
        if (t.empty()) { wipe(out); return {}; }
        put(out, t);
    }
    wipe(t);
    out.resize(L);
    return out;
}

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
    Bytes b = str("anchorbolt/e2e/v1/");
    put(b, n);
    return b;
}

Bytes buildAad(const Meta& m, const Bytes& kid) {
    if (!kindName(m.kind)) return {};
    Bytes a;
    putU8(a, kVersion);
    if (!putName(a, m.tenantId) || !putName(a, m.appId)) return {};
    putU8(a, (uint8_t)m.kind);
    putBE(a, m.seq, 8);
    putBE(a, (uint64_t)m.timeMs, 8);
    if (!putStr16(a, kid)) return {};
    return a;
}

static bool encodeEnvelopeBody(const Envelope& e, Bytes& out) {
    putU8(out, e.ver);
    putBE(out, e.kem, 2);
    putBE(out, e.kdf, 2);
    putBE(out, e.aead, 2);
    putBE(out, e.sigId, 2);
    if (!putStr16(out, e.keyId)) return false;
    put(out, e.enc.data(), e.enc.size());
    if (e.ct.size() > 0xffffffffULL) return false;
    putBE(out, e.ct.size(), 4);
    put(out, e.ct);
    return putStr16(out, e.venueKeyId);
}

Bytes encodeEnvelope(const Envelope& e) {
    Bytes out;
    if (!encodeEnvelopeBody(e, out)) return {};
    put(out, e.sig.data(), e.sig.size());
    return out;
}

optional<Envelope> decodeEnvelope(const Bytes& b) {
    Reader r(b);
    Envelope e;
    e.ver = (uint8_t)r.be(1);
    e.kem = (uint16_t)r.be(2);
    e.kdf = (uint16_t)r.be(2);
    e.aead = (uint16_t)r.be(2);
    e.sigId = (uint16_t)r.be(2);
    e.keyId = r.str16();
    r.raw(e.enc.data(), e.enc.size());
    size_t ctLen = (size_t)r.be(4);
    e.ct = r.bytes(ctLen);
    e.venueKeyId = r.str16();
    r.raw(e.sig.data(), e.sig.size());
    if (!r.done()) return nullopt;
    return e;
}

Bytes envelopeSigInput(const Bytes& aad, const Envelope& e) {
    Bytes m = str("anchorbolt/e2e/v1/envelope-sig");
    putBE(m, aad.size(), 4);
    put(m, aad);
    if (!encodeEnvelopeBody(e, m)) return {};
    return m;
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

// --- the two exported tenant secrets ---

static const char kDecryptKeyTag[] = "anchorbolt/tenant-decrypt-key/v1";
static const char kSigningKeyTag[] = "anchorbolt/tenant-signing-key/v1";

// tag | str16 tenant_id | u16 suite: what each form starts with.
static bool secretHead(const char* tag, const string& tenantId, uint16_t suite, Bytes& out) {
    put(out, tag);
    if (!putName(out, tenantId)) return false;
    putBE(out, suite, 2);
    return true;
}

Bytes exportTenantSecret(const TenantSecret& s) {
    Bytes out;
    out.reserve(256 + s.pub.tenantId.size());   // no reallocation leaves a copy behind
    if (!secretHead(kDecryptKeyTag, s.pub.tenantId, kKemMlkem768X25519, out)) return {};
    put(out, s.kemSeed.data(), 32);
    return out;
}

optional<TenantSecret> importTenantSecret(const Bytes& b, const TenantPublic& pinned) {
    Bytes head;
    if (!sigPublicValid(pinned.sig) ||
        !secretHead(kDecryptKeyTag, pinned.tenantId, kKemMlkem768X25519, head) ||
        b.size() != head.size() + 32 || !equal(head.begin(), head.end(), b.begin()))
        return nullopt;
    TenantSecret s;
    s.pub = pinned;
    memcpy(s.kemSeed.data(), b.data() + head.size(), 32);
    auto kp = kemFromSeed(s.kemSeed);
    if (!kp || kp->pk != pinned.kem) return nullopt;
    return s;
}

Bytes exportTenantSigningKey(const TenantSigningKey& k) {
    Bytes out;
    out.reserve(256 + k.tenantId.size());
    if (!secretHead(kSigningKeyTag, k.tenantId, kSigMldsa44Ed25519, out)) return {};
    put(out, k.key.mldsaSeed.data(), 32);
    put(out, k.key.edSeed.data(), 32);
    return out;
}

optional<TenantSigningKey> importTenantSigningKey(const Bytes& b, const TenantPublic& pinned) {
    Bytes head;
    if (!secretHead(kSigningKeyTag, pinned.tenantId, kSigMldsa44Ed25519, head) ||
        b.size() != head.size() + 64 || !equal(head.begin(), head.end(), b.begin()))
        return nullopt;
    Secret32 m, ed;
    memcpy(m.data(), b.data() + head.size(), 32);
    memcpy(ed.data(), b.data() + head.size() + 32, 32);
    auto kp = sigFromSeeds(m, ed);
    if (!kp || kp->pk != pinned.sig) return nullopt;
    return TenantSigningKey{pinned.tenantId, *kp};
}

VenuePublic venuePublic(const VenueKey& v) { return VenuePublic{v.kem.pk, v.sig.pk}; }

Bytes venueKeyId(const VenuePublic& v) {
    Bytes m = str("anchorbolt/venue-key/v1");
    putKeys(m, v.kem, v.sig);
    Key32 h{};
    if (!sha256(m.data(), m.size(), h)) return {};
    return Bytes(h.begin(), h.begin() + kKeyIdLen);
}

optional<VenueKey> venueKeyGenerate() {
    auto kem = kemGenerate();
    auto sig = sigGenerate();
    if (!kem || !sig) return nullopt;
    return VenueKey{*kem, *sig};
}

// Wipe every string value of a parsed JSON tree in place.
static void wipeStrings(tc::Json& j) {
    if (j.is_string()) {
        auto& s = j.get_ref<string&>();
        wipe(s.data(), s.size());
    } else if (j.is_structured()) {
        for (auto& child : j) wipeStrings(child);
    }
}

fs::path venueKeyPath() { return datadir::stateBase() / "venue-key.json"; }

optional<VenueKey> loadOrCreateVenueKey(const fs::path& file, string* err) {
    auto fail = [&](const string& m) -> optional<VenueKey> {
        if (err) *err = m;
        return nullopt;
    };
    error_code ec;
    if (!fs::exists(file, ec)) {
        if (ec) return fail("cannot check " + file.string() + ": " + ec.message());
        auto v = venueKeyGenerate();
        if (!v) return fail("no venue key made: the crypto library did not initialise "
                            "(no OS random source?)");
        const string kemId = to_string(kKemMlkem768X25519), sigId = to_string(kSigMldsa44Ed25519);
        string body;
        body.reserve(8192);   // no reallocation leaves a copy of the secrets behind
        auto secret = [&](const Secret32& k) {
            string b = base64url(k.data(), 32);
            body += b;
            wipe(&b[0], b.size());
        };
        body += "{\"v\":1,\"kem\":{\"id\":" + kemId + ",\"seed\":\"";
        secret(v->kem.seed);
        body += "\",\"pk\":\"" + base64url(v->kem.pk.data(), v->kem.pk.size()) +
                "\"},\"sig\":{\"id\":" + sigId + ",\"mldsaSeed\":\"";
        secret(v->sig.mldsaSeed);
        body += "\",\"ed25519Seed\":\"";
        secret(v->sig.edSeed);
        body += "\",\"pk\":\"" + base64url(v->sig.pk.data(), v->sig.pk.size()) + "\"}}\n";
        auto made = fileutil::createOwnerOnly(file, body);
        wipe(&body[0], body.size());
        if (made == fileutil::Create::Failed)
            return fail("cannot write the venue key to " + file.string() +
#ifdef _WIN32
                        " (is the directory writable?)");
#else
                        " (is the directory writable, on a filesystem with hard links?)");
#endif
        if (made == fileutil::Create::Created) {
            fileutil::removeStaleTemps(file);
            return v;
        }
        // Another process was faster: drop this key and load that one.
    }
    // A run that died while creating the key has left its own in a temp file.
    fileutil::removeStaleTemps(file);
#ifndef _WIN32
    struct stat st{};
    if (::stat(file.c_str(), &st) != 0) return fail("cannot read " + file.string());
    if (st.st_uid != ::geteuid())
        return fail("venue key " + file.string() + " belongs to another user; run anchorbolt as "
                    "its owner, or remove the file to make a new key (then pair again)");
    if (st.st_mode & 077) {
        char mode[8];
        snprintf(mode, sizeof mode, "%03o", (unsigned)(st.st_mode & 0777));
        return fail("venue key " + file.string() + " can be read by other users (mode " + mode +
                    "); run: chmod 600 '" + file.string() + "'");
    }
#endif
    const string bad = "venue key " + file.string() +
                       " is damaged; remove it to make a new key (then pair this venue again)";
    // Every copy of the text that this function makes is wiped: the file is
    // read into one string of its size, and the parsed strings are wiped in
    // place. What cannot be reached is the JSON parser's own token buffer,
    // which it frees without wiping.
    string body;
    const auto got = fileutil::readSecretFile(file, 65536, body);
    if (got != fileutil::ReadResult::Ok) {
        if (!body.empty()) wipe(&body[0], body.size());
        return fail(got == fileutil::ReadResult::TooLarge ? bad : "cannot read " + file.string());
    }
    VenueKey v;
    bool ok = false;
    tc::Json j;
    try {
        j = tc::Json::parse(body);
        auto field = [&](const char* group, const char* name, uint8_t* out, size_t len) {
            if (!j.contains(group) || !j[group].is_object() || !j[group].contains(name) ||
                !j[group][name].is_string())
                return false;
            auto d = base64urlDecode(j[group][name].get_ref<const string&>());
            bool good = d && d->size() == len;
            if (good) memcpy(out, d->data(), len);
            if (d) wipe(*d);
            return good;
        };
        auto suite = [&](const char* group, uint16_t id) {
            return j.contains(group) && j[group].is_object() && j[group].value("id", 0) == id;
        };
        KemPublic kpk{};
        SigPublic spk{};
        Secret32 kemSeed, mldsaSeed, edSeed;
        if (j.value("v", 0) == 1 && suite("kem", kKemMlkem768X25519) &&
            suite("sig", kSigMldsa44Ed25519) && field("kem", "seed", kemSeed.data(), 32) &&
            field("kem", "pk", kpk.data(), kpk.size()) &&
            field("sig", "mldsaSeed", mldsaSeed.data(), 32) &&
            field("sig", "ed25519Seed", edSeed.data(), 32) &&
            field("sig", "pk", spk.data(), spk.size())) {
            auto kem = kemFromSeed(kemSeed);
            auto sig = sigFromSeeds(mldsaSeed, edSeed);
            if (kem && sig && kem->pk == kpk && sig->pk == spk) {
                v.kem = *kem;
                v.sig = *sig;
                ok = true;
            }
        }
    } catch (...) {
        ok = false;
    }
    wipeStrings(j);
    wipe(body.data(), body.size());
    if (!ok) return fail(bad);
    return v;
}

const char* exportLabel(Export e) {
    switch (e) {
    case Export::ChunkKey: return "chunk-key";
    case Export::LiveKey: return "live-key";
    case Export::None: break;
    }
    return "";
}

static bool doExport(const hpke::Context& ctx, Export exp, Secret32* out) {
    if (exp == Export::None) return true;
    if (!out) return false;
    Bytes k = ctx.exportSecret(str(exportLabel(exp)), 32);
    if (k.size() != 32) return false;
    memcpy(out->data(), k.data(), 32);
    wipe(k);
    return true;
}

optional<Bytes> seal(const Meta& m, const TenantPublic& to, const VenueKey& from, const Bytes& pt,
                     Export exp, Secret32* exported) {
    Envelope e;
    e.keyId = keyId(to);
    e.venueKeyId = venueKeyId(venuePublic(from));
    if (e.keyId.size() != kKeyIdLen || e.venueKeyId.size() != kKeyIdLen) return nullopt;
    Bytes aad = buildAad(m, e.keyId);
    Bytes info = infoFor(m.kind);
    if (aad.empty() || info.empty()) return nullopt;
    hpke::Context ctx;
    if (!hpke::setupBaseS(to.kem, info, e.enc, ctx)) return nullopt;
    auto ct = ctx.seal(aad, pt);
    if (!ct) return nullopt;
    e.ct = std::move(*ct);
    if (!doExport(ctx, exp, exported)) return nullopt;
    Bytes sigIn = envelopeSigInput(aad, e);
    if (sigIn.empty() || !sigSign(from.sig, sigIn, e.sig)) return nullopt;
    Bytes out = encodeEnvelope(e);
    if (out.empty()) return nullopt;
    return out;
}

// Certificate binding + decode + suite + signature. Fills e and aad.
static bool verifyInto(const Meta& m, const Bytes& envelope, const VerifiedVenue& cert,
                       Envelope& e, Bytes& aad) {
    // The certificate must speak for exactly this tenant and app.
    if (m.tenantId != cert.tenantId() || m.appId != cert.appId()) return false;
    const VenuePublic& from = cert.venue();
    Bytes vkid = venueKeyId(from);
    if (vkid.size() != kKeyIdLen) return false;
    auto d = decodeEnvelope(envelope);
    if (!d) return false;
    e = std::move(*d);
    // The one suite of the pinned keys, whatever the message says.
    if (e.ver != kVersion || e.kem != kKemMlkem768X25519 || e.kdf != kKdfHkdfSha256 ||
        e.aead != kAeadAes256Gcm || e.sigId != kSigMldsa44Ed25519 || e.keyId.size() != kKeyIdLen ||
        e.venueKeyId.size() != kKeyIdLen || e.ct.size() < Nt)
        return false;
    if (!ctEqual(e.venueKeyId, vkid)) return false;
    aad = buildAad(m, e.keyId);
    if (aad.empty()) return false;
    Bytes sigIn = envelopeSigInput(aad, e);
    return !sigIn.empty() && sigVerify(from.sig, sigIn, e.sig);
}

bool verifyEnvelope(const Meta& m, const Bytes& envelope, const VerifiedVenue& from) {
    Envelope e;
    Bytes aad;
    return verifyInto(m, envelope, from, e, aad);
}

optional<Bytes> open(const Meta& m, const Bytes& envelope, const TenantSecret& tenant,
                     const VerifiedVenue& from, Export exp, Secret32* exported) {
    Bytes kid = keyId(tenant.pub);
    // The certificate must come from this tenant key.
    if (kid.size() != kKeyIdLen || !ctEqual(from.tenantKeyId(), kid)) return nullopt;
    Envelope e;
    Bytes aad;
    if (!verifyInto(m, envelope, from, e, aad)) return nullopt;
    if (!ctEqual(e.keyId, kid)) return nullopt;
    Bytes info = infoFor(m.kind);
    if (info.empty()) return nullopt;
    hpke::Context ctx;
    if (!hpke::setupBaseR(e.enc, tenant.kemSeed, info, ctx)) return nullopt;
    auto pt = ctx.open(aad, e.ct);
    if (!pt) return nullopt;
    if (!doExport(ctx, exp, exported)) { wipe(*pt); return nullopt; }
    return pt;
}

// ---------------------------------------------------------------------------
// records

Bytes recordAad(Kind kind, uint64_t counter, const Bytes& header) {
    Bytes a;
    putU8(a, kVersion);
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
// live setup

optional<Bytes> liveSetupSeal(const Meta& m, const TenantPublic& to, const VenueKey& from,
                              const Bytes& browserNonce, Secret32& liveKey) {
    if (m.kind != Kind::Live || browserNonce.size() < kMinBrowserNonce ||
        browserNonce.size() > kMaxBrowserNonce)
        return nullopt;
    Bytes pt;
    putU8(pt, kVersion);
    putU8(pt, (uint8_t)browserNonce.size());
    put(pt, browserNonce);
    return seal(m, to, from, pt, Export::LiveKey, &liveKey);
}

optional<Secret32> liveSetupOpen(const Meta& m, const Bytes& envelope, const TenantSecret& tenant,
                                 const VerifiedVenue& from, const Bytes& browserNonce) {
    if (m.kind != Kind::Live) return nullopt;
    Secret32 key;
    auto pt = open(m, envelope, tenant, from, Export::LiveKey, &key);
    if (!pt) return nullopt;
    bool ok = pt->size() >= 2 && (*pt)[0] == kVersion && (*pt)[1] == pt->size() - 2 &&
              ctEqual(Bytes(pt->begin() + 2, pt->end()), browserNonce);
    if (!ok) return nullopt;
    return key;
}

// ---------------------------------------------------------------------------
// venue certificate

static const char kCertTag[] = "anchorbolt/venue-cert/v1";
static const char kRotateTag[] = "anchorbolt/rotate/v1";

static bool encodeVenueCertBody(const VenueCert& c, Bytes& out) {
    putU8(out, c.ver);
    putBE(out, c.sigId, 2);
    if (!putName(out, c.tenantId) || !putName(out, c.appId)) return false;
    putBE(out, c.generation, 8);
    putKeys(out, c.venue.kem, c.venue.sig);
    return true;
}

Bytes encodeVenueCert(const VenueCert& c) {
    Bytes out;
    if (!encodeVenueCertBody(c, out)) return {};
    put(out, c.sig.data(), c.sig.size());
    return out;
}

optional<VenueCert> decodeVenueCert(const Bytes& b) {
    Reader r(b);
    VenueCert c;
    c.ver = (uint8_t)r.be(1);
    c.sigId = (uint16_t)r.be(2);
    c.tenantId = r.name();
    c.appId = r.name();
    c.generation = r.be(8);
    bool suites = readKeys(r, c.venue.kem, c.venue.sig);
    r.raw(c.sig.data(), c.sig.size());
    if (!r.done() || !suites) return nullopt;
    return c;
}

Bytes venueCertSigInput(const VenueCert& c) {
    Bytes m = str(kCertTag);
    if (!encodeVenueCertBody(c, m)) return {};
    return m;
}

// What a certificate or rotation statement is signed over, from the bytes that
// arrived: the tag and everything before the signature.
static Bytes receivedSigInput(const char* tag, const Bytes& b) {
    Bytes m = str(tag);
    put(m, b.data(), b.size() - kSignatureLen);   // the decoder has checked the length
    return m;
}

Bytes signVenueCert(VenueCert c, const TenantSigningKey& key) {
    if (c.generation == 0 || c.tenantId != key.tenantId) return {};
    Bytes in = venueCertSigInput(c);
    if (in.empty() || !sigSign(key.key, in, c.sig)) return {};
    return encodeVenueCert(c);
}

RememberedCert RememberedCert::none() {
    RememberedCert r;
    r.none_ = true;
    return r;
}

RememberedCert RememberedCert::of(uint64_t generation, const Bytes& venueKeyId) {
    RememberedCert r;
    r.generation_ = generation;
    r.venueKeyId_ = venueKeyId;
    return r;
}

bool RememberedCert::allows(uint64_t generation, const Bytes& venueKeyId) const {
    if (generation == 0) return false;
    if (none_) return true;
    // An uninitialised or damaged memory allows nothing.
    if (generation_ == 0 || venueKeyId_.size() != kKeyIdLen) return false;
    return generation > generation_ ||
           (generation == generation_ && ctEqual(venueKeyId, venueKeyId_));
}

optional<VerifiedVenue> verifyVenueCert(const Bytes& cert, const TenantPublic& tenant,
                                        const string& expectedAppId,
                                        const RememberedCert& remembered) {
    auto c = decodeVenueCert(cert);
    if (!c || c->ver != kVersion || c->sigId != kSigMldsa44Ed25519 ||
        c->tenantId != tenant.tenantId || c->appId != expectedAppId)
        return nullopt;
    Bytes kid = keyId(tenant), vkid = venueKeyId(c->venue);
    if (kid.size() != kKeyIdLen || vkid.size() != kKeyIdLen) return nullopt;
    if (!remembered.allows(c->generation, vkid)) return nullopt;
    if (!sigVerify(tenant.sig, receivedSigInput(kCertTag, cert), c->sig)) return nullopt;
    if (!kemPublicValid(c->venue.kem) || !sigPublicValid(c->venue.sig)) return nullopt;
    VerifiedVenue v;
    v.tenantId_ = c->tenantId;
    v.appId_ = c->appId;
    v.generation_ = c->generation;
    v.venue_ = c->venue;
    v.venueKeyId_ = vkid;
    v.tenantKeyId_ = kid;
    return v;
}

// ---------------------------------------------------------------------------
// rotation statement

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

Bytes signRotation(Rotation r, const TenantPublic& from, const TenantSigningKey& key) {
    // Every holder refuses generation 0, so it is never signed.
    if (r.generation == 0 || r.tenantId != from.tenantId || from.tenantId != key.tenantId || from.sig != key.key.pk)
        return {};
    if (r.newKem == from.kem && r.newSig == from.sig) return {};   // replaces nothing
    auto h = tenantKeyHash(from);
    if (!h) return {};
    r.fromHash = *h;
    Bytes in = rotationSigInput(r);
    if (in.empty() || !sigSign(key.key, in, r.sig)) return {};
    return encodeRotation(r);
}

optional<Rotation> verifyRotation(const Bytes& stmt, const TenantPublic& current,
                                  uint64_t currentGeneration) {
    auto r = decodeRotation(stmt);
    if (!r || r->ver != kVersion || r->sigId != kSigMldsa44Ed25519 ||
        r->tenantId != current.tenantId || r->generation <= currentGeneration)
        return nullopt;
    // It must rotate from exactly the key held now, not from an earlier one
    // with the same signing key.
    auto h = tenantKeyHash(current);
    if (!h || !ctEqual(r->fromHash.data(), h->data(), h->size())) return nullopt;
    if (!sigVerify(current.sig, receivedSigInput(kRotateTag, stmt), r->sig)) return nullopt;
    if (!kemPublicValid(r->newKem) || !sigPublicValid(r->newSig)) return nullopt;
    return r;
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
