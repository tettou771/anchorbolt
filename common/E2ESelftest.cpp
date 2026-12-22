// `anchorbolt e2e-selftest` (not in the help): known-answer and negative
// tests of the E2E core, and the C++ half of scripts/dev/e2e-smoke.sh.
//
//   anchorbolt e2e-selftest [--vectors <file.json>]... [--bench]
//   anchorbolt e2e-selftest make-vectors <e2e-vectors.json>
//   anchorbolt e2e-selftest venue-key <file>
//   anchorbolt e2e-selftest cross-seal <tenant.json> <out.json> <state.json>
//   anchorbolt e2e-selftest cross-open <state.json> <tenant.json> <js-out.json>
//
// --vectors takes the files of scripts/dev/e2e/: HPKE vectors, kat.json (the
// parts: ML-KEM-768, ML-DSA-44, X-Wing, the RFC 10073 composite) and
// e2e-vectors.json (this suite as a whole, written by make-vectors). --bench
// times the operations instead of testing.
//
// venue-key loads or creates a venue key file and prints its id, for several
// processes to do at once.
//
// Exit 0 when every check passed, 1 otherwise, 2 on a usage error.

#include "E2E.h"
#include "FileUtil.h"
#include "pqc/pqc.h"

#include "monocypher-ed25519.h"

#include <TrussC.h>   // tc::Json

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <thread>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#endif

using namespace std;
using tc::Json;
namespace fs = std::filesystem;

