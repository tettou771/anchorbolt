#include "Assertion.h"
#include "common/JsonSafe.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>
#include <type_traits>

using namespace std;
using namespace tc;

namespace assertion {

namespace {

string encode(string_view s) {
    return e2e::base64url(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

bool idCharacter(char ch) {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
           (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
}

bool identifier(string_view value, size_t minLength, size_t maxLength) {
    return value.size() >= minLength && value.size() <= maxLength &&
           all_of(value.begin(), value.end(), idCharacter);
}

bool stringClaim(const Json& j, const char* key) {
    auto it = j.find(key);
    return it != j.end() && it->is_string();
}

bool integerClaim(const Json& j, const char* key, int64_t& out) {
    auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) return false;
    // JsonSafe's i64 reader alone would narrow an out-of-range unsigned value.
    if (it->is_number_unsigned() && jsafe::u64(j, key) > uint64_t(INT64_MAX))
        return false;
    out = jsafe::i64(j, key);
    return true;
}

bool optionalString(const Json& j, const char* key, size_t cap, bool identifier, optional<string>& out) {
    if (!j.contains(key)) return true;
    if (!stringClaim(j, key)) return false;
    string s = jsafe::str(j, key);
    // Present but empty does not count as present.
    if (s.empty() || s.size() > cap) return false;
    for (unsigned char ch : s)
        if (identifier ? !idCharacter(ch) : (ch < 0x20 || ch == 0x7f)) return false;
    out = std::move(s);
    return true;
}

bool space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

}  // namespace

const char* reasonName(Reason reason) {
    switch (reason) {
        case Reason::Ok: return "ok";
        case Reason::TooLong: return "too_long";
        case Reason::BadShape: return "bad_shape";
        case Reason::BadHeader: return "bad_header";
        case Reason::BadSignature: return "bad_signature";
        case Reason::BadPayload: return "bad_payload";
        case Reason::DuplicateClaim: return "duplicate_claim";
        case Reason::BadIss: return "bad_iss";
        case Reason::BadAud: return "bad_aud";
        case Reason::BadSub: return "bad_sub";
        case Reason::BadNonce: return "bad_nonce";
        case Reason::BadIat: return "bad_iat";
        case Reason::BadExp: return "bad_exp";
        case Reason::BadLifetime: return "bad_lifetime";
        case Reason::LifetimeTooLong: return "lifetime_too_long";
        case Reason::NotYetValid: return "not_yet_valid";
        case Reason::Expired: return "expired";
        case Reason::BadEmail: return "bad_email";
        case Reason::BadName: return "bad_name";
        case Reason::BadSid: return "bad_sid";
        case Reason::BadAuthTime: return "bad_auth_time";
        case Reason::BadJti: return "bad_jti";
        case Reason::KeyFileRead: return "key_file_read";
        case Reason::BadPublicKey: return "bad_public_key";
        case Reason::InternalError: return "internal_error";
    }
    return "internal_error";
}

Prepared::Prepared(const Config& config)
    : config_(config),
      header_(encode("{\"alg\":\"EdDSA\",\"typ\":\"ab-login+jwt\",\"kid\":\"" + config.keyId + "\"}")) {}

optional<Prepared> prepare(const Config& config) noexcept {
    try {
        if (config.issuer.empty() || config.audience.empty() ||
            !e2e::ed25519PublicValid(config.publicKey)) return nullopt;
        if (config.keyId.empty() || config.keyId.size() > kMaxKeyIdLength) return nullopt;
        for (char ch : config.keyId)
            if (!idCharacter(ch) && ch != '.') return nullopt;
        return Prepared(config);
    } catch (...) {
        return nullopt;
    }
}

Result verify(const Prepared& prepared, string_view token,
              string_view expectedNonce, int64_t now) noexcept {
    try {
        if (token.size() > kMaxTokenLength) return {Reason::TooLong};
        size_t first = token.find('.');
        if (first == string_view::npos) return {Reason::BadShape};
        size_t second = token.find('.', first + 1);
        if (second == string_view::npos || token.find('.', second + 1) != string_view::npos)
            return {Reason::BadShape};
        auto header = token.substr(0, first);
        auto payload = token.substr(first + 1, second - first - 1);
        auto signature = token.substr(second + 1);
        if (header.size() > kMaxHeaderLength || payload.size() > kMaxPayloadLength ||
            signature.size() > kSignatureLength) return {Reason::TooLong};
        if (header.empty() || payload.empty()) return {Reason::BadShape};
        if (header != prepared.header()) return {Reason::BadHeader};
        if (signature.size() != kSignatureLength) return {Reason::BadShape};
        auto decodedSignature = e2e::base64urlDecode(string(signature));
        if (!decodedSignature || decodedSignature->size() != 64) return {Reason::BadShape};
        e2e::Sig64 sig{};
        copy(decodedSignature->begin(), decodedSignature->end(), sig.begin());
        if (!e2e::ed25519Verify(prepared.publicKey(),
                              reinterpret_cast<const uint8_t*>(token.data()), second, sig))
            return {Reason::BadSignature};

        if (!identifier(expectedNonce, kMinNonceLength, kMaxNonceLength))
            return {Reason::BadNonce};
        auto decodedPayload = e2e::base64urlDecode(string(payload));
        if (!decodedPayload) return {Reason::BadShape};
        string raw(decodedPayload->begin(), decodedPayload->end());
        // The JSON lexer treats a literal NUL as end-of-input. It cannot
        // occur in JSON text (an escaped \u0000 inside a string is fine).
        if (raw.find('\0') != string::npos) return {Reason::BadPayload};
        // The payload cap bounds the total storage for decoded root keys.
        set<string> seen;
        bool duplicate = false;
        // nlohmann 3.12.0 keeps the last duplicate value. Its callback sees
        // decoded keys before that overwrite, at depth 1 for the root object.
        auto callback = [&](int depth, Json::parse_event_t event, Json& value) {
            if (depth == 1 && event == Json::parse_event_t::key) {
                const string& key = value.get_ref<const string&>();
                if (!seen.insert(key).second) duplicate = true;
            }
            return true;
        };
        Json j = Json::parse(raw, callback, false);
        if (j.is_discarded() || !j.is_object()) return {Reason::BadPayload};
        if (duplicate) return {Reason::DuplicateClaim};
        if (!stringClaim(j, "nonce")) return {Reason::BadNonce};
        const string nonce = jsafe::str(j, "nonce");
        if (!identifier(nonce, kMinNonceLength, kMaxNonceLength) || nonce != expectedNonce)
            return {Reason::BadNonce};
        Claims c;
        if (!stringClaim(j, "iss") || jsafe::str(j, "iss") != prepared.issuer())
            return {Reason::BadIss};
        c.iss = jsafe::str(j, "iss");
        if (!stringClaim(j, "aud") || jsafe::str(j, "aud") != prepared.audience())
            return {Reason::BadAud};
        c.aud = jsafe::str(j, "aud");
        if (!stringClaim(j, "sub")) return {Reason::BadSub};
        c.sub = jsafe::str(j, "sub");
        if (c.sub.empty() || c.sub.size() > kMaxSubjectLength) return {Reason::BadSub};
        for (char ch : c.sub)
            if (!idCharacter(ch)) return {Reason::BadSub};
        if (!integerClaim(j, "iat", c.iat)) return {Reason::BadIat};
        if (!integerClaim(j, "exp", c.exp)) return {Reason::BadExp};
        if (c.exp <= c.iat) return {Reason::BadLifetime};
        // After ordering, unsigned subtraction is the exact nonnegative
        // distance even across zero, without overflowing signed arithmetic.
        if (uint64_t(c.exp) - uint64_t(c.iat) > uint64_t(kMaxLifetime))
            return {Reason::LifetimeTooLong};
        if (c.iat < INT64_MIN + kClockSkew) return {Reason::BadIat};
        if (c.exp > INT64_MAX - kClockSkew) return {Reason::BadExp};
        if (now < c.iat - kClockSkew) return {Reason::NotYetValid};
        if (now > c.exp + kClockSkew) return {Reason::Expired};
        if (!optionalString(j, "email", kMaxEmailLength, false, c.email)) return {Reason::BadEmail};
        if (!optionalString(j, "name", kMaxNameLength, false, c.name)) return {Reason::BadName};
        if (!optionalString(j, "sid", kMaxSidLength, true, c.sid)) return {Reason::BadSid};
        if (j.contains("auth_time")) {
            int64_t t;
            if (!integerClaim(j, "auth_time", t)) return {Reason::BadAuthTime};
            // Not in the future beyond the skew (now + skew may not fit).
            if (now <= INT64_MAX - kClockSkew && t > now + kClockSkew)
                return {Reason::BadAuthTime};
            c.auth_time = t;
        }
        if (!stringClaim(j, "jti")) return {Reason::BadJti};
        c.jti = jsafe::str(j, "jti");
        if (!identifier(c.jti, 1, kMaxJtiLength)) return {Reason::BadJti};
        return {Reason::Ok, std::move(c)};
    } catch (...) {
        return {Reason::InternalError};
    }
}

KeyResult loadPublicKey(const filesystem::path& path) noexcept {
    try {
        ifstream file(path, ios::binary);
        if (!file) return {Reason::KeyFileRead};
        array<char, kMaxKeyFileLength + 1> buf{};
        file.read(buf.data(), buf.size());
        size_t n = size_t(file.gcount());
        if (file.bad() || (!file.eof() && file.fail())) return {Reason::KeyFileRead};
        if (n > kMaxKeyFileLength) return {Reason::TooLong};
        string_view text(buf.data(), n);
        while (!text.empty() && space(text.front())) text.remove_prefix(1);
        while (!text.empty() && space(text.back())) text.remove_suffix(1);
        bool padded = text.size() == 44 && text.back() == '=';
        if (padded) text.remove_suffix(1);
        if (text.size() != 43) return {Reason::BadPublicKey};
        bool standard = false, url = false;
        string encoded(text);
        for (char& ch : encoded) {
            if (ch == '+' || ch == '/') {
                standard = true;
                ch = ch == '+' ? '-' : '_';
            } else if (ch == '-' || ch == '_') url = true;
        }
        if (url && (standard || padded)) return {Reason::BadPublicKey};
        auto bytes = e2e::base64urlDecode(encoded);
        if (!bytes || bytes->size() != 32) return {Reason::BadPublicKey};
        e2e::Key32 key{};
        copy(bytes->begin(), bytes->end(), key.begin());
        if (!e2e::ed25519PublicValid(key)) return {Reason::BadPublicKey};
        return {Reason::Ok, key};
    } catch (...) {
        return {Reason::KeyFileRead};
    }
}

int cmdSelftest(const vector<string>&) {
    int checks = 0, fails = 0;
    auto check = [&](const string& name, Reason got, Reason want) {
        ++checks;
        if (got == want) return;
        ++fails;
        cerr << "FAIL " << name << ": expected " << reasonName(want)
             << ", got " << reasonName(got) << endl;
    };
    auto property = [&](const string& name, bool ok) {
        check(name, ok ? Reason::Ok : Reason::InternalError, Reason::Ok);
    };
    try {
        Result defaultResult{};
        KeyResult defaultKeyResult{};
        property("default result refuses", defaultResult.reason != Reason::Ok && !defaultResult.claims);
        property("default key result refuses", defaultKeyResult.reason != Reason::Ok && !defaultKeyResult.key);
        static_assert(!is_default_constructible_v<Prepared>);
        static_assert(!is_copy_assignable_v<Prepared> && !is_move_assignable_v<Prepared>);
        // A fixed test seed; both header and payload JSON are handwritten,
        // so whitespace, order, number spelling and duplicates stay intact.
        e2e::Secret32 seed;
        for (size_t i = 0; i < seed.b.size(); ++i) seed.b[i] = uint8_t(i);
        Config config{"https://issuer.example", "serve:tenant-1", "test-key",
                      e2e::ed25519FromSeed(seed).pk};
        auto prepared = prepare(config);
        property("prepare", prepared.has_value());
        if (!prepared) throw runtime_error("prepare");
        const string login = R"({"alg":"EdDSA","typ":"ab-login+jwt","kid":"test-key"})";
        auto decodedHeader = [&](const string& encoded, const string& want) {
            auto b = e2e::base64urlDecode(encoded);
            return b && string(b->begin(), b->end()) == want;
        };
        property("prepared login bytes", decodedHeader(prepared->header(), login));
        for (const string& kid : vector<string>{"", "quote\"", "slash\\", "line\n", "\x7f",
                                               "\xc3\xa9", string(kMaxKeyIdLength + 1, 'a')}) {
            Config bad = config;
            bad.keyId = kid;
            property("invalid key id", !prepare(bad));
        }
        Config maxKid = config;
        maxKid.keyId = string(kMaxKeyIdLength, 'a');
        property("key id cap", prepare(maxKid).has_value());
        maxKid.keyId = " !#$%&'()*+,-./:;<=>?@[]^_`{|}~";
        property("printable punctuation key id refused", !prepare(maxKid));
        for (const string& kid : {string("key.1"), string("key_1"), string("key-1")}) {
            Config valid = config;
            valid.keyId = kid;
            property("key id punctuation", prepare(valid).has_value());
        }
        Config bad = config;
        bad.issuer.clear();
        property("empty issuer", !prepare(bad));
        bad = config;
        bad.audience.clear();
        property("empty audience", !prepare(bad));
        bad = config;
        bad.publicKey = {};
        property("zero public key", !prepare(bad));
        auto zeroBytes = e2e::base64urlDecode(string(86, 'A'));
        property("zero signature decoded", zeroBytes && zeroBytes->size() == 64);
        if (!zeroBytes || zeroBytes->size() != 64) throw runtime_error("zero signature");
        e2e::Sig64 zeroSig{};
        copy(zeroBytes->begin(), zeroBytes->end(), zeroSig.begin());
        const string zeroMessage = "assertion selftest";
        property("zero key and signature refused", !e2e::ed25519Verify(bad.publicKey,
                 reinterpret_cast<const uint8_t*>(zeroMessage.data()), zeroMessage.size(), zeroSig));

        const string nonce = "n0nce_selftest-0123456789";
        const vector<pair<string, string>> fields = {
            {"iss", R"("https://issuer.example")"}, {"aud", R"("serve:tenant-1")"},
            {"sub", R"("User_01-x")"}, {"iat", "1000"}, {"exp", "1060"},
            {"nonce", '"' + nonce + '"'}, {"jti", R"("id")"}
        };
        auto payload = [&](const string& key = "", const string& value = "") {
            string out = "{";
            bool found = false;
            auto add = [&](const string& k, const string& v) {
                if (v.empty()) return;  // an empty replacement means missing
                if (out.size() > 1) out += ',';
                out += '"' + k + "\":" + v;
            };
            for (const auto& [k, v] : fields) {
                if (k == key) found = true;
                add(k, k == key ? value : v);
            }
            if (!key.empty() && !found) add(key, value);
            return out + '}';
        };
        auto append = [](string raw, const string& extra) {
            raw.pop_back();
            return raw + ',' + extra + '}';
        };
        auto signParts = [&](const string& h, const string& p) {
            string message = h + '.' + p;
            auto sig = e2e::ed25519Sign(seed, reinterpret_cast<const uint8_t*>(message.data()), message.size());
            return message + '.' + e2e::base64url(sig.data(), sig.size());
        };
        auto sign = [&](const string& h, const string& p) { return signParts(encode(h), encode(p)); };
        auto test = [&](const string& name, const string& token, Reason want,
                        int64_t now = 1030) {
            Result got = verify(*prepared, token, nonce, now);
            // Refusals must never retain any untrusted claim text.
            check(name, (got.reason == Reason::Ok && !got.claims) ||
                  (got.reason != Reason::Ok && got.claims) ? Reason::InternalError : got.reason, want);
        };
        auto claim = [&](const string& name, const string& key, const string& value, Reason want) {
            test(name, sign(login, payload(key, value)), want);
        };
        const string good = sign(login, payload());
        test("good login", good, Reason::Ok);
        string allOptional = append(payload(), R"("email":"a@example.test","name":"Example","sid":"session","auth_time":999)");
        auto returned = verify(*prepared, sign(login, allOptional), nonce, 1030);
        property("claims returned", returned.reason == Reason::Ok && returned.claims &&
                 returned.claims->iss == config.issuer && returned.claims->aud == config.audience &&
                 returned.claims->sub == "User_01-x" &&
                 returned.claims->iat == 1000 && returned.claims->exp == 1060 &&
                 returned.claims->email == "a@example.test" && returned.claims->name == "Example" &&
                 returned.claims->sid == "session" && returned.claims->auth_time == 999 && returned.claims->jti == "id");
        returned = verify(*prepared, good, nonce, 1030);
        property("optional fields absent", returned.claims && !returned.claims->email && !returned.claims->name &&
                 !returned.claims->sid && !returned.claims->auth_time && returned.claims->jti == "id");

        const pair<const char*, const char*> headers[] = {
            {"header order", R"({"typ":"ab-login+jwt","alg":"EdDSA","kid":"test-key"})"},
            {"header whitespace", R"({"alg": "EdDSA","typ":"ab-login+jwt","kid":"test-key"})"},
            {"header extra", R"({"alg":"EdDSA","typ":"ab-login+jwt","kid":"test-key","x":1})"},
            {"header kid", R"({"alg":"EdDSA","typ":"ab-login+jwt","kid":"other"})"},
            {"header none", R"({"alg":"none","typ":"ab-login+jwt","kid":"test-key"})"},
            {"header HS256", R"({"alg":"HS256","typ":"ab-login+jwt","kid":"test-key"})"},
            {"header human", R"({"alg":"EdDSA","typ":"ab-human+jwt","kid":"test-key"})"},
            {"header machine", R"({"alg":"EdDSA","typ":"ab-machine+jwt","kid":"test-key"})"}
        };
        for (const auto& [name, raw] : headers) {
            test(string(name) + " signed", sign(raw, payload()), Reason::BadHeader);
            // Deliberately invalid signature: the header reason must win.
            test(name, encode(raw) + '.' + encode(payload()) + '.' + string(kSignatureLength, 'A'), Reason::BadHeader);
        }
        test("none empty signature", encode(headers[4].second) + '.' + encode(payload()) + '.', Reason::BadHeader);
        size_t dot = good.rfind('.');
        auto sig = e2e::base64urlDecode(good.substr(dot + 1));
        (*sig)[0] ^= 1;
        test("signature bit", good.substr(0, dot + 1) + e2e::base64url(*sig), Reason::BadSignature);
        e2e::Secret32 otherSeed;
        otherSeed.b.fill(0x5a);
        string message = encode(login) + '.' + encode(payload());
        auto otherSig = e2e::ed25519Sign(otherSeed, reinterpret_cast<const uint8_t*>(message.data()), message.size());
        test("other key", message + '.' + e2e::base64url(otherSig.data(), otherSig.size()), Reason::BadSignature);
        string changed = payload();
        changed[0] ^= 1;
        test("payload bit", encode(login) + '.' + encode(changed) + good.substr(dot), Reason::BadSignature);
        test("short signature", good.substr(0, good.size() - 1), Reason::BadShape);
        test("long signature", good + 'A', Reason::TooLong);
        test("empty signature", good.substr(0, dot + 1), Reason::BadShape);
        test("signature before payload parsing", encode(login) + ".!!!!." + string(86, 'A'), Reason::BadSignature);
        for (const string& raw : {string("not json"), string("[]"), string(R"("text")"), string("null")})
            test("not an object", sign(login, raw), Reason::BadPayload);
        test("payload NUL suffix", sign(login, payload() + '\0' + "junk"), Reason::BadPayload);
        test("payload trailing JSON", sign(login, payload() + "{}"), Reason::BadPayload);
        test("payload invalid UTF-8", sign(login, payload("name", string("\"\xff\""))), Reason::BadPayload);

        claim("aud array", "aud", R"(["serve:tenant-1"])", Reason::BadAud);
        claim("aud mismatch", "aud", R"("serve:other")", Reason::BadAud);
        claim("iss mismatch", "iss", R"("https://other.example")", Reason::BadIss);
        claim("aud case", "aud", R"("Serve:tenant-1")", Reason::BadAud);
        claim("aud space", "aud", R"("serve:tenant-1 ")", Reason::BadAud);
        claim("iss case", "iss", R"("https://Issuer.example")", Reason::BadIss);
        claim("iss space", "iss", R"("https://issuer.example ")", Reason::BadIss);
        for (const string& value : {string(""), string("42"), string("true"), string("null")}) {
            claim("iss missing/type", "iss", value, Reason::BadIss);
            claim("aud missing/type", "aud", value, Reason::BadAud);
        }
        for (const string& value : {string(R"("viewer")"), string(R"("operator")"),
                                   string(R"("admin")"), string(R"("owner")"), string("42")})
            claim("role ignored", "role", value, Reason::Ok);
        claim("role absent", "role", "", Reason::Ok);
        auto testNonce = [&](const string& name, const string& token, string_view expected, Reason want) {
            auto r = verify(*prepared, token, expected, 1030);
            check(name, (r.reason == Reason::Ok && !r.claims) ||
                  (r.reason != Reason::Ok && r.claims) ? Reason::InternalError : r.reason, want);
        };
        claim("nonce missing", "nonce", "", Reason::BadNonce);
        claim("nonce wrong", "nonce", R"("different_nonce-0123456789")", Reason::BadNonce);
        for (const string& value : vector<string>{"", string(15, 'a'), string(129, 'a'),
                                                  "n0nce.invalid-0123456789", "n0nce invalid-0123456789"}) {
            const string token = sign(login, payload("nonce", '"' + value + '"'));
            test("nonce malformed", token, Reason::BadNonce);
            testNonce("expected nonce malformed matching claim", token, value, Reason::BadNonce);
            testNonce("expected nonce malformed valid claim", good, value, Reason::BadNonce);
        }
        for (size_t length : {kMinNonceLength, kMaxNonceLength}) {
            const string value(length, 'a');
            testNonce("nonce length " + to_string(length), sign(login, payload("nonce", '"' + value + '"')), value, Reason::Ok);
        }
        const string mixedNonce = "Az09_-0123456789a";
        const string mixedNonceToken = sign(login, payload("nonce", '"' + mixedNonce + '"'));
        testNonce("nonce alphabet", mixedNonceToken, mixedNonce, Reason::Ok);
        testNonce("nonce case mismatch", mixedNonceToken, "az09_-0123456789a", Reason::BadNonce);
        for (const string& value : vector<string>{"42", "true", "null", "[]", "{}"})
            claim("nonce type", "nonce", value, Reason::BadNonce);
        testNonce("expected nonce mismatch", good, "different_nonce-0123456789", Reason::BadNonce);
        testNonce("signature before nonce checking", encode(login) + ".!!!!." + string(86, 'A'), "", Reason::BadSignature);
        claim("jti missing", "jti", "", Reason::BadJti);
        for (const string& value : vector<string>{R"("")", R"("a.b")", R"("a b")", "\"\xc3\xa9\"", "42", ""})
            claim("sub invalid", "sub", value, Reason::BadSub);
        claim("sub cap", "sub", '"' + string(kMaxSubjectLength, 'a') + '"', Reason::Ok);
        claim("sub over cap", "sub", '"' + string(kMaxSubjectLength + 1, 'a') + '"', Reason::BadSub);
        claim("lifetime 60", "exp", "1060", Reason::Ok);
        claim("lifetime 61", "exp", "1061", Reason::LifetimeTooLong);
        claim("lifetime zero", "exp", "1000", Reason::BadLifetime);
        claim("lifetime negative", "exp", "999", Reason::BadLifetime);
        test("iat minus 31", good, Reason::NotYetValid, 969);
        test("iat minus 30", good, Reason::Ok, 970);
        test("exp plus 30", good, Reason::Ok, 1090);
        test("exp plus 31", good, Reason::Expired, 1091);
        for (const string& value : vector<string>{"1.5", "1e9", "1000.0", R"("1000")", "true", "", "9223372036854775808", "18446744073709551616"}) {
            claim("iat integer type/range", "iat", value, Reason::BadIat);
            claim("exp integer type/range", "exp", value, Reason::BadExp);
        }
        auto times = [&](const string& iat, const string& exp) {
            string raw = payload("iat", iat);
            size_t pos = raw.find("\"exp\":1060");
            raw.replace(pos, 10, "\"exp\":" + exp);
            return sign(login, raw);
        };
        test("max skew overflow", times("9223372036854775806", "9223372036854775807"), Reason::BadExp, INT64_MAX);
        test("min skew overflow", times("-9223372036854775808", "-9223372036854775807"), Reason::BadIat, INT64_MIN);
        test("extreme lifetime", times("-9223372036854775808", "9223372036854775807"), Reason::LifetimeTooLong, 0);
        test("negative valid times", times("-60", "-1"), Reason::Ok, -30);
        test("negative expired times", times("-60", "-1"), Reason::Expired, 1030);
        test("across zero", times("-30", "30"), Reason::Ok, 0);
        test("now min", good, Reason::NotYetValid, INT64_MIN);
        test("now max", good, Reason::Expired, INT64_MAX);
        test("near max safe", times("9223372036854775747", "9223372036854775777"), Reason::Ok, INT64_MAX);
        test("near min safe", times("-9223372036854775778", "-9223372036854775748"), Reason::Ok, INT64_MIN);

        test("token oversized", string(kMaxTokenLength + 1, 'a'), Reason::TooLong);
        test("header oversized", signParts(string(kMaxHeaderLength + 1, 'A'), encode(payload())), Reason::TooLong);
        string atCap = payload();
        atCap.resize(kMaxPayloadLength * 3 / 4, ' ');
        test("payload at cap", sign(login, atCap), Reason::Ok);
        // Stay below the total cap, so this exercises the part limit itself.
        test("payload oversized signed", sign(login, atCap + ' '), Reason::TooLong);
        for (char ch : string("=+/ ")) {
            string h = encode(login), p = encode(payload()), s = good.substr(dot + 1);
            h[0] = ch;
            test("header alphabet", signParts(h, p), Reason::BadHeader);
            p[0] = ch;
            test("payload alphabet signed", signParts(encode(login), p), Reason::BadShape);
            s[0] = ch;
            test("signature alphabet", good.substr(0, dot + 1) + s, Reason::BadShape);
        }
        test("header padding", signParts(encode(login) + '=', encode(payload())), Reason::BadHeader);
        test("payload padding", signParts(encode(login), encode(payload()) + '='), Reason::BadShape);
        test("signature over cap", good + '=', Reason::TooLong);
        test("signature padding", good.substr(0, dot + 1) + string(84, 'A') + "==", Reason::BadShape);
        test("payload length mod four", signParts(encode(login), "A"), Reason::BadShape);
        test("payload trailing bits", signParts(encode(login), "Zh"), Reason::BadShape);
        string noncanonical = good;
        // A 64-byte signature has four unused low bits in its final character.
        const string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
        noncanonical.back() = alphabet[alphabet.find(noncanonical.back()) + 1];
        test("signature trailing bits", noncanonical, Reason::BadShape);
        for (const string& token : vector<string>{"a", "a.b", "", "..", ".a.b", "a..b", "a.b.c.d"})
            test("part count/empty", token, Reason::BadShape);

        test("duplicate role", sign(login, append(payload("role", R"("viewer")"), R"("role":"admin")")), Reason::DuplicateClaim);
        test("duplicate sub", sign(login, append(payload(), R"("sub":"second")")), Reason::DuplicateClaim);
        test("escaped duplicate", sign(login, append(payload(), R"("s\u0075b":"second")")), Reason::DuplicateClaim);
        for (const char* key : {"iss", "aud", "sub", "role", "nonce", "iat", "exp",
                                "email", "name", "sid", "auth_time", "jti"}) {
            string extra = '"' + string(key) + "\":null";
            string raw = payload();
            if (find_if(fields.begin(), fields.end(), [&](const auto& f) { return f.first == key; }) == fields.end())
                raw = append(raw, extra);
            test(string("duplicate ") + key, sign(login, append(raw, extra)), Reason::DuplicateClaim);
        }
        // nlohmann keeps the last duplicate; the verifier must catch it first.
        Json duplicate = Json::parse(R"({"unknown":1,"unknown":2})", nullptr, false);
        property("nlohmann duplicate last wins", jsafe::i64(duplicate, "unknown") == 2);
        test("unknown duplicate", sign(login, append(payload(), R"("unknown":1,"unknown":2)")), Reason::DuplicateClaim);
        test("escaped unknown duplicate", sign(login, append(payload(), R"("unknown":1,"unkn\u006fwn":2)")), Reason::DuplicateClaim);
        test("unknown claims", sign(login, append(payload(), R"("extra":{"sub":"nested","sub":"again"},"array":[{"role":"ignored"}])")), Reason::Ok);
        struct StringCase { const char* key; size_t cap; Reason reason; };
        for (const auto& row : {StringCase{"email", kMaxEmailLength, Reason::BadEmail},
                               {"name", kMaxNameLength, Reason::BadName},
                               {"sid", kMaxSidLength, Reason::BadSid},
                               {"jti", kMaxJtiLength, Reason::BadJti}}) {
            claim(string(row.key) + " cap", row.key, '"' + string(row.cap, 'a') + '"', Reason::Ok);
            claim(string(row.key) + " over cap", row.key, '"' + string(row.cap + 1, 'a') + '"', row.reason);
            bool identifier = string(row.key) == "sid" || string(row.key) == "jti";
            claim(string(row.key) + " empty", row.key, R"("")", row.reason);
            if (identifier) {
                for (const string& value : {string(R"("a.b")"), string(R"("a b")")})
                    claim(string(row.key) + " invalid", row.key, value, row.reason);
                claim(string(row.key) + " alphabet", row.key, R"("Az09_-")", Reason::Ok);
            } else {
                for (const string& value : {string(R"("a\nb")"), string(R"("a\tb")"),
                                           string(R"("a\u0000b")"), string(R"("a\u001fb")"),
                                           string(R"("a\u007fb")")})
                    claim(string(row.key) + " control", row.key, value, row.reason);
                claim(string(row.key) + " display text", row.key, R"("Person <a@example.test> é")", Reason::Ok);
            }
            for (const string& value : vector<string>{"null", "42", "true", "[]", "{}"})
                claim(string(row.key) + " type", row.key, value, row.reason);
        }
        for (const string& value : vector<string>{"null", "1.5", "1e9", R"("999")", "true", "9223372036854775808"})
            claim("auth_time type/range", "auth_time", value, Reason::BadAuthTime);
        // Verified at now = 1030: at most now + 30 = 1060.
        claim("auth_time now plus 30", "auth_time", "1060", Reason::Ok);
        claim("auth_time now plus 31", "auth_time", "1061", Reason::BadAuthTime);
        claim("auth_time max", "auth_time", "9223372036854775807", Reason::BadAuthTime);
        claim("auth_time min", "auth_time", "-9223372036854775808", Reason::Ok);

        // From scripts/dev/assertion-vector.mjs (Node WebCrypto); regenerate together.
        const string vectorPublicKey = "BqcpajBFAu7CfxIScgblN98i2gbYuLmPDv0A1__v9M4";
        const string vectorKid = "vector-1", vectorIssuer = "https://issuer.example";
        const string vectorAudience = "serve:tenant-vector";
        const string vectorNonce = "n0nce_vector-0123456789";
        const int64_t vectorNow = 1798000010;
        const string vectorToken =
            "eyJhbGciOiJFZERTQSIsInR5cCI6ImFiLWxvZ2luK2p3dCIsImtpZCI6InZlY3Rvci0xIn0."
            "eyJpc3MiOiJodHRwczovL2lzc3Vlci5leGFtcGxlIiwiYXVkIjoic2VydmU6dGVuYW50LXZlY3RvciIsInN1YiI6InVzZXItNDIiLCJpYXQiOjE3OTgwMDAwMDAsImV4cCI6MTc5ODAwMDA2MCwibm9uY2UiOiJuMG5jZV92ZWN0b3ItMDEyMzQ1Njc4OSIsImp0aSI6Im9uY2UtMSIsImVtYWlsIjoicGVyc29uQGV4YW1wbGUudGVzdCIsIm5hbWUiOiJUZXN0IFBlcnNvbiIsInNpZCI6InNlc3NfMSIsImF1dGhfdGltZSI6MTc5Nzk5OTk5NX0."
            "_2uIkzL32fJ_AdxDNbYKY0hmCnO8yeKtZv5RwYC0fvqF9qtzKh6sWZ94ax-2H599gqMpUsdzA0V5bePxWTHuCA";
        auto vectorBytes = e2e::base64urlDecode(vectorPublicKey);
        property("vector public key decoded", vectorBytes && vectorBytes->size() == 32);
        if (!vectorBytes || vectorBytes->size() != 32) throw runtime_error("vector public key");
        Config vectorConfig{vectorIssuer, vectorAudience, vectorKid, {}};
        copy(vectorBytes->begin(), vectorBytes->end(), vectorConfig.publicKey.begin());
        auto vectorPrepared = prepare(vectorConfig);
        property("vector prepare", vectorPrepared.has_value());
        if (!vectorPrepared) throw runtime_error("vector prepare");
        auto vectorResult = verify(*vectorPrepared, vectorToken, vectorNonce, vectorNow);
        check("vector login", vectorResult.reason, Reason::Ok);
        property("vector login claims", vectorResult.claims &&
                 vectorResult.claims->iss == vectorIssuer && vectorResult.claims->aud == vectorAudience &&
                 vectorResult.claims->sub == "user-42" &&
                 vectorResult.claims->iat == 1798000000 && vectorResult.claims->exp == 1798000060 &&
                 vectorResult.claims->email == "person@example.test" && vectorResult.claims->name == "Test Person" &&
                 vectorResult.claims->sid == "sess_1" && vectorResult.claims->jti == "once-1" &&
                 vectorResult.claims->auth_time == 1797999995);
        auto vectorRefusal = [&](const string& name, string_view expected, int64_t now, Reason want) {
            auto r = verify(*vectorPrepared, vectorToken, expected, now);
            check(name, r.claims ? Reason::InternalError : r.reason, want);
        };
        vectorRefusal("vector wrong nonce", "different_nonce-0123456789", vectorNow, Reason::BadNonce);
        vectorRefusal("vector expired", vectorNonce, 1798000060 + 31, Reason::Expired);

        struct TempDir {
            filesystem::path path;
            ~TempDir() { if (!path.empty()) { error_code ec; filesystem::remove_all(path, ec); } }
        } temp;
        auto stamp = chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 100; ++attempt) {
            auto path = filesystem::temp_directory_path() / ("assertion-selftest-" + to_string(stamp) + '-' + to_string(attempt));
            if (filesystem::create_directory(path)) { temp.path = std::move(path); break; }
        }
        if (temp.path.empty()) throw runtime_error("temp directory");
        e2e::Key32 key{};
        key.fill(0xfb);
        key[1] = 0xff;  // exercise both standard and URL-specific characters
        const string url = e2e::base64url(key.data(), key.size());
        string standard = url;
        replace(standard.begin(), standard.end(), '-', '+');
        replace(standard.begin(), standard.end(), '_', '/');
        standard += '=';
        auto keyFile = [&](const string& name, const string& contents, Reason want) {
            auto path = temp.path / "key";
            { ofstream out(path, ios::binary); out.write(contents.data(), contents.size());
              if (!out) throw runtime_error("temp write"); }
            auto r = loadPublicKey(path);
            check(name, (r.reason == Reason::Ok && (!r.key || *r.key != key)) ||
                  (r.reason != Reason::Ok && r.key) ? Reason::InternalError : r.reason, want);
            filesystem::remove(path);
        };
        keyFile("key url", url, Reason::Ok);
        keyFile("key standard padded", standard, Reason::Ok);
        keyFile("key standard unpadded", standard.substr(0, 43), Reason::Ok);
        keyFile("key newline", url + '\n', Reason::Ok);
        keyFile("key surrounding whitespace", " \t\r\n" + standard + "\r\n ", Reason::Ok);
        keyFile("key zero bytes", e2e::base64url(e2e::Bytes(32)), Reason::BadPublicKey);
        keyFile("key 31 bytes", e2e::base64url(e2e::Bytes(31)), Reason::BadPublicKey);
        keyFile("key 33 bytes", e2e::base64url(e2e::Bytes(33)), Reason::BadPublicKey);
        keyFile("key garbage", string(43, '!'), Reason::BadPublicKey);
        keyFile("key empty", "", Reason::BadPublicKey);
        keyFile("key whitespace only", " \n", Reason::BadPublicKey);
        keyFile("key oversized", string(kMaxKeyFileLength + 1, 'A'), Reason::TooLong);
        keyFile("key extra padding", standard + '=', Reason::BadPublicKey);
        keyFile("key URL padding", url + '=', Reason::BadPublicKey);
        string mixed = url;
        mixed[mixed.find('-')] = '+';
        keyFile("key mixed alphabet", mixed, Reason::BadPublicKey);
        string badBits = url;
        badBits.back() = alphabet[alphabet.find(badBits.back()) + 1];
        keyFile("key trailing bits", badBits, Reason::BadPublicKey);
        string innerSpace = url;
        innerSpace[5] = ' ';
        keyFile("key internal whitespace", innerSpace, Reason::BadPublicKey);
        check("key missing file", loadPublicKey(temp.path / "missing").reason, Reason::KeyFileRead);
        property("temp files removed", filesystem::is_empty(temp.path));
    } catch (...) {
        check("selftest setup/execution", Reason::InternalError, Reason::Ok);
    }
    if (fails) {
        cerr << "assertion-selftest: " << fails << " of " << checks << " checks failed" << endl;
        return 1;
    }
    cout << "assertion-selftest: all " << checks << " checks passed" << endl;
    return 0;
}

}  // namespace assertion
