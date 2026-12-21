#include "E2E.h"
#include "DataDir.h"
#include "FileUtil.h"

#include <TrussC.h>   // tc::Json

#include <psa/crypto.h>
#include <mbedtls/platform_util.h>   // mbedtls_platform_zeroize
#include "monocypher.h"
#include "monocypher-ed25519.h"

#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>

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
bool putStr16(Bytes& out, const string& s) {
    return putStr16(out, (const uint8_t*)s.data(), s.size());
}
bool putStr16(Bytes& out, const Bytes& b) { return putStr16(out, b.data(), b.size()); }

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

Bytes kemSuite() {
    Bytes s = str("KEM");
    putBE(s, kKemX25519Sha256, 2);
    return s;
}
Bytes hpkeSuite(uint16_t aead) {
    Bytes s = str("HPKE");
    putBE(s, kKemX25519Sha256, 2);
    putBE(s, kKdfHkdfSha256, 2);
    putBE(s, aead, 2);
    return s;
}
bool validAead(uint16_t aead) { return aead == kAeadAes128Gcm || aead == kAeadAes256Gcm; }
size_t keyLen(uint16_t aead) { return aead == kAeadAes128Gcm ? 16 : 32; }

// X25519 with the all-zero check of RFC 9180 7.1.4: Monocypher returns the
// zero output of a low-order public key instead of failing.
bool dh(const Secret32& sk, const Key32& pk, Bytes& out) {
    out.assign(32, 0);
    crypto_x25519(out.data(), sk.data(), pk.data());
    uint8_t acc = 0;
    for (uint8_t b : out) acc |= b;
    if (acc == 0) { out.clear(); return false; }
    return true;
}

Bytes extractAndExpand(const Bytes& dhv, const Bytes& kemContext) {
    Bytes suite = kemSuite();
    Bytes prk = labeledExtract(suite, {}, "eae_prk", dhv);
    if (prk.empty()) return {};
    Bytes ss = labeledExpand(suite, prk, "shared_secret", kemContext, Nh);
    wipe(prk);
    return ss;
}

