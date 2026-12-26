// `anchorbolt e2e-selftest` (not in the help): known-answer and negative
// tests of the E2E core, and the C++ half of scripts/dev/e2e-smoke.sh.
//
//   anchorbolt e2e-selftest [--vectors <file.json>]... [--bench]
//   anchorbolt e2e-selftest make-vectors <e2e-vectors.json>
//   anchorbolt e2e-selftest cross-seal <tenant.json> <out.json> <state.json>
//   anchorbolt e2e-selftest cross-open <state.json> <tenant.json> <js-out.json>
//
// --vectors takes the files of scripts/dev/e2e/: HPKE vectors, kat.json (the
// parts: ML-KEM-768, ML-DSA-44, X-Wing, the RFC 10073 composite) and
// e2e-vectors.json (this suite as a whole, written by make-vectors). --bench
// times the operations instead of testing.
//
// Exit 0 when every check passed, 1 otherwise, 2 on a usage error.

#include "E2E.h"
#include "E2ETest.h"
#include "JsonSafe.h"
#include "pqc/pqc.h"

#include "monocypher-ed25519.h"

#include <TrussC.h>   // tc::Json

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <type_traits>

using namespace std;
using tc::Json;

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

constexpr array<uint8_t, 9> kKinds{1, 2, 3, 4, 5, 6, 7, 8, 10};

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
        return jsafe::parseOrThrow(in);
    } catch (...) {
        return nullopt;
    }
}
void wipeText(string& s) { if (!s.empty()) wipe(&s[0], s.size()); }

bool writeJson(const string& path, const Json& j) {
    ofstream out(path, ios::binary | ios::trunc);
    string text = j.dump(1);
    out << text << "\n";
    wipeText(text);
    return (bool)out;
}

Json metaJson(const Meta& m) {
    return Json{{"tenantId", m.tenantId}, {"appId", m.appId}, {"kind", (int)m.kind},
                {"seq", to_string(m.seq)}, {"timeMs", m.timeMs}};
}
Meta metaFrom(const Json& j) {
    Meta m;
    m.tenantId = j.value("tenantId", "");
    m.appId = j.value("appId", "");
    m.kind = (Kind)j.value("kind", 0);
    m.seq = j.contains("seq") && j["seq"].is_string()
                ? stoull(j["seq"].get<string>()) : j.value("seq", (uint64_t)0);
    m.timeMs = j.value("timeMs", (int64_t)0);
    return m;
}

Json headerJson(const RecordHeader& h) {
    return Json{{"tenantId", h.tenantId}, {"appId", h.appId}, {"kind", (int)h.kind},
                {"seq", to_string(h.seq)}, {"atMs", h.atMs}, {"ek", b64(h.ek)}};
}
RecordHeader headerFrom(const Json& j) {
    Meta m = metaFrom(j);
    RecordHeader h{m.tenantId, m.appId, m.kind, m.seq, j.value("atMs", (int64_t)0), {}};
    if (!fill(h.ek, unb64(j.at("ek")))) throw runtime_error("invalid epoch id");
    return h;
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
    TenantSecret sec;
    SigPair sign;
    optional<TenantSigningKey> userSign;
};
optional<TenantKeys> tenantKeysFromUserKey(const Secret32& s, const string& id) {
    auto sec = userKeySecret(s, id);
    auto sign = signingKeyFromUserKey(s, id);
    auto seeds = userKeySeeds(s, id);
    auto raw = seeds ? sigFromSeeds(seeds->mldsa, seeds->ed) : nullopt;
    if (!sec || !sign || !raw) return nullopt;
    return TenantKeys{*sec, *raw, *sign};
}

TenantKeys makeTenant(const string& id) {
    auto s = userKeyGenerate();
    auto t = s ? tenantKeysFromUserKey(*s, id) : nullopt;
    if (!t) throw runtime_error("could not make test tenant");
    return *t;
}

void runHkdfTests(Results& r) {
    // RFC 5869 Appendix A, SHA-256 test cases 1, 2 and 3.
    struct V { const char *ikm, *salt, *info, *prk, *okm; };
    const V vs[] = {
        {"0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b",
         "000102030405060708090a0b0c", "f0f1f2f3f4f5f6f7f8f9",
         "077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5",
         "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865"},
        {"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"
         "202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f",
         "606162636465666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e7f"
         "808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9fa0a1a2a3a4a5a6a7a8a9aaabacadaeaf",
         "b0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0c1c2c3c4c5c6c7c8c9cacbcccdcecf"
         "d0d1d2d3d4d5d6d7d8d9dadbdcdddedfe0e1e2e3e4e5e6e7e8e9eaebecedeeeff0f1f2f3f4f5f6f7f8f9fafbfcfdfeff",
         "06a6b88c5853361a06104c9ceb35b45cef760014904671014a193f40c15fc244",
         "b11e398dc80327a1c8e7f78c596a49344f012eda2d4efad8a050cc4c19afa97c59045a99cac7827271cb41c65e590e09"
         "da3275600c2f09b8367793a9aca3db71cc30c58179ec3e87c14c01d5c1f3434f1d87"},
        {"0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b", "", "",
         "19ef24a32c717b167f33a91d6f648bdf96596776afdb6377ac434c1c293ccb04",
         "8da4e775a563c18f715f802a063c5a31b8a11f5c5ee1879ec3454e5f3c738d2d9d201395faa4b61a96c8"},
    };
    int i = 0;
    for (auto& v : vs) {
        string tag = "RFC 5869 #" + to_string(++i);
        Bytes ikm = H(v.ikm), salt = H(v.salt), info = H(v.info), want = H(v.okm);
        Bytes prk = hkdfExtract(salt, ikm), expectedPrk = H(v.prk);
        Bytes expanded = hkdfExpand(prk, info, want.size()), combined = hkdf(ikm, salt, info, want.size());
        r.check(prk == expectedPrk, tag + " Extract");
        r.check(expanded == want, tag + " Expand");
        r.check(combined == want, tag + " Extract then Expand");
        wipe(ikm); wipe(prk); wipe(expectedPrk); wipe(want); wipe(expanded); wipe(combined);
    }
    Bytes prk(32, 0x42), shortPrk(31, 0x42);
    auto empty = [&](Bytes out, const string& what) { r.check(out.empty(), what); wipe(out); };
    empty(hkdfExpand(prk, {}, 0), "HKDF Expand refuses L = 0");
    empty(hkdfExpand(prk, {}, 255 * 32 + 1), "HKDF Expand refuses L above limit");
    empty(hkdfExpand(shortPrk, {}, 32), "HKDF Expand refuses a 31-byte PRK");
    empty(hkdf(prk, {}, {}, 0), "HKDF refuses L = 0");
    empty(hkdf(prk, {}, {}, 255 * 32 + 1), "HKDF refuses L above limit");
    Bytes maxExpand = hkdfExpand(prk, {}, 255 * 32), maxHkdf = hkdf(prk, {}, {}, 255 * 32);
    r.check(maxExpand.size() == 255 * 32, "HKDF Expand accepts maximum L");
    r.check(maxHkdf.size() == 255 * 32, "HKDF accepts maximum L");
    Bytes noSalt = hkdf(prk, {}, {}, 32), zeroSalt = hkdf(prk, Bytes(32, 0), {}, 32);
    r.check(noSalt.size() == 32 && noSalt == zeroSalt, "HKDF empty salt equals 32 zero bytes");
    Bytes longPrk(65536, 0x42);
    Key32 hash{};
    bool hashed = sha256(longPrk.data(), longPrk.size(), hash);
    Bytes reduced(hash.begin(), hash.end());
    Bytes longOut = hkdfExpand(longPrk, {}, 32), reducedOut = hkdfExpand(reduced, {}, 32);
    r.check(hashed && longOut.size() == 32 && longOut == reducedOut, "HKDF accepts and normalises a long PRK");
    wipe(longPrk); wipe(hash.data(), hash.size()); wipe(reduced); wipe(longOut); wipe(reducedOut);
    wipe(prk); wipe(shortPrk); wipe(maxExpand); wipe(maxHkdf); wipe(noSalt); wipe(zeroSalt);
}

void runKeysTests(Results& r) {
    TenantKeys t = makeTenant("tenant-keys");
    Bytes keys = encodeKeys(t.sec.pub), layout{0x64, 0x7a};
    layout.insert(layout.end(), t.sec.pub.kem.begin(), t.sec.pub.kem.end());
    layout.push_back(0x00);
    layout.push_back(0x27);
    layout.insert(layout.end(), t.sec.pub.sig.begin(), t.sec.pub.sig.end());
    r.check(keys.size() == 2564 && keys == layout, "keys: suite and public-key bytes in order");
    auto back = decodeKeys(t.sec.pub.tenantId, keys);
    r.check(back && back->tenantId == t.sec.pub.tenantId && back->kem == t.sec.pub.kem && back->sig == t.sec.pub.sig,
            "keys: round trip");
    auto refused = [&](const Bytes& bad, const string& what) {
        r.check(!decodeKeys(t.sec.pub.tenantId, bad), "keys refuses " + what);
    };
    Bytes bad = keys;
    bad.pop_back();
    refused(bad, "one byte short");
    bad = keys; bad.push_back(0);
    refused(bad, "one byte long");
    bad = keys; bad[0] ^= 1;
    refused(bad, "another kem_id");
    bad = keys; bad[2 + kKemPublicLen + 1] ^= 1;
    refused(bad, "another sig_id");
    bad = keys; bad[2] = 0x01; bad[3] = (uint8_t)((bad[3] & 0xf0) | 0x0d);
    refused(bad, "ML-KEM coefficient 3329");
    for (auto& p : lowOrderPoints()) {
        bad = keys;
        copy(p.begin(), p.end(), bad.begin() + 2 + kKemPublicLen - 32);
        refused(bad, "a low-order X25519 half");
    }
    for (const char* h : kRefusedPoints) {
        bad = keys;
        Bytes point = H(h);
        copy(point.begin(), point.end(), bad.end() - 32);
        refused(bad, "an invalid Ed25519 half");
    }
    r.check(!decodeKeys("", keys), "keys refuses an empty tenant id");
    r.check(!decodeKeys(string("\xc0\x80", 2), keys), "keys refuses invalid UTF-8");
    r.check(!decodeKeys(string(65536, 'a'), keys), "keys refuses an oversized tenant id");
}

// These variants contain fixed test keys only.
vector<pair<string, string>> userKeyAccepted(const string& text) {
    string lower = text, upper = text, compact, spaces = text;
    for (char& c : lower) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    for (char& c : upper) if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    compact.reserve(text.size());
    for (char c : text) if (c != '-') compact += c;
    replace(spaces.begin(), spaces.end(), '-', ' ');
    vector<pair<string, string>> out;
    out.emplace_back("lower case", std::move(lower));
    out.emplace_back("upper case", std::move(upper));
    out.emplace_back("no dashes", std::move(compact));
    out.emplace_back("spaces", std::move(spaces));
    return out;
}

vector<pair<string, string>> userKeyRefused(const string& text) {
    vector<pair<string, string>> out;
    auto add = [&](const string& what, auto change) {
        string bad;
        bad.reserve(text.size() + 1);
        bad = text;
        change(bad);
        out.emplace_back(what, std::move(bad));
    };
    auto flip = [](char& c) { c = c == 'A' ? 'B' : 'A'; };
    add("changed check character", [&](string& s) { flip(s[s.size() - 2]); });
    add("changed secret character", [&](string& s) { flip(s[5]); });
    add("abk2 prefix", [](string& s) { s[3] = '2'; });
    add("too short", [](string& s) { wipe(&s.back(), 1); s.pop_back(); });
    add("too long", [](string& s) { s.reserve(s.size() + 1); s += 'A'; });
    add("outside alphabet", [](string& s) { s[5] = '0'; });
    add("non-zero padding bits", [](string& s) {
        const string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
        s.back() = alphabet[alphabet.find(s.back()) | 1];
    });
    return out;
}