namespace e2e {

struct RecordSealerTest {
    static void setNext(RecordSealer& s, uint64_t n) { s.next_ = n; }
};

namespace {

struct Results {
    int checks = 0;
    vector<string> failures;
    void check(bool ok, const string& what) {
        checks++;
        if (!ok) failures.push_back(what);
    }
    int report(const string& name) const {
        cout << name << ": " << (checks - (int)failures.size()) << "/" << checks
             << " checks passed" << endl;
        for (size_t i = 0; i < failures.size() && i < 40; i++)
            cout << "  FAIL " << failures[i] << endl;
        return failures.empty() ? 0 : 1;
    }
};

Bytes H(const string& h) { return fromHex(h).value_or(Bytes{}); }
Key32 K(const Bytes& b) {
    Key32 k{};
    if (b.size() == 32) memcpy(k.data(), b.data(), 32);
    return k;
}
Secret32 S(const Bytes& b) {
    Secret32 s;
    if (b.size() == 32) memcpy(s.data(), b.data(), 32);
    return s;
}
Bytes B(const string& s) { return Bytes(s.begin(), s.end()); }
Bytes B(const Secret32& k) { return Bytes(k.b.begin(), k.b.end()); }
bool eq(const Key32& a, const Key32& b) { return a == b; }
template <size_t N> Bytes B(const array<uint8_t, N>& a) { return Bytes(a.begin(), a.end()); }
// Into a fixed-size key or signature; false (and zeroed) on another length.
template <size_t N> bool fill(array<uint8_t, N>& a, const Bytes& b) {
    a.fill(0);
    if (b.size() != N) return false;
    copy(b.begin(), b.end(), a.begin());
    return true;
}

string b64(const Bytes& b) { return base64url(b); }
template <size_t N> string b64(const array<uint8_t, N>& a) { return base64url(a.data(), N); }
Bytes unb64(const Json& j) {
    if (!j.is_string()) return {};
    return base64urlDecode(j.get<string>()).value_or(Bytes{});
}

optional<Json> readJson(const string& path) {
    ifstream in(path, ios::binary);
    if (!in) return nullopt;
    try {
        return Json::parse(in);
    } catch (...) {
        return nullopt;
    }
}
bool writeJson(const string& path, const Json& j) {
    ofstream out(path, ios::binary | ios::trunc);
    out << j.dump(1) << "\n";
    return (bool)out;
}

Json metaJson(const Meta& m) {
    return Json{{"tenantId", m.tenantId}, {"appId", m.appId}, {"kind", (int)m.kind},
                {"seq", m.seq}, {"timeMs", m.timeMs}};
}
Meta metaFrom(const Json& j) {
    Meta m;
    m.tenantId = j.value("tenantId", "");
    m.appId = j.value("appId", "");
    m.kind = (Kind)j.value("kind", 0);
    m.seq = j.value("seq", (uint64_t)0);
    m.timeMs = j.value("timeMs", (int64_t)0);
    return m;
}

Bytes randomPayload(size_t n) {
    Bytes b(n);
    if (n) randomBytes(b.data(), n);
    return b;
}

// The X25519 inputs whose output is all zero for every private key: the
// low-order points and their non-canonical encodings (RFC 7748 / libsodium's
// list), with and without the ignored top bit.
vector<Key32> lowOrderPoints() {
    vector<string> hexes = {
        "0000000000000000000000000000000000000000000000000000000000000000",
        "0100000000000000000000000000000000000000000000000000000000000000",
        "e0eb7a7c3b41b8ae1656e3faf19fc46ada098deb9c32b1fd866205165f49b800",
        "5f9c95bca3508c24b1d0b1559c83ef5b04445cc4581c8e86d8224eddd09f1157",
        "ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
        "edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
        "eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
    };
    vector<Key32> out;
    for (auto& h : hexes) {
        Key32 k = K(H(h));
        out.push_back(k);
        k[31] ^= 0x80;
        out.push_back(k);
    }
    return out;
}

// --- one HPKE Base test vector (cfrg test-vectors.json format) ---
// KEM 0x0020 (RFC 9180): the key schedule from the vector's shared secret,
// AES-GCM and exports. KEM 0x647a (hpke-pq): the KEM as well; its published
// vectors use ChaCha20-Poly1305 (3), so there the ciphertexts are skipped.
void runHpkeVector(Results& r, const Json& v, int* encCount) {
    uint16_t kem = (uint16_t)v.value("kem_id", 0), aead = (uint16_t)v.value("aead_id", 0);
    string tag = "hpke base/kem" + to_string(kem) + "/aead" + to_string(aead);
    Bytes info = H(v.value("info", "")), ss = H(v.value("shared_secret", ""));
    if (kem == kKemMlkem768X25519) {
        Secret32 seed = S(H(v["skRm"])), got;
        auto kp = kemFromSeed(seed);
        r.check(kp && B(kp->pk) == H(v["pkRm"]), tag + " pkR");
        KemEnc enc{};
        Bytes eseed = H(v["ikmE"]);
        r.check(kp && kemEncap(kp->pk, enc, got, &eseed), tag + " Encap");
        r.check(B(enc) == H(v["enc"]) && B(got) == ss, tag + " enc and shared_secret");
        Secret32 dec;
        r.check(kemDecap(seed, enc, dec) && B(dec) == ss, tag + " Decap");
    }
    hpke::Context s, rc;
    r.check(hpke::keySchedule(kem, aead, ss, info, s) && hpke::keySchedule(kem, aead, ss, info, rc),
            tag + " key schedule");
    r.check(s.key == H(v["key"]), tag + " key");
    r.check(s.baseNonce == H(v["base_nonce"]), tag + " base_nonce");
    r.check(s.exporterSecret == H(v["exporter_secret"]), tag + " exporter_secret");
    int n = 0;
    if (aead == kAeadAes128Gcm || aead == kAeadAes256Gcm) {
        for (auto& e : v["encryptions"]) {
            auto ct = s.seal(H(e["aad"]), H(e["pt"]));
            r.check(ct && *ct == H(e["ct"]), tag + " seal #" + to_string(n));
            auto pt = rc.open(H(e["aad"]), H(e["ct"]));
            r.check(pt && *pt == H(e["pt"]), tag + " open #" + to_string(n));
            n++;
        }
    }
    for (auto& x : v["exports"]) {
        Bytes got = s.exportSecret(H(x["exporter_context"]), x.value("L", 0));
        r.check(got == H(x["exported_value"]), tag + " export");
    }
    if (encCount) *encCount += n;
}

// Two embedded vectors (the first encryption and one export of each), so the
// selftest means something without the vectors file.
Json embeddedVectors() {
    return Json::array({
        Json{{"kem_id", 32}, {"aead_id", 1}, {"info", "4f6465206f6e2061204772656369616e2055726e"},
             {"shared_secret", "fe0e18c9f024ce43799ae393c7e8fe8fce9d218875e8227b0187c04e7d2ea1fc"},
             {"key", "4531685d41d65f03dc48f6b8302c05b0"},
             {"base_nonce", "56d890e5accaaf011cff4b7d"},
             {"exporter_secret", "45ff1c2e220db587171952c0592d5f5ebe103f1561a2614e38f2ffd47e99e3f8"},
             {"encryptions", Json::array({Json{
                 {"aad", "436f756e742d30"},
                 {"pt", "4265617574792069732074727574682c20747275746820626561757479"},
                 {"ct", "f938558b5d72f1a23810b4be2ab4f84331acc02fc97babc53a52ae8218a355a96d8770ac83d07bea87e13c512a"}}})},
             {"exports", Json::array({Json{
                 {"exporter_context", "00"}, {"L", 32},
                 {"exported_value", "2e8f0b54673c7029649d4eb9d5e33bf1872cf76d623ff164ac185da9e88c21a5"}}})}},
        Json{{"kem_id", 32}, {"aead_id", 2}, {"info", "4f6465206f6e2061204772656369616e2055726e"},
             {"shared_secret", "3101c54c3a4f87439eaac080699ed9bbcc726ffe44e860c0424ccb7e3e2ead7b"},
             {"key", "f50b0609186798729ed0564b36ef2ef8044f1f9d05636874d1f46c819c7a669f"},
             {"base_nonce", "151d9929e2449747889bc923"},
             {"exporter_secret", "86017151bbff6a1940e8abae2ac9e0e7032e33df1eaaecc02ca6259b130d62df"},
             {"encryptions", Json::array({Json{
                 {"aad", "436f756e742d30"},
                 {"pt", "4265617574792069732074727574682c20747275746820626561757479"},
                 {"ct", "e5d84cd531cfb583096e7cfa9641bd3079cf3a91cda813c52deb5f512be9931980a41de125a925cdad859d5b7a"}}})},
             {"exports", Json::array({Json{
                 {"exporter_context", "00"}, {"L", 32},
                 {"exported_value", "04d3cb6cc116b28ffd22ad5bc276c60d31fec71ceb87ae24db811c64b7507339"}}})}},
    });
}

void runEd25519Vectors(Results& r) {
    // RFC 8032 7.1: TEST 1, 2, 3 and TEST SHA(abc).
    struct V { const char *sk, *pk, *msg, *sig; };
    const V vs[] = {
        {"9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
         "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", "",
         "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"},
        {"4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
         "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", "72",
         "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"},
        {"c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7",
         "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", "af82",
         "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a"},
        {"833fe62409237b9d62ec77587520911e9a759cec1d19755b7da901b96dca3d42",
         "ec172b93ad5e563bf4932c70e1245034c35467ef2efd4d64ebf819683467e2bf",
         "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f",
         "dc2a4459e7369633a52b1bf277839a00201009a3efbf3ecb69bea2186c26b58909351fc9ac90b3ecfdfbc7c66431e0303dca179c138ac17ad9bef1177331a704"},
    };
    int i = 0;
    for (auto& v : vs) {
        string tag = "ed25519 rfc8032 #" + to_string(++i);
        Ed25519Pair kp = ed25519FromSeed(S(H(v.sk)));
        r.check(eq(kp.pk, K(H(v.pk))), tag + " public key");
        Bytes msg = H(v.msg);
        Sig64 sig = ed25519Sign(kp.seed, msg.data(), msg.size());
        Bytes want = H(v.sig);
        r.check(Bytes(sig.begin(), sig.end()) == want, tag + " sign");
        r.check(ed25519Verify(kp.pk, msg.data(), msg.size(), sig), tag + " verify");
        Sig64 bad = sig;
        bad[7] ^= 0x10;
        r.check(!ed25519Verify(kp.pk, msg.data(), msg.size(), bad), tag + " verify refuses a changed sig");
        Bytes m2 = msg;
        m2.push_back(0);
        r.check(!ed25519Verify(kp.pk, m2.data(), m2.size(), sig), tag + " verify refuses a changed msg");
    }
}

// Ed25519 points refused as A or R: the eight of small order, and y >= p.
const char* const kRefusedPoints[] = {
    "0100000000000000000000000000000000000000000000000000000000000000",
    "ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
    "ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",
    "0000000000000000000000000000000000000000000000000000000000000000",
    "0000000000000000000000000000000000000000000000000000000000000080",
    "26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc05",
    "26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc85",
    "c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac037a",
    "c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac03fa",
    "0100000000000000000000000000000000000000000000000000000000000080",
    "eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
    "edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
    "edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",
    "eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",
};

// Where Ed25519 implementations differ. The same table is in tests.js. C++ and
// WebCrypto give the same answers, except on the two marked `differs`: they
// hold only with the cofactor, Monocypher checks it and WebCrypto does not, so
// C++ accepts what a browser refuses (Chrome and Node do; the limit is in
// docs/ARCHITECTURE.md). They stay here so that a change on this side shows.
void runEd25519EdgeTests(Results& r) {
    struct V { const char *name, *pk, *msg, *sig; bool ok; bool differs = false; };
    const V vs[] = {
        {"ordinary", "c1de54e150a9d0aa137fcc8322cce7953e44b3aa6823dea09fef589fa4e0352e", "00",
         "033377d6d9c46d4a9f1d5ed533ca3ae15b6321d6c86bf5dc6a70281ded5a7ffd99a3b93dd4941093b9c60f35292655a0d5d6268131da385199f60d2fefaa8705", true},
        {"mixed-order key, holds only with the cofactor", "3a5af045eeb3ee5e040367f3d735dfba19cbf431ebab3302cfe49cb642af81ed", "00",
         "033377d6d9c46d4a9f1d5ed533ca3ae15b6321d6c86bf5dc6a70281ded5a7ffdabe8bc47f6c8c3243c10fd33104ea987443f07b5902c3252eb5b17ad2b695608", true, true},
        {"mixed-order key, holds exactly", "3a5af045eeb3ee5e040367f3d735dfba19cbf431ebab3302cfe49cb642af81ed", "01",
         "4e9909c6cc1b8ba1c42732af6d29c8d1d3963b4ac0ffcd0b13a433cdf1ad48b669ad37bae9365976d6df9cfe1f7d5f4f300adff93c250455b1b58bd77a1af906", true},
        {"mixed-order R, holds only with the cofactor", "c1de54e150a9d0aa137fcc8322cce7953e44b3aa6823dea09fef589fa4e0352e", "00",
         "fc23af0be8f49017be5493c5f3c69eaa314b802e235b34c11b433fde1ca2de8e6d6e25c8a5483ce21f14d5b4456612d91846e739365eabd7f38b0744fe964c09", true, true},
        {"small-order key, holds exactly for any message", "0100000000000000000000000000000000000000000000000000000000000000", "00",
         "b3dfb558cb7dc22a6f6b5256786aa19b1dc392a45c9b2ef52c397445f648aab8be10408b6bd2025150500b96cf33cec20f59f2da87f2dbbd45eb9c57d1fa6c06", false},
        {"small-order R, holds exactly", "c1de54e150a9d0aa137fcc8322cce7953e44b3aa6823dea09fef589fa4e0352e", "00",
         "01000000000000000000000000000000000000000000000000000000000000000abe7c320d32020ed93afb190753546b14ddc75abd6062813dca157f5a84420b", false},
        {"non-canonical R", "c1de54e150a9d0aa137fcc8322cce7953e44b3aa6823dea09fef589fa4e0352e", "00",
         "eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7ffb6f2219492eb77aae8f84738e131860f6447e238e079e5a672cc7a752409208", false},
    };
    for (auto& v : vs) {
        Bytes msg = H(v.msg), sg = H(v.sig);
        Sig64 sig{};
        fill(sig, sg);
        const Key32 pk = K(H(v.pk));
        // Monocypher alone takes every one of them.
        r.check(crypto_ed25519_check(sig.data(), pk.data(), msg.data(), msg.size()) == 0, string("ed25519: a real case: ") + v.name);
        r.check(ed25519Verify(pk, msg.data(), msg.size(), sig) == v.ok,
                string("ed25519: ") + v.name + (v.ok ? " verifies" : " is refused") +
                    (v.differs ? " (a browser refuses it: the documented difference)" : ""));
    }
    const Secret32 seed = S(randomPayload(32));
    const Bytes m = B("m");
    const Sig64 good = ed25519Sign(seed, m.data(), m.size());
    const Key32 pk = ed25519FromSeed(seed).pk;
    int pass = 0, valid = 0;
    auto sigKey = sigGenerate();
    for (const char* h : kRefusedPoints) {
        const Key32 p = K(H(h));
        Sig64 s = good;
        copy(p.begin(), p.end(), s.begin());
        if (ed25519Verify(pk, m.data(), m.size(), s) || ed25519Verify(p, m.data(), m.size(), good)) pass++;
        SigPublic k = sigKey->pk;
        copy(p.begin(), p.end(), k.end() - 32);
        if (sigPublicValid(k)) valid++;
    }
    r.check(pass == 0 && valid == 0 && sigPublicValid(sigKey->pk), "small-order and non-canonical Ed25519 points are no public keys");
}

struct TenantKeys {
    TenantSecret sec;         // every member
    TenantSigningKey sign;    // admins
};
TenantKeys makeTenant(const string& id) {
    TenantKeys t;
    auto kem = kemGenerate();
    auto sig = sigGenerate();
    if (!kem || !sig) return t;
    t.sec.pub.tenantId = id;
    t.sec.pub.kem = kem->pk;
    t.sec.pub.sig = sig->pk;
    t.sec.kemSeed = kem->seed;
    t.sign.tenantId = id;
    t.sign.key = *sig;
    return t;
}

// What the admin's browser does when it approves a pairing: certify a venue
// key for one app, then verify the certificate as every reader does.
Bytes makeCert(const TenantKeys& t, const string& appId, const VenuePublic& v, uint64_t generation = 1) {
    VenueCert c;
    c.tenantId = t.sec.pub.tenantId;
    c.appId = appId;
    c.generation = generation;
    c.venue = v;
    return signVenueCert(c, t.sign);
}
const RememberedCert kNoCert = RememberedCert::none();
optional<VerifiedVenue> certify(const TenantKeys& t, const string& appId, const VenuePublic& v) {
    return verifyVenueCert(makeCert(t, appId, v), t.sec.pub, appId, kNoCert);
}
// What a reader remembers after a certificate for v at this generation.
RememberedCert seen(uint64_t generation, const VenuePublic& v) {
    return RememberedCert::of(generation, venueKeyId(v));
}

// The parts of a composite signature in the ways that must not verify: one
// half changed, zeroed, or taken from a valid signature of another message.
vector<pair<string, Signature>> brokenSigs(const Signature& good, const Signature& other) {
    const size_t ml = kSignatureLen - 64;
    vector<pair<string, Signature>> out;
    auto add = [&](const string& name, auto change) {
        Signature s = good;
        change(s);
        out.push_back({name, s});
    };
    add("ML-DSA half changed", [&](Signature& s) { s[100] ^= 1; });
    add("Ed25519 half changed", [&](Signature& s) { s[ml + 7] ^= 1; });
    add("ML-DSA half zeroed", [&](Signature& s) { fill_n(s.begin(), ml, (uint8_t)0); });
    add("Ed25519 half zeroed", [&](Signature& s) { fill_n(s.begin() + ml, 64, (uint8_t)0); });
    add("ML-DSA half of another message", [&](Signature& s) { copy_n(other.begin(), ml, s.begin()); });
    add("Ed25519 half of another message", [&](Signature& s) { copy_n(other.begin() + ml, 64, s.begin() + ml); });
    return out;
}

// The hybrid KEM and the composite signature by themselves.
void runHybridTests(Results& r) {
    // X-Wing draft-11 Appendix C, first vector (the long values as SHA-256).
    auto digest = [](const Bytes& b) { Key32 h{}; sha256(b.data(), b.size(), h); return B(h); };
    {
        auto kp = kemFromSeed(S(H("7f9c2ba4e88f827d616045507605853ed73b8093f6efbc88eb1a6eacfa66ef26")));
        Bytes eseed = H("3cb1eea988004b93103cfb0aeefd2a686e01fa4a58e8a3639ca8a1e3f9ae57e2"
                        "35b8cc873c23dc62b8d260169afa2f75ab916a58d974918835d25e6a435085b2");
        KemEnc enc{};
        Secret32 ss, back;
        r.check(kp && digest(B(kp->pk)) == H("2e816deebcd76c5c80d0cd2d174478871658e8e2ff42bc9d4a6e486372e856bb"), "X-Wing #1 public key");
        r.check(kp && kemEncap(kp->pk, enc, ss, &eseed) && digest(B(enc)) == H("17cd532d657e44c897ca6583e548a5424fc70bf54f99515a4d2bcf99e3469f33"), "X-Wing #1 ct");
        r.check(B(ss) == H("d2df0522128f09dd8e2c92b1e905c793d8f57a54c3da25861f10bf4ca613e384"), "X-Wing #1 ss");
        r.check(kp && kemDecap(kp->seed, enc, back) && back.b == ss.b, "X-Wing #1 decapsulation");
    }
    auto kp = kemGenerate();
    auto kp2 = kemGenerate();
    r.check(kp && kp2 && kemPublicValid(kp->pk), "KEM keygen");
    if (!kp || !kp2) return;
    KemEnc enc{}, enc2{};
    Secret32 ss, ss2, got;
    r.check(kemEncap(kp->pk, enc, ss) && kemDecap(kp->seed, enc, got) && got.b == ss.b, "KEM round trip");
    r.check(kemEncap(kp->pk, enc2, ss2) && ss2.b != ss.b && enc2 != enc, "KEM encapsulation is fresh each time");
    // One half changed or taken from another encapsulation: another secret.
    auto differs = [&](const KemEnc& e, const string& what) {
        r.check(!kemDecap(kp->seed, e, got) || got.b != ss.b, "KEM: " + what + " gives another secret");
    };
    KemEnc e = enc;
    e[5] ^= 1;
    differs(e, "a changed ML-KEM half");
    e = enc;
    e[kKemEncLen - 20] ^= 1;
    differs(e, "a changed X25519 half");
    e = enc;
    copy_n(enc2.begin(), kKemEncLen - 32, e.begin());
    differs(e, "another message's ML-KEM half");
    e = enc;
    copy_n(enc2.end() - 32, 32, e.end() - 32);
    differs(e, "another message's X25519 half");
    r.check(kemDecap(kp2->seed, enc, got) && got.b != ss.b, "KEM: another key gives another secret");
    // A 12-bit coefficient of 3329 or more is not an ML-KEM key.
    for (size_t at : {(size_t)0, (size_t)600, (size_t)1149}) {
        KemPublic bad = kp->pk;
        bad[at / 3 * 3] = 0xff;
        bad[at / 3 * 3 + 1] |= 0x0f;
        r.check(!kemPublicValid(bad) && !kemEncap(bad, enc2, ss2),
                "malformed ML-KEM public key refused (byte " + to_string(at) + ")");
    }

    auto sk = sigGenerate();
    auto sk2 = sigGenerate();
    r.check(sk && sk2, "signature keygen");
    if (!sk || !sk2) return;
    Bytes msg = B("a message");
    Signature sig{}, other{};
    r.check(sigSign(*sk, msg, sig) && sigVerify(sk->pk, msg, sig), "composite signature round trip");
    r.check(sigSign(*sk, B("another"), other) && !sigVerify(sk->pk, msg, other), "composite: other message fails");
    r.check(!sigVerify(sk->pk, msg, sig, B("ctx")), "composite: other ctx fails");
    for (auto& [name, s] : brokenSigs(sig, other)) r.check(!sigVerify(sk->pk, msg, s), "composite: " + name + " fails");
    SigPublic mixed = sk->pk;
    copy_n(sk2->pk.end() - 32, 32, mixed.end() - 32);
    r.check(!sigVerify(mixed, msg, sig), "composite: another Ed25519 key fails");
    mixed = sk2->pk;
    copy_n(sk->pk.end() - 32, 32, mixed.end() - 32);
    r.check(!sigVerify(mixed, msg, sig), "composite: another ML-DSA key fails");
    // The Ed25519 half signs M', not the message: a plain Ed25519 signature
    // is not a composite's half.
    Signature plain = sig;
    Sig64 ed = ed25519Sign(sk->edSeed, msg.data(), msg.size());
    copy(ed.begin(), ed.end(), plain.end() - 64);
    r.check(!sigVerify(sk->pk, msg, plain), "composite: a plain Ed25519 signature as its half fails");
}

// The two exported tenant secrets, which must not stand in for each other.
void runTenantSecretTests(Results& r) {
    static_assert(!is_convertible_v<TenantSigningKey, TenantSecret> &&
                      !is_convertible_v<TenantSecret, TenantSigningKey>,
                  "the decryption key and the signing key stay apart");
    TenantKeys t = makeTenant("tenant-x"), other = makeTenant("tenant-x");
    const TenantPublic& pub = t.sec.pub;
    Bytes dec = exportTenantSecret(t.sec), sig = exportTenantSigningKey(t.sign);
    r.check(dec.size() == 32 + 2 + 8 + 2 + 32 && sig.size() == 32 + 2 + 8 + 2 + 64, "exported tenant key sizes");
    auto contains = [](const Bytes& b, const Secret32& k) {
        return search(b.begin(), b.end(), k.b.begin(), k.b.end()) != b.end();
    };
    r.check(contains(dec, t.sec.kemSeed) && !contains(dec, t.sign.key.mldsaSeed) &&
                !contains(dec, t.sign.key.edSeed),
            "the exported decryption key holds no signing key");
    auto d = importTenantSecret(dec, pub);
    auto s = importTenantSigningKey(sig, pub);
    r.check(d && d->kemSeed.b == t.sec.kemSeed.b && s && s->key.pk == pub.sig, "exported tenant keys import");
    r.check(!importTenantSecret(sig, pub) && !importTenantSigningKey(dec, pub),
            "neither exported form imports as the other");
    r.check(!importTenantSecret(dec, other.sec.pub) && !importTenantSigningKey(sig, other.sec.pub),
            "a tenant key that does not belong to the pinned public keys is refused");
    TenantPublic renamed = pub;
    renamed.tenantId = "tenant-y";
    r.check(!importTenantSecret(dec, renamed) && !importTenantSigningKey(sig, renamed),
            "a tenant key of another tenant id is refused");
    int pass = 0;
    for (size_t i = 0; i < dec.size(); i++) {
        Bytes x = dec;
        x[i] ^= 1;
        if (importTenantSecret(x, pub)) pass++;
        if (importTenantSecret(Bytes(dec.begin(), dec.begin() + i), pub)) pass++;
    }
    for (size_t i = 0; i < sig.size(); i++) {
        Bytes x = sig;
        x[i] ^= 1;
        if (importTenantSigningKey(x, pub)) pass++;
        if (importTenantSigningKey(Bytes(sig.begin(), sig.begin() + i), pub)) pass++;
    }
    dec.push_back(0);
    sig.push_back(0);
    if (importTenantSecret(dec, pub) || importTenantSigningKey(sig, pub)) pass++;
    r.check(pass == 0, "a changed, cut or longer exported tenant key is refused");
}

void runFormatTests(Results& r) {
    // base64url (RFC 4648 section 10, re-alphabeted) and base32.
    const pair<const char*, const char*> b64v[] = {
        {"", ""}, {"f", "Zg"}, {"fo", "Zm8"}, {"foo", "Zm9v"}, {"foob", "Zm9vYg"},
        {"fooba", "Zm9vYmE"}, {"foobar", "Zm9vYmFy"}};
    for (auto& [plain, enc] : b64v) {
        r.check(base64url(B(plain)) == enc, string("base64url encode '") + plain + "'");
        auto d = base64urlDecode(enc);
        r.check(d && *d == B(plain), string("base64url decode '") + enc + "'");
    }
    Bytes allBytes(256);
    for (int i = 0; i < 256; i++) allBytes[i] = (uint8_t)i;
    auto rt = base64urlDecode(base64url(allBytes));
    r.check(rt && *rt == allBytes, "base64url round trip of 0..255");
    for (const char* bad : {"Zg==", "Zh", "Z", "Zm9v+A", "Zm9v/A", "Zm 9v", "Zm9vY"})
        r.check(!base64urlDecode(bad), string("base64url refuses '") + bad + "'");
    r.check(base32(B("foobar").data(), 6) == "MZXW6YTBOI", "base32 'foobar'");
    r.check(base32(B("f").data(), 1) == "MY", "base32 'f'");

    r.check(ctEqual(B("abc"), B("abc")) && !ctEqual(B("abc"), B("abd")) &&
                !ctEqual(B("abc"), B("abcd")),
            "ctEqual");

    // Kinds and info strings.
    r.check(B("anchorbolt/e2e/v1/log") == infoFor(Kind::Log), "info for log");
    r.check(B("anchorbolt/e2e/v1/live") == infoFor(Kind::Live), "info for live");
    r.check(!kindFromByte(0) && !kindFromByte(9) && !kindFromByte(10) && kindFromByte(8) == Kind::Live, "kind enum range (9 is reserved)");
    r.check(!kindName((Kind)9) && infoFor((Kind)9).empty() && buildAad(Meta{"t1", "app", (Kind)9, 1, 1}, H("00")).empty(),
            "kind 9 has no name, info or AAD");

    // AAD layout, byte for byte.
    Meta m{"t1", "app", Kind::Thumb, 0x0102030405060708ULL, -2};
    Bytes kid = H("00112233445566778899aabbccddeeff");
    Bytes want = H("01" "0002" "7431" "0003" "617070" "02" "0102030405060708"
                   "fffffffffffffffe" "0010" "00112233445566778899aabbccddeeff");
    r.check(buildAad(m, kid) == want, "AAD layout");
    Meta longId = m;
    longId.appId.assign(70000, 'a');
    r.check(buildAad(longId, kid).empty(), "AAD refuses a 70000-byte app id");
    r.check(recordAad(Kind::Live, 5, H("aabb")) == H("01" "08" "0000000000000005" "0002" "aabb"),
            "record AAD layout");

    // Pairing code and key id.
    TenantPublic tp;
    tp.tenantId = "tenant";
    for (size_t i = 0; i < tp.kem.size(); i++) tp.kem[i] = (uint8_t)(i * 7);
    for (size_t i = 0; i < tp.sig.size(); i++) tp.sig[i] = (uint8_t)(i * 5 + 1);
    Bytes hin = B("anchorbolt/tenant-key/v1");
    hin.push_back(0);
    hin.push_back(6);
    for (char c : string("tenant")) hin.push_back((uint8_t)c);
    hin.push_back(0x64);
    hin.push_back(0x7a);
    hin.insert(hin.end(), tp.kem.begin(), tp.kem.end());
    hin.push_back(0x00);
    hin.push_back(0x27);
    hin.insert(hin.end(), tp.sig.begin(), tp.sig.end());
    Key32 h{};
    r.check(sha256(hin.data(), hin.size(), h), "sha256 succeeds");
    auto th = tenantKeyHash(tp);
    r.check(th && *th == h, "tenant key hash input layout");
    r.check(keyId(tp) == Bytes(h.begin(), h.begin() + 16), "key_id = first 16 bytes");
    string code = pairingCode(tp);
    r.check(code.size() == 32 && code == base32(h.data(), 20), "pairing code = base32 of 20 bytes");
    string lower;
    for (size_t i = 0; i < code.size(); i++) {
        if (i && i % 4 == 0) lower += '-';
        lower += (char)tolower((unsigned char)code[i]);
    }
    r.check(pairingCodeMatches(tp, code) && pairingCodeMatches(tp, lower),
            "pairing code matches (also lower case with dashes)");
    string wrong = code;
    wrong[5] = wrong[5] == 'A' ? 'B' : 'A';
    r.check(!pairingCodeMatches(tp, wrong) && !pairingCodeMatches(tp, code.substr(0, 26)),
            "pairing code refuses a changed or shortened code");
    TenantPublic tp2 = tp;
    tp2.tenantId = "tenanu";
    r.check(keyId(tp2) != keyId(tp), "key_id depends on the tenant id");
    // Each of the four public keys is under key_id, pairing code and venue
    // key id: swapping any one of them is noticed.
    VenuePublic vp{tp.kem, tp.sig};
    const pair<const char*, size_t> parts[] = {{"ML-KEM", 0}, {"X25519", kKemPublicLen - 32},
                                               {"ML-DSA", kKemPublicLen},
                                               {"Ed25519", kKemPublicLen + kSigPublicLen - 32}};
    for (auto& [name, at] : parts) {
        tp2 = tp;
        (at < kKemPublicLen ? tp2.kem[at] : tp2.sig[at - kKemPublicLen]) ^= 1;
        r.check(keyId(tp2) != keyId(tp) && pairingCode(tp2) != pairingCode(tp),
                string("key_id and pairing code depend on the ") + name + " key");
        r.check(venueKeyId(VenuePublic{tp2.kem, tp2.sig}) != venueKeyId(vp),
                string("venue key id depends on the ") + name + " key");
    }
    Key32 abc{};
    r.check(sha256(B("abc").data(), 3, abc) &&
                abc == K(H("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")),
            "SHA-256('abc')");
}

void runLowOrderTests(Results& r) {
    auto good = kemGenerate();
    r.check((bool)good, "KEM keygen");
    if (!good) return;
    KemEnc goodEnc{};
    Secret32 ss;
    r.check(kemEncap(good->pk, goodEnc, ss), "KEM encap");
    int i = 0;
    for (auto& p : lowOrderPoints()) {
        string tag = "low-order point #" + to_string(i++);
        KemPublic pk = good->pk;
        copy(p.begin(), p.end(), pk.end() - 32);
        KemEnc enc{};
        hpke::Context ctx;
        r.check(!kemPublicValid(pk) && !hpke::setupBaseS(pk, B("x"), enc, ctx), tag + " refused as pkR");
        enc = goodEnc;
        copy(p.begin(), p.end(), enc.end() - 32);
        hpke::Context rc;
        r.check(!hpke::setupBaseR(enc, good->seed, B("x"), rc), tag + " refused as enc");
    }
}

void runEnvelopeTests(Results& r) {
    TenantKeys t = makeTenant("tenant-a");
    TenantKeys other = makeTenant("tenant-a");
    auto venue = venueKeyGenerate();
    auto venue2 = venueKeyGenerate();
    r.check(venue && venue2, "venue keygen");
    if (!venue || !venue2) return;
    VenuePublic vp = venuePublic(*venue), vp2 = venuePublic(*venue2);
    // Both venue keys certified for app-1, as when the app was re-paired.
    auto cA = certify(t, "app-1", vp), cB = certify(t, "app-1", vp2);
    r.check(cA && cB, "venue certs for app-1");
    if (!cA || !cB) return;
    const VerifiedVenue& vv = *cA;
    const VerifiedVenue& vv2 = *cB;

    // Kind 9 is reserved: an envelope that would be valid but for its kind.
    {
        Meta m{"tenant-a", "app-1", (Kind)9, 1, 1766300000000LL};
        r.check(!seal(m, t.sec.pub, *venue, B("x")), "seal refuses kind 9");
        Meta live = m;
        live.kind = Kind::Live;
        Envelope e;
        e.keyId = keyId(t.sec.pub);
        e.venueKeyId = venueKeyId(vp);
        Bytes aad = buildAad(live, e.keyId);
        aad[1 + 2 + 8 + 2 + 5] = 9;   // the kind byte
        hpke::Context ctx;
        bool made = hpke::setupBaseS(t.sec.pub.kem, B("anchorbolt/e2e/v1/member-key"), e.enc, ctx);
        auto ct = ctx.seal(aad, B("x"));
        if (ct) e.ct = *ct;
        made = made && ct && sigSign(venue->sig, envelopeSigInput(aad, e), e.sig);
        r.check(made && !open(m, encodeEnvelope(e), t.sec, vv) && !verifyEnvelope(m, encodeEnvelope(e), vv),
                "a signed envelope of kind 9 is refused");
        Secret32 key = S(randomPayload(32));
        r.check(!recordSeal(key, (Kind)9, 0, {}, B("x")) && !recordOpen(key, (Kind)9, 0, {}, Bytes(17)), "records refuse kind 9");
    }

    // Round trip for every kind and a few sizes.
    for (uint8_t k = 1; k <= 8; k++) {
        for (size_t n : {(size_t)0, (size_t)1, (size_t)1000, (size_t)100000}) {
            Meta m{"tenant-a", "app-1", (Kind)k, 7, 1766300000000LL};
            Bytes pt = randomPayload(n);
            auto env = seal(m, t.sec.pub, *venue, pt);
            string tag = string("envelope ") + kindName((Kind)k) + " " + to_string(n) + " B";
            r.check((bool)env, tag + " seal");
            if (!env) continue;
            r.check(verifyEnvelope(m, *env, vv), tag + " verify (no key)");
            auto out = open(m, *env, t.sec, vv);
            r.check(out && *out == pt, tag + " open");
            r.check(env->size() == 1 + 8 + 2 + 16 + 1120 + 4 + n + 16 + 2 + 16 + 2484, tag + " size");
        }
    }

    // One small envelope for the tamper tests.
    Meta m{"tenant-a", "app-1", Kind::Event, 42, 1766300000123LL};
    Bytes pt = B("door sensor 3 tripped");
    auto envOpt = seal(m, t.sec.pub, *venue, pt);
    r.check((bool)envOpt, "tamper base seal");
    if (!envOpt) return;
    const Bytes env = *envOpt;

    // Change every bit of the envelope, or one per byte inside enc and sig:
    // each must fail both verify and open, and never reach the private key.
    size_t encOff = 1 + 8 + 2 + 16, ctOff = encOff + kKemEncLen + 4, sigOff = env.size() - kSignatureLen;
    int verifyPass = 0, openPass = 0, tried = 0;
    uint64_t decaps = kemDecapCount();
    for (size_t i = 0; i < env.size(); i++) {
        bool long_ = (i >= encOff && i < encOff + kKemEncLen) || i >= sigOff;
        for (int bit = 0; bit < 8; bit++) {
            if (long_ && bit != (int)(i % 8)) continue;
            Bytes e = env;
            e[i] ^= (uint8_t)(1 << bit);
            tried++;
            if (verifyEnvelope(m, e, vv)) verifyPass++;
            if (open(m, e, t.sec, vv)) openPass++;
        }
    }
    r.check(kemDecapCount() == decaps, "a bad signature stops open() before the private key is used");
    r.check(verifyPass == 0, "every 1-bit change of the envelope fails verify (" +
                                 to_string(tried) + " tried, " + to_string(verifyPass) +
                                 " passed)");
    r.check(openPass == 0, "every 1-bit change of the envelope fails open (" +
                               to_string(openPass) + " passed)");
    // Regions by name, for the report.
    auto flipAt = [&](size_t off) { Bytes e = env; e[off] ^= 1; return e; };
    r.check(!open(m, flipAt(encOff + 3), t.sec, vv), "changed enc fails");
    r.check(!open(m, flipAt(ctOff + 2), t.sec, vv), "changed ct fails");
    r.check(!open(m, flipAt(env.size() - 1), t.sec, vv), "changed sig fails");
    r.check(!open(m, flipAt(3), t.sec, vv), "changed suite fails");
    Bytes longer = env;
    longer.push_back(0);
    r.check(!open(m, longer, t.sec, vv), "a trailing byte fails");
    int cut = 0;
    for (size_t n = 0; n < env.size(); n++)
        if (open(m, Bytes(env.begin(), env.begin() + n), t.sec, vv)) cut++;
    r.check(cut == 0, "an envelope cut at any length fails");

    // AAD fields: the same bytes under different metadata.
    auto metaFails = [&](Meta mm, const string& what) {
        r.check(!verifyEnvelope(mm, env, vv) && !open(mm, env, t.sec, vv), "changed AAD " + what + " fails");
    };
    { Meta mm = m; mm.tenantId = "tenant-b"; metaFails(mm, "tenant_id"); }
    { Meta mm = m; mm.appId = "app-2"; metaFails(mm, "app_id"); }
    { Meta mm = m; mm.kind = Kind::Log; metaFails(mm, "kind"); }
    { Meta mm = m; mm.seq = 43; metaFails(mm, "seq"); }
    { Meta mm = m; mm.timeMs += 1; metaFails(mm, "time_ms"); }

    // Wrong keys.
    r.check(!open(m, env, other.sec, vv), "another tenant key fails (key_id differs)");
    TenantSecret wrongSk = t.sec;
    wrongSk.kemSeed = other.sec.kemSeed;
    r.check(!open(m, env, wrongSk, vv), "the right key_id with a wrong private key fails");
    r.check(!verifyEnvelope(m, env, vv2) && !open(m, env, t.sec, vv2), "another venue key fails");
    // A certificate with one of the venue's four public keys swapped.
    for (int part = 0; part < 4; part++) {
        VenuePublic sw = vp;
        if (part == 0) copy_n(vp2.kem.begin(), kKemPublicLen - 32, sw.kem.begin());
        if (part == 1) copy_n(vp2.kem.end() - 32, 32, sw.kem.end() - 32);
        if (part == 2) copy_n(vp2.sig.begin(), kSigPublicLen - 32, sw.sig.begin());
        if (part == 3) copy_n(vp2.sig.end() - 32, 32, sw.sig.end() - 32);
        auto c = certify(t, "app-1", sw);
        const char* names[] = {"ML-KEM", "X25519", "ML-DSA", "Ed25519"};
        r.check(c && !verifyEnvelope(m, env, *c) && !open(m, env, t.sec, *c),
                string("a venue cert with another ") + names[part] + " key fails");
    }

    // Venue to app binding. Venue 2 is certified for app-2 only, venue 1 for
    // app-1. Venue 2 signs an envelope that claims to be app-1's data.
    {
        auto c2 = certify(t, "app-2", vp2);
        r.check((bool)c2, "venue 2 cert for app-2");
        auto forged = seal(m, t.sec.pub, *venue2, pt);   // m.appId == "app-1"
        r.check(forged && c2 && !verifyEnvelope(m, *forged, *c2) && !open(m, *forged, t.sec, *c2),
                "app-2's cert refuses venue 2's envelope claiming app-1");
        r.check(forged && !verifyEnvelope(m, *forged, *cA) && !open(m, *forged, t.sec, *cA),
                "app-1's cert (venue 1) refuses venue 2's envelope claiming app-1");
        Meta m2 = m;
        m2.appId = "app-2";
        auto own = seal(m2, t.sec.pub, *venue2, pt);
        auto o = own && c2 ? open(m2, *own, t.sec, *c2) : nullopt;
        r.check(o && *o == pt, "venue 2's own app-2 envelope opens with app-2's cert");
        r.check(own && !open(m2, *own, t.sec, *cA) && !verifyEnvelope(m2, *own, *cA),
                "app-1's cert refuses an app-2 envelope");
        Meta wrongTenant = m;
        wrongTenant.tenantId = "tenant-b";
        r.check(!verifyEnvelope(wrongTenant, env, *cA), "a cert for tenant-a refuses tenant-b metadata");
        // A certificate signed by another tenant key (same tenant id).
        auto cOther = certify(other, "app-1", vp);
        r.check(cOther && !open(m, env, t.sec, *cOther),
                "a cert signed by another tenant key does not open this tenant's data");
    }

    // Changes the venue itself signs again: only what comes after the
    // signature check can stop these.
    {
        auto base = decodeEnvelope(env);
        r.check(base && encodeEnvelope(*base) == env, "envelope decode/encode round trip");
        auto second = decodeEnvelope(*seal(m, t.sec.pub, *venue, pt));
        r.check(second && second->enc != base->enc && second->ct != base->ct, "sealing twice gives another envelope");
        auto resigned = [&](auto change) {
            Envelope e = *base;
            change(e);
            Bytes in = envelopeSigInput(buildAad(m, e.keyId), e);
            sigSign(venue->sig, in, e.sig);
            return encodeEnvelope(e);
        };
        auto aeadStops = [&](const string& what, auto change) {
            Bytes e = resigned(change);
            r.check(verifyEnvelope(m, e, vv) && !open(m, e, t.sec, vv), "re-signed " + what + " verifies but does not open");
        };
        const size_t ml = kKemEncLen - 32;
        aeadStops("changed ct", [&](Envelope& e) { e.ct[0] ^= 1; });
        aeadStops("changed ML-KEM half of enc", [&](Envelope& e) { e.enc[9] ^= 1; });
        aeadStops("changed X25519 half of enc", [&](Envelope& e) { e.enc[ml + 9] ^= 1; });
        aeadStops("ML-KEM half of another envelope", [&](Envelope& e) { copy_n(second->enc.begin(), ml, e.enc.begin()); });
        aeadStops("X25519 half of another envelope", [&](Envelope& e) { copy_n(second->enc.end() - 32, 32, e.enc.end() - 32); });
        aeadStops("enc of another envelope", [&](Envelope& e) { e.enc = second->enc; });
        aeadStops("low-order X25519 half", [&](Envelope& e) { fill_n(e.enc.end() - 32, 32, (uint8_t)0); });
        auto suiteStops = [&](const string& what, auto change) {
            Bytes e = resigned(change);
            r.check(!verifyEnvelope(m, e, vv) && !open(m, e, t.sec, vv), "re-signed " + what + " is refused");
        };
        suiteStops("version 2", [](Envelope& e) { e.ver = 2; });
        suiteStops("KEM 0x0020 (X25519 alone)", [](Envelope& e) { e.kem = 0x0020; });
        suiteStops("KEM 0x0041 (another id)", [](Envelope& e) { e.kem = 0x0041; });
        suiteStops("KDF 2", [](Envelope& e) { e.kdf = 2; });
        suiteStops("AES-128", [](Envelope& e) { e.aead = kAeadAes128Gcm; });
        suiteStops("signature suite 0", [](Envelope& e) { e.sigId = 0; });
        r.check(open(m, resigned([](Envelope&) {}), t.sec, vv).has_value(), "re-signed unchanged envelope opens");

        // One valid half of the signature is not enough.
        for (auto& [name, sg] : brokenSigs(base->sig, second->sig)) {
            Envelope e = *base;
            e.sig = sg;
            Bytes b = encodeEnvelope(e);
            r.check(!verifyEnvelope(m, b, vv) && !open(m, b, t.sec, vv), "envelope: " + name + " fails");
        }
        // The layout before the hybrid suite: a 32-byte enc and a 64-byte
        // Ed25519 signature.
        Bytes old = Bytes{1, 0, 0x20, 0, 1, 0, 2, 0, 16};
        Bytes kid = keyId(t.sec.pub), vkid = venueKeyId(vp);
        old.insert(old.end(), kid.begin(), kid.end());
        old.insert(old.end(), base->enc.end() - 32, base->enc.end());
        old.insert(old.end(), {0, 0, 0, 37});
        old.insert(old.end(), base->ct.begin(), base->ct.end());
        old.insert(old.end(), {0, 16});
        old.insert(old.end(), vkid.begin(), vkid.end());
        Bytes in = B("anchorbolt/e2e/v1/envelope-sig"), aad = buildAad(m, kid);
        in.insert(in.end(), {0, 0, 0, (uint8_t)aad.size()});
        in.insert(in.end(), aad.begin(), aad.end());
        in.insert(in.end(), old.begin(), old.end());
        Sig64 ed = ed25519Sign(venue->sig.edSeed, in.data(), in.size());
        old.insert(old.end(), ed.begin(), ed.end());
        r.check(!verifyEnvelope(m, old, vv) && !open(m, old, t.sec, vv), "an X25519 + Ed25519 envelope is refused");
    }

    // Export + records (chunks).
    {
        Meta cm{"tenant-a", "app-1", Kind::Heartbeat, 3, 1766300000000LL};
        Secret32 kS, kR, kLive;
        auto ce = seal(cm, t.sec.pub, *venue, B("chunk header"), Export::ChunkKey, &kS);
        r.check((bool)ce, "chunk seal with export");
        auto co = ce ? open(cm, *ce, t.sec, vv, Export::ChunkKey, &kR) : nullopt;
        r.check(co && kS.b == kR.b, "chunk-key matches on both ends");
        auto co2 = ce ? open(cm, *ce, t.sec, vv, Export::LiveKey, &kLive) : nullopt;
        r.check(co2 && kLive.b != kS.b, "live-key differs from chunk-key");
        RecordSealer sealer(kS, Kind::Heartbeat);
        RecordOpener opener(kR, Kind::Heartbeat);
        vector<pair<uint64_t, Bytes>> sent;
        for (int i = 0; i < 4; i++) {
            Bytes ct;
            auto c = sealer.seal(B("h" + to_string(i)), B("row " + to_string(i)), ct);
            r.check(c && *c == (uint64_t)i, "record counter " + to_string(i));
            sent.push_back({*c, ct});
        }
        r.check(sent[0].second != sent[1].second, "records differ");
        auto p0 = opener.open(0, B("h0"), sent[0].second);
        r.check(p0 && *p0 == B("row 0"), "record 0 opens");
        r.check(!opener.open(0, B("h0"), sent[0].second), "record 0 replay refused");
        r.check(!opener.open(2, B("h1"), sent[1].second), "record under a wrong counter fails");
        r.check(!opener.open(1, B("hX"), sent[1].second), "record with a changed header fails");
        auto p2 = opener.open(2, B("h2"), sent[2].second);
        r.check(p2 && *p2 == B("row 2"), "record 2 opens (1 skipped)");
        r.check(!opener.open(1, B("h1"), sent[1].second), "an older record is refused after a newer one");
        r.check(!recordOpen(kR, Kind::Log, 3, B("h3"), sent[3].second), "record under a wrong kind fails");
        Bytes flipped = sent[3].second;
        flipped.back() ^= 1;
        r.check(!recordOpen(kR, Kind::Heartbeat, 3, B("h3"), flipped), "record with a changed tag fails");
        r.check(!recordOpen(kLive, Kind::Heartbeat, 3, B("h3"), sent[3].second), "record under a wrong key fails");
        r.check(!recordSeal(kS, Kind::Heartbeat, UINT64_MAX, {}, B("x")), "counter 2^64-1 refused");
        // Nonce = 4 zero bytes | counter, checked through a known record.
        auto c5 = recordSeal(kS, Kind::Live, 5, B("hdr"), B("frame"));
        auto o5 = recordOpen(kS, Kind::Live, 5, B("hdr"), *c5);
        r.check(c5 && o5 && *o5 == B("frame") && c5->size() == 5 + 16, "record size = pt + 16");
    }

    // Live setup with the browser nonce.
    {
        Meta lm{"tenant-a", "app-1", Kind::Live, 1, 1766300000000LL};
        Bytes nonce = randomPayload(32);
        Secret32 kv;
        auto le = liveSetupSeal(lm, t.sec.pub, *venue, nonce, kv);
        r.check((bool)le, "live setup seal");
        auto kb = le ? liveSetupOpen(lm, *le, t.sec, vv, nonce) : nullopt;
        r.check(kb && kb->b == kv.b, "live setup open, same live-key");
        Bytes otherNonce = nonce;
        otherNonce[0] ^= 1;
        r.check(le && !liveSetupOpen(lm, *le, t.sec, vv, otherNonce), "live setup with another nonce fails");
        r.check(!liveSetupSeal(lm, t.sec.pub, *venue, randomPayload(8), kv), "live setup refuses a short nonce");
        Meta notLive = lm;
        notLive.kind = Kind::Thumb;
        r.check(!liveSetupSeal(notLive, t.sec.pub, *venue, nonce, kv), "live setup refuses kind != live");
        Secret32 ckey;
        auto ce = seal(lm, t.sec.pub, *venue, B("x"), Export::LiveKey, &ckey);
        r.check(ce && !liveSetupOpen(lm, *ce, t.sec, vv, nonce), "a live envelope without the nonce format fails");
    }

    // Venue certificate.
    {
        const TenantPublic& tp = t.sec.pub;
        Bytes cert = makeCert(t, "app-7", vp, 3);
        auto v = verifyVenueCert(cert, tp, "app-7", kNoCert);
        r.check(v && v->appId() == "app-7" && v->generation() == 3 && v->venue().sig == vp.sig &&
                    v->venue().kem == vp.kem && v->tenantKeyId() == keyId(tp),
                "venue cert verifies");
        r.check(cert.size() == 1 + 2 + 2 + 8 + 2 + 5 + 8 + 2564 + 2484, "venue cert size");
        r.check(verifyVenueCert(cert, tp, "app-7", seen(2, vp2)) && verifyVenueCert(cert, tp, "app-7", seen(3, vp)),
                "venue cert above the remembered generation, or the remembered one again, verifies");
        r.check(!verifyVenueCert(cert, tp, "app-7", seen(4, vp)) && !verifyVenueCert(cert, tp, "app-7", seen(UINT64_MAX, vp)),
                "venue cert below the remembered generation refused");
        // Two certificates with one generation: whichever the reader accepted
        // first stands, the other venue key is refused.
        Bytes twin = makeCert(t, "app-7", vp2, 3);
        auto tv = verifyVenueCert(twin, tp, "app-7", kNoCert);
        r.check(v && tv && v->venueKeyId() == venueKeyId(vp) && tv->venueKeyId() == venueKeyId(vp2), "two certs of one generation");
        r.check(v && tv && !verifyVenueCert(twin, tp, "app-7", v->remembered()) && !verifyVenueCert(cert, tp, "app-7", tv->remembered()),
                "another venue key at the remembered generation refused");
        r.check(v && verifyVenueCert(cert, tp, "app-7", v->remembered()) && verifyVenueCert(makeCert(t, "app-7", vp2, 4), tp, "app-7", v->remembered()),
                "the same cert again, and another venue key one generation up, verify");
        // A memory that was never written, or is damaged, allows nothing.
        r.check(!verifyVenueCert(cert, tp, "app-7", seen(0, vp)), "a remembered generation 0 is refused");
        r.check(!verifyVenueCert(cert, tp, "app-7", RememberedCert::of(1, {})) &&
                    !verifyVenueCert(cert, tp, "app-7", RememberedCert::of(1, Bytes(15))) &&
                    !verifyVenueCert(cert, tp, "app-7", RememberedCert::of(0, {})),
                "a remembered certificate without its venue key id is refused");
        r.check(makeCert(t, "app-7", vp, 0).empty(), "generation 0 is not signed");
        {
            // Generation 0, signed all the same: refused, whatever the minimum.
            VenueCert c = *decodeVenueCert(cert);
            c.generation = 0;
            sigSign(t.sign.key, venueCertSigInput(c), c.sig);
            r.check(!verifyVenueCert(encodeVenueCert(c), tp, "app-7", kNoCert) && !verifyVenueCert(encodeVenueCert(c), tp, "app-7", seen(0, vp)),
                    "a signed generation 0 is refused");
            // A venue key that cannot be used is not certified.
            c.generation = 1;
            fill_n(c.venue.kem.end() - 32, 32, (uint8_t)0);
            sigSign(t.sign.key, venueCertSigInput(c), c.sig);
            r.check(!verifyVenueCert(encodeVenueCert(c), tp, "app-7", kNoCert), "a cert for a low-order X25519 key is refused");
            c.venue.kem = vp.kem;
            c.venue.kem[0] = c.venue.kem[1] = 0xff;
            sigSign(t.sign.key, venueCertSigInput(c), c.sig);
            r.check(!verifyVenueCert(encodeVenueCert(c), tp, "app-7", kNoCert), "a cert for a malformed ML-KEM key is refused");
        }
        int pass = 0;
        for (size_t i = 0; i < cert.size(); i++) {
            Bytes e = cert;
            e[i] ^= 0x04;
            if (verifyVenueCert(e, tp, "app-7", kNoCert)) pass++;
            if (verifyVenueCert(Bytes(cert.begin(), cert.begin() + i), tp, "app-7", kNoCert)) pass++;
        }
        Bytes longer = cert;
        longer.push_back(0);
        if (verifyVenueCert(longer, tp, "app-7", kNoCert)) pass++;
        r.check(pass == 0, "a venue cert with any byte changed, cut or added fails");
        auto c = decodeVenueCert(cert), c2 = decodeVenueCert(makeCert(t, "app-8", vp, 3));
        for (auto& [name, sg] : brokenSigs(c->sig, c2->sig)) {
            c->sig = sg;
            r.check(!verifyVenueCert(encodeVenueCert(*c), tp, "app-7", kNoCert), "venue cert: " + name + " fails");
        }
        r.check(!verifyVenueCert(cert, other.sec.pub, "app-7", kNoCert), "venue cert under another tenant key fails");
        TenantPublic renamed = tp;
        renamed.tenantId = "tenant-b";
        r.check(!verifyVenueCert(cert, renamed, "app-7", kNoCert), "venue cert for another tenant id fails");
        r.check(!verifyVenueCert(makeCert(other, "app-7", vp), tp, "app-7", kNoCert), "venue cert signed by another key fails");
        VenueCert foreign;
        foreign.tenantId = "tenant-b";
        foreign.appId = "app-7";
        foreign.generation = 1;
        foreign.venue = vp;
        r.check(signVenueCert(foreign, t.sign).empty(), "a signing key signs only for its own tenant");
    }

    // Rotation statement.
    {
        TenantKeys next = makeTenant("tenant-a");
        Rotation rot;
        rot.tenantId = "tenant-a";
        rot.generation = 2;
        rot.newKem = next.sec.pub.kem;
        rot.newSig = next.sec.pub.sig;
        rot.timeMs = 1766300000000LL;
        Bytes st = signRotation(rot, t.sec.pub, t.sign);
        const TenantPublic& tp = t.sec.pub;
        auto v = verifyRotation(st, tp, 1);
        r.check(v && v->generation == 2 && v->newKem == rot.newKem && v->newSig == rot.newSig, "rotation verifies");
        r.check(!verifyRotation(st, tp, 2), "rotation at the current generation refused");
        r.check(!verifyRotation(st, tp, 5), "rotation below the current generation refused");
        {
            // A key signs only for the tenant keys it belongs to. Signed by
            // hand all the same, the statement is refused.
            r.check(signRotation(rot, tp, next.sign).empty(), "the new key signs no rotation from the current one");
            Rotation x = *decodeRotation(st);
            sigSign(next.sign.key, rotationSigInput(x), x.sig);
            r.check(!verifyRotation(encodeRotation(x), tp, 1), "rotation signed by the new key (not the current one) refused");
        }
        r.check(v && tenantKeyHash(tp) && v->fromHash == *tenantKeyHash(tp) &&
                    st.size() == 1 + 2 + 2 + 8 + 32 + 8 + 2564 + 8 + 2484,
                "a rotation carries the full hash of the key it replaces");
        TenantPublic renamed = tp;
        renamed.tenantId = "tenant-b";
        r.check(!verifyRotation(st, renamed, 1), "rotation for another tenant id refused");
        int pass = 0;
        for (size_t i = 0; i < st.size(); i++) {
            Bytes e = st;
            e[i] ^= 0x20;
            if (verifyRotation(e, tp, 1)) pass++;
            if (verifyRotation(Bytes(st.begin(), st.begin() + i), tp, 1)) pass++;
        }
        r.check(pass == 0, "a rotation statement with any byte changed or cut fails");
        Rotation rot3 = rot;
        rot3.generation = 3;
        auto a = decodeRotation(st), b = decodeRotation(signRotation(rot3, t.sec.pub, t.sign));
        for (auto& [name, sg] : brokenSigs(a->sig, b->sig)) {
            a->sig = sg;
            r.check(!verifyRotation(encodeRotation(*a), tp, 1), "rotation: " + name + " fails");
        }
        fill_n(rot.newKem.end() - 32, 32, (uint8_t)0);
        r.check(!verifyRotation(signRotation(rot, t.sec.pub, t.sign), tp, 1), "rotation to a low-order X25519 key refused");
        // Statements and certificates are not interchangeable.
        r.check(!verifyVenueCert(st, tp, "app-7", kNoCert), "a rotation is not a venue cert");
    }

    // The decryption key replaced twice, K1 -> K2 -> K3, the signing key kept.
    {
        auto k2 = kemGenerate(), k3 = kemGenerate();
        r.check(k2 && k3, "KEM keygen");
        if (!k2 || !k3) return;
        const TenantPublic& p1 = t.sec.pub;
        TenantPublic p2 = p1, p3 = p1;
        p2.kem = k2->pk;
        p3.kem = k3->pk;
        auto step = [&](const TenantPublic& from, const TenantPublic& to, uint64_t g) {
            Rotation x;
            x.tenantId = from.tenantId;
            x.generation = g;
            x.newKem = to.kem;
            x.newSig = to.sig;
            x.timeMs = 1766300000000LL;
            return signRotation(x, from, t.sign);
        };
        Bytes s12 = step(p1, p2, 2), s23 = step(p2, p3, 3);
        r.check(verifyRotation(s12, p1, 1) && verifyRotation(s12, p1, 0) && verifyRotation(s23, p2, 2) && verifyRotation(s23, p2, 0),
                "decryption-key-only rotations verify in turn");
        // The replay: the K1 -> K2 statement shown to a holder of K3 that
        // does not know its generation. Its signature is good.
        r.check(sigVerify(p3.sig, rotationSigInput(*decodeRotation(s12)), decodeRotation(s12)->sig) &&
                    !verifyRotation(s12, p3, 0) && !verifyRotation(s12, p3, 1),
                "an old rotation is not replayed to the holder of a later key");
        r.check(!verifyRotation(s23, p1, 0) && !verifyRotation(s23, p3, 0), "a rotation from another key refused");

        // Certificates across that rotation: the bytes stay valid, a
        // VerifiedVenue of the old key does not.
        Bytes cert = makeCert(t, "app-1", vp, 3);
        TenantSecret sec3;
        sec3.pub = p3;
        sec3.kemSeed = k3->seed;
        Meta m{"tenant-a", "app-1", Kind::Log, 1, 1766300000000LL};
        auto oldView = verifyVenueCert(cert, p1, "app-1", kNoCert);
        auto newView = oldView ? verifyVenueCert(cert, p3, "app-1", oldView->remembered()) : nullopt;
        auto env = seal(m, p3, *venue, B("after the rotation"));
        r.check(oldView && newView && env, "a cert verifies again after a decryption-key-only rotation");
        if (oldView && newView && env) {
            auto pt = open(m, *env, sec3, *newView);
            r.check(pt && *pt == B("after the rotation"), "verified again under the new tenant key, it opens");
            r.check(!open(m, *env, sec3, *oldView), "the cert object verified under the old tenant key is refused");
        }

        // The signing key replaced: every certificate is re-issued, and the
        // generation goes on.
        TenantKeys next = makeTenant("tenant-a");
        if (oldView) {
            const RememberedCert mem = oldView->remembered();
            r.check(!verifyVenueCert(cert, next.sec.pub, "app-1", mem), "a cert of the replaced signing key is refused");
            r.check(!verifyVenueCert(makeCert(next, "app-1", vp, 1), next.sec.pub, "app-1", mem), "a re-issue that restarts at generation 1 is refused");
            r.check((bool)verifyVenueCert(makeCert(next, "app-1", vp, 4), next.sec.pub, "app-1", mem), "a re-issue that continues the generation verifies");
        }
    }
}

// Bytes signed by hand, as only the holder of the tenant's signing key could:
// what the signing functions refuse to make, the verifying ones must refuse
// too.
Bytes signedBytes(const TenantKeys& t, const string& tag, Bytes body) {
    Bytes in = B(tag);
    in.insert(in.end(), body.begin(), body.end());
    Signature sg{};
    sigSign(t.sign.key, in, sg);
    body.insert(body.end(), sg.begin(), sg.end());
    return body;
}
void addBe(Bytes& b, uint64_t v, int n) {
    while (n-- > 0) b.push_back((uint8_t)(v >> (8 * n)));
}
void addStr(Bytes& b, const string& s) {
    addBe(b, s.size(), 2);
    b.insert(b.end(), s.begin(), s.end());
}
void addKeys(Bytes& b, const KemPublic& k, const SigPublic& s) {
    addBe(b, kKemMlkem768X25519, 2);
    b.insert(b.end(), k.begin(), k.end());
    addBe(b, kSigMldsa44Ed25519, 2);
    b.insert(b.end(), s.begin(), s.end());
}
Bytes rawCert(const TenantKeys& t, const string& tenantId, const string& appId, const VenuePublic& v) {
    Bytes b{1};
    addBe(b, kSigMldsa44Ed25519, 2);
    addStr(b, tenantId);
    addStr(b, appId);
    addBe(b, 1, 8);
    addKeys(b, v.kem, v.sig);
    return signedBytes(t, "anchorbolt/venue-cert/v1", b);
}
Bytes rawRotation(const TenantKeys& t, const string& tenantId, const Bytes& fromHash, const KemPublic& k, const SigPublic& s) {
    Bytes b{1};
    addBe(b, kSigMldsa44Ed25519, 2);
    addStr(b, tenantId);
    b.insert(b.end(), fromHash.begin(), fromHash.end());
    addBe(b, 2, 8);
    addKeys(b, k, s);
    addBe(b, 1, 8);
    return signedBytes(t, "anchorbolt/rotate/v1", b);
}

// Certificates and rotations: which app, which names, which bytes, which keys.
void runStatementTests(Results& r) {
    TenantKeys t = makeTenant("tenant-a"), next = makeTenant("tenant-a");
    const TenantPublic& tp = t.sec.pub;
    auto v1 = venueKeyGenerate(), v2 = venueKeyGenerate();
    auto h = tenantKeyHash(tp);
    r.check(v1 && v2 && h, "statement test keys");
    if (!v1 || !v2 || !h) return;
    const VenuePublic vp = venuePublic(*v1);
    const Bytes from(h->begin(), h->end());

    // The reader asks for app A's certificate for the first time; the server
    // answers with B's old one.
    {
        Bytes certB = makeCert(t, "app-b", vp);
        r.check(verifyVenueCert(certB, tp, "app-b", kNoCert) && !verifyVenueCert(certB, tp, "app-a", kNoCert) &&
                    !verifyVenueCert(certB, tp, "", kNoCert) && !verifyVenueCert(certB, tp, "app-b2", kNoCert),
                "another app's certificate is refused");
    }

    // Statements made here byte by byte are what the core makes.
    r.check(verifyVenueCert(rawCert(t, "tenant-a", "app-1", vp), tp, "app-1", kNoCert) &&
                verifyRotation(rawRotation(t, "tenant-a", from, next.sec.pub.kem, next.sec.pub.sig), tp, 1),
            "statements built by hand verify");

    // Names: well-formed UTF-8 or refused, when written and when read.
    const pair<const char*, string> bad[] = {
        {"a stray byte", string("a\xff" "b")}, {"a lone continuation byte", string("\x80")},
        {"an overlong '/'", string("\xc0\xaf")}, {"an overlong 3-byte form", string("\xe0\x9f\xbf")},
        {"an overlong 4-byte form", string("\xf0\x8f\xbf\xbf")}, {"a surrogate", string("\xed\xa0\x80")},
        {"above U+10FFFF", string("\xf4\x90\x80\x80")}, {"a truncated character", string("a\xe3\x81")},
        {"a cut 2-byte form", string("\xc3(")}, {"the lead byte F5", string("\xf5\x80\x80\x80")},
        {"the lead byte F6", string("\xf6\x80\x80\x80")}, {"the lead byte F7", string("\xf7\xbf\xbf\xbf")},
    };
    for (auto& [what, name] : bad) {
        const string tag = string("a name with ") + what;
        r.check(makeCert(t, name, vp).empty(), tag + ": no certificate is signed");
        r.check(!verifyVenueCert(rawCert(t, "tenant-a", name, vp), tp, name, kNoCert), tag + ": a signed certificate is refused");
        TenantKeys x = t;
        x.sec.pub.tenantId = x.sign.tenantId = name;
        Rotation rot;
        rot.tenantId = name;
        rot.generation = 2;
        rot.newKem = next.sec.pub.kem;
        rot.newSig = next.sec.pub.sig;
        r.check(!tenantKeyHash(x.sec.pub) && keyId(x.sec.pub).empty() && pairingCode(x.sec.pub).empty(), tag + ": no tenant key hash");
        r.check(exportTenantSecret(x.sec).empty() && exportTenantSigningKey(x.sign).empty(), tag + ": no key export");
        r.check(makeCert(x, "app-1", vp).empty() && signRotation(rot, x.sec.pub, x.sign).empty(), tag + ": nothing is signed for the tenant");
        r.check(!verifyVenueCert(rawCert(x, name, "app-1", vp), x.sec.pub, "app-1", kNoCert) &&
                    !decodeRotation(rawRotation(x, name, from, rot.newKem, rot.newSig)),
                tag + ": statements of the tenant are refused");
        Meta m{"tenant-a", name, Kind::Log, 1, 1}, m2{name, "app-1", Kind::Log, 1, 1};
        r.check(!seal(m, tp, *v1, B("x")) && !seal(m2, x.sec.pub, *v1, B("x")), tag + ": nothing is sealed");
    }
    // Everything else is a name, and the bytes decide: U+FEFF in front counts.
    int nameNo = 0;
    for (const string& name : {string("\xef\xbb\xbf" "app-1"), string("\xe3\x81\x82\xf0\x9f\x94\xa9"), string("a\0b", 3), string(), string("\xf4\x8f\xbf\xbf\xed\x9f\xbf")}) {
        Bytes c = makeCert(t, name, vp);
        r.check(verifyVenueCert(c, tp, name, kNoCert) && (name == "app-1" || !verifyVenueCert(c, tp, "app-1", kNoCert)),
                "a certificate for the name " + to_string(nameNo++) + " verifies, for that name only");
    }
    // EF BB BF put into a signed statement, the length adjusted.
    {
        auto insert = [](Bytes b, size_t len) {
            b[len + 1] += 3;
            const uint8_t bom[3] = {0xef, 0xbb, 0xbf};
            b.insert(b.begin() + len + 2, bom, bom + 3);
            return b;
        };
        const string bom = "\xef\xbb\xbf";
        Bytes c = makeCert(t, "app-1", vp);
        const size_t appAt = 3 + 2 + 8;
        TenantPublic bt = tp;
        bt.tenantId = bom + "tenant-a";
        r.check(decodeVenueCert(insert(c, appAt)) && !verifyVenueCert(insert(c, appAt), tp, "app-1", kNoCert) &&
                    !verifyVenueCert(insert(c, appAt), tp, bom + "app-1", kNoCert),
                "a certificate with EF BB BF put before the app id is refused");
        r.check(!verifyVenueCert(insert(c, 3), tp, "app-1", kNoCert) && !verifyVenueCert(insert(c, 3), bt, "app-1", kNoCert),
                "a certificate with EF BB BF put before the tenant id is refused");
        Bytes s = rawRotation(t, "tenant-a", from, next.sec.pub.kem, next.sec.pub.sig);
        r.check(decodeRotation(insert(s, 3)) && !verifyRotation(insert(s, 3), tp, 1) && !verifyRotation(insert(s, 3), bt, 1),
                "a rotation with EF BB BF put before the tenant id is refused");
    }

    // Keys no signature of which means anything.
    {
        int certs = 0, rotations = 0, pinned = 0, codes = 0;
        const Bytes sec = exportTenantSecret(t.sec);
        r.check((bool)importTenantSecret(sec, tp) && pairingCodeMatches(tp, pairingCode(tp)), "the tenant's own key imports");
        for (const char* p : kRefusedPoints) {
            const Bytes pt = H(p);
            VenuePublic bv = vp;
            copy(pt.begin(), pt.end(), bv.sig.end() - 32);
            if (verifyVenueCert(rawCert(t, "tenant-a", "app-1", bv), tp, "app-1", kNoCert)) certs++;
            SigPublic bs = next.sec.pub.sig;
            copy(pt.begin(), pt.end(), bs.end() - 32);
            if (verifyRotation(rawRotation(t, "tenant-a", from, next.sec.pub.kem, bs), tp, 1)) rotations++;
            TenantPublic bt = tp;
            copy(pt.begin(), pt.end(), bt.sig.end() - 32);
            if (importTenantSecret(sec, bt)) pinned++;
            if (pairingCodeMatches(bt, pairingCode(bt))) codes++;
        }
        r.check(certs == 0, "a certificate for a venue key with such an Ed25519 point is refused");
        r.check(rotations == 0, "a rotation to a signing key with such an Ed25519 point is refused");
        r.check(pinned == 0 && codes == 0, "a tenant key with such an Ed25519 point is not pinned");
    }

    // Rotations.
    {
        Rotation rot;
        rot.tenantId = "tenant-a";
        rot.generation = 2;
        rot.newKem = next.sec.pub.kem;
        rot.newSig = next.sec.pub.sig;
        r.check(!signRotation(rot, tp, t.sign).empty(), "a rotation is signed");
        Rotation x = rot;
        x.generation = 0;
        r.check(signRotation(x, tp, t.sign).empty(), "a rotation with generation 0 is not signed");
        x = rot;
        x.newKem = tp.kem;
        x.newSig = tp.sig;
        r.check(signRotation(x, tp, t.sign).empty(), "a rotation to the same keys is not signed");
        x.newKem = rot.newKem;
        Rotation y = rot;
        y.newKem = tp.kem;
        r.check(!signRotation(x, tp, t.sign).empty() && !signRotation(y, tp, t.sign).empty(), "a rotation of one of the two keys is signed");
        // Three tenant ids: the statement's, the replaced key's, the signing key's.
        x = rot;
        x.tenantId = "tenant-b";
        TenantPublic otherId = tp;
        otherId.tenantId = "tenant-b";
        TenantSigningKey otherKey = t.sign;
        otherKey.tenantId = "tenant-b";
        r.check(signRotation(x, tp, t.sign).empty() && signRotation(rot, otherId, t.sign).empty() && signRotation(rot, tp, otherKey).empty() &&
                    signRotation(x, otherId, t.sign).empty(),
                "a rotation is signed only when all three tenant ids agree");
        // Every byte of from_hash counts.
        int pass = 0;
        for (size_t i = 0; i < 32; i++) {
            Bytes f = from;
            f[i] ^= 1;
            if (verifyRotation(rawRotation(t, "tenant-a", f, rot.newKem, rot.newSig), tp, 1)) pass++;
        }
        r.check(pass == 0, "a signed rotation with any byte of from_hash changed is refused (" + to_string(pass) + " of 32 passed)");
    }

    // A signed envelope that names another tenant key: anyone can check it,
    // the tenant does not open it.
    {
        Meta m{"tenant-a", "app-1", Kind::Log, 1, 1};
        auto cert = certify(t, "app-1", vp);
        auto e = seal(m, tp, *v1, B("x"));
        auto d = e ? decodeEnvelope(*e) : nullopt;
        r.check(cert && d, "envelope to re-sign");
        if (!cert || !d) return;
        auto resign = [&](uint8_t flip) {
            Envelope x = *d;
            x.keyId[15] ^= flip;
            hpke::Context ctx;
            hpke::setupBaseS(tp.kem, infoFor(m.kind), x.enc, ctx);
            const Bytes aad = buildAad(m, x.keyId);
            x.ct = ctx.seal(aad, B("x")).value_or(Bytes{});
            sigSign(v1->sig, envelopeSigInput(aad, x), x.sig);
            return encodeEnvelope(x);
        };
        const uint64_t before = kemDecapCount();
        r.check(verifyEnvelope(m, resign(1), *cert) && !open(m, resign(1), t.sec, *cert) && kemDecapCount() == before,
                "a signed envelope for another key_id verifies and does not open");
        r.check((bool)open(m, resign(0), t.sec, *cert), "... and with the tenant's own key_id it opens");
    }

    // ML-DSA signing is hedged: two signatures of one message differ.
    {
        Signature a{}, b{};
        const Bytes m = B("one message");
        const bool made = sigSign(t.sign.key, m, a) && sigSign(t.sign.key, m, b);
        r.check(made && sigVerify(tp.sig, m, a) && sigVerify(tp.sig, m, b) && !equal(a.begin(), a.end() - 64, b.begin()),
                "ML-DSA signing is hedged");
    }
}

// Counters under concurrent use, and after a failure.
void runCounterTests(Results& r) {
    const int kThreads = 8, kEach = 400;
    const Secret32 key = S(randomPayload(32));
    {
        RecordSealer s(key, Kind::Log);
        RecordSealerTest::setNext(s, UINT64_MAX - 1);
        Bytes ct;
        auto last = s.seal({}, B("x"), ct);
        r.check(last && *last == UINT64_MAX - 1 && recordOpen(key, Kind::Log, *last, {}, ct) && !s.seal({}, B("x"), ct) && !s.seal({}, B("x"), ct),
                "a record sealer stops after counter 2^64-2");
    }
    auto together = [&](auto f) {
        atomic<int> ready{0};
        vector<thread> ts;
        for (int i = 0; i < kThreads; i++)
            ts.emplace_back([&, i] {
                ready++;
                while (ready < kThreads) this_thread::yield();
                f(i);
            });
        for (auto& th : ts) th.join();
    };
    {
        RecordSealer sealer(key, Kind::Log);
        vector<vector<pair<uint64_t, Bytes>>> out(kThreads);
        together([&](int i) {
            for (int k = 0; k < kEach; k++) {
                Bytes ct;
                auto c = sealer.seal(B("h"), Bytes(16), ct);   // one plaintext: equal ct means equal nonce
                if (c) out[i].push_back({*c, ct});
            }
        });
        set<uint64_t> counters;
        set<string> cts;
        int right = 0;
        for (auto& v : out)
            for (auto& [c, ct] : v) {
                counters.insert(c);
                cts.insert(b64(ct));
                if (recordOpen(key, Kind::Log, c, B("h"), ct)) right++;
            }
        const size_t n = (size_t)kThreads * kEach;
        r.check(counters.size() == n && cts.size() == n && right == (int)n && *counters.rbegin() == n - 1,
                "records sealed by several threads: one counter each (" + to_string(counters.size()) + " counters, " +
                    to_string(cts.size()) + " ciphertexts, " + to_string(right) + " right, of " + to_string(n) + ")");
        // A failed call has used its counter up.
        Bytes ct;
        r.check(!sealer.seal(Bytes(65536), B("x"), ct), "a record header over 65535 bytes is refused");
        auto c = sealer.seal(B("h"), B("x"), ct);
        r.check(c && *c == n + 1, "the counter of a failed record is not used again");
    }
    {
        // Every thread opens every record once.
        const int kRecords = 300;
        vector<Bytes> cts;
        for (int i = 0; i < kRecords; i++) cts.push_back(recordSeal(key, Kind::Log, i, {}, Bytes(64)).value_or(Bytes{}));
        RecordOpener opener(key, Kind::Log);
        vector<atomic<int>> opened(kRecords);
        together([&](int) {
            for (int i = 0; i < kRecords; i++)
                if (opener.open(i, {}, cts[i])) opened[i]++;
        });
        r.check(all_of(opened.begin(), opened.end(), [](auto& n) { return n <= 1; }), "a record opens for one of several threads");
        r.check(opened[kRecords - 1] == 1, "the last record opens for one thread");
        r.check(!opener.open(kRecords - 2, {}, cts[kRecords - 2]), "the opener never goes back");
    }
    {
        // A record that does not authenticate does not move the opener.
        RecordOpener opener(key, Kind::Log);
        Bytes a = *recordSeal(key, Kind::Log, 1, {}, B("x"));
        r.check(!opener.open(9, {}, a) && opener.open(1, {}, a), "a record that fails changes nothing");
    }
    {
        // The HPKE context itself.
        auto kp = kemGenerate();
        KemEnc enc{};
        hpke::Context s, o;
        r.check(kp && hpke::setupBaseS(kp->pk, B("i"), enc, s) && hpke::setupBaseR(enc, kp->seed, B("i"), o), "HPKE contexts");
        vector<vector<Bytes>> out(kThreads);
        together([&](int i) {
            for (int k = 0; k < kEach; k++)
                if (auto c = s.seal({}, Bytes(16))) out[i].push_back(*c);
        });
        set<string> cts;
        for (auto& v : out)
            for (auto& ct : v) cts.insert(b64(ct));
        r.check(cts.size() == (size_t)kThreads * kEach && s.seq == (uint64_t)kThreads * kEach,
                "HPKE seal by several threads: one nonce each (" + to_string(cts.size()) + ")");
        // One ciphertext opens once: opening it moves the context on.
        atomic<int> once{0};
        int rounds = 0;
        for (int i = 0; i < 50; i++) {
            hpke::Context a, b;
            KemEnc e{};
            if (!hpke::setupBaseS(kp->pk, B("i"), e, a) || !hpke::setupBaseR(e, kp->seed, B("i"), b)) break;
            const Bytes ct = a.seal({}, Bytes(4096)).value_or(Bytes{});
            together([&](int) { if (b.open({}, ct)) once++; });
            rounds++;
        }
        r.check(rounds == 50 && once == 50, "an HPKE ciphertext opens for one of several threads (" + to_string(once.load()) + " of 50)");
    }
}

void runVenueKeyFileTests(Results& r) {
#ifdef _WIN32
    string pid = to_string(_getpid());
#else
    string pid = to_string(getpid());
#endif
    error_code ec;
    fs::path dir = fs::temp_directory_path(ec) / ("ab-e2e-selftest-" + pid);
    fs::remove_all(dir, ec);
    fs::path f = dir / "sub" / "venue-key.json";
    string err;
    auto a = loadOrCreateVenueKey(f, &err);
    r.check((bool)a && fs::exists(f), "venue key created (" + err + ")");
#ifndef _WIN32
    struct stat st{};
    r.check(::stat(f.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600, "venue key file is 0600");
#endif
    {
        // Creating again changes nothing, and says so.
        auto text = [&] {
            ifstream in(f, ios::binary);
            stringstream ss;
            ss << in.rdbuf();
            return ss.str();
        };
        string before = text();
        r.check(fileutil::createOwnerOnly(f, "other") == fileutil::Create::Exists && !before.empty() && text() == before,
                "an existing venue key file is not replaced");
    }
    // Several creators at once: one makes the key, all get it.
    {
        const int kThreads = 8;
        int same = 0, whole = 0, alone = 0;
        const int kRounds = 20;
        for (int round = 0; round < kRounds; round++) {
            fs::path d = dir / ("race" + to_string(round));
            fs::create_directories(d, ec);
            vector<optional<VenueKey>> got(kThreads);
            atomic<int> ready{0};
            vector<thread> ts;
            for (int i = 0; i < kThreads; i++)
                ts.emplace_back([&, i] {
                    ready++;
                    while (ready < kThreads) this_thread::yield();
                    got[i] = loadOrCreateVenueKey(d / "venue-key.json", nullptr);
                });
            for (auto& th : ts) th.join();
            auto kept = loadOrCreateVenueKey(d / "venue-key.json", nullptr);
            if (kept) whole++;
            if (kept && all_of(got.begin(), got.end(), [&](auto& g) { return g && g->sig.pk == kept->sig.pk && g->kem.pk == kept->kem.pk; })) same++;
            if (distance(fs::directory_iterator(d, ec), fs::directory_iterator()) == 1) alone++;
        }
        r.check(whole == kRounds && same == kRounds,
                "concurrent creators all get the venue key in the file (" + to_string(same) + "/" + to_string(kRounds) + ")");
        r.check(alone == kRounds, "concurrent creators leave no other file");
    }
    // What a creator that died has left: gone at the next load, when it is old
    // and has exactly the name of a temp file.
    {
#ifdef _WIN32
        const string stale[] = {"venue-key.json.123.0.tmp", "venue-key.json.4294967295.17.tmp"}, fresh = "venue-key.json.124.0.tmp";
        const string others[] = {"venue-key.json.tmp", "venue-key.json.12.tmp", "venue-key.json.1.2.3.tmp", "venue-key.json.a.0.tmp",
                                 "venue-key.json.1.2.tmpx", "xvenue-key.json.1.2.tmp", "other.json.1.2.tmp", "venue-key.json.bak"};
        const string folder = "venue-key.json.5.5.tmp";
#else
        const string stale[] = {"venue-key.json.tmp0", "venue-key.json.tmp12345678"}, fresh = "venue-key.json.tmp7";
        const string others[] = {"venue-key.json.tmp", "venue-key.json.tmp123456789", "venue-key.json.tmp12a", "venue-key.json.tmp-1",
                                 "venue-key.json.1.2.tmp", "xvenue-key.json.tmp1", "other.json.tmp1", "venue-key.json.bak"};
        const string folder = "venue-key.json.tmp55";
#endif
        for (bool exists : {true, false}) {
            const fs::path d = dir / (exists ? "stale-load" : "stale-create"), key = d / "venue-key.json";
            fs::create_directories(d / folder, ec);
            if (exists) loadOrCreateVenueKey(key, nullptr);
            const auto old = fs::file_time_type::clock::now() - chrono::hours(2);
            auto put = [&](const string& n, bool aged) {
                ofstream(d / n) << "x";
                if (aged) fs::last_write_time(d / n, old, ec);
            };
            for (auto& n : stale) put(n, true);
            for (auto& n : others) put(n, true);
            put(fresh, false);
            fs::last_write_time(d / folder, old, ec);
            if (!exists) {
                fileutil::removeStaleTemps(key);
                r.check(fs::exists(d / stale[0]), "without the key file no temp file is removed");
            }
            auto k = loadOrCreateVenueKey(key, &err);
            const string tag = exists ? " (load)" : " (create)";
            r.check(k && !fs::exists(d / stale[0]) && !fs::exists(d / stale[1]), "stale temp files of the venue key are removed" + tag);
            r.check(fs::exists(d / fresh) && fs::exists(d / folder) && all_of(begin(others), end(others), [&](auto& n) { return fs::exists(d / n); }),
                    "a new temp file and other files stay" + tag);
        }
    }
#ifdef _WIN32
    // Another process holds the file for a moment, as MoveFileEx or a scanner.
    {
        HANDLE h = CreateFileW(f.wstring().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        thread release([&] { Sleep(300); CloseHandle(h); });
        r.check(h != INVALID_HANDLE_VALUE && loadOrCreateVenueKey(f, &err), "a venue key file that is in use is waited for (" + err + ")");
        release.join();
    }
#endif
    auto b = loadOrCreateVenueKey(f, &err);
    r.check(a && b && a->kem.pk == b->kem.pk && a->sig.pk == b->sig.pk && a->kem.seed.b == b->kem.seed.b &&
                a->sig.mldsaSeed.b == b->sig.mldsaSeed.b && a->sig.edSeed.b == b->sig.edSeed.b,
            "venue key reloads unchanged");
#ifndef _WIN32
    ::chmod(f.c_str(), 0644);
    err.clear();
    r.check(!loadOrCreateVenueKey(f, &err) && err.find("chmod 600") != string::npos,
            "group/other-readable venue key refused with a chmod hint");
    ::chmod(f.c_str(), 0600);
#endif
    {
        // One character of each public key and seed changed: the pairs no
        // longer match. Then the classical format, and no JSON at all.
        ifstream in(f, ios::binary);
        stringstream ss;
        ss << in.rdbuf();
        const string good = ss.str();
        in.close();
        auto refused = [&](const string& body, const string& what) {
            {
                ofstream out(f, ios::binary | ios::trunc);
                out << body;
            }
            err.clear();
            r.check(!loadOrCreateVenueKey(f, &err) && err.find("damaged") != string::npos, what + " refused, not replaced");
            ifstream back(f, ios::binary);
            stringstream bs;
            bs << back.rdbuf();
            r.check(bs.str() == body, what + " left as it was");
        };
        for (const char* key : {"\"seed\":\"", "\"mldsaSeed\":\"", "\"ed25519Seed\":\"", "\"pk\":\""}) {
            for (size_t p = good.find(key); p != string::npos; p = good.find(key, p + 1)) {
                string body = good;
                char& c = body[p + strlen(key)];
                c = c == 'A' ? 'B' : 'A';
                refused(body, string("venue key with a changed ") + key + "...");
            }
        }
        refused(R"({"v":1,"x25519":{"sk":"AAAA","pk":"AAAA"},"ed25519":{"seed":"AAAA","pk":"AAAA"}})",
                "a venue key file without the hybrid keys");
        refused("{not json", "malformed venue key");
    }
    fs::remove_all(dir, ec);
}

optional<TenantPublic> tenantFromJson(const Json& j) {
    TenantPublic t;
    t.tenantId = j.value("tenantId", "");
    if (!fill(t.kem, unb64(j.value("kem", Json()))) || !fill(t.sig, unb64(j.value("sig", Json())))) return nullopt;
    return t;
}
VenuePublic venueFromJson(const Json& j) {
    VenuePublic v;
    fill(v.kem, unb64(j.value("kem", Json())));
    fill(v.sig, unb64(j.value("sig", Json())));
    return v;
}
Json venueJson(const VenuePublic& v) {
    return Json{{"kem", b64(v.kem)}, {"sig", b64(v.sig)}, {"keyId", b64(venueKeyId(v))}};
}

// ---------------------------------------------------------------------------
// published vectors of the parts (scripts/dev/e2e/kat.json, see make-kat.py)

Bytes shaOf(const uint8_t* p, size_t n) {
    Key32 h{};
    return sha256(p, n, h) ? B(h) : Bytes{};
}
Bytes shaOf(const Bytes& b) { return shaOf(b.data(), b.size()); }

void runKat(Results& r, const Json& k) {
    auto get = [](const Json& t, const char* f) { return t.contains(f) ? unb64(t[f]) : Bytes{}; };
    auto name = [](const char* what, const Json& t) { return string(what) + " " + t.value("id", ""); };
    int before = r.checks;
    Bytes ek(AB_MLKEM768_PK), dk(AB_MLKEM768_SK), ct(AB_MLKEM768_CT), ss(32);
    for (auto& t : k["mlkemKeygen"]) {
        Bytes coins = get(t, "coins");
        r.check(coins.size() == 64 && ab_mlkem768_keypair(ek.data(), dk.data(), coins.data()) == 0 &&
                    shaOf(ek) == get(t, "ek") && shaOf(dk) == get(t, "dk"),
                name("ML-KEM-768 keygen", t));
    }
    for (auto& t : k["mlkemEncaps"]) {
        Bytes pk = get(t, "ek"), m = get(t, "m");
        m.resize(32);   // refused keys come without one
        bool ran = pk.size() == ek.size() && ab_mlkem768_encaps(ct.data(), ss.data(), pk.data(), m.data()) == 0;
        r.check(ran == t.value("ok", false), name("ML-KEM-768 encaps", t));
        if (ran) r.check(shaOf(ct) == get(t, "c") && ss == get(t, "k"), name("ML-KEM-768 encaps output", t));
    }
    for (auto& t : k["mlkemDecaps"]) {
        Bytes sk = get(t, "dk"), coins = get(t, "coins"), c = get(t, "c");
        if (coins.size() == 64 && ab_mlkem768_keypair(ek.data(), dk.data(), coins.data()) == 0) sk = dk;
        bool ran = sk.size() == dk.size() && c.size() == ct.size() && ab_mlkem768_decaps(ss.data(), c.data(), sk.data()) == 0;
        r.check(ran == t.value("ok", false), name("ML-KEM-768 decaps", t));
        if (ran) r.check(ss == get(t, "k"), name("ML-KEM-768 decaps output", t));
    }
    int mlkem = r.checks - before;
    before = r.checks;
    Bytes pk(AB_MLDSA44_PK), sk(AB_MLDSA44_SK), sig(AB_MLDSA44_SIG);
    for (auto& t : k["mldsaKeygen"]) {
        Bytes seed = get(t, "seed");
        r.check(seed.size() == 32 && ab_mldsa44_keypair(pk.data(), sk.data(), seed.data()) == 0 &&
                    shaOf(pk) == get(t, "pk") && shaOf(sk) == get(t, "sk"),
                name("ML-DSA-44 keygen", t));
    }
    for (auto& t : k["mldsaSign"]) {
        Bytes key = get(t, "sk"), seed = get(t, "seed"), msg = get(t, "msg"), ctx = get(t, "ctx"), rnd = get(t, "rnd");
        rnd.resize(32);   // zeros = deterministic
        bool haveSeed = seed.size() == 32;
        if (haveSeed) {
            r.check(ab_mldsa44_keypair(pk.data(), sk.data(), seed.data()) == 0 && shaOf(pk) == get(t, "pk"),
                    name("ML-DSA-44 sign, key", t));
            key = sk;
        }
        bool ran = key.size() == sk.size() &&
                   ab_mldsa44_sign(sig.data(), msg.data(), msg.size(), ctx.data(), ctx.size(), rnd.data(), key.data()) == 0;
        r.check(ran == t.value("ok", false), name("ML-DSA-44 sign", t));
        if (!ran) continue;
        r.check(shaOf(sig) == get(t, "sig"), name("ML-DSA-44 sign output", t));
        if (haveSeed)
            r.check(ab_mldsa44_verify(sig.data(), msg.data(), msg.size(), ctx.data(), ctx.size(), pk.data()) == 0,
                    name("ML-DSA-44 sign, verify", t));
    }
    for (auto& t : k["mldsaVerify"]) {
        Bytes key = unb64(k["mldsaPublicKeys"][t.value("pk", 0)]), msg = get(t, "msg"), ctx = get(t, "ctx"), s = get(t, "sig");
        bool ok = key.size() == pk.size() && s.size() == sig.size() &&
                  ab_mldsa44_verify(s.data(), msg.data(), msg.size(), ctx.data(), ctx.size(), key.data()) == 0;
        r.check(ok == t.value("ok", false), name("ML-DSA-44 verify", t));
    }
    int mldsa = r.checks - before;
    before = r.checks;
    for (auto& t : k["xwing"]) {
        Secret32 seed = S(get(t, "sk")), out, back;
        Bytes eseed = get(t, "eseed");
        KemEnc enc{};
        auto kp = kemFromSeed(seed);
        r.check(kp && shaOf(B(kp->pk)) == get(t, "pk"), "X-Wing pk");
        r.check(kp && kemEncap(kp->pk, enc, out, &eseed) && shaOf(B(enc)) == get(t, "ct") && B(out) == get(t, "ss"), "X-Wing encapsulate");
        r.check(kemDecap(seed, enc, back) && B(back) == get(t, "ss"), "X-Wing decapsulate");
    }
    int xwing = r.checks - before;
    before = r.checks;
    {
        const Json& c = k["composite"];
        Bytes m = get(c, "m"), ctx = get(c, "ctx"), seeds = get(c, "sk");
        SigPublic pub;
        Signature s, sc, own;
        r.check(fill(pub, get(c, "pk")) && fill(s, get(c, "s")) && fill(sc, get(c, "sWithContext")) && seeds.size() == 64, "RFC 10073 vector sizes");
        seeds.resize(64);
        r.check(sigVerify(pub, m, s), "RFC 10073 s");
        r.check(sigVerify(pub, m, sc, ctx), "RFC 10073 sWithContext");
        r.check(!sigVerify(pub, m, sc) && !sigVerify(pub, m, s, ctx), "RFC 10073: the context counts");
        for (auto& [what, bad] : brokenSigs(s, sc)) r.check(!sigVerify(pub, m, bad), "RFC 10073: " + what + " fails");
        auto kp = sigFromSeeds(S(Bytes(seeds.begin(), seeds.begin() + 32)), S(Bytes(seeds.begin() + 32, seeds.end())));
        r.check(kp && kp->pk == pub, "RFC 10073 sk gives pk");
        r.check(kp && sigSign(*kp, m, own, ctx) && sigVerify(pub, m, own, ctx), "RFC 10073 sk signs");
        // Ed25519 is deterministic, so that half must be the published one.
        r.check(kp && sigSign(*kp, m, own) && equal(own.end() - 64, own.end(), s.end() - 64), "RFC 10073 Ed25519 half");
    }
    cout << "part vectors: ML-KEM-768 " << mlkem << ", ML-DSA-44 " << mldsa << ", X-Wing " << xwing
         << ", RFC 10073 " << (r.checks - before) << " checks" << endl;
}

// ---------------------------------------------------------------------------
// vectors of the whole suite (scripts/dev/e2e/e2e-vectors.json)
//
// No published vectors use 0x647a with AES-256-GCM, and none can know these
// formats. This file was written once by make-vectors; C++ and the browser
// both recompute it. Every input is fixed, so all of it except the
// signatures (which are randomised) comes out the same each time.

Secret32 fixedSecret(const string& label) {
    Bytes in = B("anchorbolt test vector: " + label);
    return S(shaOf(in));
}

bool makeSuiteVectors(Json& out) {
    TenantKeys t;
    auto tk = kemFromSeed(fixedSecret("tenant kem"));
    auto ts = sigFromSeeds(fixedSecret("tenant ml-dsa"), fixedSecret("tenant ed25519"));
    auto nk = kemFromSeed(fixedSecret("next kem"));
    auto ns = sigFromSeeds(fixedSecret("next ml-dsa"), fixedSecret("next ed25519"));
    auto vk = kemFromSeed(fixedSecret("venue kem"));
    auto vs = sigFromSeeds(fixedSecret("venue ml-dsa"), fixedSecret("venue ed25519"));
    if (!tk || !ts || !nk || !ns || !vk || !vs) return false;
    t.sec.pub = TenantPublic{"tenant-vectors", tk->pk, ts->pk};
    t.sec.kemSeed = tk->seed;
    t.sign = TenantSigningKey{"tenant-vectors", *ts};
    VenueKey venue{*vk, *vs};
    VenuePublic vp = venuePublic(venue);

    out["about"] = "Vectors of the whole AnchorBolt E2E suite, written by `anchorbolt e2e-selftest make-vectors`. "
                   "The keys are fixed test keys. Bytes are base64url.";
    out["suite"] = Json{{"kem", kKemMlkem768X25519}, {"kdf", kKdfHkdfSha256}, {"aead", kAeadAes256Gcm}, {"sig", kSigMldsa44Ed25519}};
    out["tenant"] = Json{{"tenantId", t.sec.pub.tenantId}, {"kem", b64(tk->pk)}, {"sig", b64(ts->pk)},
                         {"decryptKey", b64(exportTenantSecret(t.sec))}, {"signingKey", b64(exportTenantSigningKey(t.sign))},
                         {"keyId", b64(keyId(t.sec.pub))}, {"pairingCode", pairingCode(t.sec.pub)}};
    out["venue"] = venueJson(vp);
    out["venue"]["mldsaSeed"] = b64(B(vs->mldsaSeed));
    out["venue"]["ed25519Seed"] = b64(B(vs->edSeed));
    out["cert"] = Json{{"appId", "app-vectors"}, {"generation", 3}, {"bytes", b64(makeCert(t, "app-vectors", vp, 3))}};
    Rotation rot;
    rot.tenantId = t.sec.pub.tenantId;
    rot.generation = 2;
    rot.newKem = nk->pk;
    rot.newSig = ns->pk;
    rot.timeMs = 1766300000000LL;
    out["rotation"] = Json{{"generation", 2}, {"timeMs", rot.timeMs}, {"newKem", b64(rot.newKem)}, {"newSig", b64(rot.newSig)},
                           {"bytes", b64(signRotation(rot, t.sec.pub, t.sign))}};

    Json envs = Json::array();
    uint64_t seq = 9007199254740993ULL;   // above 2^53
    for (uint8_t k = 1; k <= 8; k++) {
        Meta m{t.sec.pub.tenantId, "app-vectors", (Kind)k, seq++, 1766300000000LL + k};
        string text = k == 1 ? "" : string("vector ") + kindName((Kind)k) + " / \xe8\xa8\x98\xe9\x8c\xb2";
        Bytes eseed = B(fixedSecret("eseed ml-kem " + to_string(k))), x = B(fixedSecret("eseed x25519 " + to_string(k)));
        eseed.insert(eseed.end(), x.begin(), x.end());
        Envelope e;
        e.keyId = keyId(t.sec.pub);
        e.venueKeyId = venueKeyId(vp);
        Bytes aad = buildAad(m, e.keyId);
        hpke::Context ctx;
        if (!hpke::setupBaseS(t.sec.pub.kem, infoFor(m.kind), e.enc, ctx, &eseed)) return false;
        auto ct = ctx.seal(aad, B(text));
        if (!ct) return false;
        e.ct = *ct;
        if (!sigSign(venue.sig, envelopeSigInput(aad, e), e.sig)) return false;
        envs.push_back(Json{{"meta", metaJson(m)}, {"eseed", b64(eseed)}, {"pt", b64(B(text))}, {"aad", b64(aad)},
                            {"key", b64(ctx.key)}, {"baseNonce", b64(ctx.baseNonce)}, {"exporterSecret", b64(ctx.exporterSecret)},
                            {"chunkKey", b64(ctx.exportSecret(B(exportLabel(Export::ChunkKey)), 32))},
                            {"liveKey", b64(ctx.exportSecret(B(exportLabel(Export::LiveKey)), 32))},
                            {"env", b64(encodeEnvelope(e))}});
        // The seq goes through JSON as text: above 2^53 a browser would round it.
        envs.back()["meta"]["seq"] = to_string(m.seq);
    }
    out["envelopes"] = envs;
    Json recs = Json::array();
    for (uint64_t c : {(uint64_t)0, (uint64_t)1, (uint64_t)9007199254740993ULL}) {
        Bytes header = B("header " + to_string(c)), pt = B("record " + to_string(c));
        Secret32 key = fixedSecret("record key");
        auto ct = recordSeal(key, Kind::Live, c, header, pt);
        if (!ct) return false;
        recs.push_back(Json{{"key", b64(B(key))}, {"kind", (int)Kind::Live}, {"counter", to_string(c)},
                            {"header", b64(header)}, {"pt", b64(pt)}, {"ct", b64(*ct)}});
    }
    out["records"] = recs;
    return true;
}

void runSuiteVectors(Results& r, const Json& file) {
    int before = r.checks;
    // Recompute the whole file; only the signatures may differ.
    Json own;
    r.check(makeSuiteVectors(own), "suite vectors recomputed");
    auto cut = [](const Json& j) {
        Bytes b = unb64(j);
        b.resize(b.size() > kSignatureLen ? b.size() - kSignatureLen : 0);
        return b;
    };
    for (const char* k : {"suite", "tenant", "venue", "records"}) r.check(own[k] == file.value(k, Json()), string("suite vectors: ") + k);
    for (const char* k : {"cert", "rotation"}) {
        Json a = own[k], b = file.value(k, Json::object());
        r.check(!cut(a["bytes"]).empty() && cut(a["bytes"]) == cut(b["bytes"]), string("suite vectors: ") + k + " bytes");
        a.erase("bytes");
        b.erase("bytes");
        r.check(a == b, string("suite vectors: ") + k);
    }
    const Json fe = file.value("envelopes", Json::array());
    r.check(fe.size() == 8 && own["envelopes"].size() == 8, "suite vectors: 8 envelopes");
    for (size_t i = 0; i < fe.size() && i < own["envelopes"].size(); i++) {
        Json a = own["envelopes"][i], b = fe[i];
        r.check(!cut(a["env"]).empty() && cut(a["env"]) == cut(b["env"]), "suite vectors: envelope bytes " + to_string(i));
        a.erase("env");
        b.erase("env");
        r.check(a == b, "suite vectors: envelope " + to_string(i) + " key, nonce, exports");
    }
    // The file's own signatures verify and its envelopes open.
    auto t = tenantFromJson(file.value("tenant", Json::object()));
    r.check((bool)t, "suite vectors: tenant");
    if (!t) return;
    auto sec = importTenantSecret(unb64(file["tenant"]["decryptKey"]), *t);
    auto cert = verifyVenueCert(unb64(file["cert"]["bytes"]), *t, file["cert"]["appId"], seen(3, venueFromJson(file["venue"])));
    r.check(sec && importTenantSigningKey(unb64(file["tenant"]["signingKey"]), *t), "suite vectors: exported tenant keys import");
    r.check((bool)cert && !verifyVenueCert(unb64(file["cert"]["bytes"]), *t, file["cert"]["appId"], seen(4, venueFromJson(file["venue"]))), "suite vectors: cert, generation 3");
    r.check(verifyRotation(unb64(file["rotation"]["bytes"]), *t, 1) && !verifyRotation(unb64(file["rotation"]["bytes"]), *t, 2),
            "suite vectors: rotation to generation 2");
    if (!sec || !cert) return;
    for (auto& e : fe) {
        Json mj = e["meta"];
        mj["seq"] = strtoull(mj.value("seq", "0").c_str(), nullptr, 10);
        auto pt = open(metaFrom(mj), unb64(e["env"]), *sec, *cert);
        r.check(pt && *pt == unb64(e["pt"]), "suite vectors: envelope seq " + e["meta"].value("seq", "") + " opens");
    }
    cout << "suite vectors: " << (r.checks - before) << " checks" << endl;
}

// Mean time of each operation, over about half a second each.
int runBench() {
    TenantKeys t = makeTenant("tenant-bench");
    auto venue = venueKeyGenerate();
    if (!venue) return 1;
    auto cert = certify(t, "app-1", venuePublic(*venue));
    if (!cert) return 1;
    bool allOk = true;
    auto time = [&](const string& name, auto f) {
        using clock = chrono::steady_clock;
        int n = 0;
        auto t0 = clock::now();
        double ms = 0;
        do {
            if (!f()) allOk = false;
            n++;
            ms = chrono::duration<double, milli>(clock::now() - t0).count();
        } while (ms < 500);
        ostringstream o;
        o.precision(3);
        o << fixed << ms / n;
        cout << "bench: " << name << string(name.size() < 26 ? 26 - name.size() : 1, ' ') << o.str() << " ms (" << n << " runs)" << endl;
    };
    KemEnc enc{};
    Secret32 ss, ss2;
    Signature sig{};
    Bytes msg = randomPayload(1000);
    time("KEM keygen", [&] { return (bool)kemGenerate(); });
    time("KEM encapsulate", [&] { return kemEncap(t.sec.pub.kem, enc, ss); });
    time("KEM decapsulate", [&] { return kemDecap(t.sec.kemSeed, enc, ss2); });
    time("signature keygen", [&] { return (bool)sigGenerate(); });
    time("sign", [&] { return sigSign(venue->sig, msg, sig); });
    time("verify", [&] { return sigVerify(venue->sig.pk, msg, sig); });
    for (size_t n : {(size_t)1024, (size_t)262144}) {
        Meta m{"tenant-bench", "app-1", Kind::Log, 1, 1766300000000LL};
        Bytes pt = randomPayload(n), env;
        string of = " " + to_string(n / 1024) + " KiB";
        time("seal" + of, [&] { auto e = seal(m, t.sec.pub, *venue, pt); if (e) env = *e; return (bool)e; });
        time("open" + of, [&] { return (bool)open(m, env, t.sec, *cert); });
    }
    return allOk ? 0 : 1;
}

// ---------------------------------------------------------------------------
// cross tests with the browser module (scripts/dev/e2e-smoke.sh)

Json recordsJson(const Secret32& key, Kind kind, int n, const string& label) {
    RecordSealer s(key, kind);
    Json arr = Json::array();
    for (int i = 0; i < n; i++) {
        // A live-like header: step, width, crop (x, y, w, h).
        Bytes header = H("02" "0780" "0010002001000100");
        header.push_back((uint8_t)i);
        Bytes pt = i == 2 ? randomPayload(70000) : B(label + " record " + to_string(i) + " / 記録");
        Bytes ct;
        auto c = s.seal(header, pt, ct);
        if (!c) break;
        arr.push_back(Json{{"counter", *c}, {"header", b64(header)}, {"ct", b64(ct)}, {"pt", b64(pt)}});
    }
    return arr;
}

int crossSeal(const vector<string>& a) {
    if (a.size() != 4) { cerr << "usage: e2e-selftest cross-seal <tenant.json> <out.json> <state.json>\n"; return 2; }
    Results r;
    auto tj = readJson(a[1]);
    auto tenant = tj ? tenantFromJson(*tj) : nullopt;
    r.check((bool)tenant, "tenant.json readable");
    if (!tenant) return r.report("cross-seal");
    r.check(b64(keyId(*tenant)) == tj->value("keyId", ""), "key_id matches the browser's");
    r.check(pairingCode(*tenant) == tj->value("pairingCode", ""), "pairing code matches the browser's");
    Bytes browserNonce = unb64(tj->value("browserNonce", Json()));

    auto venue = venueKeyGenerate();
    TenantKeys cppTenant = makeTenant("cpp-tenant");
    r.check((bool)venue, "venue keygen");
    if (!venue) return r.report("cross-seal");
    VenuePublic vp = venuePublic(*venue);

    Json out;
    out["venue"] = venueJson(vp);
    out["keyId"] = b64(keyId(*tenant));
    out["pairingCode"] = pairingCode(*tenant);
    Json envs = Json::array();
    int seq = 0;
    for (uint8_t k = 1; k <= 8; k++) {
        for (string text : {string(""), string("hello"), string("日本語のログ行 ✓"), string("")}) {
            Meta m{tenant->tenantId, "app-" + to_string(k), (Kind)k, (uint64_t)seq++,
                   1766300000000LL + seq};
            Bytes pt = text.empty() && seq % 2 ? randomPayload(100000) : B(text);
            auto env = seal(m, *tenant, *venue, pt);
            r.check((bool)env, "seal kind " + to_string(k));
            if (env) envs.push_back(Json{{"meta", metaJson(m)}, {"env", b64(*env)}, {"pt", b64(pt)}});
        }
    }
    out["envelopes"] = envs;
    {
        Meta m{tenant->tenantId, "app-1", Kind::Log, 1000, 1766300001000LL};
        Secret32 key;
        auto env = seal(m, *tenant, *venue, B("chunk stream 1"), Export::ChunkKey, &key);
        r.check((bool)env, "chunk setup seal");
        out["chunk"] = Json{{"meta", metaJson(m)}, {"env", b64(env.value_or(Bytes{}))},
                            {"pt", b64(B("chunk stream 1"))},
                            {"records", recordsJson(key, Kind::Log, 4, "chunk")}};
    }
    {
        Meta m{tenant->tenantId, "app-1", Kind::Live, 1, 1766300002000LL};
        Secret32 key;
        auto env = liveSetupSeal(m, *tenant, *venue, browserNonce, key);
        r.check((bool)env, "live setup seal");
        out["live"] = Json{{"meta", metaJson(m)}, {"env", b64(env.value_or(Bytes{}))},
                           {"records", recordsJson(key, Kind::Live, 4, "live")}};
    }
    // Venue binding: venue A signs an envelope claiming "app-b", an app the
    // browser has certified only venue B for. The browser must refuse it.
    {
        auto venueB = venueKeyGenerate();
        r.check((bool)venueB, "venue B keygen");
        if (venueB) {
            Meta m{tenant->tenantId, "app-b", Kind::Event, 9, 1766300002500LL};
            auto env = seal(m, *tenant, *venue, B("not from app-b"));
            out["venueB"] = venueJson(venuePublic(*venueB));
            out["impostor"] = Json{{"meta", metaJson(m)}, {"env", b64(env.value_or(Bytes{}))}};
        }
    }
    // C++ as the signer for the browser to verify: a venue cert and a
    // rotation statement under cppTenant.
    {
        TenantKeys next = makeTenant(cppTenant.sec.pub.tenantId);
        Rotation rot;
        rot.tenantId = cppTenant.sec.pub.tenantId;
        rot.generation = 7;
        rot.newKem = next.sec.pub.kem;
        rot.newSig = next.sec.pub.sig;
        rot.timeMs = 1766300003000LL;
        out["cppTenant"] = Json{{"tenantId", cppTenant.sec.pub.tenantId},
                                {"kem", b64(cppTenant.sec.pub.kem)},
                                {"sig", b64(cppTenant.sec.pub.sig)},
                                {"keyId", b64(keyId(cppTenant.sec.pub))},
                                {"pairingCode", pairingCode(cppTenant.sec.pub)}};
        out["certByCpp"] = b64(makeCert(cppTenant, "app-cpp", vp, 4));
        out["rotationByCpp"] = b64(signRotation(rot, cppTenant.sec.pub, cppTenant.sign));
    }
    // A nonce for the browser's live setup (C++ plays the browser there).
    Bytes cppNonce = randomPayload(24);
    out["cppNonce"] = b64(cppNonce);

    Json state{{"venue", venueJson(vp)},
               {"cppTenant", Json{{"tenantId", cppTenant.sec.pub.tenantId},
                                  {"kem", b64(cppTenant.sec.pub.kem)},
                                  {"sig", b64(cppTenant.sec.pub.sig)},
                                  {"decryptKey", b64(exportTenantSecret(cppTenant.sec))},
                                  {"signingKey", b64(exportTenantSigningKey(cppTenant.sign))}}},
               {"cppNonce", b64(cppNonce)}};
    r.check(writeJson(a[2], out), "write out.json");
    r.check(writeJson(a[3], state), "write state.json");
    cout << "cross-seal: " << envs.size() << " envelopes, 4 chunk records, 4 live records" << endl;
    return r.report("cross-seal");
}

int crossOpen(const vector<string>& a) {
    if (a.size() != 4) { cerr << "usage: e2e-selftest cross-open <state.json> <tenant.json> <js-out.json>\n"; return 2; }
    Results r;
    auto sj = readJson(a[1]);
    auto tj = readJson(a[2]);
    auto jj = readJson(a[3]);
    r.check(sj && tj && jj, "input files readable");
    if (!sj || !tj || !jj) return r.report("cross-open");
    auto jsTenant = tenantFromJson(*tj);
    r.check((bool)jsTenant, "browser tenant public key");

    VenuePublic venue = venueFromJson((*sj)["venue"]);
    TenantKeys cppTenant;
    {
        const Json& ct = (*sj)["cppTenant"];
        auto pub = tenantFromJson(ct);
        auto sec = pub ? importTenantSecret(unb64(ct["decryptKey"]), *pub) : nullopt;
        auto sign = pub ? importTenantSigningKey(unb64(ct["signingKey"]), *pub) : nullopt;
        r.check(sec && sign, "cppTenant reloads");
        if (!sec || !sign) return r.report("cross-open");
        cppTenant.sec = *sec;
        cppTenant.sign = *sign;
    }
    Bytes cppNonce = unb64((*sj)["cppNonce"]);

    // The browser's own "venue" key signed these.
    VenuePublic jsVenue = venueFromJson((*jj)["venue"]);
    r.check(b64(venueKeyId(jsVenue)) == (*jj)["venue"].value("keyId", ""), "venue key id matches the browser's");
    // C++ holds cppTenant here, so it certifies the browser's venue key for
    // each app the browser sealed for (what the admin's browser does on pairing).
    auto certFor = [&](const string& appId, const VenuePublic& v) {
        return certify(cppTenant, appId, v);
    };

    int opened = 0;
    for (auto& e : (*jj)["envelopes"]) {
        Meta m = metaFrom(e["meta"]);
        Bytes env = unb64(e["env"]), pt = unb64(e["pt"]);
        string tag = "js envelope seq " + to_string(m.seq);
        auto cv = certFor(m.appId, jsVenue);
        r.check((bool)cv, tag + " cert");
        if (!cv) continue;
        const VerifiedVenue& jsVenueCert = *cv;
        r.check(verifyEnvelope(m, env, jsVenueCert), tag + " verify");
        auto o = open(m, env, cppTenant.sec, jsVenueCert);
        r.check(o && *o == pt, tag + " open");
        if (o && *o == pt) opened++;
        if (!env.empty()) {
            for (size_t off : {(size_t)3, (size_t)30, env.size() / 2, env.size() - 2490, env.size() - 70, env.size() - 1}) {
                Bytes t = env;
                t[off] ^= 0x01;
                r.check(!open(m, t, cppTenant.sec, jsVenueCert), tag + " flipped byte " + to_string(off) + " fails");
            }
            Meta mm = m;
            mm.seq++;
            r.check(!open(mm, env, cppTenant.sec, jsVenueCert), tag + " other seq fails");
            auto ov = certFor(m.appId, venue);
            r.check(ov && !open(m, env, cppTenant.sec, *ov), tag + " other venue key fails");
        }
    }
    auto streams = [&](const char* name, Kind kind, bool live) {
        const Json& s = (*jj)[name];
        Meta m = metaFrom(s["meta"]);
        Bytes env = unb64(s["env"]);
        Secret32 key;
        bool ok = false;
        auto cv = certFor(m.appId, jsVenue);
        r.check((bool)cv, string(name) + " cert");
        if (!cv) return;
        const VerifiedVenue& jsVenueCert = *cv;
        if (live) {
            auto k = liveSetupOpen(m, env, cppTenant.sec, jsVenueCert, cppNonce);
            ok = (bool)k;
            if (k) key = *k;
            Bytes other = cppNonce;
            other[1] ^= 1;
            r.check(!liveSetupOpen(m, env, cppTenant.sec, jsVenueCert, other), string(name) + " setup with another nonce fails");
        } else {
            auto o = open(m, env, cppTenant.sec, jsVenueCert, Export::ChunkKey, &key);
            ok = o && *o == unb64(s["pt"]);
        }
        r.check(ok, string(name) + " setup opens");
        RecordOpener op(key, kind);
        for (auto& rec : s["records"]) {
            uint64_t c = rec.value("counter", (uint64_t)0);
            Bytes hdr = unb64(rec["header"]), ct = unb64(rec["ct"]);
            Bytes hdr2 = hdr;
            if (!hdr2.empty()) hdr2[0] ^= 1;
            r.check(!recordOpen(key, kind, c, hdr2, ct), string(name) + " record " + to_string(c) + " with a changed header fails");
            r.check(!recordOpen(key, kind, c + 1, hdr, ct), string(name) + " record " + to_string(c) + " under another counter fails");
            auto pt = op.open(c, hdr, ct);
            r.check(pt && *pt == unb64(rec["pt"]), string(name) + " record " + to_string(c) + " opens");
        }
    };
    streams("chunk", Kind::Log, false);
    streams("live", Kind::Live, true);

    // Venue binding: the browser's venue A signed an envelope claiming
    // "js-impostor", an app certified here for venue B only.
    {
        const Json& im = (*jj)["impostor"];
        Meta m = metaFrom(im["meta"]);
        Bytes env = unb64(im["env"]);
        VenuePublic vb = venueFromJson((*jj)["venueB"]);
        auto cB = certFor(m.appId, vb);
        r.check(cB && !verifyEnvelope(m, env, *cB) && !open(m, env, cppTenant.sec, *cB),
                "impostor: venue B's cert for js-impostor refuses venue A's envelope");
        auto cA = certFor("js-1", jsVenue);
        r.check(cA && !verifyEnvelope(m, env, *cA) && !open(m, env, cppTenant.sec, *cA),
                "impostor: venue A's cert for js-1 refuses its envelope claiming js-impostor");
    }

    // The browser's tenant signed a venue cert for our venue and a rotation.
    if (jsTenant) {
        auto c = verifyVenueCert(unb64((*jj)["cert"]), *jsTenant, "app-1", seen(5, venue));
        r.check(c && c->venue().kem == venue.kem && c->venue().sig == venue.sig && c->appId() == "app-1" &&
                    c->generation() == 5,
                "browser-made venue cert verifies");
        r.check(!verifyVenueCert(unb64((*jj)["cert"]), *jsTenant, "app-1", seen(6, venue)), "browser venue cert refused below generation 6");
        r.check(!verifyVenueCert(unb64((*jj)["cert"]), *jsTenant, "app-1", seen(5, jsVenue)), "browser venue cert refused for another venue key at generation 5");
        // The browser exported its tenant's two secrets.
        auto sec = importTenantSecret(unb64((*jj)["decryptKey"]), *jsTenant);
        auto sign = importTenantSigningKey(unb64((*jj)["signingKey"]), *jsTenant);
        r.check(sec && sign, "the browser's exported tenant keys import");
        r.check(!importTenantSecret(unb64((*jj)["signingKey"]), *jsTenant) &&
                    !importTenantSigningKey(unb64((*jj)["decryptKey"]), *jsTenant),
                "the browser's exported tenant keys do not import as each other");
        Bytes cb = unb64((*jj)["cert"]);
        if (!cb.empty()) { cb[cb.size() / 2] ^= 1; }
        r.check(!verifyVenueCert(cb, *jsTenant, "app-1", kNoCert), "changed browser venue cert fails");
        auto rot = verifyRotation(unb64((*jj)["rotation"]), *jsTenant, 1);
        r.check(rot && rot->generation == 2, "browser-made rotation verifies (generation 2 over 1)");
        r.check(!verifyRotation(unb64((*jj)["rotation"]), *jsTenant, 2), "browser rotation refused at generation 2");
    }
    cout << "cross-open: " << opened << " browser envelopes opened" << endl;
    return r.report("cross-open");
}

} // namespace

int cmdSelftest(const vector<string>& args) {
    if (!init()) {
        cerr << "e2e-selftest: PSA crypto did not initialise" << endl;
        return 1;
    }
    if (!args.empty() && args[0] == "cross-seal") return crossSeal(args);
    if (!args.empty() && args[0] == "cross-open") return crossOpen(args);
    if (args.size() == 2 && args[0] == "venue-key") {
        string err;
        auto v = loadOrCreateVenueKey(args[1], &err);
        if (!v) { cerr << "e2e-selftest: " << err << endl; return 1; }
        cout << hex(venueKeyId(venuePublic(*v))) << endl;
        return 0;
    }
    if (args.size() == 2 && args[0] == "make-vectors") {
        Json out;
        bool ok = makeSuiteVectors(out) && writeJson(args[1], out);
        cout << (ok ? "wrote " : "could not write ") << args[1] << endl;
        return ok ? 0 : 1;
    }
    if (args.size() == 1 && args[0] == "--bench") return runBench();
    vector<string> files;
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i] == "--vectors" && i + 1 < args.size()) files.push_back(args[++i]);
        else {
            cerr << "usage: anchorbolt e2e-selftest [--vectors <file>]...\n"
                    "       anchorbolt e2e-selftest --bench\n"
                    "       anchorbolt e2e-selftest make-vectors <out.json>\n"
                    "       anchorbolt e2e-selftest cross-seal <tenant.json> <out.json> <state.json>\n"
                    "       anchorbolt e2e-selftest cross-open <state.json> <tenant.json> <js-out.json>\n";
            return 2;
        }
    }
    Results r;
    int encs = 0, vecs = 0;
    for (auto& v : embeddedVectors()) runHpkeVector(r, v, nullptr);
    for (auto& f : files) {
        auto vj = readJson(f);
        bool known = vj && (vj->is_array() || (vj->is_object() && (vj->contains("kat") || vj->contains("suite"))));
        r.check(known, "vectors file readable: " + f);
        if (!known) continue;
        if (vj->is_object()) {
            if (vj->contains("kat")) runKat(r, *vj);
            else runSuiteVectors(r, *vj);
            continue;
        }
        for (auto& v : *vj) {
            if (v.value("mode", -1) != 0 || v.value("kdf_id", 0) != kKdfHkdfSha256) continue;
            runHpkeVector(r, v, &encs);
            vecs++;
        }
    }
    if (vecs) {
        cout << "hpke vectors: " << vecs << " Base-mode suites, " << encs << " encryptions" << endl;
    }
    int before = r.checks;
    runEd25519Vectors(r);
    runEd25519EdgeTests(r);
    runHybridTests(r);
    runLowOrderTests(r);
    runFormatTests(r);
    runTenantSecretTests(r);
    runEnvelopeTests(r);
    runStatementTests(r);
    runCounterTests(r);
    runVenueKeyFileTests(r);
    cout << "other checks: " << (r.checks - before) << endl;
    return r.report("e2e-selftest");
}

} // namespace e2e