bool keySchedule(uint16_t aead, const Bytes& sharedSecret, const Bytes& info, hpke::Context& ctx) {
    const uint8_t modeBase = 0x00;
    Bytes suite = hpkeSuite(aead);
    Bytes pskIdHash = labeledExtract(suite, {}, "psk_id_hash", {});
    Bytes infoHash = labeledExtract(suite, {}, "info_hash", info);
    if (pskIdHash.empty() || infoHash.empty()) return false;
    Bytes ksc{modeBase};
    put(ksc, pskIdHash);
    put(ksc, infoHash);
    Bytes secret = labeledExtract(suite, sharedSecret, "secret", {});
    if (secret.empty()) return false;
    ctx.aead = aead;
    ctx.key = labeledExpand(suite, secret, "key", ksc, keyLen(aead));
    ctx.baseNonce = labeledExpand(suite, secret, "base_nonce", ksc, Nn);
    ctx.exporterSecret = labeledExpand(suite, secret, "exp", ksc, Nh);
    ctx.seq = 0;
    wipe(secret);
    return ctx.key.size() == keyLen(aead) && ctx.baseNonce.size() == Nn &&
           ctx.exporterSecret.size() == Nh;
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

X25519Pair x25519FromSecret(const Secret32& sk) {
    X25519Pair kp;
    kp.sk = sk;
    crypto_x25519_public_key(kp.pk.data(), kp.sk.data());
    return kp;
}

optional<X25519Pair> x25519Generate() {
    Secret32 sk;
    if (!randomBytes(sk.data(), 32)) return nullopt;
    return x25519FromSecret(sk);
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

optional<Ed25519Pair> ed25519Generate() {
    Secret32 seed;
    if (!randomBytes(seed.data(), 32)) return nullopt;
    return ed25519FromSeed(seed);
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

bool ed25519Verify(const Key32& pk, const uint8_t* msg, size_t len, const Sig64& sig) {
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
    // RFC 9180 5.2: the sequence number must not wrap.
    if (seq == UINT64_MAX || baseNonce.size() != Nn) return nullopt;
    uint8_t nonce[Nn];
    computeNonce(baseNonce, seq, nonce);
    Bytes ct;
    if (!aesGcm(true, key, nonce, aad, pt, ct)) return nullopt;
    seq++;
    return ct;
}

optional<Bytes> Context::open(const Bytes& aad, const Bytes& ct) {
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
    return labeledExpand(hpkeSuite(aead), exporterSecret, "sec", exporterContext, len);
}

bool setupBaseS(uint16_t aead, const Key32& pkR, const Bytes& info, Key32& enc, Context& ctx,
                const Secret32* skE) {
    if (!validAead(aead) || !init()) return false;
    X25519Pair e;
    if (skE) {
        e = x25519FromSecret(*skE);
    } else {
        auto g = x25519Generate();
        if (!g) return false;
        e = *g;
    }
    Bytes d;
    if (!dh(e.sk, pkR, d)) return false;
    enc = e.pk;
    Bytes kemCtx;
    put(kemCtx, enc.data(), 32);
    put(kemCtx, pkR.data(), 32);
    Bytes ss = extractAndExpand(d, kemCtx);
    wipe(d);
    if (ss.empty()) return false;
    bool ok = keySchedule(aead, ss, info, ctx);
    wipe(ss);
    return ok;
}

bool setupBaseR(uint16_t aead, const Key32& enc, const X25519Pair& r, const Bytes& info,
                Context& ctx) {
    if (!validAead(aead) || !init()) return false;
    Bytes d;
    if (!dh(r.sk, enc, d)) return false;
    Bytes kemCtx;
    put(kemCtx, enc.data(), 32);
    put(kemCtx, r.pk.data(), 32);
    Bytes ss = extractAndExpand(d, kemCtx);
    wipe(d);
    if (ss.empty()) return false;
    bool ok = keySchedule(aead, ss, info, ctx);
    wipe(ss);
    return ok;
}

X25519Pair deriveKeyPair(const Bytes& ikm) {
    Bytes suite = kemSuite();
    Bytes prk = labeledExtract(suite, {}, "dkp_prk", ikm);
    Bytes sk = labeledExpand(suite, prk, "sk", {}, 32);
    wipe(prk);
    Secret32 s;
    if (sk.size() == 32) memcpy(s.data(), sk.data(), 32);
    wipe(sk);
    return x25519FromSecret(s);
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
    case Kind::MemberKey: return "member-key";
    }
    return nullptr;
}

optional<Kind> kindFromByte(uint8_t b) {
    if (b < 1 || b > 9) return nullopt;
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
    if (!putStr16(a, m.tenantId) || !putStr16(a, m.appId)) return {};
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
    if (!putStr16(out, e.keyId)) return false;
    put(out, e.enc.data(), 32);
    if (e.ct.size() > 0xffffffffULL) return false;
    putBE(out, e.ct.size(), 4);
    put(out, e.ct);
    return putStr16(out, e.venueKeyId);
}

Bytes encodeEnvelope(const Envelope& e) {
    Bytes out;
    if (!encodeEnvelopeBody(e, out)) return {};
    put(out, e.sig.data(), 64);
    return out;
}

optional<Envelope> decodeEnvelope(const Bytes& b) {
    Reader r(b);
    Envelope e;
    e.ver = (uint8_t)r.be(1);
    e.kem = (uint16_t)r.be(2);
    e.kdf = (uint16_t)r.be(2);
    e.aead = (uint16_t)r.be(2);
    e.keyId = r.str16();
    r.raw(e.enc.data(), 32);
    size_t ctLen = (size_t)r.be(4);
    e.ct = r.bytes(ctLen);
    e.venueKeyId = r.str16();
    r.raw(e.sig.data(), 64);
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
    if (!putStr16(m, t.tenantId)) return nullopt;
    put(m, t.x25519.data(), 32);
    put(m, t.ed25519.data(), 32);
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
    if (!init()) return false;
    string norm;
    for (char c : code) {
        if (c == '-' || c == ' ') continue;
        norm += (char)toupper((unsigned char)c);
    }
    string want = pairingCode(t);
    return !want.empty() && norm.size() == want.size() &&
           ctEqual((const uint8_t*)norm.data(), (const uint8_t*)want.data(), want.size());
}

VenuePublic venuePublic(const VenueKey& v) { return VenuePublic{v.x.pk, v.ed.pk}; }

Bytes venueKeyId(const VenuePublic& v) {
    Bytes m = str("anchorbolt/venue-key/v1");
    put(m, v.x25519.data(), 32);
    put(m, v.ed25519.data(), 32);
    Key32 h{};
    if (!sha256(m.data(), m.size(), h)) return {};
    return Bytes(h.begin(), h.begin() + kKeyIdLen);
}

optional<VenueKey> venueKeyGenerate() {
    auto x = x25519Generate();
    auto ed = ed25519Generate();
    if (!x || !ed) return nullopt;
    return VenueKey{*x, *ed};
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
        string body = string("{\"v\":1,\"x25519\":{\"sk\":\"") + base64url(v->x.sk.data(), 32) +
                      "\",\"pk\":\"" + base64url(v->x.pk.data(), 32) +
                      "\"},\"ed25519\":{\"seed\":\"" + base64url(v->ed.seed.data(), 32) +
                      "\",\"pk\":\"" + base64url(v->ed.pk.data(), 32) + "\"}}\n";
        bool ok = fileutil::writeOwnerOnly(file, body);
        wipe(&body[0], body.size());
        if (!ok) return fail("cannot write the venue key to " + file.string() +
                             " (is the directory writable?)");
        return v;
    }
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
    string body;
    {
        ifstream in(file, ios::binary);
        if (!in) return fail("cannot read " + file.string());
        ostringstream ss;
        ss << in.rdbuf();
        body = ss.str();
    }
    const string bad = "venue key " + file.string() +
                       " is damaged; remove it to make a new key (then pair this venue again)";
    VenueKey v;
    bool ok = false;
    try {
        tc::Json j = tc::Json::parse(body);
        auto field = [&](const char* group, const char* name, uint8_t* out) {
            if (!j.contains(group) || !j[group].is_object() || !j[group].contains(name) ||
                !j[group][name].is_string())
                return false;
            string s = j[group][name].get<string>();
            auto d = base64urlDecode(s);
            wipe(&s[0], s.size());
            if (!d || d->size() != 32) return false;
            memcpy(out, d->data(), 32);
            wipe(*d);
            return true;
        };
        Key32 xpk{}, edpk{};
        Secret32 xsk, seed;
        if (j.value("v", 0) == 1 && field("x25519", "sk", xsk.data()) &&
            field("x25519", "pk", xpk.data()) && field("ed25519", "seed", seed.data()) &&
            field("ed25519", "pk", edpk.data())) {
            v.x = x25519FromSecret(xsk);
            v.ed = ed25519FromSeed(seed);
            ok = ctEqual(v.x.pk.data(), xpk.data(), 32) && ctEqual(v.ed.pk.data(), edpk.data(), 32);
        }
    } catch (...) {
        ok = false;
    }
    wipe(&body[0], body.size());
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
    if (!hpke::setupBaseS(e.aead, to.x25519, info, e.enc, ctx)) return nullopt;
    auto ct = ctx.seal(aad, pt);
    if (!ct) return nullopt;
    e.ct = std::move(*ct);
    if (!doExport(ctx, exp, exported)) return nullopt;
    Bytes sigIn = envelopeSigInput(aad, e);
    if (sigIn.empty()) return nullopt;
    e.sig = ed25519Sign(from.ed.seed, sigIn.data(), sigIn.size());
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
    if (e.ver != kVersion || e.kem != kKemX25519Sha256 || e.kdf != kKdfHkdfSha256 ||
        e.aead != kAeadAes256Gcm || e.keyId.size() != kKeyIdLen ||
        e.venueKeyId.size() != kKeyIdLen || e.ct.size() < Nt)
        return false;
    if (!ctEqual(e.venueKeyId, vkid)) return false;
    aad = buildAad(m, e.keyId);
    if (aad.empty()) return false;
    Bytes sigIn = envelopeSigInput(aad, e);
    return !sigIn.empty() && ed25519Verify(from.ed25519, sigIn.data(), sigIn.size(), e.sig);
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
    X25519Pair r;
    r.sk = tenant.x25519Sk;
    r.pk = tenant.pub.x25519;
    hpke::Context ctx;
    if (!hpke::setupBaseR(e.aead, e.enc, r, info, ctx)) return nullopt;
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
    if (next_ == UINT64_MAX) return nullopt;
    auto c = recordSeal(key_, kind_, next_, header, pt);
    if (!c) return nullopt;
    ct = std::move(*c);
    return next_++;
}

optional<Bytes> RecordOpener::open(uint64_t counter, const Bytes& header, const Bytes& ct) {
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

static bool encodeVenueCertBody(const VenueCert& c, Bytes& out) {
    putU8(out, c.ver);
    if (!putStr16(out, c.tenantId) || !putStr16(out, c.appId)) return false;
    put(out, c.venue.x25519.data(), 32);
    put(out, c.venue.ed25519.data(), 32);
    return true;
}

Bytes encodeVenueCert(const VenueCert& c) {
    Bytes out;
    if (!encodeVenueCertBody(c, out)) return {};
    put(out, c.sig.data(), 64);
    return out;
}

optional<VenueCert> decodeVenueCert(const Bytes& b) {
    Reader r(b);
    VenueCert c;
    c.ver = (uint8_t)r.be(1);
    Bytes t = r.str16(), v = r.str16();
    r.raw(c.venue.x25519.data(), 32);
    r.raw(c.venue.ed25519.data(), 32);
    r.raw(c.sig.data(), 64);
    if (!r.done()) return nullopt;
    c.tenantId.assign(t.begin(), t.end());
    c.appId.assign(v.begin(), v.end());
    return c;
}

Bytes venueCertSigInput(const VenueCert& c) {
    Bytes m = str("anchorbolt/venue-cert/v1");
    if (!encodeVenueCertBody(c, m)) return {};
    return m;
}

Bytes signVenueCert(VenueCert c, const Secret32& tenantEdSeed) {
    Bytes in = venueCertSigInput(c);
    if (in.empty()) return {};
    c.sig = ed25519Sign(tenantEdSeed, in.data(), in.size());
    return encodeVenueCert(c);
}

optional<VerifiedVenue> verifyVenueCert(const Bytes& cert, const TenantPublic& tenant) {
    auto c = decodeVenueCert(cert);
    if (!c || c->ver != kVersion || c->tenantId != tenant.tenantId) return nullopt;
    Bytes kid = keyId(tenant);
    if (kid.size() != kKeyIdLen) return nullopt;
    Bytes in = venueCertSigInput(*c);
    if (in.empty() || !ed25519Verify(tenant.ed25519, in.data(), in.size(), c->sig)) return nullopt;
    VerifiedVenue v;
    v.tenantId_ = c->tenantId;
    v.appId_ = c->appId;
    v.venue_ = c->venue;
    v.tenantKeyId_ = kid;
    return v;
}

// ---------------------------------------------------------------------------
// rotation statement

static bool encodeRotationBody(const Rotation& r, Bytes& out) {
    putU8(out, r.ver);
    if (!putStr16(out, r.tenantId)) return false;
    putBE(out, r.generation, 8);
    put(out, r.newX25519.data(), 32);
    put(out, r.newEd25519.data(), 32);
    putBE(out, (uint64_t)r.timeMs, 8);
    return true;
}

Bytes encodeRotation(const Rotation& r) {
    Bytes out;
    if (!encodeRotationBody(r, out)) return {};
    put(out, r.sig.data(), 64);
    return out;
}

optional<Rotation> decodeRotation(const Bytes& b) {
    Reader rd(b);
    Rotation r;
    r.ver = (uint8_t)rd.be(1);
    Bytes t = rd.str16();
    r.generation = rd.be(8);
    rd.raw(r.newX25519.data(), 32);
    rd.raw(r.newEd25519.data(), 32);
    r.timeMs = (int64_t)rd.be(8);
    rd.raw(r.sig.data(), 64);
    if (!rd.done()) return nullopt;
    r.tenantId.assign(t.begin(), t.end());
    return r;
}

Bytes rotationSigInput(const Rotation& r) {
    Bytes m = str("anchorbolt/rotate/v1");
    if (!encodeRotationBody(r, m)) return {};
    return m;
}

Bytes signRotation(Rotation r, const Secret32& currentEdSeed) {
    Bytes in = rotationSigInput(r);
    if (in.empty()) return {};
    r.sig = ed25519Sign(currentEdSeed, in.data(), in.size());
    return encodeRotation(r);
}

optional<Rotation> verifyRotation(const Bytes& stmt, const TenantPublic& current,
                                  uint64_t currentGeneration) {
    auto r = decodeRotation(stmt);
    if (!r || r->ver != kVersion || r->tenantId != current.tenantId ||
        r->generation <= currentGeneration)
        return nullopt;
    Bytes in = rotationSigInput(*r);
    if (in.empty() || !ed25519Verify(current.ed25519, in.data(), in.size(), r->sig))
        return nullopt;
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