void runUserKeyTests(Results& r) {
    Secret32 s;
    for (size_t i = 0; i < s.b.size(); i++) s.b[i] = (uint8_t)i;
    auto seeds = userKeySeeds(s, "tenant-a");
    auto pub = userKeyPublic(s, "tenant-a");
    auto sec = userKeySecret(s, "tenant-a");
    r.check(seeds && pub && sec, "user key derives tenant keys");
    if (!seeds || !pub || !sec) return;
    Bytes ikm = B(s);
    auto manual = [&](const string& id) {
        Bytes salt = B("anchorbolt/user-key/v1");
        salt.push_back((uint8_t)(id.size() >> 8));
        salt.push_back((uint8_t)id.size());
        salt.insert(salt.end(), id.begin(), id.end());
        auto got = userKeySeeds(s, id);
        Bytes kem = hkdf(ikm, salt, B("kem"), 32), ml = hkdf(ikm, salt, B("mldsa"), 32);
        Bytes ed = hkdf(ikm, salt, B("ed25519"), 32);
        r.check(got && kem.size() == 32 && ctEqual(kem.data(), got->kem.data(), 32), "user key hand-built kem salt: " + id);
        r.check(got && ml.size() == 32 && ctEqual(ml.data(), got->mldsa.data(), 32), "user key hand-built mldsa salt: " + id);
        r.check(got && ed.size() == 32 && ctEqual(ed.data(), got->ed.data(), 32), "user key hand-built ed25519 salt: " + id);
        wipe(kem); wipe(ml); wipe(ed);
    };
    for (const string& id : {string("tenant-a"), string("a"), string("ab"), string("\xe8\xa8\x98\xe9\x8c\xb2")}) manual(id);
    wipe(ikm);
    auto kem = kemFromSeed(seeds->kem);
    auto sig = sigFromSeeds(seeds->mldsa, seeds->ed);
    r.check(kem && pub->kem == kem->pk, "user key KEM public key matches its seed");
    r.check(sig && pub->sig == sig->pk, "user key signature public key matches its seeds");
    r.check(sec->pub.tenantId == pub->tenantId && sec->pub.kem == pub->kem && sec->pub.sig == pub->sig &&
            sec->kemSeed.b == seeds->kem.b, "user key secret retains only KEM seed and public keys");
    KemEnc enc{};
    Secret32 shared, back;
    r.check(kemEncap(pub->kem, enc, shared) && kemDecap(sec->kemSeed, enc, back) && shared.b == back.b,
            "user key secret decapsulates for its public key");
    auto otherSeeds = userKeySeeds(s, "tenant-b");
    auto otherPub = userKeyPublic(s, "tenant-b");
    r.check(otherSeeds && otherSeeds->kem.b != seeds->kem.b, "tenant id separates KEM seeds");
    r.check(otherSeeds && otherSeeds->mldsa.b != seeds->mldsa.b, "tenant id separates ML-DSA seeds");
    r.check(otherSeeds && otherSeeds->ed.b != seeds->ed.b, "tenant id separates Ed25519 seeds");
    r.check(otherPub && otherPub->kem != pub->kem && otherPub->sig != pub->sig, "tenant id separates public keys");
    Secret32 another = s;
    another.b[0] ^= 1;
    auto anotherPub = userKeyPublic(another, "tenant-a");
    r.check(anotherPub && anotherPub->kem != pub->kem && anotherPub->sig != pub->sig, "different user keys separate public keys");
    r.check(seeds->kem.b != seeds->mldsa.b && seeds->kem.b != seeds->ed.b && seeds->mldsa.b != seeds->ed.b,
            "user key seed purposes are separated");
    auto a = userKeySeeds(s, "a"), ab = userKeySeeds(s, "ab");
    r.check(a && ab && a->kem.b != ab->kem.b && a->mldsa.b != ab->mldsa.b && a->ed.b != ab->ed.b,
            "user key length-prefixed names differ");
    for (const string& id : {string(), string("\xc0\x80", 2), string(65536, 'a')}) {
        string tag = "user key invalid tenant length " + to_string(id.size());
        r.check(!userKeySeeds(s, id), tag + " seeds");
        r.check(!userKeyPublic(s, id), tag + " public");
        r.check(!userKeySecret(s, id), tag + " secret");
    }
    r.check((bool)userKeySeeds(s, string(65535, 'a')), "user key accepts maximum name length");
    auto fresh = userKeyGenerate(), fresh2 = userKeyGenerate();
    r.check(fresh && fresh2 && fresh->b != fresh2->b, "user key generator makes fresh secrets");

    string text = userKeyText(s);
    r.check(text.size() == 77 && text.compare(0, 5, "abk1-") == 0, "user key text length and prefix");
    if (text.size() != 77) { wipeText(text); return; }
    bool groups = true;
    string compact;
    compact.reserve(58);
    for (size_t i = 5; i < text.size(); i++) {
        if ((i - 5) % 5 == 4) groups = groups && text[i] == '-';
        else { groups = groups && text[i] != '-'; compact += text[i]; }
    }
    r.check(groups && compact.size() == 58, "user key text groups of four and final two");
    auto decoded = userKeyFromText(text);
    r.check(decoded && decoded->b == s.b, "user key text round trip");
    Bytes checkInput = B("anchorbolt/user-key/v1/check");
    checkInput.reserve(checkInput.size() + 32);
    checkInput.insert(checkInput.end(), s.b.begin(), s.b.end());
    Key32 hash{};
    bool hashed = sha256(checkInput.data(), checkInput.size(), hash);
    wipe(checkInput);
    Bytes checked;
    checked.reserve(36);
    checked.insert(checked.end(), s.b.begin(), s.b.end());
    checked.insert(checked.end(), hash.begin(), hash.begin() + 4);
    string expected = base32(checked.data(), checked.size());
    r.check(hashed && compact == expected, "user key text has first four SHA-256 check bytes");
    wipe(checked); wipeText(expected); wipeText(compact);
    auto accepted = userKeyAccepted(text);
    string extra;
    extra.reserve(text.size() + 5);
    extra += "--"; extra += text; extra += "---";
    accepted.emplace_back("extra dashes", std::move(extra));
    for (auto& [what, variant] : accepted) {
        auto got = userKeyFromText(variant);
        r.check(got && got->b == s.b, "user key text accepts " + what);
        wipeText(variant);
    }
    auto refused = userKeyRefused(text);
    refused.emplace_back("no prefix", text.substr(5));
    for (char c : {'1', '8'}) {
        string bad = text;
        bad[5] = c;
        refused.emplace_back(string("outside alphabet ") + c, std::move(bad));
    }
    refused.emplace_back("empty string", "");
    for (auto& [what, variant] : refused) {
        r.check(!userKeyFromText(variant), "user key text refuses " + what);
        wipeText(variant);
    }
    wipeText(text);
    // Without the alphabet check, -1 can decode like 31 here (all-one bytes).
    Secret32 ones;
    ones.b.fill(0xff);
    string allOnes = userKeyText(ones);
    r.check(allOnes.size() == 77, "user key all-one text encoded");
    if (allOnes.size() == 77) {
        for (char c : {'0', '1', '8'}) {
            allOnes[5] = c;
            r.check(!userKeyFromText(allOnes), string("user key alphabet check refuses ") + c);
        }
    }
    wipeText(allOnes);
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
    r.check(B("anchorbolt/e2e/v2/log") == infoFor(Kind::Log), "info for log");
    r.check(B("anchorbolt/e2e/v2/live") == infoFor(Kind::Live), "info for live");
    r.check(kindFromByte(10) == Kind::Key && B("anchorbolt/e2e/v2/key") == infoFor(Kind::Key), "key kind and info");
    r.check(!kindFromByte(0) && !kindFromByte(9) && !kindFromByte(11) && kindFromByte(8) == Kind::Live, "kind enum range (9 is reserved)");
    r.check(!kindName((Kind)9) && infoFor((Kind)9).empty() && buildAad(Meta{"t1", "app", (Kind)9, 1, 1}, H("00")).empty(),
            "kind 9 has no name, info or AAD");

    Secret32 key = S(randomPayload(32));
    r.check(!recordSeal(key, (Kind)9, 0, {}, B("x")) && !recordOpen(key, (Kind)9, 0, {}, Bytes(17)),
            "records refuse kind 9");
    auto keyCt = recordSeal(key, Kind::Key, 0, {}, B("x"));
    r.check(keyCt && recordOpen(key, Kind::Key, 0, {}, *keyCt) == optional<Bytes>(B("x")),
            "record primitive accepts kind key");
    r.check(recordAad((Kind)9, 0, {}).empty(), "record AAD refuses reserved kind");
    RecordSealer reserved(key, (Kind)9);
    Bytes ct;
    r.check(!reserved.seal({}, B("x"), ct), "record sealer refuses kind 9");

    // AAD layout, byte for byte.
    Meta m{"t1", "app", Kind::Thumb, 0x0102030405060708ULL, -2};
    Bytes kid = H("00112233445566778899aabbccddeeff");
    Bytes want = H("02" "0002" "7431" "0003" "617070" "02" "0102030405060708"
                   "fffffffffffffffe" "0010" "00112233445566778899aabbccddeeff");
    r.check(buildAad(m, kid) == want, "AAD layout");
    Meta longId = m;
    longId.appId.assign(70000, 'a');
    r.check(buildAad(longId, kid).empty(), "AAD refuses a 70000-byte app id");
    r.check(recordAad(Kind::Live, 5, H("aabb")) == H("02" "08" "0000000000000005" "0002" "aabb"),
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
    // Each of the four public keys is under key_id and the pairing code:
    // swapping any one of them is noticed.
    const pair<const char*, size_t> parts[] = {{"ML-KEM", 0}, {"X25519", kKemPublicLen - 32},
                                               {"ML-DSA", kKemPublicLen},
                                               {"Ed25519", kKemPublicLen + kSigPublicLen - 32}};
    for (auto& [name, at] : parts) {
        tp2 = tp;
        (at < kKemPublicLen ? tp2.kem[at] : tp2.sig[at - kKemPublicLen]) ^= 1;
        r.check(keyId(tp2) != keyId(tp) && pairingCode(tp2) != pairingCode(tp),
                string("key_id and pairing code depend on the ") + name + " key");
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

void runHpkeRecordTests(Results& r) {
    TenantKeys t = makeTenant("tenant-a");
    TenantKeys other = makeTenant("tenant-a");
    auto openMessage = [&](const Meta& m, const KemEnc& enc, const Bytes& ct, const TenantSecret& to) -> optional<Bytes> {
        hpke::Context ctx;
        if (!hpke::setupBaseR(enc, to.kemSeed, infoFor(m.kind), ctx)) return nullopt;
        return ctx.open(buildAad(m, keyId(to.pub)), ct);
    };

    // Round trip for every kind and a few sizes.
    for (uint8_t k : kKinds) {
        for (size_t n : {(size_t)0, (size_t)1, (size_t)1000, (size_t)100000}) {
            Meta m{"tenant-a", "app-1", (Kind)k, 7, 1766300000000LL};
            Bytes pt = randomPayload(n);
            KemEnc enc{};
            hpke::Context ctx;
            bool made = hpke::setupBaseS(t.sec.pub.kem, infoFor(m.kind), enc, ctx);
            auto ct = made ? ctx.seal(buildAad(m, keyId(t.sec.pub)), pt) : nullopt;
            string tag = string("HPKE ") + kindName((Kind)k) + " " + to_string(n) + " B";
            r.check((bool)ct, tag + " seal");
            if (!ct) continue;
            auto out = openMessage(m, enc, *ct, t.sec);
            r.check(out && *out == pt, tag + " open");
            r.check(ct->size() == n + 16, tag + " size");
            Meta changed = m;
            changed.seq++;
            r.check(!openMessage(changed, enc, *ct, t.sec), tag + " other seq fails");
            changed = m;
            changed.appId = "app-2";
            r.check(!openMessage(changed, enc, *ct, t.sec), tag + " other app fails");
            changed = m;
            changed.tenantId = "tenant-b";
            r.check(!openMessage(changed, enc, *ct, t.sec), tag + " other tenant id fails");
            changed = m;
            changed.timeMs++;
            r.check(!openMessage(changed, enc, *ct, t.sec), tag + " other time fails");
            changed = m;
            changed.kind = k >= 8 ? Kind::Log : (Kind)(k + 1);
            r.check(!openMessage(changed, enc, *ct, t.sec), tag + " other kind fails");
            TenantSecret wrongSeed{t.sec.pub, other.sec.kemSeed};
            r.check(!openMessage(m, enc, *ct, wrongSeed), tag + " wrong tenant private key fails");
            r.check(!openMessage(m, enc, *ct, other.sec), tag + " other tenant key fails");
            // Isolate the kind in info from the kind in AAD.
            hpke::Context wrongInfo;
            bool ready = hpke::setupBaseR(enc, t.sec.kemSeed, infoFor(changed.kind), wrongInfo);
            r.check(ready && !wrongInfo.open(buildAad(m, keyId(t.sec.pub)), *ct), tag + " other info fails");
            for (size_t at : {(size_t)0, kKemEncLen - 32, kKemEncLen - 1}) {
                KemEnc flipped = enc;
                flipped[at] ^= 1;
                r.check(!openMessage(m, flipped, *ct, t.sec), tag + " changed enc fails");
            }
            for (size_t at : {(size_t)0, ct->size() / 2, ct->size() - 1}) {
                Bytes flipped = *ct;
                flipped[at] ^= 1;
                r.check(!openMessage(m, enc, flipped, t.sec), tag + " changed ct fails");
            }
        }
    }

    // Export + records (chunks).
    {
        Meta cm{"tenant-a", "app-1", Kind::Heartbeat, 3, 1766300000000LL};
        KemEnc enc{};
        hpke::Context sender, receiver;
        bool made = hpke::setupBaseS(t.sec.pub.kem, infoFor(cm.kind), enc, sender) &&
                    hpke::setupBaseR(enc, t.sec.kemSeed, infoFor(cm.kind), receiver);
        r.check(made, "chunk HPKE contexts");
        if (!made) return;
        Bytes aad = buildAad(cm, keyId(t.sec.pub));
        auto ce = sender.seal(aad, B("chunk header"));
        r.check((bool)ce, "chunk seal with export");
        auto co = ce ? receiver.open(aad, *ce) : nullopt;
        r.check(co && *co == B("chunk header"), "chunk header opens");
        Bytes chunkS = sender.exportSecret(B(exportLabel(Export::ChunkKey)), 32);
        Bytes chunkR = receiver.exportSecret(B(exportLabel(Export::ChunkKey)), 32);
        Bytes liveS = sender.exportSecret(B(exportLabel(Export::LiveKey)), 32);
        Bytes liveR = receiver.exportSecret(B(exportLabel(Export::LiveKey)), 32);
        r.check(chunkS.size() == 32 && chunkS == chunkR, "chunk-key matches on both ends");
        r.check(liveS.size() == 32 && liveS == liveR, "live-key matches on both ends");
        r.check(liveS != chunkS, "live-key differs from chunk-key");
        Secret32 kS = S(chunkS), kR = S(chunkR), kLive = S(liveR);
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
}

void runEnvelopeTests(Results& r) {
    TenantKeys t = makeTenant("tenant-envelope"), other = makeTenant("tenant-envelope");
    for (uint8_t kind : kKinds) {
        for (size_t n : {size_t(0), size_t(1), size_t(1000), size_t(100000)}) {
            Meta m{t.sec.pub.tenantId, "app", (Kind)kind, 7, -2};
            Bytes pt(n, 0x5a);
            Secret32 sent, received, live;
            Bytes b = sealEnvelope(t.sec.pub, m, pt, Export::ChunkKey, &sent);
            string tag = "envelope " + to_string(kind) + "/" + to_string(n);
            r.check(b.size() == n + 1165, tag + " size");
            auto out = openEnvelope(t.sec, m, b, Export::ChunkKey, &received);
            r.check(out && *out == pt, tag + " opens");
            r.check(out && sent.b == received.b, tag + " chunk-key matches");
            auto livePt = openEnvelope(t.sec, m, b, Export::LiveKey, &live);
            r.check(livePt && live.b != sent.b, tag + " live-key differs");
            auto e = decodeEnvelope(b);
            auto d = e ? decodeEnvelope(encodeEnvelope(*e)) : nullopt;
            r.check(d && e && d->ver == e->ver && d->kemId == e->kemId && d->kdfId == e->kdfId &&
                    d->aeadId == e->aeadId && d->keyId == e->keyId && d->enc == e->enc && d->ct == e->ct,
                    tag + " encode/decode");
        }
    }
    Meta m{t.sec.pub.tenantId, "app", Kind::Log, 1, 123};
    Bytes eseed(64);
    for (size_t i = 0; i < eseed.size(); i++) eseed[i] = (uint8_t)i;
    Bytes b = sealEnvelope(t.sec.pub, m, B("hello"), Export::None, nullptr, &eseed);
    auto e = decodeEnvelope(b);
    r.check((bool)e, "fixed envelope decodes");
    if (!e) return;
    hpke::Context ctx;
    KemEnc enc{};
    bool ready = hpke::setupBaseS(t.sec.pub.kem, infoFor(m.kind), enc, ctx, &eseed);
    auto ct = ready ? ctx.seal(buildAad(m, keyId(t.sec.pub)), B("hello")) : nullopt;
    Bytes layout = H("02647a000100020010"), kid = keyId(t.sec.pub);
    layout.insert(layout.end(), kid.begin(), kid.end());
    layout.insert(layout.end(), enc.begin(), enc.end());
    Bytes len = H("00000015");
    layout.insert(layout.end(), len.begin(), len.end());
    if (ct) layout.insert(layout.end(), ct->begin(), ct->end());
    r.check(ct && b == layout, "envelope layout: version, suite, key_id, enc, ct_len, ct");
    auto refused = [&](const Bytes& bad, const string& what) {
        r.check(!decodeEnvelope(bad), "decode refuses " + what);
        r.check(!openEnvelope(t.sec, m, bad), "open refuses " + what);
    };
    for (uint8_t ver : array<uint8_t, 2>{1, 3}) {
        Bytes bad = b; bad[0] = ver;
        refused(bad, "version " + to_string(ver));
    }
    for (size_t at : {size_t(2), size_t(4), size_t(6)}) {
        Bytes bad = b; bad[at] ^= 1;
        refused(bad, "suite field " + to_string(at));
    }
    for (size_t n : {size_t(15), size_t(17)}) {
        Envelope bad = *e; bad.keyId.resize(n);
        r.check(encodeEnvelope(bad).empty(), "encode refuses key_id length " + to_string(n));
        Bytes wire = b;
        wire[8] = (uint8_t)n;
        if (n == 15) wire.erase(wire.begin() + 9);
        else wire.insert(wire.begin() + 9, 0);
        refused(wire, "key_id length " + to_string(n));
    }
    for (int delta : {-1, 1}) {
        Bytes bad = b; bad[1148] = (uint8_t)(bad[1148] + delta);
        refused(bad, "ct_len delta " + to_string(delta));
    }
    Bytes bad = b; bad.push_back(0); refused(bad, "trailing byte");
    bad = b; bad.pop_back(); refused(bad, "cut ciphertext");
    bad.assign(b.begin(), b.begin() + 100); refused(bad, "cut encapsulation");
    Envelope shortCt = *e; shortCt.ct.resize(15); refused(encodeEnvelope(shortCt), "ct shorter than tag");
    vector<size_t> offsets;
    for (size_t i = 0; i < 25; i++) offsets.push_back(i);
    for (size_t i = 1145; i < 1149; i++) offsets.push_back(i);
    for (size_t i : {size_t(25), size_t(600), size_t(1113), size_t(1144), size_t(1149), b.size() - 1})
        offsets.push_back(i);
    for (size_t i : offsets) {
        bad = b; bad[i] ^= 1;
        r.check(!openEnvelope(t.sec, m, bad), "flipped envelope byte " + to_string(i));
    }
    vector<Meta> changed(5, m);
    changed[0].tenantId += "x"; changed[1].appId += "x"; changed[2].kind = Kind::Thumb;
    changed[3].seq++; changed[4].timeMs++;
    for (size_t i = 0; i < changed.size(); i++)
        r.check(!openEnvelope(t.sec, changed[i], b), "envelope changed metadata " + to_string(i));
    r.check(sealEnvelope(t.sec.pub, changed[0], {}).empty(), "seal refuses another tenant id");
    uint64_t tenantCount = kemDecapCount();
    r.check(!openEnvelope(t.sec, changed[0], b) && kemDecapCount() == tenantCount,
            "wrong tenant metadata refused before decapsulation");
    r.check(!openEnvelope(other.sec, m, b), "another tenant key refused");
    TenantSecret wrongSeed{t.sec.pub, other.sec.kemSeed};
    r.check(!openEnvelope(wrongSeed, m, b), "matching key id but wrong private seed refused");
    for (uint8_t k : array<uint8_t, 4>{0, 9, 11, 255}) {
        Meta invalid = m; invalid.kind = (Kind)k;
        r.check(sealEnvelope(t.sec.pub, invalid, {}).empty(), "seal refuses kind " + to_string(k));
        r.check(!openEnvelope(t.sec, invalid, b), "open refuses kind " + to_string(k));
    }
    for (const string& name : {string(70000, 'a'), string("\xc0\x80", 2)}) {
        Meta invalid = m; invalid.appId = name;
        r.check(sealEnvelope(t.sec.pub, invalid, {}).empty(), "envelope refuses invalid app name on seal");
        r.check(!openEnvelope(t.sec, invalid, b), "envelope refuses invalid app name on open");
    }
    Bytes otherEnvelope = sealEnvelope(other.sec.pub, m, B("hello"));
    uint64_t count = kemDecapCount();
    r.check(!openEnvelope(t.sec, m, otherEnvelope) && kemDecapCount() == count,
            "another recipient envelope does not decapsulate");
    Envelope swapped = *e; swapped.keyId = keyId(other.sec.pub);
    r.check(!openEnvelope(t.sec, m, encodeEnvelope(swapped)) && kemDecapCount() == count,
            "only key_id changed does not decapsulate");
    r.check(openEnvelope(t.sec, m, b).has_value() && kemDecapCount() == count + 1,
            "matching key_id decapsulates exactly once");
    Secret32 untouched; untouched.b.fill(0xa5);
    bad = b; bad.back() ^= 1;
    r.check(!openEnvelope(t.sec, m, bad, Export::ChunkKey, &untouched) && untouched.b == S(Bytes(32, 0xa5)).b,
            "failed open does not set exported key");
    r.check(!openEnvelope(t.sec, m, b, (Export)99, &untouched) && untouched.b == S(Bytes(32, 0xa5)).b,
            "failed export refuses opened plaintext and leaves output unchanged");
    Bytes shortSeed(63);
    r.check(sealEnvelope(t.sec.pub, m, {}, Export::ChunkKey, &untouched, &shortSeed).empty() &&
            untouched.b == S(Bytes(32, 0xa5)).b, "failed setup leaves exported key unchanged");
}

void runKeyRecordTests(Results& r) {
    TenantKeys t = makeTenant("tenant-key-record");
    EpochId ek{0, 1, 2, 3, 4, 5, 6, 7}, other = ek; other[0] ^= 1;
    Meta m{t.sec.pub.tenantId, "app", Kind::Key, 4, -2};
    Secret32 key;
    Bytes envelope = sealEnvelope(t.sec.pub, m, B(ek), Export::ChunkKey, &key);
    auto opened = openKeyRecord(t.sec, m, envelope, ek);
    r.check(opened && opened->b == key.b, "key record exports data key");
    r.check(!openKeyRecord(t.sec, m, envelope, other), "key record refuses another ek");
    for (size_t n : {size_t(7), size_t(9)}) {
        Bytes pt = B(ek);
        if (n < pt.size()) pt.pop_back();
        else pt.push_back(0xa5);
        Bytes bad = sealEnvelope(t.sec.pub, m, pt);
        r.check(!openKeyRecord(t.sec, m, bad, ek), "key record refuses plaintext length " + to_string(n));
    }
    Meta changed = m; changed.kind = Kind::Log;
    Bytes nonKey = sealEnvelope(t.sec.pub, changed, B(ek));
    r.check(!openKeyRecord(t.sec, changed, nonKey, ek), "key record refuses authentic non-key envelope");
    changed = m; changed.seq++;
    r.check(!openKeyRecord(t.sec, changed, envelope, ek), "key record refuses changed metadata");
    changed = m; changed.kind = (Kind)9;
    r.check(!openKeyRecord(t.sec, changed, envelope, ek), "key record refuses reserved kind");
    RecordHeader h{"t1", "app", Kind::Thumb, 0x0102030405060708ULL, -2, ek};
    r.check(recordHeader(h) == H("02" "0002" "7431" "0003" "617070" "02" "0102030405060708"
                                 "fffffffffffffffe" "0001020304050607"), "record header layout");
    Bytes pt = B("epoch data");
    auto ct = sealEpochRecord(key, h, pt);
    r.check(ct && ct == recordSeal(key, h.kind, h.seq, recordHeader(h), pt), "epoch counter equals seq");
    if (!ct) return;
    vector<RecordHeader> altered(6, h);
    altered[0].tenantId += "x"; altered[1].appId += "x"; altered[2].kind = Kind::Log;
    altered[3].seq++; altered[4].atMs++; altered[5].ek = other;
    for (size_t i = 0; i < altered.size(); i++)
        r.check(!openEpochRecord(key, altered[i], *ct), "changed record header field " + to_string(i));
    for (uint8_t k : array<uint8_t, 5>{0, 9, 10, 11, 255}) {
        RecordHeader invalid = h; invalid.kind = (Kind)k;
        r.check(recordHeader(invalid).empty(), "header refuses kind " + to_string(k));
        r.check(!sealEpochRecord(key, invalid, pt), "epoch seal refuses kind " + to_string(k));
        r.check(!openEpochRecord(key, invalid, *ct), "epoch open refuses kind " + to_string(k));
    }
    for (bool tenant : {true, false}) {
        for (const string& name : {string(70000, 'a'), string("\xed\xa0\x80", 3)}) {
            RecordHeader invalid = h;
            (tenant ? invalid.tenantId : invalid.appId) = name;
            r.check(recordHeader(invalid).empty(), "record header refuses invalid name");
            r.check(!sealEpochRecord(key, invalid, pt) && !openEpochRecord(key, invalid, *ct),
                    "epoch record refuses invalid name");
        }
    }
    RecordHeader max = h; max.seq = UINT64_MAX;
    r.check(!sealEpochRecord(key, max, pt), "epoch seal refuses UINT64_MAX");
    r.check(!openEpochRecord(key, max, *ct), "epoch open refuses UINT64_MAX");
    vector<pair<RecordHeader, Bytes>> records;
    set<string> ciphertexts, bodies;
    for (uint8_t k = 1; k <= 8; k++) {
        h.kind = (Kind)k; h.seq = k;
        auto c = sealEpochRecord(key, h, pt);
        r.check(c.has_value(), "seal across kinds " + to_string(k));
        if (!c) continue;
        records.push_back({h, *c}); ciphertexts.insert(hex(*c));
        bodies.insert(hex(c->data(), c->size() - 16));
    }
    r.check(ciphertexts.size() == 8 && bodies.size() == 8, "different seqs across kinds use distinct nonces");
    for (auto it = records.rbegin(); it != records.rend(); ++it) {
        auto p = openEpochRecord(key, it->first, it->second);
        r.check(p && *p == pt, "read epoch records in reverse order");
        auto again = openEpochRecord(key, it->first, it->second);
        r.check(again && *again == pt, "stateless reader permits repeated reads");
    }
}

void runEpochSealerTests(Results& r) {
    TenantKeys t = makeTenant("tenant-epoch");
    int64_t now = 1000;
    auto clock = [&] { return now; };
    EpochSealer s(t.sec.pub, "app", 100, 1000, clock);
    Bytes pt = B("data");
    auto first = s.seal(Kind::Log, 1, 100, pt);
    r.check(first && first->keyRecord, "first record starts epoch");
    if (!first || !first->keyRecord) return;
    auto keyFor = [&](const EpochSealer::Sealed& rec) -> optional<Secret32> {
        if (!rec.keyRecord) return nullopt;
        const auto& kr = *rec.keyRecord;
        return openKeyRecord(t.sec, kr.meta, kr.envelope, rec.ek);
    };
    auto key = keyFor(*first);
    r.check(key.has_value(), "epoch key opens");
    if (!key) return;
    const auto& meta = first->keyRecord->meta;
    r.check(meta.tenantId == t.sec.pub.tenantId && meta.appId == "app" && meta.kind == Kind::Key &&
            meta.seq == 1 && meta.timeMs == 100 && first->keyRecord->ek == first->ek,
            "key record bound to starting record metadata");
    auto openRecord = [&](const EpochSealer::Sealed& rec, const Secret32& k, Kind kind, uint64_t seq, int64_t at) {
        return openEpochRecord(k, RecordHeader{t.sec.pub.tenantId, "app", kind, seq, at, rec.ek}, rec.ct);
    };
    r.check(openRecord(*first, *key, Kind::Log, 1, 100) == optional<Bytes>(pt), "first epoch record opens");
    for (uint64_t seq : {uint64_t(2), uint64_t(3)}) {
        auto rec = s.seal(Kind::Event, seq, 101, pt);
        r.check(rec && !rec->keyRecord && rec->ek == first->ek, "increasing seq stays in epoch");
        r.check(rec && openRecord(*rec, *key, Kind::Event, seq, 101) == optional<Bytes>(pt),
                "later first observed record opens by ek lookup");
    }
    EpochId previousEk = first->ek;
    for (uint64_t seq : {uint64_t(3), uint64_t(2)}) {
        auto rec = s.seal(Kind::Thumb, seq, 102, pt);
        r.check(rec && rec->keyRecord && rec->ek != previousEk, "repeat or backwards seq starts epoch");
        if (!rec) continue;
        previousEk = rec->ek;
        auto own = keyFor(*rec);
        r.check(own && openRecord(*rec, *own, Kind::Thumb, seq, 102) == optional<Bytes>(pt), "new epoch opens");
        r.check(!openRecord(*rec, *key, Kind::Thumb, seq, 102), "new epoch refuses old data key");
        r.check(own && !openRecord(*first, *own, Kind::Log, 1, 100), "old epoch refuses new data key");
    }
    EpochSealer limit(t.sec.pub, "app", 3, 1000, clock);
    for (int i = 0; i < 3; i++) r.check(limit.seal(Kind::Log, 1, 0, pt).has_value(), "epoch within budget");
    r.check(!limit.seal(Kind::Log, 1, 0, pt) && limit.failed(), "fourth epoch permanently fails");
    r.check(!limit.seal(Kind::Log, 2, 0, pt), "failed sealer refuses increasing seq");
    now += 1001;
    r.check(!limit.seal(Kind::Log, 3, 0, pt) && limit.failed(), "failure survives window expiry");
    EpochSealer rolling(t.sec.pub, "app", 1, 1000, clock);
    for (int i = 0; i < 5; i++) {
        r.check(rolling.seal(Kind::Log, 1, 0, pt).has_value() && !rolling.failed(), "epochs outside window allowed");
        now += 1001;
    }
    EpochSealer boundary(t.sec.pub, "app", 1, 1000, clock);
    r.check(boundary.seal(Kind::Log, 1, 0, pt).has_value(), "window boundary first epoch");
    now += 1000;
    r.check(boundary.seal(Kind::Log, 1, 0, pt).has_value(), "window excludes epoch exactly windowMs old");
    EpochSealer backClock(t.sec.pub, "app", 1, 1000, clock);
    r.check(backClock.seal(Kind::Log, 1, 0, pt).has_value(), "backwards clock first epoch");
    now--;
    r.check(!backClock.seal(Kind::Log, 1, 0, pt) && backClock.failed(), "backwards clock retains budget");
    EpochSealer invalid(t.sec.pub, string(70000, 'a'), 3, 1000, clock);
    r.check(invalid.failed() && !invalid.seal(Kind::Log, 1, 0, pt), "long app id fails at construction");
    EpochSealer invalidUtf8(t.sec.pub, string("\xc0\x80", 2), 3, 1000, clock);
    r.check(invalidUtf8.failed(), "invalid UTF-8 app fails at construction");
    EpochSealer combined(t.sec.pub, string(65535, 'a'), 3, 1000, clock);
    r.check(combined.failed(), "header too large for record AAD fails at construction");
    TenantPublic badPin = t.sec.pub; badPin.tenantId.assign(70000, 'a');
    EpochSealer invalidTenant(badPin, "app", 3, 1000, clock);
    r.check(invalidTenant.failed(), "bad tenant name fails at construction");
    EpochSealer zeroBudget(t.sec.pub, "app", 0, 1000, clock), zeroWindow(t.sec.pub, "app", 3, 0, clock);
    r.check(zeroBudget.failed() && zeroWindow.failed(), "invalid epoch limits fail at construction");
    badPin = t.sec.pub; badPin.kem.fill(0);
    EpochSealer badSetup(badPin, "app", 3, 1000, clock);
    r.check(!badSetup.seal(Kind::Log, 1, 0, pt) && badSetup.failed(), "failed HPKE setup is permanent");
    r.check(!badSetup.seal(Kind::Log, 2, 0, pt), "HPKE failure refuses later seal");
    EpochSealer filters(t.sec.pub, "app", 1, 1000, clock);
    for (uint8_t k : array<uint8_t, 5>{0, 9, 10, 11, 255})
        r.check(!filters.seal((Kind)k, 1, 0, pt) && !filters.failed(), "invalid kind takes no first epoch");
    auto f = filters.seal(Kind::Log, 2, 0, pt);
    r.check(f && f->keyRecord, "valid first epoch after invalid kinds");
    for (uint8_t k : array<uint8_t, 5>{0, 9, 10, 11, 255})
        r.check(!filters.seal((Kind)k, 100, 0, pt) && !filters.failed(), "invalid kind takes no seq");
    auto g = filters.seal(Kind::Log, 3, 0, pt);
    r.check(g && f && g->ek == f->ek && !g->keyRecord, "invalid kinds did not advance state");
    EpochSealer exhausted(t.sec.pub, "app", 10, 1000, clock);
    auto previous = exhausted.seal(Kind::Log, 1, 0, pt);
    r.check(previous.has_value(), "epoch before failed encryption");
    r.check(!exhausted.seal(Kind::Log, UINT64_MAX, 0, pt) && !exhausted.failed(), "max seq encryption fails");
    auto next = exhausted.seal(Kind::Log, 2, 0, pt);
    r.check(next && next->keyRecord && previous && next->ek != previous->ek, "failed encryption used seq and forces new epoch");
    EpochSealer firstFailure(t.sec.pub, "app", 10, 1000, clock);
    r.check(!firstFailure.seal(Kind::Log, UINT64_MAX, 0, pt), "first encryption can fail");
    next = firstFailure.seal(Kind::Log, 1, 0, pt);
    r.check(next && next->keyRecord && keyFor(*next), "failure never strands a key record");
    EpochSealer independent(t.sec.pub, "app", 3, 1000);
    auto separate = independent.seal(Kind::Log, 1, 0, pt);
    r.check(separate && separate->ek != first->ek, "two sealers have different epochs");

    for (bool ordered : {true, false}) {
        EpochSealer concurrent(t.sec.pub, "app", 200, 1000, clock);
        mutex spool, results;
        atomic<uint64_t> seq{0};
        struct Record { uint64_t seq; Bytes pt; EpochSealer::Sealed sealed; };
        vector<Record> records;
        vector<thread> workers;
        atomic<int> failures{0};
        for (int i = 0; i < 4; i++) workers.emplace_back([&] {
            for (int j = 0; j < 16; j++) {
                unique_lock<mutex> outer(spool, defer_lock);
                if (ordered) outer.lock();
                uint64_t n = ++seq;
                if (!ordered) this_thread::yield();
                auto rec = concurrent.seal((Kind)(1 + n % 8), n, 123, pt);
                if (!rec) { failures++; continue; }
                lock_guard<mutex> lk(results);
                records.push_back({n, pt, std::move(*rec)});
            }
        });
        for (auto& worker : workers) worker.join();
        if (!ordered) {
            for (int round = 0; round < 16; round++) {
                uint64_t n = ++seq;
                array<Bytes, 2> pts{B("left " + to_string(n)), B("right " + to_string(n))};
                array<optional<EpochSealer::Sealed>, 2> pair;
                atomic<int> ready{0};
                workers.clear();
                for (int i = 0; i < 2; i++) workers.emplace_back([&, i] {
                    ready++;
                    while (ready != 2) this_thread::yield();
                    pair[i] = concurrent.seal((Kind)(1 + n % 8), n, 123, pts[i]);
                });
                for (auto& worker : workers) worker.join();
                r.check(pair[0] && pair[1] && pair[0]->ek != pair[1]->ek,
                        "concurrent same seq uses different epochs");
                for (int i = 0; i < 2; i++) {
                    if (!pair[i]) { failures++; continue; }
                    records.push_back({n, pts[i], std::move(*pair[i])});
                }
            }
        }
        r.check(failures == 0 && records.size() == (ordered ? 64 : 96), "concurrent seals complete");
        map<EpochId, Secret32> keys;
        set<pair<EpochId, uint64_t>> used;
        bool allKeysOpened = true;
        for (auto& rec : records) {
            if (rec.sealed.keyRecord) {
                auto k = keyFor(rec.sealed);
                if (!k) allKeysOpened = false;
                if (k) keys.emplace(rec.sealed.ek, *k);
            }
            r.check(used.emplace(rec.sealed.ek, rec.seq).second, "unique concurrent (ek, seq)");
        }
        r.check(allKeysOpened && !keys.empty(), "concurrent key records open");
        r.check(!ordered || keys.size() == 1, "outer spool mutex gives one epoch");
        for (auto& rec : records) {
            auto it = keys.find(rec.sealed.ek);
            r.check(it != keys.end() && openRecord(rec.sealed, it->second, (Kind)(1 + rec.seq % 8), rec.seq, 123) == optional<Bytes>(rec.pt),
                    "concurrent record opens by ek");
        }
    }
}

// Bytes signed by hand, as only the holder of the tenant's signing key could:
// what the signing functions refuse to make, the verifying ones must refuse
// too.
Bytes signedBytes(const SigPair& key, const string& tag, Bytes body) {
    Bytes in = B(tag);
    in.insert(in.end(), body.begin(), body.end());
    Signature sg{};
    sigSign(key, in, sg);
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
Bytes rawRotation(const TenantKeys& t, const string& tenantId, const Bytes& fromHash, const KemPublic& k, const SigPublic& s) {
    Bytes b{1};
    addBe(b, kSigMldsa44Ed25519, 2);
    addStr(b, tenantId);
    b.insert(b.end(), fromHash.begin(), fromHash.end());
    addBe(b, 2, 8);
    addKeys(b, k, s);
    addBe(b, 1, 8);
    return signedBytes(t.sign, "anchorbolt/rotate/v1", b);
}

Holder holder(uint64_t gen) {
    Holder h;
    h.generation = gen;
    h.maxGenerationStep = 1000;
    return h;
}

Bytes rawOff(const SigPair& key, const Off& o, const char* tag = kOffTag) {
    Bytes b{o.ver};
    addBe(b, o.sigId, 2);
    addStr(b, o.tenantId);
    b.insert(b.end(), o.fromHash.begin(), o.fromHash.end());
    addBe(b, o.generation, 8);
    b.push_back(o.mode);
    addBe(b, (uint64_t)o.timeMs, 8);
    addBe(b, (uint64_t)o.expiresMs, 8);
    return signedBytes(key, tag, b);
}

Bytes rawRotationFields(const SigPair& key, const Rotation& o, const char* tag = kRotateTag) {
    Bytes b{o.ver};
    addBe(b, o.sigId, 2);
    addStr(b, o.tenantId);
    b.insert(b.end(), o.fromHash.begin(), o.fromHash.end());
    addBe(b, o.generation, 8);
    addKeys(b, o.newKem, o.newSig);
    addBe(b, (uint64_t)o.timeMs, 8);
    return signedBytes(key, tag, b);
}

Key32 rawTenantKeyHash(const TenantPublic& pub) {
    Bytes b = B("anchorbolt/tenant-key/v1");
    addStr(b, pub.tenantId);
    addKeys(b, pub.kem, pub.sig);
    Key32 hash{};
    sha256(b.data(), b.size(), hash);
    return hash;
}

Bytes rawRotationFrom(const SigPair& key, const TenantPublic& from, Rotation rot) {
    rot.fromHash = rawTenantKeyHash(from);
    return rawRotationFields(key, rot);
}

Bytes rawOffFrom(const SigPair& key, const TenantPublic& from, Off off) {
    off.fromHash = rawTenantKeyHash(from);
    return rawOff(key, off);
}

struct StatementCase {
    string what, kind;
    Bytes bytes;
    Holder h;
    bool accept = false;
};

vector<StatementCase> rotationCases(const TenantKeys& t, const TenantKeys& next, const Off& off,
                                    const Rotation& rot) {
    vector<StatementCase> cases;
    Holder h = holder(1);
    h.nowMs = off.timeMs + 1000;
    Holder known;
    auto add = [&](const string& what, const char* kind, const Bytes& bytes, const Holder& state, bool accept = false) {
        cases.push_back(StatementCase{what, kind, bytes, state, accept});
    };
    add("off is not rotation", "rotation", rawOff(t.sign, off), h);
    add("rotation signed with off tag", "rotation", rawRotationFields(t.sign, rot, kOffTag), h);
    const Bytes rotation = rawRotationFields(t.sign, rot);
    add("fresh rotation", "rotation", rotation, h, true);
    known = h; known.maxGenerationStep = rot.generation - h.generation;
    add("rotation step exactly at limit", "rotation", rotation, known, true);
    known.maxGenerationStep--;
    add("rotation step too large", "rotation", rotation, known);
    known = h; known.maxGenerationStep = 0;
    add("rotation zero maximum step", "rotation", rotation, known);
    known = h; known.generation = rot.generation;
    add("rotation generation equal", "rotation", rotation, known);
    known.generation++;
    add("rotation generation below", "rotation", rotation, known);
    known = h;
    known.seenKeys = {*tenantKeyHash(t.sec.pub), *tenantKeyHash(next.sec.pub)};
    add("rotation to seen keys", "rotation", rotation, known);
    Rotation rr = rot;
    rr.newSig = t.sec.pub.sig;
    TenantPublic kemOnly{rot.tenantId, rr.newKem, rr.newSig};
    known.seenKeys = {*tenantKeyHash(t.sec.pub), *tenantKeyHash(kemOnly)};
    add("KEM-only rotation to seen keys", "rotation", rawRotationFields(t.sign, rr), known);
    add("old KEM half with different signature key", "rotation", rotation, known, true);
    rr = rot; rr.newKem = t.sec.pub.kem; rr.newSig = t.sec.pub.sig;
    add("rotation to current keys", "rotation", rawRotationFields(t.sign, rr), h);
    rr = rot; rr.tenantId += "-other";
    add("rotation another tenant with matching from_hash", "rotation", rawRotationFields(t.sign, rr), h);
    rr = rot; rr.generation = 0;
    known = h; known.generation = UINT64_MAX;
    add("rotation generation must not wrap", "rotation", rawRotationFields(t.sign, rr), known);
    rr = rot; rr.ver = 2;
    add("rotation version 2", "rotation", rawRotationFields(t.sign, rr), h);
    rr = rot; rr.sigId = 0x0028;
    add("rotation another signature suite", "rotation", rawRotationFields(t.sign, rr), h);
    return cases;
}

// Shared by the tests and browser vectors, including independently signed
// invalid fields: a refusal must not just be a broken signature.
vector<StatementCase> statementCases(const TenantKeys& t, const TenantKeys& next, const Off& off,
                                     const Rotation& rot, bool fullSweeps = true) {
    vector<StatementCase> cases;
    Holder h = holder(1);
    h.nowMs = off.timeMs + 1000;
    auto add = [&](const string& what, const char* kind, const Bytes& bytes, const Holder& known, bool accept = false) {
        cases.push_back(StatementCase{what, kind, bytes, known, accept});
    };
    auto offCase = [&](const string& what, const Off& o, const Holder& known, bool accept = false) {
        add(what, "off", rawOff(t.sign, o), known, accept);
    };
    offCase("fresh", off, h, true);
    Off o = off;
    o.expiresMs = o.timeMs + kOffMaxLifetimeMs;
    offCase("exactly 30 days", o, h, true);
    Holder known = h;
    known.nowMs = off.timeMs - kOffMaxAheadMs;
    offCase("exactly 24 hours ahead", off, known, true);
    known.nowMs--;
    offCase("24 hours plus 1 ms ahead", off, known);
    for (uint8_t mode : {uint8_t{1}, uint8_t{255}}) {
        o = off; o.mode = mode;
        offCase("mode " + to_string(mode), o, h);
    }
    known = h; known.nowMs = off.expiresMs;
    offCase("now equals expiry", off, known);
    known.nowMs++;
    offCase("now past expiry", off, known);
    o = off; o.expiresMs = o.timeMs + kOffMaxLifetimeMs + 1;
    offCase("30 days plus 1 ms", o, h);
    for (int64_t time : {int64_t{0}, int64_t{-1}, INT64_MIN}) {
        o = off; o.timeMs = time; o.expiresMs = 1000;
        known = h; known.nowMs = 1;
        offCase("nonpositive time " + to_string(time), o, known);
    }
    o = off; o.expiresMs = o.timeMs;
    known = h; known.nowMs = o.timeMs - 1;
    offCase("expiry equals signing time", o, known);
    o.expiresMs--;
    known.nowMs--;
    offCase("expiry before signing time", o, known);
    o = off; o.timeMs = 1; o.expiresMs = INT64_MAX;
    known = h; known.nowMs = 2;
    offCase("lifetime to INT64_MAX", o, known);
    o.timeMs = INT64_MAX - 1;
    known.nowMs = INT64_MIN;
    offCase("ahead across both i64 ends", o, known);
    known = h; known.nowMs = INT64_MAX;
    offCase("now INT64_MAX", off, known);
    o = off; o.expiresMs = INT64_MIN;
    offCase("expiry INT64_MIN", o, h);
    // A negative holder clock is valid when the signing time is close enough.
    o = off; o.timeMs = 1; o.expiresMs = 1000;
    known = h; known.nowMs = 1 - kOffMaxAheadMs;
    offCase("valid with negative holder clock", o, known, true);
    known.nowMs--;
    offCase("negative holder clock too far behind", o, known);
    for (size_t i = 0; i < off.fromHash.size(); i++) {
        if (!fullSweeps && i != 0 && i != off.fromHash.size() - 1) continue;
        o = off; o.fromHash[i] ^= 1;
        offCase("from_hash byte " + to_string(i), o, h);
    }
    known = h; known.generation = off.generation;
    offCase("generation equal", off, known);
    known.generation++;
    offCase("generation below", off, known);
    o = off; o.generation = h.generation + h.maxGenerationStep + 1;
    offCase("generation step too large", o, h);
    o.generation--;
    offCase("generation step exactly at limit", o, h, true);
    known = h; known.maxGenerationStep = 0;
    offCase("zero maximum step", off, known);
    o = off; o.generation = 0;
    known = h; known.generation = UINT64_MAX;
    offCase("generation must not wrap", o, known);
    o = off; o.tenantId += "-other";
    offCase("another tenant", o, h);
    add("another signing key", "off", rawOff(next.sign, off), h);
    o = off; o.ver = 2;
    offCase("version 2", o, h);
    o = off; o.sigId = 0x0028;
    offCase("another signature suite", o, h);
    for (const string& name : {string("a\xff" "b"), string("\xc0\xaf"), string("\xed\xa0\x80")}) {
        o = off; o.tenantId = name;
        offCase("invalid UTF-8 " + hex(B(name)), o, h);
    }
    const Bytes good = rawOff(t.sign, off);
    auto decoded = decodeOff(good);
    o = off; o.generation++;
    auto other = decodeOff(rawOff(t.sign, o));
    if (decoded && other) {
        for (const auto& [what, sig] : brokenSigs(decoded->sig, other->sig)) {
            Off bad = *decoded; bad.sig = sig;
            add("signature " + what, "off", encodeOff(bad), h);
        }
    }
    // Runtime tests sweep every byte and strict prefix; the file samples fields
    // and boundaries to keep the browser vectors small.
    const size_t fromHash = 5 + off.tenantId.size();
    const size_t generation = fromHash + off.fromHash.size();
    const size_t mode = generation + 8;
    const size_t timeMs = mode + 1;
    const size_t expiresMs = timeMs + 8;
    const set<size_t> changedBytes{0, 1, 3, 5, fromHash, generation - 1,
                                   generation, mode, timeMs, expiresMs,
                                   good.size() - kSignatureLen, good.size() - 1};
    const set<size_t> cuts{0, 1, good.size() / 2, good.size() - 1};
    for (size_t i = 0; i < good.size(); i++) {
        if (fullSweeps || changedBytes.count(i)) {
            Bytes bad = good; bad[i] ^= 0x20;
            add("changed byte " + to_string(i), "off", bad, h);
        }
        if (fullSweeps || cuts.count(i))
            add("cut at byte " + to_string(i), "off", Bytes(good.begin(), good.begin() + i), h);
    }
    Bytes extra(good.begin(), good.end() - kSignatureLen);
    extra.push_back(0);
    add("trailing body byte", "off", signedBytes(t.sign, kOffTag, extra), h);
    add("off signed with rotation tag", "off", rawOff(t.sign, off, kRotateTag), h);
    add("rotation is not off", "off", rawRotationFields(t.sign, rot), h);
    auto rotations = rotationCases(t, next, off, rot);
    cases.insert(cases.end(), rotations.begin(), rotations.end());
    return cases;
}

void runOffTests(Results& r) {
    auto s = userKeyGenerate();
    auto keys = s ? tenantKeysFromUserKey(*s, "tenant-off") : nullopt;
    r.check((bool)keys, "off test user key");
    if (!keys) return;
    const TenantKeys& t = *keys;
    const TenantPublic& pub = t.sec.pub;
    TenantKeys next = makeTenant(pub.tenantId);
    Off o;
    o.tenantId = pub.tenantId;
    o.generation = 2;
    o.timeMs = 1766300003000LL;
    o.expiresMs = o.timeMs + 60000;
    o.fromHash = *tenantKeyHash(pub);
    Rotation rot;
    rot.tenantId = pub.tenantId;
    rot.fromHash = o.fromHash;
    rot.generation = 2;
    rot.newKem = next.sec.pub.kem;
    rot.newSig = next.sec.pub.sig;
    rot.timeMs = o.timeMs;
    const Bytes bytes = signOff(o, *t.userSign);
    auto decoded = decodeOff(bytes);
    r.check(decoded && encodeOff(*decoded) == bytes, "off round trip");
    r.check(bytes.size() == 2546 + o.tenantId.size(), "off size 2546 + n");
    Bytes raw = rawOff(t.sign, o);
    r.check(decoded && raw.size() == bytes.size() &&
                equal(raw.begin(), raw.end() - kSignatureLen, bytes.begin()), "off independent body matches encoder");
    // Compare the independent body and the complete tagged signature input.
    Bytes input = B(kOffTag);
    input.insert(input.end(), raw.begin(), raw.end() - kSignatureLen);
    r.check(decoded && offSigInput(*decoded) == input, "off layout byte by byte and tag");
    for (const auto& c : statementCases(t, next, o, rot)) {
        if (c.kind == "off") r.check((bool)verifyOff(c.bytes, pub, c.h) == c.accept, "off: " + c.what);
    }
    r.check(!decodeRotation(bytes), "off bytes do not decode as rotation");
    r.check(!decodeOff(signRotation(rot, *t.userSign)), "rotation bytes do not decode as off");
    Bytes trailing = bytes; trailing.push_back(0);
    r.check(!decodeOff(trailing), "off trailing byte refused");
    Off x = o; x.fromHash.fill(0);
    auto fromSet = decodeOff(signOff(x, *t.userSign));
    r.check(fromSet && fromSet->fromHash == o.fromHash, "signOff sets from_hash from current keys");
    x = o; x.generation = 0;
    r.check(signOff(x, *t.userSign).empty(), "signOff refuses generation zero");
    x = o; x.mode = 1;
    r.check(signOff(x, *t.userSign).empty(), "signOff refuses mode 1");
    x = o; x.timeMs = 0; x.expiresMs = 1000;
    r.check(signOff(x, *t.userSign).empty(), "signOff refuses time zero");
    x.timeMs = -1;
    r.check(signOff(x, *t.userSign).empty(), "signOff refuses negative time");
    x = o; x.expiresMs = x.timeMs;
    r.check(signOff(x, *t.userSign).empty(), "signOff refuses equal expiry");
    x.expiresMs--;
    r.check(signOff(x, *t.userSign).empty(), "signOff refuses earlier expiry");
    x = o; x.expiresMs = x.timeMs + kOffMaxLifetimeMs + 1;
    r.check(signOff(x, *t.userSign).empty(), "signOff refuses long lifetime");
    x.expiresMs--;
    r.check(!signOff(x, *t.userSign).empty(), "signOff accepts exactly 30 days");
    x = o; x.tenantId += "-other";
    r.check(signOff(x, *t.userSign).empty(), "signOff refuses another statement tenant");
    auto otherSign = signingKeyFromUserKey(*s, x.tenantId);
    r.check(otherSign && signOff(o, *otherSign).empty(), "signOff refuses another signing key tenant");
    x = o; x.tenantId = string("\xff");
    r.check(!signingKeyFromUserKey(*s, x.tenantId) && signOff(x, *t.userSign).empty() &&
                encodeOff(x).empty() && offSigInput(x).empty(), "off invalid name cannot be written");
    r.check(!decodeOff(rawOff(t.sign, x)), "off decoder refuses invalid UTF-8");
    auto sign = signingKeyFromUserKey(*s, pub.tenantId);
    auto derived = userKeyPublic(*s, pub.tenantId);
    r.check(sign && derived && sign->pub().tenantId == derived->tenantId &&
                sign->pub().kem == derived->kem && sign->pub().sig == derived->sig, "user signing public key matches userKeyPublic");
    Holder h = holder(1); h.nowMs = o.timeMs + 1000;
    r.check(sign && verifyRotation(signRotation(rot, *sign), pub, h), "user signing key signs rotation");
    r.check(sign && verifyOff(signOff(o, *sign), pub, h), "user signing key signs off");
    r.check(!signingKeyFromUserKey(*s, ""), "user signing key refuses empty tenant");
}

static_assert(!is_default_constructible_v<TenantSigningKey>);
static_assert(!is_aggregate_v<TenantSigningKey>);
static_assert(!is_constructible_v<TenantSigningKey, TenantPublic, SigPair>);
static_assert(is_same_v<decltype(declval<TenantSigningKey&>().pub()), const TenantPublic&>);

void runSigningInterfaceTests(Results& r) {
    Secret32 s; s.b.fill(0x42);
    auto t = tenantKeysFromUserKey(s, "tenant-interface");
    auto pub = userKeyPublic(s, "tenant-interface");
    r.check(t && pub, "signing interface test keys");
    if (!t || !pub) return;
    TenantKeys next = makeTenant(pub->tenantId);
    const TenantSigningKey& key = *t->userSign;
    auto hash = tenantKeyHash(*pub);
    r.check(key.pub().tenantId == pub->tenantId && key.pub().kem == pub->kem && key.pub().sig == pub->sig,
            "signing key carries the full userKeyPublic");
    Off off;
    off.tenantId = pub->tenantId;
    off.generation = 2;
    off.timeMs = 1766300003000LL;
    off.expiresMs = off.timeMs + 60000;
    Rotation rot;
    rot.tenantId = pub->tenantId;
    rot.generation = 2;
    rot.newKem = next.sec.pub.kem;
    rot.newSig = next.sec.pub.sig;
    rot.timeMs = off.timeMs;
    const Bytes offDefault = signOff(off, key), rotDefault = signRotation(rot, key);
    off.fromHash.fill(0xa5);
    rot.fromHash.fill(0xa5);
    auto o = decodeOff(signOff(off, key));
    auto rr = decodeRotation(signRotation(rot, key));
    r.check(hash && o && o->fromHash == *hash, "signOff replaces caller from_hash with userKeyPublic hash");
    r.check(hash && rr && rr->fromHash == *hash, "signRotation replaces caller from_hash with userKeyPublic hash");
    off.ver = rot.ver = 0xff;
    off.sigId = rot.sigId = 0xffff;
    const Bytes offConstants = signOff(off, key), rotConstants = signRotation(rot, key);
    auto sameBody = [](const Bytes& a, const Bytes& b) {
        return a.size() >= kSignatureLen && a.size() == b.size() &&
               equal(a.begin(), a.end() - kSignatureLen, b.begin());
    };
    Holder h; h.nowMs = off.timeMs + 1000;
    r.check(sameBody(offDefault, offConstants) && verifyOff(offConstants, *pub, h),
            "signOff writes constants: default body and valid signature");
    r.check(sameBody(rotDefault, rotConstants) && verifyRotation(rotConstants, *pub, h),
            "signRotation writes constants: default body and valid signature");
}

void runGenerationStepTests(Results& r) {
    TenantKeys t = makeTenant("tenant-generation"), next = makeTenant("tenant-generation");
    r.check(Holder{}.maxGenerationStep == kMaxGenerationStep && kMaxGenerationStep == (1ULL << 32),
            "holder default generation step is 2^32");
    Off off;
    off.tenantId = t.sec.pub.tenantId;
    off.timeMs = 1766300003000LL;
    off.expiresMs = off.timeMs + 60000;
    Rotation rot;
    rot.tenantId = t.sec.pub.tenantId;
    rot.newKem = next.sec.pub.kem;
    rot.newSig = next.sec.pub.sig;
    rot.timeMs = off.timeMs;
    for (uint64_t generation : {uint64_t{0}, uint64_t{5}}) {
        Holder h; h.generation = generation; h.nowMs = off.timeMs + 1000;
        for (uint64_t step : {kMaxGenerationStep - 1, kMaxGenerationStep, kMaxGenerationStep + 1, UINT64_MAX - generation}) {
            off.generation = rot.generation = generation + step;
            const string tag = " generation " + to_string(off.generation) + " from " + to_string(generation);
            const Bytes o = rawOffFrom(t.sign, t.sec.pub, off), rr = rawRotationFrom(t.sign, t.sec.pub, rot);
            r.check((bool)verifyOff(o, t.sec.pub, h) == (step <= kMaxGenerationStep), "off default step" + tag);
            r.check((bool)verifyRotation(rr, t.sec.pub, h) == (step <= kMaxGenerationStep), "rotation default step" + tag);
            Holder none = h; none.maxGenerationStep = 0;
            r.check(!verifyOff(o, t.sec.pub, none) && !verifyRotation(rr, t.sec.pub, none), "zero step refuses" + tag);
        }
    }
}

void runEmptyTenantTests(Results& r) {
    const Secret32 s;
    auto keys = tenantKeysFromUserKey(s, "tenant-nonempty");
    r.check((bool)keys, "empty tenant test keys");
    if (!keys) return;
    const TenantKeys& t = *keys;
    TenantKeys next = makeTenant(t.sec.pub.tenantId);
    TenantSecret empty = t.sec; empty.pub.tenantId.clear();
    const Key32 hash = rawTenantKeyHash(empty.pub);
    const Bytes kid(hash.begin(), hash.begin() + kKeyIdLen);
    Meta m{"", "", Kind::Log, 1, 1766300003000LL};
    RecordHeader header{"", "", Kind::Log, 1, m.timeMs, {}};
    r.check(buildAad(m, kid).empty(), "empty tenant: buildAad");
    r.check(recordHeader(header).empty(), "empty tenant: recordHeader");
    r.check(!tenantKeyHash(empty.pub), "empty tenant: tenantKeyHash");
    r.check(keyId(empty.pub).empty(), "empty tenant: keyId");
    r.check(pairingCode(empty.pub).empty(), "empty tenant: pairingCode");
    r.check(!pairingCodeMatches(empty.pub, base32(hash.data(), kPairingHashBytes)), "empty tenant: pairingCodeMatches");
    r.check(!decodeKeys("", encodeKeys(t.sec.pub)), "empty tenant: decodeKeys");
    r.check(!userKeySeeds(s, ""), "empty tenant: userKeySeeds");
    r.check(!userKeyPublic(s, ""), "empty tenant: userKeyPublic");
    r.check(!userKeySecret(s, ""), "empty tenant: userKeySecret");
    r.check(!signingKeyFromUserKey(s, ""), "empty tenant: signingKeyFromUserKey");
    EpochSealer sealer(empty.pub, "", 4, 1000);
    r.check(sealer.failed() && !sealer.seal(Kind::Log, 1, m.timeMs, B("x")), "empty tenant: EpochSealer fails at construction");
    Off off;
    off.generation = 2;
    off.timeMs = m.timeMs;
    off.expiresMs = off.timeMs + 60000;
    Rotation rot;
    rot.generation = 2;
    rot.newKem = next.sec.pub.kem;
    rot.newSig = next.sec.pub.sig;
    rot.timeMs = off.timeMs;
    const Bytes o = rawOffFrom(t.sign, empty.pub, off), rr = rawRotationFrom(t.sign, empty.pub, rot);
    r.check(encodeOff(off).empty(), "empty tenant: encodeOff");
    r.check(offSigInput(off).empty(), "empty tenant: offSigInput");
    r.check(!decodeOff(o), "empty tenant: decodeOff");
    r.check(signOff(off, *t.userSign).empty(), "empty tenant: signOff");
    r.check(encodeRotation(rot).empty(), "empty tenant: encodeRotation");
    r.check(rotationSigInput(rot).empty(), "empty tenant: rotationSigInput");
    r.check(!decodeRotation(rr), "empty tenant: decodeRotation");
    r.check(signRotation(rot, *t.userSign).empty(), "empty tenant: signRotation");
    Holder h; h.nowMs = off.timeMs + 1000;
    r.check(!verifyOff(o, empty.pub, h), "empty tenant: verifyOff");
    r.check(!verifyRotation(rr, empty.pub, h), "empty tenant: verifyRotation");
    r.check(sealEnvelope(empty.pub, m, B("x")).empty(), "empty tenant: sealEnvelope");
    // A correctly encrypted envelope with an empty tenant id, built by hand.
    Bytes aad{kAadVersion};
    addStr(aad, ""); addStr(aad, "");
    aad.push_back((uint8_t)m.kind);
    addBe(aad, m.seq, 8); addBe(aad, (uint64_t)m.timeMs, 8);
    addBe(aad, kid.size(), 2); aad.insert(aad.end(), kid.begin(), kid.end());
    Envelope e; e.keyId = kid;
    hpke::Context ctx;
    bool setup = hpke::setupBaseS(empty.pub.kem, infoFor(m.kind), e.enc, ctx);
    auto ct = setup ? ctx.seal(aad, B("x")) : nullopt;
    r.check((bool)ct, "empty tenant: raw envelope fixture");
    if (ct) {
        e.ct = *ct;
        r.check(!openEnvelope(empty, m, encodeEnvelope(e)), "empty tenant: openEnvelope");
    }
    m.tenantId = header.tenantId = t.sec.pub.tenantId;
    r.check(!buildAad(m, keyId(t.sec.pub)).empty() && !recordHeader(header).empty(), "empty app remains valid in AAD and headers");
    Bytes envelope = sealEnvelope(t.sec.pub, m, B("x"));
    r.check(openEnvelope(t.sec, m, envelope) == optional<Bytes>(B("x")), "empty app envelope round trip");
    EpochSealer app(t.sec.pub, "", 4, 1000);
    r.check(!app.failed() && app.seal(Kind::Log, 1, m.timeMs, B("x")), "empty app EpochSealer remains valid");
}

// Rotations: which names, which bytes, which keys.
void runStatementTests(Results& r) {
    TenantKeys t = makeTenant("tenant-a"), next = makeTenant("tenant-a");
    const TenantPublic& tp = t.sec.pub;
    auto h = tenantKeyHash(tp);
    r.check((bool)h, "statement test keys");
    if (!h) return;
    const Bytes from(h->begin(), h->end());

    Off off;
    off.tenantId = tp.tenantId;
    off.fromHash = *h;
    off.generation = 2;
    off.timeMs = 1766300003000LL;
    off.expiresMs = off.timeMs + 60000;
    Rotation rotation;
    rotation.tenantId = tp.tenantId;
    rotation.fromHash = *h;
    rotation.generation = 2;
    rotation.timeMs = off.timeMs;
    rotation.newKem = next.sec.pub.kem;
    rotation.newSig = next.sec.pub.sig;
    for (const auto& c : rotationCases(t, next, off, rotation))
        r.check((bool)verifyRotation(c.bytes, tp, c.h) == c.accept, "rotation: " + c.what);

    // Statements made here byte by byte are what the core makes.
    r.check((bool)verifyRotation(rawRotation(t, "tenant-a", from, next.sec.pub.kem, next.sec.pub.sig), tp, holder(1)),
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
        TenantKeys x = t;
        x.sec.pub.tenantId = name;
        Rotation rot;
        rot.tenantId = name;
        rot.generation = 2;
        rot.newKem = next.sec.pub.kem;
        rot.newSig = next.sec.pub.sig;
        r.check(!tenantKeyHash(x.sec.pub) && keyId(x.sec.pub).empty() && pairingCode(x.sec.pub).empty(), tag + ": no tenant key hash");
        r.check(signRotation(rot, *x.userSign).empty(), tag + ": nothing is signed for the tenant");
        r.check(!decodeRotation(rawRotation(x, name, from, rot.newKem, rot.newSig)),
                tag + ": statements of the tenant are refused");
        Meta m{"tenant-a", name, Kind::Log, 1, 1}, m2{name, "app-1", Kind::Log, 1, 1};
        r.check(buildAad(m, keyId(tp)).empty() && buildAad(m2, keyId(x.sec.pub)).empty(), tag + ": no AAD is built");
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
        TenantPublic bt = tp;
        bt.tenantId = bom + "tenant-a";
        Bytes s = rawRotation(t, "tenant-a", from, next.sec.pub.kem, next.sec.pub.sig);
        r.check(decodeRotation(insert(s, 3)) && !verifyRotation(insert(s, 3), tp, holder(1)) && !verifyRotation(insert(s, 3), bt, holder(1)),
                "a rotation with EF BB BF put before the tenant id is refused");
    }

    // Keys no signature of which means anything.
    {
        int rotations = 0, codes = 0;
        r.check(pairingCodeMatches(tp, pairingCode(tp)), "the tenant's own pairing code matches");
        for (const char* p : kRefusedPoints) {
            const Bytes pt = H(p);
            SigPublic bs = next.sec.pub.sig;
            copy(pt.begin(), pt.end(), bs.end() - 32);
            if (verifyRotation(rawRotation(t, "tenant-a", from, next.sec.pub.kem, bs), tp, holder(1))) rotations++;
            TenantPublic bt = tp;
            copy(pt.begin(), pt.end(), bt.sig.end() - 32);
            if (pairingCodeMatches(bt, pairingCode(bt))) codes++;
        }
        r.check(rotations == 0, "a rotation to a signing key with such an Ed25519 point is refused");
        r.check(codes == 0, "a tenant key with such an Ed25519 point is not pinned");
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
        Bytes st = signRotation(rot, *t.userSign);
        const TenantPublic& tp = t.sec.pub;
        auto v = verifyRotation(st, tp, holder(1));
        r.check(v && v->generation == 2 && v->newKem == rot.newKem && v->newSig == rot.newSig, "rotation verifies");
        r.check(!verifyRotation(st, tp, holder(2)), "rotation at the current generation refused");
        r.check(!verifyRotation(st, tp, holder(5)), "rotation below the current generation refused");
        {
            // A signature made by the replacement key does not authorize rotation.
            Rotation x = *decodeRotation(st);
            sigSign(next.sign, rotationSigInput(x), x.sig);
            r.check(!verifyRotation(encodeRotation(x), tp, holder(1)), "rotation signed by the new key (not the current one) refused");
        }
        r.check(v && tenantKeyHash(tp) && v->fromHash == *tenantKeyHash(tp) &&
                    st.size() == 1 + 2 + 2 + 8 + 32 + 8 + 2564 + 8 + 2484,
                "a rotation carries the full hash of the key it replaces");
        TenantPublic renamed = tp;
        renamed.tenantId = "tenant-b";
        r.check(!verifyRotation(st, renamed, holder(1)), "rotation for another tenant id refused");
        int pass = 0;
        for (size_t i = 0; i < st.size(); i++) {
            Bytes e = st;
            e[i] ^= 0x20;
            if (verifyRotation(e, tp, holder(1))) pass++;
            if (verifyRotation(Bytes(st.begin(), st.begin() + i), tp, holder(1))) pass++;
        }
        r.check(pass == 0, "a rotation statement with any byte changed or cut fails");
        Rotation rot3 = rot;
        rot3.generation = 3;
        auto a = decodeRotation(st), b = decodeRotation(signRotation(rot3, *t.userSign));
        for (auto& [name, sg] : brokenSigs(a->sig, b->sig)) {
            a->sig = sg;
            r.check(!verifyRotation(encodeRotation(*a), tp, holder(1)), "rotation: " + name + " fails");
        }
        fill_n(rot.newKem.end() - 32, 32, (uint8_t)0);
        r.check(!verifyRotation(signRotation(rot, *t.userSign), tp, holder(1)), "rotation to a low-order X25519 key refused");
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
            return rawRotationFrom(t.sign, from, x);
        };
        Bytes s12 = step(p1, p2, 2), s23 = step(p2, p3, 3);
        r.check(verifyRotation(s12, p1, holder(1)) && verifyRotation(s12, p1, holder(0)) && verifyRotation(s23, p2, holder(2)) && verifyRotation(s23, p2, holder(0)),
                "decryption-key-only rotations verify in turn");
        // The replay: the K1 -> K2 statement shown to a holder of K3 that
        // does not know its generation. Its signature is good.
        r.check(sigVerify(p3.sig, rotationSigInput(*decodeRotation(s12)), decodeRotation(s12)->sig) &&
                    !verifyRotation(s12, p3, holder(0)) && !verifyRotation(s12, p3, holder(1)),
                "an old rotation is not replayed to the holder of a later key");
        r.check(!verifyRotation(s23, p1, holder(0)) && !verifyRotation(s23, p3, holder(0)), "a rotation from another key refused");
    }

    // Rotations.
    {
        Rotation rot;
        rot.tenantId = "tenant-a";
        rot.generation = 2;
        rot.newKem = next.sec.pub.kem;
        rot.newSig = next.sec.pub.sig;
        r.check(!signRotation(rot, *t.userSign).empty(), "a rotation is signed");
        Rotation x = rot;
        x.generation = 0;
        r.check(signRotation(x, *t.userSign).empty(), "a rotation with generation 0 is not signed");
        x = rot;
        x.newKem = tp.kem;
        x.newSig = tp.sig;
        r.check(signRotation(x, *t.userSign).empty(), "a rotation to the same keys is not signed");
        x.newKem = rot.newKem;
        Rotation y = rot;
        y.newKem = tp.kem;
        r.check(!signRotation(x, *t.userSign).empty() && !signRotation(y, *t.userSign).empty(), "a rotation of one of the two keys is signed");
        // The statement and signing key must belong to the same tenant.
        x = rot;
        x.tenantId = "tenant-b";
        TenantKeys other = makeTenant("tenant-b");
        r.check(signRotation(x, *t.userSign).empty() && signRotation(rot, *other.userSign).empty(),
                "a rotation is signed only when the statement and key tenant ids agree");
        // Every byte of from_hash counts.
        int pass = 0;
        for (size_t i = 0; i < 32; i++) {
            Bytes f = from;
            f[i] ^= 1;
            if (verifyRotation(rawRotation(t, "tenant-a", f, rot.newKem, rot.newSig), tp, holder(1))) pass++;
        }
        r.check(pass == 0, "a signed rotation with any byte of from_hash changed is refused (" + to_string(pass) + " of 32 passed)");
    }

    // ML-DSA signing is hedged: two signatures of one message differ.
    {
        Signature a{}, b{};
        const Bytes m = B("one message");
        const bool made = sigSign(t.sign, m, a) && sigSign(t.sign, m, b);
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

optional<TenantPublic> tenantFromJson(const Json& j) {
    TenantPublic t;
    t.tenantId = j.value("tenantId", "");
    if (!fill(t.kem, unb64(j.value("kem", Json()))) || !fill(t.sig, unb64(j.value("sig", Json())))) return nullopt;
    return t;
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

bool makeUserKeyVectors(Json& out) {
    out = Json{{"derive", Json::array()}, {"accepted", Json::array()}, {"refused", Json::array()}};
    string longId = "t-0123456789abcdefghijklmnopqrstuvwxyz-0123456789abcdefghijklmnop";
    longId.resize(64, 'a');
    for (int i = 1; i <= 3; i++) {
        Secret32 s = fixedSecret("user key " + to_string(i));
        for (const string& id : {string("tenant-vectors"), longId}) {
            auto seeds = userKeySeeds(s, id);
            auto pub = userKeyPublic(s, id);
            if (!seeds || !pub) return false;
            out["derive"].push_back(Json{{"s", b64(s.b)}, {"tenantId", id}, {"text", userKeyText(s)},
                                         {"kemSeed", b64(seeds->kem.b)}, {"mldsaSeed", b64(seeds->mldsa.b)},
                                         {"ed25519Seed", b64(seeds->ed.b)}, {"keysSha256", b64(shaOf(encodeKeys(*pub)))},
                                         {"keyId", b64(keyId(*pub))}, {"pairingCode", pairingCode(*pub)}});
        }
    }
    Secret32 s = fixedSecret("user key 1");
    string text = userKeyText(s);
    if (text.size() != 77) { wipeText(text); return false; }
    auto accepted = userKeyAccepted(text), refused = userKeyRefused(text);
    for (auto& variant : accepted) {
        out["accepted"].push_back(Json{{"text", variant.second}, {"s", b64(s.b)}});
        wipeText(variant.second);
    }
    for (auto& [what, variant] : refused) {
        out["refused"].push_back(Json{{"what", what}, {"text", variant}});
        wipeText(variant);
    }
    wipeText(text);
    return true;
}

void runUserKeyVectors(Results& r, const Json& file) {
    const Json vectors = file.value("userKey", Json::object());
    const Json derive = vectors.value("derive", Json::array());
    r.check(derive.size() == 6, "user key vectors: six derivations");
    for (auto& v : derive) {
        Bytes raw = unb64(v.value("s", Json()));
        Secret32 s;
        bool valid = fill(s.b, raw);
        wipe(raw);
        string text = v.value("text", ""), id = v.value("tenantId", "");
        auto decoded = userKeyFromText(text);
        wipeText(text);
        r.check(valid && decoded && decoded->b == s.b, "user key vectors: text decodes to s");
        auto seeds = valid ? userKeySeeds(s, id) : nullopt;
        auto pub = valid ? userKeyPublic(s, id) : nullopt;
        auto matches = [](const Secret32& seed, const Json& encoded) {
            Bytes expected = unb64(encoded);
            bool ok = expected.size() == 32 && ctEqual(seed.data(), expected.data(), 32);
            wipe(expected);
            return ok;
        };
        r.check(seeds && matches(seeds->kem, v.value("kemSeed", Json())), "user key vectors: KEM seed");
        r.check(seeds && matches(seeds->mldsa, v.value("mldsaSeed", Json())), "user key vectors: ML-DSA seed");
        r.check(seeds && matches(seeds->ed, v.value("ed25519Seed", Json())), "user key vectors: Ed25519 seed");
        r.check(pub && shaOf(encodeKeys(*pub)) == unb64(v.value("keysSha256", Json())), "user key vectors: keys hash");
        r.check(pub && keyId(*pub) == unb64(v.value("keyId", Json())), "user key vectors: key id");
        r.check(pub && pairingCode(*pub) == v.value("pairingCode", ""), "user key vectors: pairing code");
    }
    for (auto& v : vectors.value("accepted", Json::array())) {
        string text = v.value("text", "");
        auto s = userKeyFromText(text);
        wipeText(text);
        Bytes expected = unb64(v.value("s", Json()));
        r.check(s && expected.size() == 32 && ctEqual(s->data(), expected.data(), 32), "user key vectors: accepted text");
        wipe(expected);
    }
    for (auto& v : vectors.value("refused", Json::array())) {
        string text = v.value("text", "");
        r.check(!userKeyFromText(text), "user key vectors: refuses " + v.value("what", ""));
        wipeText(text);
    }
}

Bytes vectorEseed(const string& label) {
    Bytes eseed = B(fixedSecret(label + " ml-kem")), x = B(fixedSecret(label + " x25519"));
    eseed.insert(eseed.end(), x.begin(), x.end());
    wipe(x);
    return eseed;
}

bool makeStatementVectors(Json& out) {
    const Secret32 s = fixedSecret("statement user key");
    auto t = tenantKeysFromUserKey(s, "tenant-vectors");
    auto next = tenantKeysFromUserKey(fixedSecret("statement next user key"), "tenant-vectors");
    if (!t || !next) return false;
    Off off;
    off.tenantId = t->sec.pub.tenantId;
    off.fromHash = *tenantKeyHash(t->sec.pub);
    off.generation = 2;
    off.timeMs = 1766300003000LL;
    off.expiresMs = off.timeMs + 60000;
    Rotation rot;
    rot.tenantId = off.tenantId;
    rot.fromHash = off.fromHash;
    rot.generation = 2;
    rot.timeMs = off.timeMs;
    rot.newKem = next->sec.pub.kem;
    rot.newSig = next->sec.pub.sig;
    out = Json{{"s", b64(s.b)}, {"tenantId", off.tenantId}, {"sig", b64(t->sec.pub.sig)},
               {"kem", b64(t->sec.pub.kem)}, {"nowMs", off.timeMs + 1000},
               {"holderGeneration", 1}, {"maxGenerationStep", 1000},
               {"rotation", Json{{"generation", rot.generation}, {"timeMs", rot.timeMs},
                                 {"newKem", b64(rot.newKem)}, {"newSig", b64(rot.newSig)},
                                 {"bytes", b64(signRotation(rot, *t->userSign))}}},
               {"off", Json{{"generation", off.generation}, {"timeMs", off.timeMs},
                            {"expiresMs", off.expiresMs}, {"bytes", b64(signOff(off, *t->userSign))}}},
               {"cases", Json::array()}};
    for (const auto& c : statementCases(*t, *next, off, rot, false)) {
        Json v{{"what", c.what}, {"kind", c.kind}, {"bytes", b64(c.bytes)}, {"nowMs", c.h.nowMs},
               {"holderGeneration", c.h.generation}, {"maxGenerationStep", c.h.maxGenerationStep}, {"accept", c.accept}};
        if (c.kind == "rotation") {
            v["seenKeys"] = Json::array();
            for (const auto& hash : c.h.seenKeys) v["seenKeys"].push_back(b64(hash));
        }
        out["cases"].push_back(v);
    }
    return !unb64(out["off"]["bytes"]).empty() && !unb64(out["rotation"]["bytes"]).empty();
}

Holder vectorHolder(const Json& v) {
    Holder h;
    h.generation = v.value("holderGeneration", uint64_t{0});
    h.maxGenerationStep = v.value("maxGenerationStep", uint64_t{0});
    h.nowMs = v.value("nowMs", int64_t{0});
    for (const auto& seen : v.value("seenKeys", Json::array())) {
        Key32 hash{};
        if (!fill(hash, unb64(seen))) throw runtime_error("invalid statement vector seenKeys hash");
        h.seenKeys.push_back(hash);
    }
    return h;
}

void runStatementVectors(Results& r, const Json& own, const Json& file) {
    Json a = own, b = file;
    // Only signatures are random. Keep lengths too, including strict prefixes.
    auto unsignedBytes = [](Json& v) {
        Bytes bytes = unb64(v.at("bytes"));
        const size_t size = bytes.size();
        bytes.resize(size > kSignatureLen ? size - kSignatureLen : 0);
        v["bytes"] = Json{{"size", size}, {"body", b64(bytes)}};
    };
    for (const char* kind : {"rotation", "off"}) {
        unsignedBytes(a.at(kind));
        unsignedBytes(b.at(kind));
    }
    for (auto& v : a.at("cases")) unsignedBytes(v);
    for (auto& v : b.at("cases")) unsignedBytes(v);
    r.check(a == b, "statement vectors: all fields and received bodies match");
    auto pub = tenantFromJson(file);
    Secret32 s;
    const bool haveSecret = fill(s.b, unb64(file.at("s")));
    auto derived = haveSecret ? userKeyPublic(s, file.value("tenantId", "")) : nullopt;
    r.check(pub && derived && pub->sig == derived->sig && pub->kem == derived->kem,
            "statement vectors: user key derives both public keys");
    if (!pub) return;
    const Holder h = vectorHolder(file);
    r.check((bool)verifyRotation(unb64(file.at("rotation").at("bytes")), *pub, h), "statement vectors: rotation verifies");
    r.check((bool)verifyOff(unb64(file.at("off").at("bytes")), *pub, h), "statement vectors: off verifies");
    for (const auto& v : file.at("cases")) {
        const Bytes bytes = unb64(v.at("bytes"));
        const Holder known = vectorHolder(v);
        const string kind = v.at("kind").get<string>();
        const bool accepted = kind == "off" ? (bool)verifyOff(bytes, *pub, known) :
                              kind == "rotation" && (bool)verifyRotation(bytes, *pub, known);
        r.check(accepted == v.at("accept").get<bool>(), "statement vectors: " + kind + ": " + v.value("what", ""));
    }
}

bool makeSuiteVectors(Json& out) {
    TenantKeys t;
    auto tk = kemFromSeed(fixedSecret("tenant kem"));
    auto ts = sigFromSeeds(fixedSecret("tenant ml-dsa"), fixedSecret("tenant ed25519"));
    auto nk = kemFromSeed(fixedSecret("next kem"));
    auto ns = sigFromSeeds(fixedSecret("next ml-dsa"), fixedSecret("next ed25519"));
    if (!tk || !ts || !nk || !ns) return false;
    t.sec.pub = TenantPublic{"tenant-vectors", tk->pk, ts->pk};
    t.sec.kemSeed = tk->seed;
    t.sign = *ts;

    out["about"] = "Vectors of the whole AnchorBolt E2E suite, written by `anchorbolt e2e-selftest make-vectors`. "
                   "The keys are fixed test keys. Bytes are base64url; seq is decimal text. "
                   "Envelope plaintext byte i is (i * 7 + 3) mod 256, including the 100000-byte log. "
                   "Key record i uses eseed = SHA256('anchorbolt test vector: key record i ml-kem') | "
                   "SHA256('anchorbolt test vector: key record i x25519'), with i = 0, 1.";
    out["suite"] = Json{{"kem", kKemMlkem768X25519}, {"kdf", kKdfHkdfSha256}, {"aead", kAeadAes256Gcm}, {"sig", kSigMldsa44Ed25519}};
    out["tenant"] = Json{{"tenantId", t.sec.pub.tenantId}, {"kem", b64(tk->pk)}, {"sig", b64(ts->pk)},
                         {"kemSeed", b64(B(tk->seed))}, {"mldsaSeed", b64(B(ts->mldsaSeed))},
                         {"ed25519Seed", b64(B(ts->edSeed))},
                         {"keyId", b64(keyId(t.sec.pub))}, {"pairingCode", pairingCode(t.sec.pub)}};
    Rotation rot;
    rot.tenantId = t.sec.pub.tenantId;
    rot.generation = 2;
    rot.newKem = nk->pk;
    rot.newSig = ns->pk;
    rot.timeMs = 1766300000000LL;
    out["rotation"] = Json{{"generation", 2}, {"timeMs", rot.timeMs}, {"newKem", b64(rot.newKem)}, {"newSig", b64(rot.newSig)},
                           {"bytes", b64(rawRotationFrom(t.sign, t.sec.pub, rot))}};

    Json messages = Json::array();
    uint64_t seq = 9007199254740993ULL;   // above 2^53
    for (uint8_t k : kKinds) {
        Meta m{t.sec.pub.tenantId, "app-vectors", (Kind)k, seq++, 1766300000000LL + k};
        string text = k == 1 ? "" : string("vector ") + kindName((Kind)k) + " / \xe8\xa8\x98\xe9\x8c\xb2";
        Bytes eseed = B(fixedSecret("eseed ml-kem " + to_string(k))), x = B(fixedSecret("eseed x25519 " + to_string(k)));
        eseed.insert(eseed.end(), x.begin(), x.end());
        KemEnc enc{};
        Bytes aad = buildAad(m, keyId(t.sec.pub));
        hpke::Context ctx;
        if (!hpke::setupBaseS(t.sec.pub.kem, infoFor(m.kind), enc, ctx, &eseed)) return false;
        auto ct = ctx.seal(aad, B(text));
        if (!ct) return false;
        messages.push_back(Json{{"meta", metaJson(m)}, {"eseed", b64(eseed)}, {"pt", b64(B(text))}, {"aad", b64(aad)},
                            {"key", b64(ctx.key)}, {"baseNonce", b64(ctx.baseNonce)}, {"exporterSecret", b64(ctx.exporterSecret)},
                            {"chunkKey", b64(ctx.exportSecret(B(exportLabel(Export::ChunkKey)), 32))},
                            {"liveKey", b64(ctx.exportSecret(B(exportLabel(Export::LiveKey)), 32))},
                            {"enc", b64(enc)}, {"ct", b64(*ct)}});
        // The seq goes through JSON as text: above 2^53 a browser would round it.
        messages.back()["meta"]["seq"] = to_string(m.seq);
    }
    out["hpke"] = messages;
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
    out["envelopes"] = Json::array();
    for (uint8_t k : kKinds) {
        for (size_t n : {size_t(0), size_t(5), size_t(100000)}) {
            if (n == 100000 && k != 1) continue;
            Meta m{t.sec.pub.tenantId, "app-vectors", (Kind)k, seq++, 1766300000000LL + k};
            Bytes pt(n);
            for (size_t i = 0; i < n; i++) pt[i] = (uint8_t)(i * 7 + 3);
            Bytes eseed = vectorEseed("envelope " + to_string(k) + "/" + to_string(n));
            Secret32 key;
            Bytes envelope = sealEnvelope(t.sec.pub, m, pt, Export::ChunkKey, &key, &eseed);
            if (envelope.empty()) return false;
            out["envelopes"].push_back(Json{{"meta", metaJson(m)}, {"eseed", b64(eseed)},
                                          {"pt", b64(pt)}, {"envelope", b64(envelope)}, {"chunkKey", b64(key.b)}});
        }
    }
    out["keyRecords"] = Json::array();
    out["epochRecords"] = Json::array();
    for (int i = 0; i < 2; i++) {
        EpochId ek{};
        for (size_t j = 0; j < ek.size(); j++) ek[j] = (uint8_t)((size_t)i * 8 + j);
        Meta m{t.sec.pub.tenantId, "app-vectors", Kind::Key, (uint64_t)(i + 1), 1766300000000LL + i};
        Bytes eseed = vectorEseed("key record " + to_string(i));
        Secret32 key;
        Bytes envelope = sealEnvelope(t.sec.pub, m, B(ek), Export::ChunkKey, &key, &eseed);
        if (envelope.empty()) return false;
        out["keyRecords"].push_back(Json{{"meta", metaJson(m)}, {"ek", b64(ek)},
                                       {"envelope", b64(envelope)}, {"dataKey", b64(key.b)}});
        if (i != 0) continue;
        for (uint8_t k = 1; k <= 8; k++) {
            RecordHeader h{m.tenantId, m.appId, (Kind)k, k == 8 ? 9007199254740993ULL : (uint64_t)k,
                           m.timeMs + k, ek};
            Bytes pt = B("epoch record " + to_string(k));
            auto ct = sealEpochRecord(key, h, pt);
            if (!ct) return false;
            out["epochRecords"].push_back(Json{{"header", headerJson(h)}, {"headerBytes", b64(recordHeader(h))},
                                             {"pt", b64(pt)}, {"ct", b64(*ct)}});
        }
    }
    return makeUserKeyVectors(out["userKey"]) && makeStatementVectors(out["statements"]);
}

void runSuiteVectors(Results& r, const Json& file) {
    int before = r.checks;
    // Recompute the whole file; only statement signatures may differ.
    Json own;
    r.check(makeSuiteVectors(own), "suite vectors recomputed");
    auto cut = [](const Json& j) {
        Bytes b = unb64(j);
        b.resize(b.size() > kSignatureLen ? b.size() - kSignatureLen : 0);
        return b;
    };
    for (const char* k : {"suite", "tenant", "records", "hpke", "userKey", "envelopes", "keyRecords", "epochRecords"}) r.check(own[k] == file.value(k, Json()), string("suite vectors: ") + k);
    runUserKeyVectors(r, file);
    runStatementVectors(r, own.at("statements"), file.at("statements"));
    Json a = own["rotation"], b = file.value("rotation", Json::object());
    r.check(!cut(a["bytes"]).empty() && cut(a["bytes"]) == cut(b["bytes"]), "suite vectors: rotation bytes");
    a.erase("bytes");
    b.erase("bytes");
    r.check(a == b, "suite vectors: rotation");
    const Json messages = file.value("hpke", Json::array());
    r.check(messages.size() == 9 && own["hpke"].size() == 9, "suite vectors: 9 HPKE messages");
    // The file's rotation verifies and its HPKE messages open.
    const Json tj = file.value("tenant", Json::object());
    auto t = tenantFromJson(tj);
    r.check((bool)t, "suite vectors: tenant");
    if (!t) return;
    Secret32 seed, mldsaSeed, edSeed;
    bool seeds = fill(seed.b, unb64(tj.value("kemSeed", Json()))) &&
                 fill(mldsaSeed.b, unb64(tj.value("mldsaSeed", Json()))) &&
                 fill(edSeed.b, unb64(tj.value("ed25519Seed", Json())));
    auto kem = seeds ? kemFromSeed(seed) : nullopt;
    auto sig = seeds ? sigFromSeeds(mldsaSeed, edSeed) : nullopt;
    bool keys = kem && sig && kem->pk == t->kem && sig->pk == t->sig;
    r.check(keys, "suite vectors: tenant seeds match public keys");
    r.check(verifyRotation(unb64(file["rotation"]["bytes"]), *t, holder(1)) && !verifyRotation(unb64(file["rotation"]["bytes"]), *t, holder(2)),
            "suite vectors: rotation to generation 2");
    if (!keys) return;
    for (auto& e : messages) {
        Json mj = e["meta"];
        mj["seq"] = strtoull(mj.value("seq", "0").c_str(), nullptr, 10);
        Meta m = metaFrom(mj);
        KemEnc enc{};
        hpke::Context ctx;
        bool ready = fill(enc, unb64(e["enc"])) && hpke::setupBaseR(enc, seed, infoFor(m.kind), ctx);
        auto pt = ready ? ctx.open(buildAad(m, keyId(*t)), unb64(e["ct"])) : nullopt;
        r.check(pt && *pt == unb64(e["pt"]), "suite vectors: HPKE seq " + e["meta"].value("seq", "") + " opens");
        r.check(ready && ctx.exportSecret(B(exportLabel(Export::ChunkKey)), 32) == unb64(e["chunkKey"]) &&
                    ctx.exportSecret(B(exportLabel(Export::LiveKey)), 32) == unb64(e["liveKey"]),
                "suite vectors: HPKE exported keys");
    }
    TenantSecret recipient{*t, seed};
    r.check(file.at("envelopes").size() == 19, "suite vectors: 19 envelopes");
    for (const auto& e : file.at("envelopes")) {
        Secret32 key;
        auto pt = openEnvelope(recipient, metaFrom(e.at("meta")), unb64(e.at("envelope")), Export::ChunkKey, &key);
        r.check(pt && *pt == unb64(e.at("pt")), "suite vectors: envelope opens");
        r.check(pt && B(key) == unb64(e.at("chunkKey")), "suite vectors: envelope chunk-key");
    }
    r.check(file.at("keyRecords").size() == 2, "suite vectors: two key records");
    map<EpochId, Secret32> dataKeys;
    for (const auto& e : file.at("keyRecords")) {
        EpochId ek{};
        bool valid = fill(ek, unb64(e.at("ek")));
        auto key = valid ? openKeyRecord(recipient, metaFrom(e.at("meta")), unb64(e.at("envelope")), ek) : nullopt;
        r.check(key && B(*key) == unb64(e.at("dataKey")), "suite vectors: key record opens");
        if (key) dataKeys.emplace(ek, *key);
    }
    r.check(file.at("epochRecords").size() == 8, "suite vectors: eight epoch records");
    for (const auto& e : file.at("epochRecords")) {
        RecordHeader h = headerFrom(e.at("header"));
        r.check(recordHeader(h) == unb64(e.at("headerBytes")), "suite vectors: record header bytes");
        auto it = dataKeys.find(h.ek);
        auto pt = it == dataKeys.end() ? nullopt : openEpochRecord(it->second, h, unb64(e.at("ct")));
        r.check(pt && *pt == unb64(e.at("pt")), "suite vectors: epoch record opens");
    }
    cout << "suite vectors: " << (r.checks - before) << " checks" << endl;
}

// Mean time of each operation, over about half a second each.
int runBench() {
    TenantKeys t = makeTenant("tenant-bench");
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
    time("sign", [&] { return sigSign(t.sign, msg, sig); });
    time("verify", [&] { return sigVerify(t.sec.pub.sig, msg, sig); });
    for (size_t n : {(size_t)1024, (size_t)262144}) {
        Meta m{"tenant-bench", "app-1", Kind::Log, 1, 1766300000000LL};
        Bytes pt = randomPayload(n), ct;
        string of = " " + to_string(n / 1024) + " KiB";
        Bytes aad = buildAad(m, keyId(t.sec.pub)), info = infoFor(m.kind);
        time("HPKE seal" + of, [&] {
            hpke::Context ctx;
            if (!hpke::setupBaseS(t.sec.pub.kem, info, enc, ctx)) return false;
            auto c = ctx.seal(aad, pt);
            if (c) ct = *c;
            return (bool)c;
        });
        time("HPKE open" + of, [&] {
            hpke::Context ctx;
            return hpke::setupBaseR(enc, t.sec.kemSeed, info, ctx) && (bool)ctx.open(aad, ct);
        });
    }
    return allOk ? 0 : 1;
}

// ---------------------------------------------------------------------------
// cross tests with the browser module (scripts/dev/e2e-smoke.sh)

Json recordsJson(const Secret32& key, const Meta& m, const EpochId& ek) {
    Json arr = Json::array();
    for (uint8_t i = 0; i < 4; i++) {
        RecordHeader h{m.tenantId, m.appId, (Kind)(i + 1), m.seq + i, m.timeMs + i, ek};
        Bytes pt = i == 2 ? randomPayload(70000) : B("chunk record " + to_string(i) + " / 記録");
        auto ct = sealEpochRecord(key, h, pt);
        if (!ct) break;
        arr.push_back(Json{{"header", headerJson(h)}, {"ct", b64(*ct)}, {"pt", b64(pt)}});
    }
    return arr;
}

// Cross-test JSON holds random user keys; wipe its owned strings on every exit.
void wipeJson(Json& j) {
    if (j.is_string()) wipeText(j.get_ref<string&>());
    else if (j.is_object() || j.is_array()) for (auto& value : j) wipeJson(value);
}
struct JsonWiper {
    Json* j;
    ~JsonWiper() { if (j) wipeJson(*j); }
};

optional<Secret32> userKeyFromJson(const Json& j) {
    auto it = j.find("userKey");
    if (it == j.end() || !it->is_string()) return nullopt;
    return userKeyFromText(it->get_ref<const string&>());
}

// Cross JSON: tenant.json is {tenantId, kem, sig, keyId, pairingCode, userKey}.
// userKey is its abk1- text; both ends derive and check the public keys.
// cross-seal writes {keyId, pairingCode, hpke, chunk, cppTenant, rotationByCpp,
// offByCpp, statementsNowMs}. Both statements use the user-key signing key;
// statementsNowMs is the holder clock for both. Off is generation 8 with a
// 30-day lifetime beginning at 1766300003000.
// cppTenant has the same fields as tenant.json. hpke has 32 {meta, envelope,
// pt} entries: four sizes for kinds 1..5, three for kinds 6..8 and 10.
// chunk is a key record {meta, ek, envelope, records}; its four epoch records
// are {header, ct, pt}. Header is {tenantId, appId, kind, seq, atMs, ek}.
// Bytes are base64url; all seqs are decimal strings (also above 2^53).
// state.json is {cppTenant: {tenantId, kem, sig, userKey}} (no seeds).
// cross-open reads {hpke, chunk, rotation, off, statementsNowMs} from the browser:
// the same fields, encrypted to cppTenant, and statements signed with the
// browser tenant's user-key signing key (rotation generation 2, off above 1).
// The scratch state contains only test keys.
int crossSeal(const vector<string>& a) {
    if (a.size() != 4) { cerr << "usage: e2e-selftest cross-seal <tenant.json> <out.json> <state.json>\n"; return 2; }
    Results r;
    auto tj = readJson(a[1]);
    JsonWiper tenantWiper{tj ? &*tj : nullptr};
    auto tenant = tj ? tenantFromJson(*tj) : nullopt;
    r.check((bool)tenant, "tenant.json readable");
    if (!tenant) return r.report("cross-seal");
    r.check(b64(keyId(*tenant)) == tj->value("keyId", ""), "key_id matches the browser's");
    r.check(pairingCode(*tenant) == tj->value("pairingCode", ""), "pairing code matches the browser's");

    auto browserKey = userKeyFromJson(*tj);
    auto browserPublic = browserKey ? userKeyPublic(*browserKey, tenant->tenantId) : nullopt;
    bool browserMatches = browserPublic && browserPublic->kem == tenant->kem && browserPublic->sig == tenant->sig;
    r.check(browserMatches, "the browser's user key derives the browser's tenant keys");
    if (!browserMatches) return r.report("cross-seal");
    auto cppKey = userKeyGenerate();
    auto cppKeys = cppKey ? userKeySecret(*cppKey, "cpp-tenant") : nullopt;
    r.check((bool)cppKeys, "C++ user key derives tenant keys");
    if (!cppKeys) return r.report("cross-seal");
    TenantSecret cppTenant = *cppKeys;
    Json out;
    JsonWiper outWiper{&out};
    out["keyId"] = b64(keyId(*tenant));
    out["pairingCode"] = pairingCode(*tenant);
    Json messages = Json::array();
    uint64_t seq = 0;
    for (uint8_t k : kKinds) {
        int sizes = k <= 5 ? 4 : 3;
        for (int i = 0; i < sizes; i++) {
            Meta m{tenant->tenantId, "app-" + to_string(k), (Kind)k, seq++, 1766300000000LL + (int64_t)seq};
            Bytes pt = i == 0 ? Bytes{} : i == 1 ? B("hello") : i == 2 ? randomPayload(100000) : B("日本語のログ行 ✓");
            Bytes envelope = sealEnvelope(*tenant, m, pt);
            r.check(!envelope.empty(), "seal kind " + to_string(k));
            if (!envelope.empty()) messages.push_back(Json{{"meta", metaJson(m)}, {"envelope", b64(envelope)}, {"pt", b64(pt)}});
        }
    }
    out["hpke"] = messages;
    EpochId ek{};
    bool random = randomBytes(ek.data(), ek.size());
    r.check(random, "chunk epoch id generated");
    if (!random) return r.report("cross-seal");
    Meta m{tenant->tenantId, "app-1", Kind::Key, 1000, 1766300001000LL};
    Secret32 key;
    Bytes envelope = sealEnvelope(*tenant, m, B(ek), Export::ChunkKey, &key);
    r.check(!envelope.empty(), "chunk key envelope sealed");
    if (envelope.empty()) return r.report("cross-seal");
    out["chunk"] = Json{{"meta", metaJson(m)}, {"ek", b64(ek)}, {"envelope", b64(envelope)},
                         {"records", recordsJson(key, m, ek)}};
    r.check(out["chunk"]["records"].size() == 4, "chunk epoch records sealed");
    // Derive the signing key only for these two statements; its seeds wipe on exit.
    {
        auto signing = signingKeyFromUserKey(*cppKey, cppTenant.pub.tenantId);
        r.check((bool)signing, "C++ user key derives signing key");
        if (!signing) return r.report("cross-seal");
        TenantKeys next = makeTenant(cppTenant.pub.tenantId);
        Rotation rot;
        rot.tenantId = cppTenant.pub.tenantId;
        rot.generation = 7;
        rot.newKem = next.sec.pub.kem;
        rot.newSig = next.sec.pub.sig;
        rot.timeMs = 1766300003000LL;
        out["cppTenant"] = Json{{"tenantId", cppTenant.pub.tenantId},
                                {"kem", b64(cppTenant.pub.kem)},
                                {"sig", b64(cppTenant.pub.sig)},
                                {"keyId", b64(keyId(cppTenant.pub))},
                                {"pairingCode", pairingCode(cppTenant.pub)}};
        out["cppTenant"]["userKey"] = userKeyText(*cppKey);
        r.check(!out["cppTenant"]["userKey"].get_ref<const string&>().empty(), "C++ user key text encoded");
        Bytes rotation = signRotation(rot, *signing);
        r.check(!rotation.empty(), "C++ rotation signed");
        out["rotationByCpp"] = b64(rotation);
        Off off;
        off.tenantId = cppTenant.pub.tenantId;
        off.generation = 8;
        off.timeMs = 1766300003000LL;
        off.expiresMs = off.timeMs + kOffMaxLifetimeMs;
        Bytes statement = signOff(off, *signing);
        r.check(!statement.empty(), "C++ off signed");
        out["offByCpp"] = b64(statement);
        out["statementsNowMs"] = off.timeMs + 1000;
    }
    Json state{{"cppTenant", Json{{"tenantId", cppTenant.pub.tenantId},
                                  {"kem", b64(cppTenant.pub.kem)},
                                  {"sig", b64(cppTenant.pub.sig)}}}};
    JsonWiper stateWiper{&state};
    state["cppTenant"]["userKey"] = out["cppTenant"]["userKey"];
    r.check(writeJson(a[2], out), "write out.json");
    r.check(writeJson(a[3], state), "write state.json");
    cout << "cross-seal: " << messages.size() << " hpke envelopes, 4 chunk epoch records" << endl;
    return r.report("cross-seal");
}

int crossOpen(const vector<string>& a) {
    if (a.size() != 4) { cerr << "usage: e2e-selftest cross-open <state.json> <tenant.json> <js-out.json>\n"; return 2; }
    Results r;
    auto sj = readJson(a[1]);
    auto tj = readJson(a[2]);
    auto jj = readJson(a[3]);
    JsonWiper stateWiper{sj ? &*sj : nullptr}, tenantWiper{tj ? &*tj : nullptr};
    r.check(sj && tj && jj, "input files readable");
    if (!sj || !tj || !jj) return r.report("cross-open");
    auto jsTenant = tenantFromJson(*tj);
    r.check((bool)jsTenant, "browser tenant public key");

    TenantSecret cppTenant;
    {
        const Json& ct = (*sj)["cppTenant"];
        auto pub = tenantFromJson(ct);
        auto s = userKeyFromJson(ct);
        auto keys = pub && s ? userKeySecret(*s, pub->tenantId) : nullopt;
        bool matches = keys && keys->pub.kem == pub->kem && keys->pub.sig == pub->sig;
        r.check(matches, "cppTenant user key reloads and matches public keys");
        if (!matches) return r.report("cross-open");
        cppTenant = *keys;
    }
    int opened = 0;
    r.check((*jj)["hpke"].size() == 32, "browser sends 32 envelopes");
    for (auto& e : (*jj)["hpke"]) {
        Meta m = metaFrom(e["meta"]);
        Bytes envelope = unb64(e["envelope"]), pt = unb64(e["pt"]);
        string tag = "js envelope seq " + to_string(m.seq);
        auto o = openEnvelope(cppTenant, m, envelope);
        r.check(o && *o == pt, tag + " open");
        if (o && *o == pt) opened++;
        vector<size_t> offsets;
        for (size_t off = 0; off < 25; off++) offsets.push_back(off);
        for (size_t off = 1145; off < 1149; off++) offsets.push_back(off);
        for (size_t off : {size_t(25), size_t(600), size_t(1113), size_t(1144), size_t(1149),
                          envelope.size() / 2, envelope.size() - 1}) offsets.push_back(off);
        for (size_t off : offsets) {
            if (off >= envelope.size()) continue;
            Bytes changed = envelope;
            changed[off] ^= 1;
            r.check(!openEnvelope(cppTenant, m, changed), tag + " flipped byte " + to_string(off) + " fails");
        }
        vector<Meta> altered(5, m);
        altered[0].tenantId += "x"; altered[1].appId += "x"; altered[2].kind = m.kind == Kind::Log ? Kind::Thumb : Kind::Log;
        altered[3].seq++; altered[4].timeMs++;
        for (const auto& mm : altered)
            r.check(!openEnvelope(cppTenant, mm, envelope), tag + " changed metadata fails");
        auto decoded = decodeEnvelope(envelope);
        r.check(decoded.has_value(), tag + " decodes");
        if (decoded) {
            decoded->keyId[0] ^= 1;
            uint64_t count = kemDecapCount();
            r.check(!openEnvelope(cppTenant, m, encodeEnvelope(*decoded)) && kemDecapCount() == count,
                    tag + " another key_id refused without decapsulation");
        }
    }
    const Json& chunk = (*jj)["chunk"];
    EpochId ek{};
    bool validEk = fill(ek, unb64(chunk["ek"]));
    auto key = validEk ? openKeyRecord(cppTenant, metaFrom(chunk["meta"]), unb64(chunk["envelope"]), ek) : nullopt;
    r.check(key.has_value(), "chunk key record opens");
    r.check(chunk["records"].size() == 4, "chunk has four records");
    if (key) for (const auto& rec : chunk["records"]) {
        RecordHeader h = headerFrom(rec["header"]);
        Bytes ct = unb64(rec["ct"]);
        vector<RecordHeader> altered(6, h);
        altered[0].tenantId += "x"; altered[1].appId += "x"; altered[2].kind = h.kind == Kind::Log ? Kind::Thumb : Kind::Log;
        altered[3].seq++; altered[4].atMs++; altered[5].ek[0] ^= 1;
        for (const auto& changed : altered)
            r.check(!openEpochRecord(*key, changed, ct), "chunk changed record header fails");
        auto pt = openEpochRecord(*key, h, ct);
        r.check(h.ek == ek && pt && *pt == unb64(rec["pt"]), "chunk epoch record opens");
    }

    // The browser's tenant signed a rotation.
    bool rotationOk = false;
    if (jsTenant) {
        auto rot = verifyRotation(unb64((*jj)["rotation"]), *jsTenant, holder(1));
        bool accepted = rot && rot->generation == 2;
        bool refused = !verifyRotation(unb64((*jj)["rotation"]), *jsTenant, holder(2));
        r.check(accepted, "browser-made rotation verifies (generation 2 over 1)");
        r.check(refused, "browser rotation refused at generation 2");
        rotationOk = accepted && refused;
    }
    bool offOk = false;
    if (jsTenant) {
        const Bytes statement = unb64((*jj)["off"]);
        Holder h = holder(1);
        h.nowMs = jj->value("statementsNowMs", int64_t{0});
        auto off = verifyOff(statement, *jsTenant, h);
        r.check((bool)off, "browser-made off verifies above holder generation 1");
        if (off) {
            Holder expired = h;
            expired.nowMs = off->expiresMs < INT64_MAX ? off->expiresMs + 1 : INT64_MAX;
            bool refusedExpired = !verifyOff(statement, *jsTenant, expired);
            h.generation = off->generation;
            bool refusedGeneration = !verifyOff(statement, *jsTenant, h);
            r.check(refusedExpired, "browser off refused past expiry");
            r.check(refusedGeneration, "browser off refused at its generation");
            offOk = refusedExpired && refusedGeneration;
        }
    }
    cout << "cross-open: " << opened << " browser hpke messages opened" << endl;
    // Shown in the smoke output: the browser signed, C++ verified.
    cout << "cross-open: browser-signed rotation " << (rotationOk ? "verified" : "NOT verified")
         << " by C++ (generation 2 over 1; refused at 2)" << endl;
    cout << "cross-open: browser-signed off " << (offOk ? "verified" : "NOT verified")
         << " by C++ (above generation 1; refused past expiry and at its generation)" << endl;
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
    runHkdfTests(r);
    runKeysTests(r);
    runUserKeyTests(r);
    runHybridTests(r);
    runLowOrderTests(r);
    runFormatTests(r);
    runHpkeRecordTests(r);
    runSigningInterfaceTests(r);
    runGenerationStepTests(r);
    runEmptyTenantTests(r);
    for (auto group : {pair<const char*, void (*)(Results&)>{"envelopes", runEnvelopeTests},
                       {"key records", runKeyRecordTests}, {"epoch sealer", runEpochSealerTests}}) {
        int start = r.checks;
        group.second(r);
        cout << group.first << ": " << r.checks - start << " checks" << endl;
    }
    for (auto group : {pair<const char*, void (*)(Results&)>{"rotation statements", runStatementTests},
                       {"off statements", runOffTests}}) {
        int start = r.checks;
        group.second(r);
        cout << group.first << ": " << r.checks - start << " checks" << endl;
    }
    runCounterTests(r);
    cout << "other checks: " << (r.checks - before) << endl;
    return r.report("e2e-selftest");
}

} // namespace e2e
