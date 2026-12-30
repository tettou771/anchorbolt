#include "ServeE2E.h"
#include "Token.h"
#include "common/FileUtil.h"
#include "common/JsonSafe.h"
#include <cerrno>
#include <chrono>
#include <fstream>
#include <iostream>
#ifndef _WIN32
#include <sys/stat.h>
#endif

using namespace std;
using namespace tc;
namespace fs = filesystem;

namespace e2estate {
namespace {
constexpr int64_t kNow = 1600000000000;
constexpr int64_t kLoadLimitMs = 60000;
struct Material {
    string tenant;
    vector<e2e::TenantSigningKey> keys;
    explicit Material(const string& id, int count = 4) : tenant(id) {
        for (int n = 1; n <= count; ++n) {
            e2e::Secret32 user;
            user.b.fill(uint8_t(n));
            auto key = e2e::signingKeyFromUserKey(user, id);
            if (!key) throw runtime_error("could not derive test keys");
            keys.push_back(*key);
        }
    }
    string publicKeys(int i) const { return e2e::base64url(e2e::encodeKeys(keys[i].pub())); }
    e2e::Bytes rotation(int from, int to, uint64_t generation, int64_t now = kNow) const {
        e2e::Rotation r;
        r.tenantId = tenant;
        r.newKem = keys[to].pub().kem;
        r.newSig = keys[to].pub().sig;
        r.generation = generation;
        r.timeMs = now;
        return e2e::signRotation(r, keys[from]);
    }
    e2e::Bytes off(int from, uint64_t generation, int64_t now = kNow) const {
        e2e::Off o;
        o.tenantId = tenant;
        o.generation = generation;
        o.timeMs = now;
        o.expiresMs = now + 24LL * 60 * 60 * 1000;
        return e2e::signOff(o, keys[from]);
    }
    Json enable(int i = 0) const { return {{"type", "enable"}, {"keys", publicKeys(i)}, {"atMs", kNow}, {"by", "test"}}; }
    Json reset(int i, uint64_t generation) const {
        Json j = enable(i);
        j["type"] = "reset"; j["unsigned"] = true; j["generation"] = generation;
        return j;
    }
    Json body(int i = 0) const { return {{"tenantId", tenant}, {"keys", publicKeys(i)}, {"deleteBefore", false}}; }
};
Json statement(const e2e::Bytes& bytes, const string& type = "rotation", int64_t at = kNow) {
    return {{"type", type}, {"statement", e2e::base64url(bytes)}, {"atMs", at}, {"by", "test"}};
}
string read(const fs::path& path) {
    ifstream in(path, ios::binary);
    return string(istreambuf_iterator<char>(in), istreambuf_iterator<char>());
}
struct Temp {
    fs::path path;
    Temp() {
        path = fs::temp_directory_path() / ("e2e-state-" + to_string(chrono::steady_clock::now().time_since_epoch().count()));
        if (!fs::create_directory(path)) throw runtime_error("cannot create test directory");
    }
    ~Temp() { error_code ec; fs::remove_all(path, ec); }
};
}

int cmdSelftest(const vector<string>& args) {
    if (args.size() == 3 && args[0] == "--make") {
        if (!validTenantId(args[2])) return 2;
        Material m(args[2]);
        fs::path dir = args[1];
        error_code ec;
        fs::create_directories(dir, ec);
        if (ec) return 1;
        auto put = [&](const string& name, const string& text) {
            if (!fileutil::writeDurable(dir / name, text + "\n")) throw runtime_error("cannot write test material");
        };
        int64_t now = chrono::duration_cast<chrono::milliseconds>(chrono::system_clock::now().time_since_epoch()).count();
        for (int i = 0; i < 3; ++i) put("k" + to_string(i + 1) + ".keys", m.publicKeys(i));
        put("jump", e2e::base64url(m.rotation(0, 1, kGenerationStep + 1, now)));
        put("short13-again", e2e::base64url(m.rotation(0, 2, 5, now)));
        put("rot12", e2e::base64url(m.rotation(0, 1, 1, now)));
        put("off2", e2e::base64url(m.off(1, 2, now)));
        put("rot23", e2e::base64url(m.rotation(1, 2, 3, now)));
        put("short13", e2e::base64url(m.rotation(0, 2, 4, now)));
        auto bad = m.rotation(0, 1, 1, now); bad.back() ^= 1;
        put("bad-signature", e2e::base64url(bad));
        put("unrelated", e2e::base64url(m.rotation(3, 1, 1, now)));
        Material other(m.tenant == "other-tenant" ? "different-tenant" : "other-tenant");
        put("wrong-tenant", e2e::base64url(other.rotation(0, 1, 1, now)));
        put("old-key", e2e::base64url(m.rotation(1, 0, 2, now)));
        put("expired", e2e::base64url(m.off(1, 2, now - 2LL * 24 * 60 * 60 * 1000)));
        auto high = *e2e::decodeRotation(m.rotation(1, 2, 2, now));
        high.generation = 1ULL << 32;
        put("too-high", e2e::base64url(e2e::encodeRotation(high)));
        return 0;
    }
    if (!args.empty()) return 2;
    int passed = 0, failed = 0;
    auto check = [&](const string& label, bool ok) {
        (ok ? ++passed : ++failed);
        (ok ? cout : cerr) << (ok ? "PASS " : "FAIL ") << label << endl;
    };
    try {
        Material m("test-tenant");
        Chain empty; empty.tenantId = m.tenant;
        auto accept = [&](const Chain& before, const Json& entry, const string& name) {
            auto r = apply(before, entry, kNow);
            check(name, bool(r.state));
            return r.state ? *r.state : before;
        };
        auto reject = [&](const Chain& before, const Json& entry, const string& reason) {
            auto r = apply(before, entry, kNow);
            check("refuse " + reason, !r.state && r.reason == reason);
            Chain target = before;
            string refusal = applyTo(target, entry, kNow);
            check("in-place refusal leaves chain untouched: " + reason, refusal == reason &&
                  target.entries == before.entries && target.summary == before.summary &&
                  target.keys.size() == before.keys.size() && target.hashes.size() == before.hashes.size() &&
                  target.generation == before.generation && target.on == before.on && target.shortcuts == before.shortcuts &&
                  target.replacedByReset == before.replacedByReset && target.newestReset == before.newestReset);
        };
        check("tenant id boundaries", validTenantId("a") && validTenantId(string(64, '-')) &&
              !validTenantId("") && !validTenantId(string(65, 'a')) && !validTenantId("A") && !validTenantId("a_b"));
        Json bad = m.enable(); bad["keys"] = "AA";
        reject(empty, bad, "bad_keys");
        reject(empty, m.reset(0, 0), "needs_statement");
        bad = m.enable(); bad["atMs"] = 1.5;
        reject(empty, bad, "bad_statement");
        bad = m.enable(); bad["by"] = false;
        reject(empty, bad, "bad_statement");
        Chain first = accept(empty, m.enable(), "first enable");
        check("enable head and generation", first.on && first.generation == 0 && first.keys.size() == 1);
        reject(first, m.enable(1), "already_on");
        reject(first, statement({1}), "bad_statement");
        Material other("other-tenant");
        reject(first, statement(other.rotation(0, 1, 1)), "wrong_tenant");
        reject(first, statement(m.rotation(3, 1, 1)), "not_from_head");
        auto bytes = m.rotation(0, 1, 1); bytes.back() ^= 1;
        reject(first, statement(bytes), "bad_signature");
        auto rotation = *e2e::decodeRotation(m.rotation(0, 1, 1));
        rotation.generation = 1ULL << 32;
        reject(first, statement(e2e::encodeRotation(rotation)), "generation_too_high");
        rotation.generation = 0;
        reject(first, statement(e2e::encodeRotation(rotation)), "old_generation");
        accept(first, statement(m.rotation(0, 1, kGenerationStep)), "largest rotation step");
        reject(first, statement(m.rotation(0, 1, kGenerationStep + 1)), "generation_step_too_large");
        accept(first, statement(m.off(0, kGenerationStep), "off"), "largest off step");
        reject(first, statement(m.off(0, kGenerationStep + 1), "off"), "generation_step_too_large");
        Chain zeroShortcut = accept(first, m.reset(1, 0), "reset at generation zero");
        accept(zeroShortcut, statement(m.rotation(0, 1, kGenerationStep)), "largest shortcut step");
        reject(zeroShortcut, statement(m.rotation(0, 1, kGenerationStep + 1)), "generation_step_too_large");
        Chain high = first; high.generation = (1ULL << 32) - 2;
        auto limit = accept(high, statement(m.rotation(0, 1, (1ULL << 32) - 1)), "last signed generation step");
        check("generation boundary preserved", limit.generation == (1ULL << 32) - 1);
        rotation.generation = 1; rotation.newKem.fill(0);
        reject(first, statement(e2e::encodeRotation(rotation)), "bad_keys");
        rotation = *e2e::decodeRotation(m.rotation(0, 1, 1)); rotation.ver = 2;
        reject(first, statement(e2e::encodeRotation(rotation)), "bad_signature");
        Chain second = accept(first, statement(m.rotation(0, 1, 1)), "rotation from head");
        reject(second, statement(m.rotation(0, 2, 2)), "not_from_head");
        reject(second, statement(m.rotation(1, 0, 2)), "key_used_before");
        Chain shortcut = accept(second, statement(m.rotation(0, 1, 2)), "shortcut before reset");
        check("shortcut changes only generation", shortcut.generation == 2 && shortcut.keys.size() == 2 &&
              shortcut.on && shortcut.summary.back()["shortcut"] == true);
        reject(shortcut, statement(m.rotation(0, 1, 3)), "shortcut_used");
        Chain usedOff = accept(shortcut, statement(m.off(1, 3), "off"), "off after shortcut");
        reject(usedOff, statement(m.rotation(0, 1, 4)), "shortcut_used");
        Chain newHead = accept(usedOff, statement(m.rotation(1, 2, 4)), "rotation clears shortcut use");
        newHead = accept(newHead, statement(m.rotation(0, 2, 5)), "earlier key shortcuts again after rotation");
        bytes = m.rotation(1, 2, 6); bytes.back() ^= 1;
        reject(newHead, statement(bytes), "bad_signature");
        newHead = accept(newHead, statement(m.rotation(1, 2, 6)), "different earlier key shortcuts to same head");
        reject(newHead, statement(m.rotation(0, 2, 7)), "shortcut_used");
        reject(newHead, statement(m.rotation(1, 2, 7)), "shortcut_used");
        Chain reset1 = accept(second, m.reset(2, 1), "reset K1 to K2");
        Chain resetShortcut = accept(reset1, statement(m.rotation(1, 2, 2)), "replaced head shortcuts before next reset");
        resetShortcut = accept(resetShortcut, m.reset(3, 2), "reset clears shortcut use");
        accept(resetShortcut, statement(m.rotation(1, 3, 3)), "eligible earlier key shortcuts again after reset");
        Chain reset2 = accept(reset1, m.reset(3, 1), "reset K2 to K3");
        check("resets preserve generation", reset2.generation == 1 && reset2.on);
        reject(reset2, m.reset(0, 1), "key_used_before");
        reject(reset2, m.reset(0, 2), "key_used_before");
        reject(second, m.reset(2, 0), "old_generation");
        reject(reset2, statement(m.rotation(0, 3, 2)), "not_from_head");
        Chain after = accept(reset2, statement(m.rotation(1, 3, 2)), "shortcut from head replaced by older reset");
        after = accept(after, statement(m.rotation(2, 3, 3)), "shortcut from head replaced by newest reset");
        reject(after, statement(m.off(3, 3), "off"), "old_generation");
        Chain off = accept(second, statement(m.off(1, 2), "off"), "off from head");
        check("off keeps head", !off.on && off.keys.size() == 2 && off.generation == 2);
        reject(off, m.enable(1), "needs_statement");
        reject(off, statement(m.off(0, 3), "off"), "not_from_head");
        off = accept(off, statement(m.off(1, 3), "off"), "off again");
        Chain offShortcut = accept(off, statement(m.rotation(0, 1, 4)), "shortcut while off");
        check("shortcut stays off", !offShortcut.on && offShortcut.generation == 4);
        after = accept(offShortcut, statement(m.rotation(1, 2, 5)), "rotation turns encryption on again");
        check("generation continues", after.on && after.generation == 5);
        Chain resetOff = accept(off, m.reset(2, 3), "reset while off");
        check("reset turns on", resetOff.on && resetOff.generation == 3);
        after = accept(resetOff, statement(m.rotation(2, 3, 4)), "rotation after reset");
        after = accept(after, statement(m.rotation(2, 3, 5)), "shortcut from newest reset key");
        auto offValue = *e2e::decodeOff(m.off(1, 4));
        offValue.expiresMs = kNow;
        reject(off, statement(e2e::encodeOff(offValue), "off"), "expired");
        offValue.timeMs = kNow; offValue.expiresMs = kNow + e2e::kOffMaxLifetimeMs + 1;
        reject(off, statement(e2e::encodeOff(offValue), "off"), "expired");
        offValue.timeMs = kNow + e2e::kOffMaxAheadMs + 1; offValue.expiresMs = offValue.timeMs + 1000;
        reject(off, statement(e2e::encodeOff(offValue), "off"), "expired");
        offValue = *e2e::decodeOff(m.off(1, 4)); offValue.mode = 1;
        reject(off, statement(e2e::encodeOff(offValue), "off"), "bad_signature");
        offValue = *e2e::decodeOff(m.off(1, 4)); offValue.timeMs = 0;
        reject(off, statement(e2e::encodeOff(offValue), "off"), "expired");
        offValue = *e2e::decodeOff(m.off(1, 4)); offValue.generation = 1ULL << 32;
        reject(off, statement(e2e::encodeOff(offValue), "off"), "generation_too_high");
        bytes = m.off(1, 4); bytes.back() ^= 1;
        reject(off, statement(bytes, "off"), "bad_signature");
        reject(off, statement(other.off(1, 4), "off"), "wrong_tenant");
        reject(off, statement({1}, "off"), "bad_statement");

        Temp temp;
        fs::path file = temp.path / "state" / "e2e" / "chain.json";
        Store disabled(temp.path, false, "");
        check("disabled has no tenant or directory", !disabled.get().contains("tenantId") && !fs::exists(file.parent_path()));
        check("empty chain reports entry counts", disabled.get()["entriesUsed"] == 0 && disabled.get()["entriesMax"] == kMaxEntries);
        int status;
        auto result = disabled.post(true, m.body(), "test", kNow, status);
        check("preview required", status == 403 && result["error"] == "not_available" && !fs::exists(file.parent_path()));
        Store generated(temp.path, true, "");
        string generatedId = generated.get()["tenantId"];
        check("generated tenant stable and valid", generatedId.size() == 31 && generatedId.rfind("self-", 0) == 0 &&
              validTenantId(generatedId) && generated.get()["tenantId"] == generatedId && !fs::exists(file.parent_path()));
        Store store(temp.path, true, m.tenant);
        check("GET reports no sign-in check", store.get()["signInCheck"] == "not_checked");
        auto post = [&](bool enable, const Json& body) { return store.post(enable, body, "test", kNow, status); };
        bad = m.body(); bad["tenantId"] = "changed";
        check("tenant id changed", post(true, bad)["error"] == "tenant_id_changed" && status == 409);
        bad = m.body(); bad.erase("deleteBefore");
        check("deleteBefore required", post(true, bad)["error"] == "bad_request" && status == 400);
        bad["deleteBefore"] = 1;
        check("deleteBefore strictly bool", post(true, bad)["error"] == "bad_request" && status == 400);
        bad["deleteBefore"] = true;
        check("deletion not supported", post(true, bad)["error"] == "not_supported" && status == 501);
        result = post(true, m.body());
        check("save enable", result["changed"] == true && status == 200 && result["signInCheck"] == "not_checked");
        check("enable duplicate", post(true, m.body())["changed"] == false && status == 200);
        check("enable different key", post(true, m.body(1))["error"] == "already_on" && status == 409);
        result = post(false, statement(m.rotation(0, 1, 1)));
        check("save rotation", result["changed"] == true && status == 200 && result["signInCheck"] == "not_checked");
        check("save off", post(false, statement(m.off(1, 2), "off"))["state"] == "off");
        Store expired(temp.path, false, "ignored");
        check("off valid at atMs loads after expiration", expired.get() == store.get());
        check("enable while off", post(true, m.body(1))["error"] == "needs_statement");
        check("off retry exact bytes", post(false, jsafe::parse(read(file))["entries"].back())["changed"] == false);
        result = store.post(false, jsafe::parse(read(file))["entries"].back(), "test",
                            kNow + e2e::kOffMaxLifetimeMs, status);
        check("exact off retry succeeds after expiration", status == 200 && result["changed"] == false);
        check("save rotation after off", post(false, statement(m.rotation(1, 2, 3)))["changed"] == true);
        Store loaded(temp.path, false, "ignored");
        check("save and load same state", loaded.get() == store.get());
        check("GET never returns statements", store.get().dump().find("statement") == string::npos);
        auto names = [](const Json& view, bool visible) {
            for (const auto& row : view["chain"]) if (row.contains("by") != visible) return false;
            return !view["chain"].empty();
        };
        check("GET hides names by default", names(store.get(), false));
        check("admin GET includes names", names(store.get(true), true));
        check("POST includes names", names(post(false, jsafe::parse(read(file))["entries"].back()), true));
        string saved = read(file);
        Json lastShortcut = statement(m.rotation(0, 2, 4));
        result = loaded.post(false, lastShortcut, "test", kNow, status);
        check("save shortcut", status == 200 && result["changed"] == true);
        Store shortcutLoaded(temp.path, false, m.tenant);
        result = shortcutLoaded.post(false, statement(m.rotation(0, 2, 5)), "test", kNow, status);
        check("shortcut refusal survives reload", status == 409 && result["error"] == "shortcut_used");
        string shortcutSaved = read(file);
        result = shortcutLoaded.post(false, lastShortcut, "test", kNow, status);
        check("last shortcut retry succeeds unchanged", status == 200 && result["changed"] == false && read(file) == shortcutSaved);
        fileutil::writeDurable(file, saved);
        Json resetFile = {{"v", 1}, {"tenantId", m.tenant}, {"entries", reset2.entries}};
        fileutil::writeDurable(file, resetFile.dump());
        Store resetLoaded(temp.path, false, "");
        check("loader replays multiple resets", resetLoaded.get()["head"]["keys"] == m.publicKeys(3) &&
              resetLoaded.get()["generation"] == 1);
        result = resetLoaded.post(false, statement(m.rotation(1, 3, 2)), "test", kNow, status);
        check("loaded reset permits replaced head shortcut", status == 200 && result["generation"] == 2);
        fileutil::writeDurable(file, saved);
        Json persisted = jsafe::parse(saved);
        vector<Json> corrupt;
        bad = persisted;
        bytes = *e2e::base64urlDecode(bad["entries"][1]["statement"]); bytes.back() ^= 1;
        bad["entries"][1]["statement"] = e2e::base64url(bytes); corrupt.push_back(bad);
        bad = persisted; swap(bad["entries"][1], bad["entries"][2]); corrupt.push_back(bad);
        bad = persisted; bad["entries"].erase(1); corrupt.push_back(bad);
        bad = persisted; bad["v"] = 2; corrupt.push_back(bad);
        bad = persisted; bad["v"] = 1.0; corrupt.push_back(bad);
        bad = persisted; bad["entries"][1] = m.enable(1); corrupt.push_back(bad);
        bad = persisted; bad["entries"] = Json::array(); corrupt.push_back(bad);
        for (const Json& version : {Json("1"), Json(true), Json(nullptr), Json(UINT64_MAX)}) {
            bad = persisted; bad["v"] = version; corrupt.push_back(bad);
        }
        vector<string> damaged{saved.substr(0, saved.size() / 2)};
        for (const auto& j : corrupt) damaged.push_back(j.dump());
        for (size_t i = 0; i < damaged.size(); ++i) {
            fileutil::writeDurable(file, damaged[i]);
            Store broken(temp.path, true, m.tenant);
            check("damaged chain unreadable " + to_string(i), broken.get()["state"] == "unreadable");
            result = broken.post(true, m.body(), "test", kNow, status);
            check("damaged chain untouched " + to_string(i), status == 500 && result["error"] == "unreadable" && read(file) == damaged[i]);
        }
        Material many(m.tenant, 0);
        for (uint64_t n = 0; n <= kMaxEntries; ++n) {
            e2e::Secret32 user;
            user.b.fill(0);
            for (size_t b = 0; b < 8; ++b) user.b[b] = uint8_t(n >> (8 * b));
            user.b.back() = 0xa5;
            auto key = e2e::signingKeyFromUserKey(user, m.tenant);
            if (!key) throw runtime_error("could not derive chain limit keys");
            many.keys.push_back(*key);
        }
        Json entries = Json::array();
        entries.push_back(many.enable());
        for (size_t n = 1; n < kMaxEntries; ++n) entries.push_back(statement(many.rotation(n - 1, n, n)));
        Chain full; full.tenantId = m.tenant;
        full.keys.reserve(kMaxEntries);
        auto storage = full.keys.data();
        check("replay full chain in place", replay(full, entries).empty() && full.keys.data() == storage &&
              full.entries.size() == kMaxEntries && full.keys.size() == kMaxEntries && full.on);
        int head = int(kMaxEntries) - 1;
        Json extra = statement(many.rotation(head, head + 1, kMaxEntries));
        vector<Json> overflow{extra, statement(many.off(head, kMaxEntries), "off"),
                              statement(many.rotation(0, head, kMaxEntries)), many.reset(head + 1, full.generation)};
        for (const auto& entry : overflow) reject(full, entry, "chain_full");
        reject(full, many.enable(), "chain_full");
        bad = extra; bad["by"] = false;
        reject(full, bad, "bad_statement");
        Json fullFile = {{"v", 1}, {"tenantId", m.tenant}, {"entries", entries}};
        check("write full chain", fileutil::writeDurable(file, fullFile.dump()));
        auto start = chrono::steady_clock::now();
        Store fullStore(temp.path, false, m.tenant);
        auto elapsed = chrono::duration_cast<chrono::milliseconds>(chrono::steady_clock::now() - start).count();
        cout << "Full chain Store load: " << elapsed << " ms" << endl;
        check("full chain loads within time limit", elapsed < kLoadLimitMs);
        Json fullView = fullStore.get();
        check("full chain state and entry counts", fullView["state"] == "on" &&
              fullView["entriesUsed"] == kMaxEntries && fullView["entriesMax"] == kMaxEntries);
        string fullSaved = read(file);
        for (size_t n = 0; n < 3; ++n) {
            result = fullStore.post(false, overflow[n], "test", kNow, status);
            check("full chain POST refuses " + to_string(n), status == 409 && result["error"] == "chain_full" && read(file) == fullSaved);
        }
        result = fullStore.post(false, entries.back(), "test", kNow, status);
        check("full chain last statement retry succeeds unchanged", status == 200 && result["changed"] == false && read(file) == fullSaved);
        fullFile["entries"].push_back(extra);
        check("write overfull chain", fileutil::writeDurable(file, fullFile.dump()));
        Store overfull(temp.path, false, m.tenant);
        check("overfull chain unreadable", overfull.get()["state"] == "unreadable" &&
              overfull.get()["entriesUsed"] == 0 && overfull.get()["entriesMax"] == kMaxEntries);
        Chain stopped; stopped.tenantId = m.tenant;
        check("replay stops at first refusal", replay(stopped, Json::array({m.enable(), bad, m.reset(1, 0)})) == "bad_statement" &&
              stopped.entries.size() == 1 && stopped.keys.size() == 1 && stopped.generation == 0);
        fileutil::writeDurable(file, saved);
        Json before = store.get();
        Json retry = statement(m.rotation(0, 2, 4));
        fileutil::detail::tempNameForTest = []() -> uint32_t { throw runtime_error("test write failure"); };
        result = post(false, retry);
        fileutil::detail::tempNameForTest = {};
        check("save failure changes neither memory nor file", status == 500 && result["error"] == "could_not_save" &&
              store.get() == before && read(file) == saved);
#ifndef _WIN32
        {
            struct Mask { mode_t old = umask(022); ~Mask() { umask(old); } } mask;
            Temp permissions;
            Store privateStore(permissions.path, true, m.tenant);
            check("permission test starts without state directory", !fs::exists(permissions.path / "state"));
            result = privateStore.post(true, m.body(), "test", kNow, status);
            struct stat state{}, e2e{};
            check("save creates owner-only state and e2e directories", status == 200 &&
                  stat((permissions.path / "state").c_str(), &state) == 0 && (state.st_mode & 0777) == 0700 &&
                  stat((permissions.path / "state" / "e2e").c_str(), &e2e) == 0 && (e2e.st_mode & 0777) == 0700);
        }
        for (const string& directory : {"e2e", "state"}) {
            for (int error : {EINVAL, ENOTSUP, EOPNOTSUPP, EIO}) {
                Temp disk;
                Store diskStore(disk.path, true, m.tenant);
                for (bool enable : {true, false}) {
                    Json body = enable ? m.body() : statement(m.rotation(0, 1, 1));
                    string label = directory + " errno " + to_string(error) + (enable ? " enable" : " statement");
                    int attempts = 0;
                    auto failSync = [&](const fs::path& path) {
                        if (path.filename() != directory) return true;
                        ++attempts;
                        errno = error;
                        return false;
                    };
                    fileutil::detail::directorySyncForTest = failSync;
                    result = diskStore.post(enable, body, "test", kNow, status);
                    check(label + " save", attempts > 0 && (error == EIO
                          ? status == 500 && result["error"] == "not_confirmed"
                          : status == 200 && result["changed"] == true));
                    Store reloaded(disk.path, true, m.tenant);
                    attempts = 0;
                    result = reloaded.post(enable, body, "test", kNow, status);
                    check(label + " confirm", attempts > 0 && (error == EIO
                          ? status == 500 && result["error"] == "not_confirmed"
                          : status == 200 && result["changed"] == false));
                    fileutil::detail::directorySyncForTest = {};
                    result = diskStore.post(enable, body, "test", kNow, status);
                    check(label + " retry", status == 200 && result["changed"] == false &&
                          result["chain"].size() == (enable ? 1 : 2));
                }
            }
        }
        int syncs = 0;
        fileutil::detail::directorySyncForTest = [&](const fs::path&) { ++syncs; errno = EIO; return false; };
        result = post(false, retry);
        check("rename followed by failed sync follows disk", status == 500 && result["error"] == "not_confirmed" &&
              store.get()["generation"] == 4 && read(file) != saved);
        string replaced = read(file);
        Store restarted(temp.path, false, m.tenant);
        check("unconfirmed replacement reloads to same state", restarted.get() == store.get());
        int previous = syncs;
        result = post(false, retry);
        check("duplicate retries directory sync", status == 500 && result["error"] == "not_confirmed" &&
              syncs > previous && read(file) == replaced);
        fileutil::detail::directorySyncForTest = {};
        result = restarted.post(false, retry, "test", kNow, status);
        check("restarted retry confirms replacement", status == 200 && result["changed"] == false);
        result = post(false, retry);
        check("duplicate succeeds only after sync", status == 200 && result["changed"] == false && read(file) == replaced);
        Temp enabling;
        Store enableStore(enabling.path, true, m.tenant);
        fileutil::detail::directorySyncForTest = [](const fs::path&) { errno = EIO; return false; };
        result = enableStore.post(true, m.body(), "test", kNow, status);
        check("first enable follows unconfirmed replacement", status == 500 && result["error"] == "not_confirmed" &&
              enableStore.get()["state"] == "on");
        fileutil::detail::directorySyncForTest = {};
        result = enableStore.post(true, m.body(), "test", kNow, status);
        check("first enable retry confirms without appending", status == 200 && result["changed"] == false && result["chain"].size() == 1);
#endif
    } catch (const exception& e) {
        fileutil::detail::tempNameForTest = {};
        fileutil::detail::directorySyncForTest = {};
        check(string("exception: ") + e.what(), false);
    }
    cout << passed << " passed, " << failed << " failed" << endl;
    return failed ? 1 : 0;
}
} // namespace e2estate
