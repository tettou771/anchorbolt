// `anchorbolt e2e-selftest` (not in the help): known-answer and negative
// tests of the E2E core, and the C++ half of scripts/dev/e2e-smoke.sh.
//
//   anchorbolt e2e-selftest [--vectors <hpke-base-vectors.json>]
//   anchorbolt e2e-selftest cross-seal <tenant.json> <out.json> <state.json>
//   anchorbolt e2e-selftest cross-open <state.json> <tenant.json> <js-out.json>
//
// Exit 0 when every check passed, 1 otherwise, 2 on a usage error.

#include "E2E.h"

#include <TrussC.h>   // tc::Json

#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#else
#include <process.h>
#endif

using namespace std;
using tc::Json;
namespace fs = std::filesystem;

namespace e2e {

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
Bytes B(const Key32& k) { return Bytes(k.begin(), k.end()); }
Bytes B(const Secret32& k) { return Bytes(k.b.begin(), k.b.end()); }
bool eq(const Key32& a, const Key32& b) { return a == b; }

string b64(const Bytes& b) { return base64url(b); }
string b64(const Key32& k) { return base64url(k.data(), 32); }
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
void runHpkeVector(Results& r, const Json& v, int* encCount) {
    uint16_t aead = (uint16_t)v.value("aead_id", 0);
    string tag = "hpke base/aead" + to_string(aead);
    Bytes info = H(v.value("info", ""));
    if (v.contains("ikmE")) {
        r.check(hpke::deriveKeyPair(H(v["ikmE"])).sk.b == S(H(v["skEm"])).b, tag + " DeriveKeyPair(E)");
        r.check(hpke::deriveKeyPair(H(v["ikmR"])).sk.b == S(H(v["skRm"])).b, tag + " DeriveKeyPair(R)");
    }
    Secret32 skE = S(H(v["skEm"]));
    X25519Pair recip = x25519FromSecret(S(H(v["skRm"])));
    r.check(eq(recip.pk, K(H(v["pkRm"]))), tag + " pkR");
    Key32 enc{};
    hpke::Context s, rc;
    bool okS = hpke::setupBaseS(aead, recip.pk, info, enc, s, &skE);
    r.check(okS, tag + " SetupBaseS");
    r.check(eq(enc, K(H(v["enc"]))), tag + " enc");
    bool okR = hpke::setupBaseR(aead, enc, recip, info, rc);
    r.check(okR, tag + " SetupBaseR");
    r.check(s.key == H(v["key"]), tag + " key");
    r.check(s.baseNonce == H(v["base_nonce"]), tag + " base_nonce");
    r.check(s.exporterSecret == H(v["exporter_secret"]), tag + " exporter_secret");
    int n = 0;
    for (auto& e : v["encryptions"]) {
        auto ct = s.seal(H(e["aad"]), H(e["pt"]));
        r.check(ct && *ct == H(e["ct"]), tag + " seal #" + to_string(n));
        auto pt = rc.open(H(e["aad"]), H(e["ct"]));
        r.check(pt && *pt == H(e["pt"]), tag + " open #" + to_string(n));
        n++;
    }
    for (auto& x : v["exports"]) {
        Bytes got = s.exportSecret(H(x["exporter_context"]), x.value("L", 0));
        r.check(got == H(x["exported_value"]), tag + " export");
        r.check(rc.exportSecret(H(x["exporter_context"]), x.value("L", 0)) == got,
                tag + " export (receiver)");
    }
    if (encCount) *encCount += n;
}

// Two embedded vectors (the first encryption and one export of each), so the
// selftest means something without the vectors file.
Json embeddedVectors() {
    return Json::array({
        Json{{"aead_id", 1}, {"info", "4f6465206f6e2061204772656369616e2055726e"},
             {"skEm", "52c4a758a802cd8b936eceea314432798d5baf2d7e9235dc084ab1b9cfa2f736"},
             {"skRm", "4612c550263fc8ad58375df3f557aac531d26850903e55a9f23f21d8534e8ac8"},
             {"pkRm", "3948cfe0ad1ddb695d780e59077195da6c56506b027329794ab02bca80815c4d"},
             {"enc", "37fda3567bdbd628e88668c3c8d7e97d1d1253b6d4ea6d44c150f741f1bf4431"},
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
        Json{{"aead_id", 2}, {"info", "4f6465206f6e2061204772656369616e2055726e"},
             {"skEm", "179d4b53b6365c45b600c4163b61d95cbc2f4d9e36f1695558dce265ab8bab11"},
             {"skRm", "497b4502664cfea5d5af0b39934dac72242a74f8480451e1aee7d6a53320333d"},
             {"pkRm", "430f4b9859665145a6b1ba274024487bd66f03a2dd577d7753c68d7d7d00c00c"},
             {"enc", "6c93e09869df3402d7bf231bf540fadd35cd56be14f97178f0954db94b7fc256"},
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

struct TenantKeys {
    TenantSecret sec;
    Ed25519Pair ed;
};
TenantKeys makeTenant(const string& id) {
    TenantKeys t;
    auto x = x25519Generate();
    auto ed = ed25519Generate();
    if (!x || !ed) return t;
    t.sec.pub.tenantId = id;
    t.sec.pub.x25519 = x->pk;
    t.sec.pub.ed25519 = ed->pk;
    t.sec.x25519Sk = x->sk;
    t.ed = *ed;
    return t;
}

// What the admin's browser does when it approves a pairing: certify a venue
// key for one app, then verify the certificate as every reader does.
optional<VerifiedVenue> certify(const TenantKeys& t, const string& appId, const VenuePublic& v) {
    VenueCert c;
    c.tenantId = t.sec.pub.tenantId;
    c.appId = appId;
    c.venue = v;
    return verifyVenueCert(signVenueCert(c, t.ed.seed), t.sec.pub);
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
    r.check(B("anchorbolt/e2e/v1/member-key") == infoFor(Kind::MemberKey), "info for member-key");
    r.check(!kindFromByte(0) && !kindFromByte(10) && kindFromByte(8) == Kind::Live, "kind enum range");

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
    for (int i = 0; i < 32; i++) { tp.x25519[i] = (uint8_t)i; tp.ed25519[i] = (uint8_t)(i + 32); }
    Bytes hin = B("anchorbolt/tenant-key/v1");
    hin.push_back(0);
    hin.push_back(6);
    for (char c : string("tenant")) hin.push_back((uint8_t)c);
    hin.insert(hin.end(), tp.x25519.begin(), tp.x25519.end());
    hin.insert(hin.end(), tp.ed25519.begin(), tp.ed25519.end());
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
    tp2 = tp;
    tp2.ed25519[0] ^= 1;
    r.check(keyId(tp2) != keyId(tp), "key_id depends on the Ed25519 key");
    Key32 abc{};
    r.check(sha256(B("abc").data(), 3, abc) &&
                abc == K(H("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")),
            "SHA-256('abc')");
}

void runLowOrderTests(Results& r) {
    auto good = x25519Generate();
    r.check((bool)good, "x25519 keygen");
    if (!good) return;
    int i = 0;
    for (auto& p : lowOrderPoints()) {
        string tag = "low-order point #" + to_string(i++);
        Key32 enc{};
        hpke::Context ctx;
        r.check(!hpke::setupBaseS(kAeadAes256Gcm, p, B("x"), enc, ctx), tag + " refused as pkR");
        hpke::Context rc;
        r.check(!hpke::setupBaseR(kAeadAes256Gcm, p, *good, B("x"), rc), tag + " refused as enc");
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

    // Round trip for every kind and a few sizes.
    for (uint8_t k = 1; k <= 9; k++) {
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
            r.check(env->size() == 1 + 6 + 2 + 16 + 32 + 4 + n + 16 + 2 + 16 + 64, tag + " size");
        }
    }

    // One small envelope for the tamper tests.
    Meta m{"tenant-a", "app-1", Kind::Event, 42, 1766300000123LL};
    Bytes pt = B("door sensor 3 tripped");
    auto envOpt = seal(m, t.sec.pub, *venue, pt);
    r.check((bool)envOpt, "tamper base seal");
    if (!envOpt) return;
    const Bytes env = *envOpt;

    // Flip every bit of the envelope: each must fail both verify and open.
    int verifyPass = 0, openPass = 0;
    for (size_t i = 0; i < env.size(); i++) {
        for (int bit = 0; bit < 8; bit++) {
            Bytes e = env;
            e[i] ^= (uint8_t)(1 << bit);
            if (verifyEnvelope(m, e, vv)) verifyPass++;
            if (open(m, e, t.sec, vv)) openPass++;
        }
    }
    r.check(verifyPass == 0, "every 1-bit change of the envelope fails verify (" +
                                 to_string(env.size() * 8) + " tried, " + to_string(verifyPass) +
                                 " passed)");
    r.check(openPass == 0, "every 1-bit change of the envelope fails open (" +
                               to_string(openPass) + " passed)");
    // Regions by name, for the report.
    auto flipAt = [&](size_t off) { Bytes e = env; e[off] ^= 1; return e; };
    size_t encOff = 1 + 6 + 2 + 16, ctOff = encOff + 32 + 4, sigOff = env.size() - 64;
    r.check(!open(m, flipAt(encOff + 3), t.sec, vv), "changed enc fails");
    r.check(!open(m, flipAt(ctOff + 2), t.sec, vv), "changed ct fails");
    r.check(!open(m, flipAt(env.size() - 1), t.sec, vv), "changed sig fails");
    r.check(!open(m, flipAt(3), t.sec, vv), "changed suite fails");
    Bytes longer = env;
    longer.push_back(0);
    r.check(!open(m, longer, t.sec, vv), "a trailing byte fails");
    r.check(!open(m, Bytes(env.begin(), env.end() - 1), t.sec, vv), "a truncated envelope fails");
    r.check(!open(m, Bytes{}, t.sec, vv), "an empty envelope fails");
    (void)sigOff;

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
    wrongSk.x25519Sk = other.sec.x25519Sk;
    r.check(!open(m, env, wrongSk, vv), "the right key_id with a wrong private key fails");
    r.check(!verifyEnvelope(m, env, vv2) && !open(m, env, t.sec, vv2), "another venue key fails");
    VenuePublic swapped = vp;
    swapped.ed25519 = vp2.ed25519;
    auto cSwapped = certify(t, "app-1", swapped);
    r.check(cSwapped && !verifyEnvelope(m, env, *cSwapped),
            "a venue cert with another Ed25519 key fails");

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

    // A venue that signs garbage still cannot get past the AEAD.
    {
        auto e = decodeEnvelope(env);
        r.check(e && encodeEnvelope(*e) == env, "envelope decode/encode round trip");
        e->ct[0] ^= 1;
        Bytes aad = buildAad(m, e->keyId);
        Bytes in = envelopeSigInput(aad, *e);
        e->sig = ed25519Sign(venue->ed.seed, in.data(), in.size());
        Bytes resigned = encodeEnvelope(*e);
        r.check(verifyEnvelope(m, resigned, vv), "re-signed changed ct verifies");
        r.check(!open(m, resigned, t.sec, vv), "re-signed changed ct still fails open (AEAD)");
        auto e2 = decodeEnvelope(env);
        e2->aead = kAeadAes128Gcm;
        in = envelopeSigInput(aad, *e2);
        e2->sig = ed25519Sign(venue->ed.seed, in.data(), in.size());
        r.check(!open(m, encodeEnvelope(*e2), t.sec, vv), "re-signed AES-128 suite is refused");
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
        VenueCert c;
        c.tenantId = "tenant-a";
        c.appId = "app-7";
        c.venue = vp;
        Bytes cert = signVenueCert(c, t.ed.seed);
        auto v = verifyVenueCert(cert, t.sec.pub);
        r.check(v && v->appId() == "app-7" && v->venue().ed25519 == vp.ed25519 &&
                    v->tenantKeyId() == keyId(t.sec.pub),
                "venue cert verifies");
        int pass = 0;
        for (size_t i = 0; i < cert.size(); i++) {
            Bytes e = cert;
            e[i] ^= 0x04;
            if (verifyVenueCert(e, t.sec.pub)) pass++;
        }
        r.check(pass == 0, "every changed byte of the venue cert fails");
        TenantPublic otherT = other.sec.pub;
        r.check(!verifyVenueCert(cert, otherT), "venue cert under another tenant key fails");
        TenantPublic renamed = t.sec.pub;
        renamed.tenantId = "tenant-b";
        r.check(!verifyVenueCert(cert, renamed), "venue cert for another tenant id fails");
        r.check(!verifyVenueCert(signVenueCert(c, other.ed.seed), t.sec.pub),
                "venue cert signed by another key fails");
    }

    // Rotation statement.
    {
        TenantKeys next = makeTenant("tenant-a");
        Rotation rot;
        rot.tenantId = "tenant-a";
        rot.generation = 2;
        rot.newX25519 = next.sec.pub.x25519;
        rot.newEd25519 = next.sec.pub.ed25519;
        rot.timeMs = 1766300000000LL;
        Bytes st = signRotation(rot, t.ed.seed);
        auto v = verifyRotation(st, t.sec.pub, 1);
        r.check(v && v->generation == 2 && v->newX25519 == next.sec.pub.x25519, "rotation verifies");
        r.check(!verifyRotation(st, t.sec.pub, 2), "rotation at the current generation refused");
        r.check(!verifyRotation(st, t.sec.pub, 5), "rotation below the current generation refused");
        r.check(!verifyRotation(signRotation(rot, next.ed.seed), t.sec.pub, 1),
                "rotation signed by the new key (not the current one) refused");
        TenantPublic renamed = t.sec.pub;
        renamed.tenantId = "tenant-b";
        r.check(!verifyRotation(st, renamed, 1), "rotation for another tenant id refused");
        int pass = 0;
        for (size_t i = 0; i < st.size(); i++) {
            Bytes e = st;
            e[i] ^= 0x20;
            if (verifyRotation(e, t.sec.pub, 1)) pass++;
        }
        r.check(pass == 0, "every changed byte of the rotation statement fails");
        // Statements and certificates are not interchangeable.
        r.check(!decodeVenueCert(st) || !verifyVenueCert(st, t.sec.pub), "a rotation is not a venue cert");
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
    auto b = loadOrCreateVenueKey(f, &err);
    r.check(a && b && a->x.pk == b->x.pk && a->ed.pk == b->ed.pk && a->x.sk.b == b->x.sk.b &&
                a->ed.seed.b == b->ed.seed.b,
            "venue key reloads unchanged");
#ifndef _WIN32
    ::chmod(f.c_str(), 0644);
    err.clear();
    r.check(!loadOrCreateVenueKey(f, &err) && err.find("chmod 600") != string::npos,
            "group/other-readable venue key refused with a chmod hint");
    ::chmod(f.c_str(), 0600);
#endif
    {
        // Damage the public key: the pair no longer matches.
        ifstream in(f, ios::binary);
        stringstream ss;
        ss << in.rdbuf();
        string body = ss.str();
        in.close();
        size_t p = body.rfind("\"pk\":\"");
        if (p != string::npos) body[p + 6] = body[p + 6] == 'A' ? 'B' : 'A';
        fs::remove(f, ec);
        {
            ofstream out(f, ios::binary);
            out << body;
        }
#ifndef _WIN32
        ::chmod(f.c_str(), 0600);
#endif
        err.clear();
        r.check(!loadOrCreateVenueKey(f, &err) && err.find("damaged") != string::npos,
                "venue key with a mismatched public key refused");
        {
            ofstream out(f, ios::binary | ios::trunc);
            out << "{not json";
        }
        err.clear();
        r.check(!loadOrCreateVenueKey(f, &err) && err.find("damaged") != string::npos,
                "malformed venue key refused, not replaced");
    }
    fs::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// cross tests with the browser module (scripts/dev/e2e-smoke.sh)

optional<TenantPublic> tenantFromJson(const Json& j) {
    TenantPublic t;
    t.tenantId = j.value("tenantId", "");
    Bytes x = unb64(j.value("x25519", Json())), ed = unb64(j.value("ed25519", Json()));
    if (x.size() != 32 || ed.size() != 32) return nullopt;
    t.x25519 = K(x);
    t.ed25519 = K(ed);
    return t;
}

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
    out["venue"] = Json{{"x25519", b64(vp.x25519)}, {"ed25519", b64(vp.ed25519)},
                        {"keyId", b64(venueKeyId(vp))}};
    out["keyId"] = b64(keyId(*tenant));
    out["pairingCode"] = pairingCode(*tenant);
    Json envs = Json::array();
    int seq = 0;
    for (uint8_t k = 1; k <= 9; k++) {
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
            VenuePublic vb = venuePublic(*venueB);
            Meta m{tenant->tenantId, "app-b", Kind::Event, 9, 1766300002500LL};
            auto env = seal(m, *tenant, *venue, B("not from app-b"));
            out["venueB"] = Json{{"x25519", b64(vb.x25519)}, {"ed25519", b64(vb.ed25519)}};
            out["impostor"] = Json{{"meta", metaJson(m)}, {"env", b64(env.value_or(Bytes{}))}};
        }
    }
    // C++ as the signer for the browser to verify: a venue cert and a
    // rotation statement under cppTenant.
    {
        VenueCert c;
        c.tenantId = cppTenant.sec.pub.tenantId;
        c.appId = "app-cpp";
        c.venue = vp;
        TenantKeys next = makeTenant(cppTenant.sec.pub.tenantId);
        Rotation rot;
        rot.tenantId = cppTenant.sec.pub.tenantId;
        rot.generation = 7;
        rot.newX25519 = next.sec.pub.x25519;
        rot.newEd25519 = next.sec.pub.ed25519;
        rot.timeMs = 1766300003000LL;
        out["cppTenant"] = Json{{"tenantId", cppTenant.sec.pub.tenantId},
                                {"x25519", b64(cppTenant.sec.pub.x25519)},
                                {"ed25519", b64(cppTenant.sec.pub.ed25519)},
                                {"keyId", b64(keyId(cppTenant.sec.pub))},
                                {"pairingCode", pairingCode(cppTenant.sec.pub)}};
        out["certByCpp"] = b64(signVenueCert(c, cppTenant.ed.seed));
        out["rotationByCpp"] = b64(signRotation(rot, cppTenant.ed.seed));
    }
    // A nonce for the browser's live setup (C++ plays the browser there).
    Bytes cppNonce = randomPayload(24);
    out["cppNonce"] = b64(cppNonce);

    Json state{{"venue", Json{{"xsk", b64(B(venue->x.sk))}, {"edSeed", b64(B(venue->ed.seed))}}},
               {"cppTenant", Json{{"tenantId", cppTenant.sec.pub.tenantId},
                                  {"xsk", b64(B(cppTenant.sec.x25519Sk))},
                                  {"edSeed", b64(B(cppTenant.ed.seed))}}},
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

    VenueKey venue;
    venue.x = x25519FromSecret(S(unb64((*sj)["venue"]["xsk"])));
    venue.ed = ed25519FromSeed(S(unb64((*sj)["venue"]["edSeed"])));
    TenantKeys cppTenant;
    {
        X25519Pair x = x25519FromSecret(S(unb64((*sj)["cppTenant"]["xsk"])));
        cppTenant.ed = ed25519FromSeed(S(unb64((*sj)["cppTenant"]["edSeed"])));
        cppTenant.sec.pub.tenantId = (*sj)["cppTenant"].value("tenantId", "");
        cppTenant.sec.pub.x25519 = x.pk;
        cppTenant.sec.pub.ed25519 = cppTenant.ed.pk;
        cppTenant.sec.x25519Sk = x.sk;
    }
    Bytes cppNonce = unb64((*sj)["cppNonce"]);

    // The browser's own "venue" key signed these.
    VenuePublic jsVenue;
    jsVenue.x25519 = K(unb64((*jj)["venue"]["x25519"]));
    jsVenue.ed25519 = K(unb64((*jj)["venue"]["ed25519"]));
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
            for (size_t off : {(size_t)3, (size_t)30, env.size() / 2, env.size() - 70, env.size() - 1}) {
                Bytes t = env;
                t[off] ^= 0x01;
                r.check(!open(m, t, cppTenant.sec, jsVenueCert), tag + " flipped byte " + to_string(off) + " fails");
            }
            Meta mm = m;
            mm.seq++;
            r.check(!open(mm, env, cppTenant.sec, jsVenueCert), tag + " other seq fails");
            auto ov = certFor(m.appId, venuePublic(venue));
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
        VenuePublic vb;
        vb.x25519 = K(unb64((*jj)["venueB"]["x25519"]));
        vb.ed25519 = K(unb64((*jj)["venueB"]["ed25519"]));
        auto cB = certFor(m.appId, vb);
        r.check(cB && !verifyEnvelope(m, env, *cB) && !open(m, env, cppTenant.sec, *cB),
                "impostor: venue B's cert for js-impostor refuses venue A's envelope");
        auto cA = certFor("js-1", jsVenue);
        r.check(cA && !verifyEnvelope(m, env, *cA) && !open(m, env, cppTenant.sec, *cA),
                "impostor: venue A's cert for js-1 refuses its envelope claiming js-impostor");
    }

    // The browser's tenant signed a venue cert for our venue and a rotation.
    if (jsTenant) {
        auto c = verifyVenueCert(unb64((*jj)["cert"]), *jsTenant);
        r.check(c && c->venue().x25519 == venue.x.pk && c->venue().ed25519 == venue.ed.pk &&
                    c->appId() == "app-1",
                "browser-made venue cert verifies");
        Bytes cb = unb64((*jj)["cert"]);
        if (!cb.empty()) { cb[cb.size() / 2] ^= 1; }
        r.check(!verifyVenueCert(cb, *jsTenant), "changed browser venue cert fails");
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
    string vectorsFile;
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i] == "--vectors" && i + 1 < args.size()) vectorsFile = args[++i];
        else {
            cerr << "usage: anchorbolt e2e-selftest [--vectors <file>]\n"
                    "       anchorbolt e2e-selftest cross-seal <tenant.json> <out.json> <state.json>\n"
                    "       anchorbolt e2e-selftest cross-open <state.json> <tenant.json> <js-out.json>\n";
            return 2;
        }
    }
    Results r;
    int encs = 0, vecs = 0;
    for (auto& v : embeddedVectors()) runHpkeVector(r, v, nullptr);
    if (!vectorsFile.empty()) {
        auto vj = readJson(vectorsFile);
        r.check(vj && vj->is_array(), "vectors file readable");
        if (vj && vj->is_array()) {
            for (auto& v : *vj) {
                if (v.value("mode", -1) != 0 || v.value("kem_id", 0) != kKemX25519Sha256 ||
                    v.value("kdf_id", 0) != kKdfHkdfSha256)
                    continue;
                int aead = v.value("aead_id", 0);
                if (aead != kAeadAes128Gcm && aead != kAeadAes256Gcm) continue;
                runHpkeVector(r, v, &encs);
                vecs++;
            }
        }
        cout << "hpke vectors: " << vecs << " Base-mode suites, " << encs << " encryptions" << endl;
    }
    int before = r.checks;
    runEd25519Vectors(r);
    runLowOrderTests(r);
    runFormatTests(r);
    runEnvelopeTests(r);
    runVenueKeyFileTests(r);
    cout << "other checks: " << (r.checks - before) << endl;
    return r.report("e2e-selftest");
}

} // namespace e2e
