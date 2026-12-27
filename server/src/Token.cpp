// Registry locks: operators -> sessions -> codes, covering their .json files.
// shares.lock covers shares.json; apps.lock covers the roster.
// These leaves are held alone. All locks live in the data dir.
#include "Token.h"
#include "FileStamp.h"
#include "LogThrottle.h"
#include "HttpsFetch.h"
#include "OAuth.h"
#include "Oidc.h"
#include "RegistryLock.h"
#include "Sha.h"
#include "common/DataDir.h"
#include "common/FileUtil.h"
#include "common/JsonSafe.h"
#include "common/Proto.h"
#include "common/Secret.h"

#include <TrussC.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <limits>
#include <memory>
#include <mutex>
#include <set>

using namespace std;
using namespace tc;
namespace fs = std::filesystem;

namespace {

function<chrono::steady_clock::time_point()> g_rosterClockForTest;
thread_local function<void(const fs::path&, token::Durability)> g_registrySaveForTest;
using token::Durability;

RegistryLock::Gate sessionsGate, codesGate, sharesGate, appsGate;
mutex registrySyncGate;
struct RegistrySync {
    uint64_t generation = 0;
    bool owed = false;
};
map<fs::path, RegistrySync> registrySyncOwed;

// The lock file this thread last could not take, for the CLI's message.
thread_local fs::path g_lockNotHad;
thread_local string g_registryProblem;
thread_local bool g_registrySyncFailed = false;
thread_local fs::path g_problemPath;
thread_local int g_sessionsEnded = 0, g_codesEnded = 0;
thread_local string g_endedName;

void resetChange() {
    g_lockNotHad.clear();
    g_registryProblem.clear();
    g_registrySyncFailed = false;
    g_problemPath.clear();
    g_sessionsEnded = g_codesEnded = 0;
    g_endedName.clear();
}

void registryProblem(const fs::path& path, const char* why) {
    g_problemPath = path;
    g_registryProblem = path.string() + why;
    g_registrySyncFailed = false;
}

// Acquire only the chosen registries, always in this order.
class RegistryLocks {
public:
    RegistryLocks(const string& dataDir, bool ops, bool sessions, bool codes) {
        if (ops) take(token::operatorsGate(), token::operatorsLockPath(dataDir));
        if (sessions) take(sessionsGate, fs::path(dataDir) / "sessions.lock");
        if (codes) take(codesGate, fs::path(dataDir) / "codes.lock");
    }
    Stored state() const { return result; }
private:
    void take(RegistryLock::Gate& gate, const fs::path& path) {
        if (result != Stored::Ok) return;
        locks.push_back(make_unique<RegistryLock>(gate, path));
        result = locks.back()->state();
        if (result == Stored::Ok) return;
        g_lockNotHad = path;
        if (result == Stored::Failed) g_registryProblem = locks.back()->problem();
        logError("anchorbolt") << locks.back()->problem();
    }
    vector<unique_ptr<RegistryLock>> locks;
    Stored result = Stored::Ok;
};

// Three outcomes when reading a registry file. Missing is a normal state (a
// fresh data dir has none yet); Bad means the file is there but cannot be
// trusted (unreadable, not valid JSON, not a JSON object) — callers that guard
// access treat that as "deny", never as "empty".
enum class Reg { Missing, Ok, Bad };

bool registryMissing(const fs::path& path) {
    error_code ec;
    auto status = fs::symlink_status(path, ec);
    if (status.type() != fs::file_type::not_found || (ec && ec != errc::no_such_file_or_directory)) return false;
    // Nor is it missing when config/ or state/ is a link that leads nowhere.
    fs::path dir = path.parent_path();
    return !fs::is_symlink(fs::symlink_status(dir, ec)) || fs::is_directory(dir, ec);
}

enum class Expiry { Absent, Value, Invalid };

Expiry readExpiry(const Json& entry, int64_t& value) {
    if (!entry.is_object()) return Expiry::Invalid;
    auto it = entry.find("expires");
    if (it == entry.end()) return Expiry::Absent;
    if (!it->is_number_integer()) return Expiry::Invalid;
    if (it->is_number_unsigned() && jsafe::u64(entry, "expires") > (uint64_t)numeric_limits<int64_t>::max())
        return Expiry::Invalid;
    value = jsafe::i64(entry, "expires");
    return Expiry::Value;
}

bool validShare(const Json& entry) {
    int64_t value = 0;
    return readExpiry(entry, value) == Expiry::Value;
}

// Adjacent sorted keys have the longest shared prefixes, including malformed entries.
map<string, size_t> shareIdLengths(const Json& shares) {
    map<string, size_t> lengths;
    for (auto& [key, entry] : shares.items()) lengths[key] = 12;
    for (auto it = lengths.begin(); it != lengths.end(); ++it) {
        auto after = next(it);
        if (after == lengths.end()) break;
        size_t n = 0;
        while (n < min(it->first.size(), after->first.size()) && it->first[n] == after->first[n]) ++n;
        it->second = max(it->second, n + 1);
        after->second = max(after->second, n + 1);
    }
    return lengths;
}

void checkRegistryEntries(const fs::path& path, const Json& j) {
    bool apps = path.filename() == "apps.json", shares = path.filename() == "shares.json";
    bool sessions = path.filename() == "sessions.json";
    if (!apps && !shares && !sessions) return;
    auto lengths = shares ? shareIdLengths(j) : map<string, size_t>{};
    for (auto& [key, e] : j.items()) {
        if (sessions) {
            int64_t exp = 0;
            if (readExpiry(e, exp) == Expiry::Invalid &&
                registryLogThrottle().record(Json::array({path.string(), key}).dump()))
                logError("anchorbolt") << path.string() << ": a session of '"
                    << token::plainText(jsafe::str(e, "name")) << "' has an expiry that is not valid and is removed";
            continue;
        }
        string fields;
        bool valid = shares ? validShare(e) : e.is_object();
        if (apps && e.is_object()) for (const char* field : {"token", "group", "hidden", "description", "scheduledHours"}) {
            auto it = e.find(field);
            if (it == e.end()) continue;
            bool rightType = string(field) == "hidden" ? it->is_boolean() :
                string(field) == "scheduledHours" ? it->is_object() : it->is_string();
            if (!rightType) {
                if (!fields.empty()) fields += ", ";
                fields += field;
            }
        }
        if ((!valid || !fields.empty()) && registryLogThrottle().record(Json::array({path.string(), key}).dump()))
            logError("anchorbolt") << path.string() << ": the entry '"
                << token::plainText(apps ? key : key.substr(0, lengths.at(key)))
                << (fields.empty() ? "' is not valid and is ignored" : "' has fields of the wrong type, which are ignored: " + fields);
    }
}

Reg loadRegistryEx(const fs::path& path, Json& out) {
    out = Json::object();
    if (registryMissing(path)) return Reg::Missing;   // an error or broken link is not "missing"
    string data;
    auto read = token::readRegistryFile(path, 64 * 1024 * 1024, data);
    if (read == fileutil::ReadResult::TooLarge) {
        if (auto count = registryLogThrottle().record(path.string()))
            logError("anchorbolt") << path.string() << " is too large" << LogThrottle::countNote(count);
        return Reg::Bad;
    }
    if (read != fileutil::ReadResult::Ok) {
        if (auto count = registryLogThrottle().record(path.string()))
            logError("anchorbolt") << "cannot read " << path.string() << LogThrottle::countNote(count);
        return Reg::Bad;
    }
    Json j = jsafe::parse(data);
    if (!j.is_object()) {
        if (auto count = registryLogThrottle().record(path.string()))
            logError("anchorbolt") << path.string() << " is not a valid JSON object" << LogThrottle::countNote(count);
        return Reg::Bad;
    }
    checkRegistryEntries(path, j);
    out = std::move(j);
    return Reg::Ok;
}

// Temp file + rename; additions may return before the contents reach disk.
bool saveRegistry(const string& dataDir, const fs::path& path, const Json& j,
                  Durability durability = Durability::Durable) {
    if (!token::createRegistryDir(path.parent_path())) { registryProblem(path, " cannot be written"); return false; }
    bool sync = durability != Durability::NotDurable;
    auto owed = sync ? token::registryDirectorySyncOwed(path) : 0;
    if (!fileutil::writeAtomic(path, j.dump(2) + "\n", sync, true)) {
        registryProblem(path, " cannot be written");
        return false;
    }
    if (sync) {
        bool synced = fileutil::syncPath(path.parent_path(), true);
        g_registrySyncFailed = false;
        if (!token::syncRegistryDirectory(path, owed, synced) && durability == Durability::DurableEnd) return false;
    }
    if (g_registrySaveForTest) g_registrySaveForTest(path, durability);
    return true;
}

// Record failures only for changes, not incidental reads.
Reg loadForChange(const fs::path& path, Json& out) {
    Reg r = loadRegistryEx(path, out);
    if (r == Reg::Bad) registryProblem(path, " cannot be read");
    return r;
}

bool saveForChange(const string& dataDir, const fs::path& path, const Json& j,
                   Durability durability = Durability::Durable) {
    if (saveRegistry(dataDir, path, j, durability)) return true;
    if (g_registryProblem.empty()) registryProblem(path, " cannot be written");
    return false;
}

fs::path operatorsPath(const string& dataDir) {
    return fs::path(dataDir) / "config" / "operators.json";
}

mutex g_operatorsMutex;
map<fs::path, bool> g_operatorsSeen;

fs::path operatorsKey(const string& dataDir) {
    // Do not resolve links: the key survives a move.
    return fs::absolute(operatorsPath(dataDir)).lexically_normal().parent_path().parent_path();
}

Reg loadOperators(const string& dataDir, Json& out, bool forChange = false) {
    auto path = operatorsPath(dataDir);
    auto key = operatorsKey(dataDir);
    Reg r = loadRegistryEx(path, out);
    bool gone = false;
    {
        lock_guard<mutex> lock(g_operatorsMutex);
        auto& seen = g_operatorsSeen[key];
        if (r == Reg::Bad || (r == Reg::Ok && !out.empty())) seen = true;
        else if (r == Reg::Missing && seen) { r = Reg::Bad; gone = true; }
    }
    if (gone) {
        if (auto count = registryLogThrottle().record(path.string()))
            logError("anchorbolt") << path.string() << " is gone; sign-in stays required" << LogThrottle::countNote(count);
    }
    if (forChange && r == Reg::Bad) registryProblem(path, " cannot be read");
    return r;
}

fs::path sharesPath(const string& dataDir) {
    return fs::path(dataDir) / "config" / "shares.json";
}
fs::path sessionsPath(const string& dataDir) {
    return fs::path(dataDir) / "state" / "sessions.json";
}
fs::path codesPath(const string& dataDir) {
    return fs::path(dataDir) / "state" / "codes.json";
}

// *bad is set when the roster exists but cannot be read; writers refuse to
// save over it (that would silently drop whatever it held).
Json loadApps(const string& dataDir, bool* bad = nullptr) {
    Json a;
    if (loadRegistryEx(fs::path(dataDir) / "config" / "apps.json", a) == Reg::Bad && bad)
        *bad = true;
    return a;
}

constexpr int kRosterMaxUnreadableSec = 120;

// ANCHORBOLT_TEST_ROSTER_LIMIT_SEC can only shorten the two minutes; invalid values are ignored.
int rosterLimitSec() {
    static const int limit = token::parseRosterLimitSec(getenv("ANCHORBOLT_TEST_ROSTER_LIMIT_SEC"));
    return limit;
}

// The parsed roster, kept between requests: agent auth reads it on every
// ingest request, and parsing it each time costs O(apps) per request. Reused
// while the registry's stamp is unchanged (FileStamp.h); any write
// (serve's own or `anchorbolt-server token ...` beside it) changes it, and on
// Linux and macOS so does a change of permissions or owner. A read racing a write may
// cache the new content under the old stamp; the next call just reloads. A
// read that fails (unreadable, not valid JSON) is never cached: the previous
// roster stays available for display, and briefly for access checks. With
// none, this call denies and the next one reads again.
struct AppsCache {
    string dataDir;
    FileStamp stamp;
    shared_ptr<const Json> apps;
    optional<chrono::steady_clock::time_point> unreadableSince;
    bool limitLogged = false;
};
mutex g_appsCacheMutex;
AppsCache g_appsCache;

void rosterReadable(const string& dataDir) {
    logNotice("anchorbolt") << "the app registry can be read again: "
                           << (fs::path(dataDir) / "config" / "apps.json").string();
}

shared_ptr<const Json> appsView(const string& dataDir, bool* unreadable = nullptr, bool* expired = nullptr) {
    if (unreadable) *unreadable = false;
    if (expired) *expired = false;
    fs::path d(dataDir);
    FileStamp stamp = stampOf(d / "config" / "apps.json");
    unique_lock<mutex> lock(g_appsCacheMutex);
    AppsCache& c = g_appsCache;
    bool same = c.apps && c.dataDir == dataDir;
    bool recovered = same && c.limitLogged;
    // A blank stamp after a save forces another read, even if stat now fails.
    bool unchanged = same && c.stamp.exists && c.stamp == stamp;
    bool bad = false;
    auto fresh = unchanged ? c.apps : make_shared<const Json>(loadApps(dataDir, &bad));
    if (bad) {
        if (unreadable) *unreadable = true;
        bool passed = false, report = false;
        if (same) {
            auto now = g_rosterClockForTest ? g_rosterClockForTest() : chrono::steady_clock::now();
            if (!c.unreadableSince) c.unreadableSince = now;
            passed = now - *c.unreadableSince >= chrono::seconds(rosterLimitSec());
            report = passed && !c.limitLogged;
            if (report) c.limitLogged = true;
        }
        if (expired) *expired = passed;
        auto view = same ? c.apps : fresh;
        lock.unlock();
        if (report)
            logError("anchorbolt") << "the app registry has been unreadable for more than " << rosterLimitSec()
                << " s: venue requests are refused until it can be read: "
                << (d / "config" / "apps.json").string();
        return view;
    }
    c.dataDir = dataDir;
    c.stamp = stamp;
    c.apps = fresh;
    c.unreadableSince.reset();
    c.limitLogged = false;
    lock.unlock();
    if (recovered) rosterReadable(dataDir);
    return fresh;
}

// Access decisions share one cutoff; descriptive views keep the last roster.
shared_ptr<const Json> appsAccessView(const string& dataDir, bool* unreadable) {
    bool expired = false;
    auto view = appsView(dataDir, unreadable, &expired);
    static const auto empty = make_shared<const Json>(Json::object());
    return expired ? empty : view;
}

bool saveApps(const string& dataDir, const Json& apps, Durability durability = Durability::Durable) {
    bool ok = saveForChange(dataDir, fs::path(dataDir) / "config" / "apps.json", apps, durability);
    // The roster just saved is what a later failed read falls back to; the
    // blank stamp makes the next call read the file. After a failed save
    // nothing is kept: the cached roster may be older than the file.
    unique_lock<mutex> lock(g_appsCacheMutex);
    AppsCache& c = g_appsCache;
    bool recovered = ok && c.dataDir == dataDir && c.limitLogged;
    c = AppsCache{};
    if (ok) {
        c.dataDir = dataDir;
        c.apps = make_shared<const Json>(apps);
    }
    lock.unlock();
    if (recovered) rosterReadable(dataDir);
    return ok;
}

// Load, change, save operators.json, under the lock that every writer of it
// takes, in serve and in the CLI. `change` returns false when there is no such
// operator; nothing is written then. Only with `create` may there be no
// operators.json, or no data dir, yet.
template <class F>
Stored changeOperators(const string& dataDir, F change, bool create = false, bool cancel = false,
                       Durability durability = Durability::DurableEnd) {
    error_code ec;
    if (create) {
        fs::create_directories(dataDir, ec);
    } else if (registryMissing(operatorsPath(dataDir)) &&
               !fs::exists(token::operatorsLockPath(dataDir), ec) && !ec) {
        // A wrong --data: leave nothing in it. With a lock file there, serve may
        // be creating the operator just now; look again once we hold the lock.
        Json ops;
        Reg r = loadOperators(dataDir, ops, true);
        if (r == Reg::Missing) return durability != Durability::DurableEnd ||
            token::syncRegistryDirectory(operatorsPath(dataDir)) ? Stored::NotFound : Stored::Failed;
        if (r == Reg::Bad) return Stored::Failed;
    }
    RegistryLocks locks(dataDir, true, cancel, cancel);
    if (locks.state() != Stored::Ok) return locks.state();
    Json ops;
    if (loadOperators(dataDir, ops, true) == Reg::Bad) return Stored::Failed;
    Json before = ops;
    if (!change(ops)) return durability != Durability::DurableEnd ||
        token::syncRegistryDirectory(operatorsPath(dataDir)) ? Stored::NotFound : Stored::Failed;
    bool ends = before == ops;
    for (auto& [name, entry] : before.items())
        if (!ops.contains(name) || ops[name] != entry) { ends = true; break; }
    if (saveForChange(dataDir, operatorsPath(dataDir), ops, ends ? durability : Durability::Durable)) {
        if (!ops.empty()) {
            auto key = operatorsKey(dataDir);
            lock_guard<mutex> lock(g_operatorsMutex);
            g_operatorsSeen[key] = true;
        }
        return Stored::Ok;
    }
    if (!token::lastRegistrySyncFailed())
        logError("anchorbolt") << g_registryProblem;
    return Stored::Failed;
}

// Drop an entry once nothing is left in it (no token, no group, not hidden,
// no description, no scheduled hours) — a fully-reset app should disappear
// from the roster.
void pruneAppEntry(Json& apps, const string& id) {
    if (!apps.contains(id) || !apps[id].is_object()) return;
    const Json& e = apps[id];
    if (jsafe::str(e, "token").empty() && jsafe::str(e, "group").empty() &&
        !jsafe::boolean(e, "hidden") && jsafe::str(e, "description").empty() &&
        (!e.contains("scheduledHours") || !e["scheduledHours"].is_object()))
        apps.erase(id);
}

// 32 random bytes from the OS CSPRNG, as "<prefix><hex>".
string mintToken(const char* prefix) {
    return prefix + secret::mint();
}

bool validRole(const string& r) {
    return r == "viewer" || r == "operator" || r == "admin";
}

// Read a "scope" array out of a stored entry into a vector<string>.
vector<string> scopeVec(const Json& entry, bool& invalid) {
    vector<string> out;
    invalid = false;
    if (!entry.is_object() || !entry.contains("scope")) return out;
    const auto& scope = entry["scope"];
    if (scope.is_array())
        for (auto& s : scope) if (s.is_string()) out.push_back(s.get<string>());
    invalid = !scope.is_array() || (!scope.empty() && out.empty());
    return out;
}

void logInvalidScope(const string& dataDir, const string& who, bool share) {
    if (auto count = registryLogThrottle().record(Json::array({dataDir, "scope", who}).dump()))
        logError("anchorbolt") << token::plainText(who) << ": the stored scope is not valid, no app is shown to them; "
                              << (share ? "revoke the link and make a new one" : "set it again in the settings")
                              << LogThrottle::countNote(count);
}

token::Operator operatorFrom(const string& dataDir, const string& name, const Json& entry) {
    token::Operator op{name, jsafe::str(entry, "role", "viewer"), {}, jsafe::str(entry, "id"), ""};
    op.scope = scopeVec(entry, op.scopeInvalid);
    if (op.scopeInvalid) logInvalidScope(dataDir, "operator '" + name + "'", false);
    return op;
}

token::Operator shareFrom(const string& dataDir, const string& hash, const Json& entry) {
    token::Operator op{"share", "viewer", {}, "", ""};
    op.scope = scopeVec(entry, op.scopeInvalid);
    if (op.scopeInvalid) logInvalidScope(dataDir, "share link '" + hash.substr(0, 12) + "'", true);
    return op;
}

bool validOidcIssuer(const string& iss) {
    return iss.size() <= oidc::kMaxIssuerBytes && httpsfetch::isHttpsUrl(iss) &&
           iss.find_first_of("?#") == string::npos;
}

bool validOidcSubject(const string& sub) {
    if (sub.empty() || sub.size() > 255) return false;
    for (unsigned char c : sub) if (c < 0x21 || c > 0x7e) return false;
    return true;
}

bool hasOidcPair(const Json& entry, const string& iss, const string& sub) {
    if (!entry.is_object() || !entry.contains("oidc")) return false;
    return jsafe::str(entry["oidc"], "iss") == iss &&
           jsafe::str(entry["oidc"], "sub") == sub;
}

// These helpers use state loaded while the caller holds the registry locks.
int revokeSessionsLocked(Json& sessions, const string& name) {
    int count = 0;
    for (auto it = sessions.begin(); it != sessions.end();) {
        if (jsafe::str(*it, "name") == name) { it = sessions.erase(it); ++count; }
        else ++it;
    }
    return count;
}

int revokeLoginCodesLocked(Json& codes, const string& name) {
    int count = 0;
    for (auto it = codes.begin(); it != codes.end();) {
        if (jsafe::str(*it, "kind") == "login" && jsafe::str(*it, "subject") == name) {
            it = codes.erase(it);
            ++count;
        } else ++it;
    }
    return count;
}

bool endCredentialsLocked(const string& dataDir, const string& name, bool bestEffort = false,
                           int* ended = nullptr, Json* remaining = nullptr) {
    Json sessions, codes;
    bool sessionsOk = loadForChange(sessionsPath(dataDir), sessions) != Reg::Bad;
    bool codesOk = loadForChange(codesPath(dataDir), codes) != Reg::Bad;
    if (!bestEffort && (!sessionsOk || !codesOk)) return false;
    int count = sessionsOk ? revokeSessionsLocked(sessions, name) : 0;
    int codeCount = codesOk ? revokeLoginCodesLocked(codes, name) : 0;
    if (count && !saveForChange(dataDir, sessionsPath(dataDir), sessions, Durability::DurableEnd)) sessionsOk = false;
    g_endedName = name;
    if (sessionsOk || token::lastRegistrySyncFailed()) g_sessionsEnded += count;
    if (ended && sessionsOk) *ended = count;
    if (!sessionsOk) logError("anchorbolt") << "cannot end operator sessions";
    if (!bestEffort && !sessionsOk) return false;
    if (codeCount && !saveForChange(dataDir, codesPath(dataDir), codes, Durability::DurableEnd)) codesOk = false;
    if (codesOk || token::lastRegistrySyncFailed()) g_codesEnded += codeCount;
    if (remaining && sessionsOk) *remaining = std::move(sessions);
    if (!codesOk) logError("anchorbolt") << "cannot end operator login codes";
    if (!count && !codeCount && !token::syncRegistryDirectory(sessionsPath(dataDir))) return false;
    return sessionsOk && codesOk;
}

bool holdsCredential(const Json& ops, const Json& sessions, const string& name, const string& tok) {
    auto op = ops.find(name);
    if (op == ops.end() || !op->is_object()) return false;
    string hash = sha::sha256Hex(tok);
    if (tok.rfind("op-", 0) == 0) return jsafe::str(*op, "hash") == hash;
    if (tok.rfind("os-", 0) != 0) return false;
    auto session = sessions.find(hash);
    if (session == sessions.end() || !session->is_object() || jsafe::str(*session, "name") != name) return false;
    int64_t exp = 0;
    auto expiry = readExpiry(*session, exp);
    return expiry == Expiry::Absent || (expiry == Expiry::Value && (int64_t)time(nullptr) < exp);
}

// Keep the CLI's refusal details and the previous binding under the same lock
// as the change, so another writer cannot make the message describe a new state.
Stored bindOperatorOidcImpl(const string& dataDir, const string& name,
                            const string& iss, const string& sub, bool replace = false,
                            string* problem = nullptr, int* ended = nullptr, bool* replaced = nullptr) {
    resetChange();
    if (!validOidcIssuer(iss)) {
        if (problem) *problem = "bad issuer: --issuer must be an https URL (at most 2048 bytes, no userinfo, whitespace, query or fragment)";
        return Stored::Failed;
    }
    if (!validOidcSubject(sub)) {
        if (problem) *problem = "bad subject: --subject must be 1-255 printable ASCII bytes (no spaces)";
        return Stored::Failed;
    }
    string freshId;
    do { freshId = secret::mint().substr(0, 16); }
    while (freshId.find_first_not_of('0') == string::npos);
    bool refused = false;
    Stored r = changeOperators(dataDir, [&](Json& ops) {
        if (!ops.contains(name) || !ops[name].is_object()) return false;
        for (auto& [other, entry] : ops.items()) {
            if (other != name && hasOidcPair(entry, iss, sub)) {
                refused = true;
                if (problem) *problem = "pair held by '" + token::exactText(other) + "'";
                return false;
            }
        }
        if (hasOidcPair(ops[name], iss, sub)) return true;
        if (ops[name].contains("oidc")) {
            if (!replace) {
                refused = true;
                if (problem) *problem = "current binding: iss=" + token::exactText(jsafe::str(ops[name]["oidc"], "iss")) +
                    " sub=" + token::exactText(jsafe::str(ops[name]["oidc"], "sub")) +
                    "; add --replace or run unbind-oidc first";
                return false;
            }
            if (!endCredentialsLocked(dataDir, name, false, ended)) {
                refused = true;
                return false;
            }
            ops[name]["id"] = freshId;
            if (replaced) *replaced = true;
        }
        if (jsafe::str(ops[name], "id").empty())
            ops[name]["id"] = freshId;
        ops[name]["oidc"] = {{"iss", iss}, {"sub", sub}};
        return true;
    }, false, true);
    return refused ? Stored::Failed : r;
}

Stored unbindOperatorOidcImpl(const string& dataDir, const string& name, bool* had = nullptr,
                              int* ended = nullptr, bool* tokenWorks = nullptr) {
    resetChange();
    if (tokenWorks) *tokenWorks = false;
    string freshId;
    do { freshId = secret::mint().substr(0, 16); }
    while (freshId.find_first_not_of('0') == string::npos);
    bool failed = false;
    Stored r = changeOperators(dataDir, [&](Json& ops) {
        if (!ops.contains(name) || !ops[name].is_object()) return false;
        if (tokenWorks) *tokenWorks = !jsafe::str(ops[name], "hash").empty();
        bool removed = ops[name].erase("oidc") > 0;
        if (had) *had = removed;
        if (removed) {
            if (!endCredentialsLocked(dataDir, name, false, ended)) { failed = true; return false; }
            ops[name]["id"] = freshId;
        }
        return true;
    }, false, true);
    return failed ? Stored::Failed : r;
}

// To stderr with exit 1 on a bad call; to stdout with exit 0 for --help.
int usage(bool requested = false) {
    (requested ? cout : cerr) <<
        "usage: anchorbolt-server token agent new <app-id>        [--data <dir>]\n"
        "       anchorbolt-server token agent revoke <app-id>     [--data <dir>]\n"
        "       anchorbolt-server token operator new <name> --role viewer|operator|admin\n"
        "                                 [--scope <g1,app:id,...>] [--data <dir>]\n"
        "           (an existing name is replaced: its token, sessions, login codes\n"
        "           and AI clients connected over OAuth end; 'renew' changes the token only)\n"
        "       anchorbolt-server token operator revoke <name>    [--data <dir>]\n"
        "       anchorbolt-server token operator bind-oidc <name> --issuer <url> --subject <sub>\n"
        "                                                        [--replace] [--data <dir>]\n"
        "           (a different binding needs --replace; replacing or unbinding\n"
        "           ends the operator's dashboard sessions, login codes and AI clients)\n"
        "       anchorbolt-server token operator unbind-oidc <name> [--data <dir>]\n"
        "       anchorbolt-server token renew <name>              [--data <dir>]\n"
        "       anchorbolt-server token oauth list               [--data <dir>]\n"
        "       anchorbolt-server token oauth revoke <id>        [--data <dir>]\n"
        "       anchorbolt-server token list                     [--data <dir>]" << endl;
    return requested ? 0 : 1;
}

// A scope word that means "unrestricted": "all" (any case) or "*".
bool isGlobalScopeWord(const string& s) {
    if (s == "*") return true;
    if (s.size() != 3) return false;
    return (s[0] == 'a' || s[0] == 'A') && (s[1] == 'l' || s[1] == 'L') &&
           (s[2] == 'l' || s[2] == 'L');
}

// Split a comma-separated --scope value into trimmed, non-empty entries.
vector<string> parseScopeArg(const string& csv) {
    vector<string> out;
    string cur;
    for (char c : csv) {
        if (c == ',') { if (!cur.empty()) out.push_back(cur); cur.clear(); }
        else if (c != ' ') cur.push_back(c);
    }
    if (!cur.empty()) out.push_back(cur);
    // "all" (any case) or "*" means unrestricted — the same as no --scope. Treat
    // it as a global scope (empty) instead of a literal group named "all", which
    // would match no app and hide everything.
    for (const auto& s : out) if (isGlobalScopeWord(s)) return {};
    return out;
}

} // namespace

namespace token {

fileutil::ReadResult readRegistryFile(const fs::path& path, size_t limit, string& data) {
#ifdef _WIN32
    const auto until = chrono::steady_clock::now() + chrono::milliseconds(200);
#endif
    auto read = fileutil::readSecretFile(path, limit, data);
#ifdef _WIN32
    while (read == fileutil::ReadResult::Failed && chrono::steady_clock::now() < until) {
        this_thread::sleep_for(chrono::milliseconds(10));
        if (chrono::steady_clock::now() >= until) break;
        read = fileutil::readSecretFile(path, limit, data);
    }
#endif
    return read;
}

uint64_t registryDirectorySyncOwed(const fs::path& file) {
    auto dir = fs::absolute(file.parent_path()).lexically_normal();
    lock_guard<mutex> lock(registrySyncGate);
    auto it = registrySyncOwed.find(dir);
    return it != registrySyncOwed.end() && it->second.owed ? it->second.generation : 0;
}

bool syncRegistryDirectory(const fs::path& file, NoChange noChange) {
    auto owed = registryDirectorySyncOwed(file);
    if (noChange == NoChange::CheckOwed) {
        if (!owed) return true;
        registryProblem(file, ": the change was made but the disk did not confirm it, try again");
        g_registrySyncFailed = true;
        return false;
    }
    error_code ec;
    if (!fs::exists(file.parent_path(), ec) && !ec) return true;
    bool synced = fileutil::syncPath(file.parent_path(), true);
    return syncRegistryDirectory(file, owed, synced);
}

bool syncRegistryDirectory(const fs::path& file, uint64_t owed, bool synced) {
#ifdef _WIN32
    (void)file; (void)owed; (void)synced;
    return true;
#else
    int error = errno;
    auto dir = fs::absolute(file.parent_path()).lexically_normal();
    bool confirmed = synced || error == EINVAL || error == ENOTSUP || error == EOPNOTSUPP;
    bool cleared = false;
    {
        lock_guard<mutex> lock(registrySyncGate);
        if (confirmed) {
            auto it = registrySyncOwed.find(dir);
            if (it != registrySyncOwed.end() && it->second.owed && it->second.generation == owed) {
                it->second.owed = false;
                cleared = true;
            }
        } else {
            auto& state = registrySyncOwed[dir];
            ++state.generation;
            state.owed = true;
        }
    }
    if (cleared) logNotice("anchorbolt") << dir.string() << ": the disk confirmed the earlier change";
    if (confirmed) return true;
    const auto& source = file.filename().empty() ? dir : file;
    registryProblem(source, ": the change was made but the disk did not confirm it, try again");
    g_registrySyncFailed = true;
    if (auto count = registryLogThrottle().record("directory-sync:" + source.string()))
        logError("anchorbolt") << g_registryProblem << LogThrottle::countNote(count);
    return false;
#endif
}

void syncRegistryDirectoriesAtStartup(const string& dataDir) {
#ifdef _WIN32
    (void)dataDir;
#else
    for (const auto* name : {"config", "state"}) {
        fs::path dir = fs::path(dataDir) / name;
        error_code ec;
        if (!fs::exists(dir, ec) && !ec) continue;
        auto owed = registryDirectorySyncOwed(dir / "");
        bool synced = fileutil::syncPath(dir, true);
        syncRegistryDirectory(dir / "", owed, synced);
    }
#endif
}

void retryOwedDirectoryFlushes(const atomic<bool>& stop) {
#ifdef _WIN32
    (void)stop;
#else
    vector<pair<fs::path, uint64_t>> pending;
    {
        lock_guard<mutex> lock(registrySyncGate);
        for (const auto& [dir, state] : registrySyncOwed)
            if (state.owed) pending.emplace_back(dir, state.generation);
    }
    for (const auto& [dir, generation] : pending) {
        if (stop) break;
        bool synced = fileutil::syncPath(dir, true);
        syncRegistryDirectory(dir / "", generation, synced);
    }
#endif
}

void forgetDirectorySyncsForTest() {
    lock_guard<mutex> lock(registrySyncGate);
    registrySyncOwed.clear();
}

void setRegistrySaveForTest(function<void(const fs::path&, Durability)> hook) {
    g_registrySaveForTest = std::move(hook);
}

void recoverCredentialsAtStartup(const string& dataDir) {
    RegistryLocks locks(dataDir, false, true, true);
    if (locks.state() != Stored::Ok) return;
    for (const auto& path : {sessionsPath(dataDir), codesPath(dataDir)}) {
        if (registryMissing(path)) continue;
        error_code ec;
        string data;
        if (!fs::is_regular_file(path, ec) || ec ||
            fileutil::readSecretFile(path, 64 * 1024 * 1024, data) != fileutil::ReadResult::Ok) {
            logError("anchorbolt") << "cannot read " << path.string() << "; left in place";
            continue;
        }
        if (jsafe::parse(data).is_object()) continue;
        fs::path aside = path.string() + ".unreadable";
        if (!fileutil::replaceFile(path, aside)) {
            logWarning("anchorbolt") << "cannot move " << path.string() << " to " << aside.string()
                                     << "; left in place";
            continue;
        }
        fileutil::syncPath(path.parent_path(), true);
        logWarning("anchorbolt") << path.string() << " is not a valid JSON object; moved to "
                                 << aside.string() << " ("
                                 << (path == sessionsPath(dataDir) ? "everyone signs in again" : "codes have to be made again")
                                 << ")";
    }
}

bool createRegistryDir(const fs::path& path) {
    error_code ec;
    if (fs::is_directory(path, ec)) return true;
    if (ec && ec != errc::no_such_file_or_directory) return false;
    fs::create_directories(path.parent_path(), ec);   // the data dir itself, by the umask
    if (ec) return false;
#ifdef _WIN32
    bool created = fs::create_directory(path, ec);
    if (ec) return false;
#else
    bool created = ::mkdir(path.c_str(), 0700) == 0;
    if (!created && (errno != EEXIST || !fs::is_directory(path, ec))) return false;
    if (created && ::geteuid() == 0) {
        struct stat st;
        if (::stat(path.parent_path().c_str(), &st) != 0 || ::chown(path.c_str(), st.st_uid, st.st_gid) != 0)
            return false;
    }
#endif
    if (created) fileutil::syncPath(path.parent_path(), true);
    return true;
}

string dataDirProblem(const string& dataDir) {
    static constexpr const char* migrationHelp =
        "\nThis layout was last migrated by AnchorBolt 0.15.0: start anchorbolt-server 0.15.0 once on this directory"
        " (it migrates it or says what to do first), then use this version. Nothing was changed.";
    string reading = dataDir;
    try {
        fs::path root = dataDir, config = root / "config";
        error_code ec;
        // Absent, a directory or a link to one, or something else: asked here,
        // since what listing something else reports depends on the system.
        enum class Place { Absent, Directory, Other };
        auto placeOf = [&](const fs::path& path) {
            auto type = fs::symlink_status(path, ec).type();
            if (type == fs::file_type::not_found && (!ec || ec == errc::no_such_file_or_directory)) return Place::Absent;
            return !ec && fs::is_directory(path, ec) ? Place::Directory : Place::Other;
        };
        auto place = placeOf(root);
        if (place == Place::Absent) return {};
        if (place == Place::Other) return "cannot read " + reading;
        // Listing also detects a directory that allows lookup but not reading.
        fs::directory_iterator top(root, ec);
        if (ec) return "cannot read " + reading;
        string names;
        for (const char* name : {"tokens.json", "groups.json", "apps.json", "operators.json",
                                 "shares.json", "sinks.json", "sessions.json", "codes.json", "approvals.json"}) {
            reading = dataDir + "/" + name;
            auto status = fs::symlink_status(root / name, ec);
            if (ec == errc::no_such_file_or_directory) continue;
            if (ec) return "cannot read " + reading;
            if (!fs::exists(status) || fs::is_directory(status)) continue;
            if (!names.empty()) names += ", ";
            names += name;
        }
        if (!names.empty())
            return dataDir + " has registry files of the layout before AnchorBolt 0.8.1 at its top level: " + names +
                migrationHelp;
        reading = dataDir + "/config";
        place = placeOf(config);
        if (place == Place::Absent) return {};
        if (place == Place::Other) return "cannot read " + reading;
        reading += "/migrating";
        auto status = fs::symlink_status(config / "migrating", ec);
        if (ec && ec != errc::no_such_file_or_directory) return "cannot read " + reading;
        if (fs::exists(status))
            return dataDir + " has a migration of the layout before AnchorBolt 0.8.1 that did not finish: config/migrating" +
                migrationHelp;
        for (const char* name : {"apps.json", "operators.json", "shares.json", "notify.json", "tenant.json"}) {
            reading = dataDir + "/config/" + name;
            status = fs::symlink_status(config / name, ec);
            if (status.type() == fs::file_type::not_found && (!ec || ec == errc::no_such_file_or_directory)) continue;
            if (ec || !fs::is_regular_file(config / name, ec)) return "cannot read " + reading;
        }
        reading = dataDir + "/config";
        fs::directory_iterator it(config, ec), end;
        if (ec) return "cannot read " + reading;
        vector<string> found;
        for (; it != end; it.increment(ec)) {
            if (ec) return "cannot read " + reading;
            reading = dataDir + "/config";
            string name;
            try {
                name = it->path().filename().string();
            } catch (const system_error&) {
                continue;   // Windows: outside the code page, so no name of ours
            }
            reading += "/" + name;
            auto status = it->status(ec);
            if (ec == errc::no_such_file_or_directory) { reading = dataDir + "/config"; continue; }
            if (ec) return "cannot read " + reading;
            bool app = false;
            if (fs::is_directory(status))
                app = name == "thumbs" || name == "images" || name == "other";
            else {
                app = name == "recpos.json" || name == "logpos.json" ||
                      name == "recpos.checkpoint.json" || name == "logpos.checkpoint.json";
                for (const string prefix : {"log-", "heartbeat-", "alert-"}) {
                    if (name.rfind(prefix, 0) != 0) continue;
                    string tail = name.substr(prefix.size());
                    if (tail.size() != 16 && tail.size() != 20) continue;
                    if (tail.substr(10) != ".jsonl" && tail.substr(10) != ".jsonl.lz4") continue;
                    bool date = true;
                    for (size_t i = 0; i < 10; ++i)
                        date = date && ((i == 4 || i == 7) ? tail[i] == '-' : tail[i] >= '0' && tail[i] <= '9');
                    app = app || date;
                }
            }
            if (app) found.push_back(name);
            reading = dataDir + "/config";
        }
        if (ec) return "cannot read " + reading;
        if (found.empty()) return {};
        sort(found.begin(), found.end());
        for (size_t i = 0; i < min(size_t(10), found.size()); ++i) {
            if (!names.empty()) names += ", ";
            names += found[i];
        }
        if (found.size() > 10) names += ", and " + to_string(found.size() - 10) + " more";
        return dataDir + "/config holds files of an app's folder: " + names +
            "\nconfig/ is for the registry files (apps.json, operators.json, ...); an app's files belong in apps/<id>/."
            " Move these to the folder of their app. Nothing was changed.";
    } catch (...) {
        return "cannot read " + reading;
    }
}

void setRosterClockForTest(function<chrono::steady_clock::time_point()> clock) {
    g_rosterClockForTest = std::move(clock);
}

int parseRosterLimitSec(const char* value) {
    if (value) {
        int n = 0;
        auto end = value + strlen(value);
        auto parsed = from_chars(value, end, n);
        if (parsed.ec == errc{} && parsed.ptr == end && n > 0)
            return min(n, kRosterMaxUnreadableSec);
    }
    return kRosterMaxUnreadableSec;
}

string lastRegistryProblem() { return g_registryProblem; }
bool lastRegistrySyncFailed() { return g_registrySyncFailed; }
void resetRegistrySyncFailure() { g_registrySyncFailed = false; }

// A session lasts as long as its cookie (Max-Age 30 days).
constexpr int64_t kSessionTtlSec = 30 * 24 * 3600;

// --- agent tokens ---

bool verify(const string& dataDir, const string& appId, const string& tok, bool* unreadable) {
    if (unreadable) *unreadable = false;
    bool bad = false;
    auto view = appsAccessView(dataDir, &bad);
    const Json& apps = *view;
    auto it = apps.find(appId);
    if (it != apps.end() && it->is_object()) {
        string h = jsafe::str(*it, "token");
        if (!h.empty() && h == sha::sha256Hex(tok)) return true;
    }
    if (unreadable) *unreadable = bad;
    return false;
}

optional<string> resolveAgent(const string& dataDir, const string& tok, bool* unreadable) {
    if (unreadable) *unreadable = false;
    if (tok.empty()) return nullopt;
    bool bad = false;
    auto view = appsAccessView(dataDir, &bad);
    const Json& apps = *view;
    string hash = sha::sha256Hex(tok);
    for (auto& [app, e] : apps.items())
        if (e.is_object() && jsafe::str(e, "token") == hash) return app;
    if (unreadable) *unreadable = bad;
    return nullopt;
}

string mintAgent(const string& dataDir, const string& appId, const string& tok) {
    resetChange();
    error_code ec;
    fs::create_directories(dataDir, ec);   // the CLI may mint into a new --data dir
    RegistryLock lock(appsGate, fs::path(dataDir) / "apps.lock");
    if (lock.state() != Stored::Ok) { logError("anchorbolt") << lock.problem(); return ""; }
    bool bad = false;
    Json apps = loadApps(dataDir, &bad);
    if (bad) return "";
    if (!apps[appId].is_object()) apps[appId] = Json::object();
    apps[appId]["token"] = sha::sha256Hex(tok);
    if (!saveApps(dataDir, apps)) return "";
    return tok;
}

string mintAgent(const string& dataDir, const string& appId) {
    return mintAgent(dataDir, appId, mintToken("tc-"));
}

bool revokeAgent(const string& dataDir, const string& appId, Stored* how) {
    resetChange();
    RegistryLock lock(appsGate, fs::path(dataDir) / "apps.lock");
    if (how) *how = lock.state();
    if (lock.state() != Stored::Ok) {
        g_registryProblem = lock.problem();
        logError("anchorbolt") << lock.problem();
        return false;
    }
    if (how) *how = Stored::Failed;
    bool bad = false;
    Json apps = loadApps(dataDir, &bad);
    if (bad) { g_registryProblem = "the app registry cannot be read"; return false; }
    if (!apps.contains(appId) || (apps[appId].is_object() &&
        (!apps[appId].contains("token") || apps[appId]["token"] == ""))) {
        if (!syncRegistryDirectory(fs::path(dataDir) / "config" / "apps.json")) return false;
        if (how) *how = Stored::NotFound;
        return false;
    }
    if (apps[appId].is_object()) apps[appId].erase("token");
    else apps.erase(appId);
    pruneAppEntry(apps, appId);   // keep the entry only if group/hidden remain
    if (!saveApps(dataDir, apps, Durability::DurableEnd)) {
        if (!lastRegistrySyncFailed()) g_registryProblem = "the app registry cannot be written";
        return false;
    }
    if (how) *how = Stored::Ok;
    return true;
}

Json listAgents(const string& dataDir, bool* unreadable) {
    auto view = appsAccessView(dataDir, unreadable);
    const Json& apps = *view;
    Json out = Json::array();
    for (auto& [app, e] : apps.items()) {
        if (!e.is_object()) continue;
        string h = jsafe::str(e, "token");
        if (h.empty()) continue;   // roster entry without a token (group/hidden only)
        out.push_back({{"id", app}, {"hashPrefix", h.substr(0, 12)}});
    }
    return out;
}

// --- operator tokens ---

namespace {
atomic<bool> g_openAllowed{false};
}

void setOpenAllowed(bool on) { g_openAllowed = on; }

Operators operatorsState(const string& dataDir) {
    Json ops;
    if (loadOperators(dataDir, ops) == Reg::Bad) return Operators::Unreadable;
    return ops.empty() ? Operators::None : Operators::Some;
}

// Open mode requires explicit opt-in and an empty or never-present registry.
// An unreadable registry or one missing after operators were seen stays closed.
bool signInRequired(const string& dataDir, Operators* operators) {
    if (operators) *operators = Operators::None;
    if (!g_openAllowed) return true;
    Json t;
    Reg st = loadOperators(dataDir, t);
#ifdef _WIN32
    // A replace can make the file look absent for a moment; writers hold the
    // operators lock meanwhile, so "missing" is confirmed under it. Busy means
    // a writer is at work: not open mode. A lock that cannot be made at all
    // leaves the answer as read.
    if (st == Reg::Missing) {
        RegistryLock lock(operatorsGate(), operatorsLockPath(dataDir));
        if (lock.state() == Stored::Busy) {
            if (operators) *operators = Operators::Unreadable;
            return true;
        }
        if (lock.state() == Stored::Ok) st = loadOperators(dataDir, t);
    }
#endif
    if (operators) *operators = st == Reg::Bad ? Operators::Unreadable
                                              : t.empty() ? Operators::None : Operators::Some;
    if (st == Reg::Bad) return true;
    return !t.empty();
}

optional<Operator> verifyOperator(const string& dataDir, const string& tok, bool* unreadable) {
    if (unreadable) *unreadable = false;
    auto bad = [&]() -> optional<Operator> {
        if (unreadable) *unreadable = true;
        return nullopt;
    };
    Json ops;
    Reg opsRead = loadOperators(dataDir, ops);
    if (opsRead == Reg::Bad) return bad();
    if (tok.empty()) return nullopt;
    // An AI client's token is no login: it must never decide an approval.
    if (tok.rfind("oa-", 0) == 0 || tok.rfind("or-", 0) == 0) return nullopt;
    string hash = sha::sha256Hex(tok);
    // Direct operator token.
    for (auto& [name, entry] : ops.items()) {
        if (jsafe::str(entry, "hash") == hash) {
            return operatorFrom(dataDir, name, entry);
        }
    }
    // Login-code session token: resolve the session hash back to a live
    // operator. A revoked operator leaves the session orphaned — treat it as
    // dead and prune it lazily so revocation stays instant here too.
    Json sessions;
    if (loadRegistryEx(sessionsPath(dataDir), sessions) == Reg::Bad) return bad();
    if (sessions.contains(hash)) {
        int64_t now = (int64_t)time(nullptr);
        int64_t exp = 0;
        auto expiry = readExpiry(sessions[hash], exp);
        string name = jsafe::str(sessions[hash], "name");
        bool member = ops.contains(name) && ops[name].is_object();
        // The common case reads only: a live session of a live operator.
        if (expiry == Expiry::Value && now < exp && member) return operatorFrom(dataDir, name, ops[name]);
        // Writes go under the sessions lock, on a fresh copy of the file.
        RegistryLock lock(sessionsGate, fs::path(dataDir) / "sessions.lock");
        if (lock.state() != Stored::Ok) {
            logError("anchorbolt") << lock.problem();
            return expiry == Expiry::Absent && member ? bad() : nullopt;
        }
        if (loadRegistryEx(sessionsPath(dataDir), sessions) == Reg::Bad) return bad();
        if (!sessions.contains(hash)) return nullopt;
        expiry = readExpiry(sessions[hash], exp);
        name = jsafe::str(sessions[hash], "name");
        member = ops.contains(name) && ops[name].is_object();
        if (expiry == Expiry::Absent && member) {
            // A session from before expiry existed: its window starts now.
            sessions[hash]["expires"] = now + kSessionTtlSec;
            if (!saveRegistry(dataDir, sessionsPath(dataDir), sessions)) return bad();
            return operatorFrom(dataDir, name, ops[name]);
        }
        if (expiry == Expiry::Value && now < exp && member) return operatorFrom(dataDir, name, ops[name]);
        // An orphan is pruned only on an operators.json that was read: one
        // that looked missing (on Windows, also for a moment during a
        // replace) proves nothing about this session.
        if (opsRead == Reg::Ok || expiry == Expiry::Invalid || (expiry == Expiry::Value && now >= exp)) {
            sessions.erase(hash);
            saveRegistry(dataDir, sessionsPath(dataDir), sessions);
        }
    }
    // Share link: a viewer-scoped token with an expiry, delivered as a URL. Not
    // a named human, so it lives in its own registry; expired ones are pruned.
    Json shares;
    if (loadRegistryEx(sharesPath(dataDir), shares) == Reg::Bad) return bad();
    if (shares.contains(hash) && validShare(shares[hash])) {
        int64_t exp = 0;
        readExpiry(shares[hash], exp);
        if (exp == 0 || (int64_t)time(nullptr) < exp)
            return shareFrom(dataDir, hash, shares[hash]);
        RegistryLock lock(sharesGate, fs::path(dataDir) / "shares.lock");
        if (lock.state() != Stored::Ok) { logError("anchorbolt") << lock.problem(); return nullopt; }
        if (loadRegistryEx(sharesPath(dataDir), shares) == Reg::Bad) return bad();
        auto it = shares.find(hash);
        if (it != shares.end() && validShare(*it)) {
            readExpiry(*it, exp);
            if (exp != 0 && (int64_t)time(nullptr) >= exp) {
                shares.erase(it);
                saveRegistry(dataDir, sharesPath(dataDir), shares);
            }
        }
    }
    return nullopt;
}

// Mint a share link: a viewer-scoped token with an optional expiry (ttlSec=0 =
// never expires). Returns the plaintext token (embedded in a URL, shown once).
string mintShare(const string& dataDir, const vector<string>& scope, int ttlSec) {
    RegistryLock lock(sharesGate, fs::path(dataDir) / "shares.lock");
    if (lock.state() != Stored::Ok) { logError("anchorbolt") << lock.problem(); return ""; }
    Json shares;
    if (loadRegistryEx(sharesPath(dataDir), shares) == Reg::Bad) return "";
    int64_t now = (int64_t)time(nullptr);
    string tok = mintToken("sh-");
    Json e = {{"expires", ttlSec > 0 ? now + ttlSec : 0},
              {"created", getTimestampString("%Y-%m-%d")}};
    if (!scope.empty()) e["scope"] = scope;
    shares[sha::sha256Hex(tok)] = e;
    if (!saveRegistry(dataDir, sharesPath(dataDir), shares)) return "";
    return tok;
}

// Active shares for the settings UI (never the token — only a hash prefix to
// revoke by). Prunes expired ones as a side effect.
Json listShares(const string& dataDir, Stored* how) {
    RegistryLock lock(sharesGate, fs::path(dataDir) / "shares.lock");
    if (how) *how = lock.state();
    if (lock.state() != Stored::Ok) { logError("anchorbolt") << lock.problem(); return Json::array(); }
    Json shares;
    if (how) *how = Stored::Failed;
    if (loadRegistryEx(sharesPath(dataDir), shares) == Reg::Bad) return Json::array();
    if (how) *how = Stored::Ok;
    int64_t now = (int64_t)time(nullptr);
    Json out = Json::array();
    bool changed = false;
    auto lengths = shareIdLengths(shares);
    for (auto it = shares.begin(); it != shares.end();) {
        if (!validShare(*it)) { ++it; continue; }
        int64_t exp = 0;
        readExpiry(*it, exp);
        if (exp != 0 && now >= exp) { it = shares.erase(it); changed = true; continue; }
        auto op = shareFrom(dataDir, it.key(), *it);
        out.push_back({{"id", it.key().substr(0, lengths.at(it.key()))},
                       {"scope", op.scope},
                       {"expires", exp},
                       {"created", jsafe::str(*it, "created")}});
        if (op.scopeInvalid) out.back()["scopeInvalid"] = true;
        ++it;
    }
    if (changed) saveRegistry(dataDir, sharesPath(dataDir), shares);
    return out;
}

bool revokeShare(const string& dataDir, const string& hashPrefix, Stored* how, size_t* uniqueLength) {
    resetChange();
    if (uniqueLength) *uniqueLength = 0;
    if (how) *how = Stored::NotFound;
    if (hashPrefix.empty()) return false;   // an empty prefix would match the first share
    RegistryLock lock(sharesGate, fs::path(dataDir) / "shares.lock");
    if (how) *how = lock.state();
    if (lock.state() != Stored::Ok) {
        g_registryProblem = lock.problem();
        logError("anchorbolt") << lock.problem();
        return false;
    }
    if (how) *how = Stored::Failed;
    Json shares;
    if (loadForChange(sharesPath(dataDir), shares) == Reg::Bad) return false;
    vector<string> matches;
    if (shares.contains(hashPrefix)) matches.push_back(hashPrefix);
    else for (auto& [key, entry] : shares.items())
        if (key.rfind(hashPrefix, 0) == 0) matches.push_back(key);
    if (matches.size() > 1) {
        sort(matches.begin(), matches.end());
        size_t needed = 0;
        for (size_t i = 1; i < matches.size(); ++i) {
            size_t n = 0;
            while (n < min(matches[i - 1].size(), matches[i].size()) && matches[i - 1][n] == matches[i][n]) ++n;
            needed = max(needed, n + 1);
        }
        if (uniqueLength) *uniqueLength = needed;
        g_registryProblem = "the id matches more than one share link: give at least " + to_string(needed) + " characters";
        return false;
    }
    if (!matches.empty()) {
        shares.erase(matches.front());
        if (!saveForChange(dataDir, sharesPath(dataDir), shares, Durability::DurableEnd)) return false;
        if (how) *how = Stored::Ok;
        return true;
    }
    if (!syncRegistryDirectory(sharesPath(dataDir))) return false;
    if (how) *how = Stored::NotFound;
    return false;
}

optional<Operator> operatorNamed(const string& dataDir, const string& name, bool* unknown, bool* unreadable) {
    if (unreadable) *unreadable = false;
    Json ops;
    Reg read = loadOperators(dataDir, ops);
    if (read != Reg::Ok) {
        if (unknown) *unknown = true;
        if (unreadable) *unreadable = read == Reg::Bad;
        return nullopt;
    }
    auto it = ops.find(name);
    if (it == ops.end() || !it->is_object()) return nullopt;
    return operatorFrom(dataDir, name, *it);
}

optional<Operator> operatorByOidc(const string& dataDir, const string& iss, const string& sub, bool* unreadable) {
    if (unreadable) *unreadable = false;
    if (iss.empty() || sub.empty()) return nullopt;
    Json ops;
    if (loadOperators(dataDir, ops) == Reg::Bad) {
        if (unreadable) *unreadable = true;
        return nullopt;
    }
    optional<Operator> found;
    for (auto& [name, entry] : ops.items()) {
        if (!hasOidcPair(entry, iss, sub)) continue;
        if (found) return nullopt;
        found = operatorFrom(dataDir, name, entry);
    }
    return found;
}

RegistryLock::Gate& operatorsGate() {
    static RegistryLock::Gate gate;
    return gate;
}

// In the data dir itself: there before config/ is, and where 0.15.0 has it.
fs::path operatorsLockPath(const string& dataDir) { return fs::path(dataDir) / "operators.lock"; }

Stored ensureOperatorId(const string& dataDir, const string& name, string& id) {
    resetChange();
    string freshId = secret::mint().substr(0, 16);
    return changeOperators(dataDir, [&](Json& ops) {
        if (!ops.contains(name) || !ops[name].is_object()) return false;
        id = jsafe::str(ops[name], "id");
        if (id.empty()) ops[name]["id"] = id = freshId;
        return true;
    }, false, false, Durability::Durable);
}

Stored repairOperatorIds(const string& dataDir, vector<OperatorIdChange>& changed) {
    resetChange();
    changed.clear();
    // Retry a concurrent roster change without drawing under the lock or
    // overwriting another writer's work. No attempt writes a partial batch.
    for (int attempt = 0; attempt < 3; ++attempt) {
        Json before;
        if (loadOperators(dataDir, before, true) != Reg::Ok) return Stored::Ok;
        map<string, size_t> counts;
        for (auto& op : before)
            if (op.is_object()) ++counts[jsafe::str(op, "id")];
        set<string> used;
        for (auto& [id, count] : counts) used.insert(id);
        map<string, string> replacements;
        vector<OperatorIdChange> pending;
        for (auto& [name, op] : before.items()) {
            if (!op.is_object()) continue;
            string id = jsafe::str(op, "id");
            // An empty id is given one when first needed (ensureOperatorId).
            if (id.empty() || (id.find_first_not_of('0') != string::npos && counts[id] == 1)) continue;
            string fresh;
            do { fresh = secret::mint().substr(0, 16); }
            while (fresh.find_first_not_of('0') == string::npos || !used.insert(fresh).second);
            replacements[name] = fresh;
            pending.push_back({name, id});
        }
        if (pending.empty()) return Stored::Ok;
        bool retry = false;
        Stored saved = changeOperators(dataDir, [&](Json& ops) {
            if (ops != before) { retry = true; return false; }
            for (auto& [name, id] : replacements) ops[name]["id"] = id;
            return true;
        });
        if (retry) continue;
        if (saved == Stored::Ok) changed = std::move(pending);
        return saved == Stored::NotFound ? Stored::Ok : saved;
    }
    return Stored::Busy;
}

string plainName(const string& s) {
    constexpr size_t kMaxChars = 64;
    string out;
    size_t chars = 0;
    bool gap = false;
    for (size_t i = 0; i < s.size() && chars < kMaxChars;) {
        unsigned char c = (unsigned char)s[i];
        size_t n = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        if (i + n > s.size()) break;
        uint32_t cp = n == 1 ? c : c & (0x7f >> n);
        for (size_t k = 1; k < n; ++k) cp = (cp << 6) | ((unsigned char)s[i + k] & 0x3f);
        // A point only in a number ("2.1"): chats make a link of "a.example".
        bool point = c == '.' && i > 0 && isdigit((unsigned char)s[i - 1]) &&
                     i + 1 < s.size() && isdigit((unsigned char)s[i + 1]);
        // Letters and digits of any script. Symbols and punctuation go: ASCII,
        // Latin-1, U+2000-2BFF and 2E00-2E7F, CJK and full-width forms (their brackets, @
        // and < look like the ASCII ones).
        bool keep = n == 1 ? isalnum(c) || c == '-' || c == '_' || point
                           : cp >= 0xc0 && !(cp >= 0x2000 && cp <= 0x2bff) && !(cp >= 0x3000 && cp <= 0x303f) &&
                             !(cp >= 0x2e00 && cp <= 0x2e7f) && cp != 0xfd3e && cp != 0xfd3f && !(cp >= 0xfe00 && cp <= 0xfe6f) &&
                             !(cp >= 0xff00 && cp <= 0xff0f) && !(cp >= 0xff1a && cp <= 0xff20) &&
                             !(cp >= 0xff3b && cp <= 0xff40) && !(cp >= 0xff5b && cp <= 0xff65) &&
                             !(cp >= 0xffe0 && cp <= 0xffff) && cp < 0xe0000;
        if (keep) {
            if (gap && !out.empty()) { out.push_back(' '); ++chars; }
            out.append(s, i, n);
            ++chars;
        }
        gap = !keep;
        i += n;
    }
    // "_word_" is markup in a chat: a _ stays only inside a word.
    string text;
    for (size_t i = 0; i < out.size();) {
        size_t end = min(out.find(' ', i), out.size());
        size_t a = out.find_first_not_of('_', i), b = out.find_last_not_of('_', end - 1);
        if (a < end) text += (text.empty() ? "" : " ") + out.substr(a, b + 1 - a);
        i = end + 1;
    }
    return text.empty() ? "unnamed" : text;
}

string plainText(const string& s) {
    string out;
    for (size_t i = 0; i < s.size();) {
        unsigned char c = (unsigned char)s[i];
        size_t n = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        if (i + n > s.size()) break;
        uint32_t cp = n == 1 ? c : c & (0x7f >> n);
        for (size_t k = 1; k < n; ++k) cp = (cp << 6) | ((unsigned char)s[i + k] & 0x3f);
        bool drop = cp < 0x20 || (cp >= 0x7f && cp < 0xa0) || cp == 0xad || cp == 0x61c ||
                    (cp >= 0x200b && cp <= 0x200f) || (cp >= 0x2028 && cp <= 0x202e) ||
                    (cp >= 0x2060 && cp <= 0x206f) || cp == 0xfeff || cp >= 0xe0000;
        if (c == '\n' || c == '\r' || c == '\t') out.push_back(' ');
        else if (!drop) out.append(s, i, n);
        i += n;
    }
    return out;
}

string exactText(const string& s) {
    constexpr size_t kMaxBytes = 200;
    string out;
    bool plain = !s.empty();
    size_t i = 0;
    while (i < s.size() && i < kMaxBytes) {
        unsigned char c = (unsigned char)s[i];
        size_t n = c < 0x80 ? 1 : c < 0xc2 ? 0 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : c < 0xf5 ? 4 : 0;
        uint32_t cp = n <= 1 ? c : c & (0x7f >> n);
        for (size_t k = 1; k < n; ++k) {
            if (i + k >= s.size() || ((unsigned char)s[i + k] & 0xc0) != 0x80) { n = 0; break; }
            cp = (cp << 6) | ((unsigned char)s[i + k] & 0x3f);
        }
        if ((n == 3 && cp < 0x800) || (n == 4 && (cp < 0x10000 || cp > 0x10ffff))) n = 0;   // overlong
        if (!(n == 1 && (isalnum(c) || (c && strchr("_-./:", c))))) plain = false;
        // Nothing to see, or it changes how the rest is seen: controls, spaces
        // other than ' ', fillers, joiners, direction marks, variation selectors,
        // private use, tags, format controls of scripts and music, noncharacters.
        bool hidden = cp < 0x20 || (cp >= 0x7f && cp <= 0xa0) || cp == 0xad || cp == 0x34f || cp == 0x61c ||
                      cp == 0x115f || cp == 0x1160 || cp == 0x1680 || cp == 0x17b4 || cp == 0x17b5 ||
                      (cp >= 0x180b && cp <= 0x180f) || (cp >= 0x2000 && cp <= 0x200f) ||
                      (cp >= 0x2028 && cp <= 0x202f) || (cp >= 0x205f && cp <= 0x206f) || cp == 0x2800 ||
                      cp == 0x3000 || cp == 0x3164 || (cp >= 0xd800 && cp <= 0xf8ff) ||
                      (cp >= 0xfe00 && cp <= 0xfe0f) || cp == 0xfeff || cp == 0xffa0 ||
                      (cp >= 0xfff0 && cp <= 0xfffb) || (cp >= 0xfdd0 && cp <= 0xfdef) ||
                      (cp & 0xfffe) == 0xfffe || (cp >= 0x13430 && cp <= 0x13440) ||
                      (cp >= 0x1bca0 && cp <= 0x1bca3) || (cp >= 0x1d173 && cp <= 0x1d17a) || cp >= 0xe0000;
        char esc[16] = "";
        if (n == 0) snprintf(esc, sizeof(esc), "\\x%02x", c);
        else if (c == '\n') snprintf(esc, sizeof(esc), "\\n");
        else if (c == '\r') snprintf(esc, sizeof(esc), "\\r");
        else if (c == '\t') snprintf(esc, sizeof(esc), "\\t");
        else if (c == '"' || c == '\\') snprintf(esc, sizeof(esc), "\\%c", c);
        else if (hidden) snprintf(esc, sizeof(esc), cp > 0xffff ? "\\U%08x" : "\\u%04x", (unsigned)cp);
        if (*esc) out += esc;
        else out.append(s, i, n);
        i += max<size_t>(n, 1);
    }
    if (!plain) out = '"' + out + '"';
    if (i >= s.size()) return out;
    // Two long names that start the same are told apart by the hash of the whole.
    return out + "... (" + to_string(s.size()) + " bytes, sha256 " + sha::sha256Hex(s).substr(0, 16) + ")";
}

string displayName(const string& name, const string& via) {
    return via.empty() ? name : name + " (" + plainName(via) + ")";
}

int roleRank(const string& role) {
    if (role == "admin") return 3;
    if (role == "operator") return 2;
    if (role == "viewer") return 1;
    return 0;
}

bool inScope(const Operator& op, const string& appId, const string& group) {
    if (op.scopeInvalid) return false;
    if (op.scope.empty()) return true;  // unscoped operator sees everything
    for (const auto& s : op.scope) {
        if (isGlobalScopeWord(s)) return true;  // "all"/"*" stored on an old token
        if (!group.empty() && s == group) return true;
        if (s == "app:" + appId) return true;
    }
    return false;
}

namespace {
bool pruneSessions(Json& sessions, int64_t now) {
    bool changed = false;
    for (auto it = sessions.begin(); it != sessions.end();) {
        int64_t exp = 0;
        auto expiry = readExpiry(*it, exp);
        if (expiry == Expiry::Invalid || (expiry == Expiry::Value && now >= exp)) {
            it = sessions.erase(it);
            changed = true;
        } else ++it;
    }
    return changed;
}

// The caller holds the sessions lock and has checked the operator.
string storeSession(const string& dataDir, Json& sessions, const string& name,
                    const string& tok, const OidcSession* oidc, Stored* how) {
    int64_t now = (int64_t)time(nullptr);
    bool pruned = pruneSessions(sessions, now);
    string hash = sha::sha256Hex(tok);
    // A caller-supplied token that replaces a live session also ends one.
    Durability durability = pruned || sessions.contains(hash) ? Durability::Durable : Durability::NotDurable;
    auto& entry = sessions[hash];
    entry = {{"name", name}, {"created", getTimestampString("%Y-%m-%dT%H:%M:%S")},
             {"expires", now + kSessionTtlSec}};
    if (oidc) {
        entry["via"] = "oidc";
        entry["iss"] = oidc->iss;
        entry["sub"] = oidc->sub;
        if (oidc->authTime) entry["authTime"] = *oidc->authTime;
    }
    bool saved = saveForChange(dataDir, sessionsPath(dataDir), sessions, durability);
    if (how) *how = saved ? Stored::Ok : Stored::Failed;
    return saved ? tok : "";
}

} // namespace

string mintOperator(const string& dataDir, const string& name,
                    const string& role, const vector<string>& scope, Stored* how,
                    const string& requester, string* session, bool* denied) {
    resetChange();
    if (session) session->clear();
    if (denied) *denied = false;
    if (how) *how = Stored::NotFound;
    if (!validRole(role)) return "";
    string tok = mintToken("op-");
    string sessionTok = session ? mintToken("os-") : "";
    bool signedIn = false;
    string id = secret::mint().substr(0, 16);
    bool failed = false;
    Stored r = changeOperators(dataDir, [&](Json& ops) {
        Json sessions;
        bool open = ops.empty() && g_openAllowed;
        if (denied && !open) {
            if (loadForChange(sessionsPath(dataDir), sessions) == Reg::Bad) { failed = true; return false; }
            bool admin = false;
            for (auto& [who, entry] : ops.items()) {
                if (jsafe::str(entry, "role") == "admin" && holdsCredential(ops, sessions, who, requester)) {
                    admin = true;
                    break;
                }
            }
            if (!admin) { *denied = true; return false; }
        }
        // Open mode only: a server that requires a login has no anonymous creator.
        bool keepSession = session && open;
        if (session && !keepSession && requester.rfind("os-", 0) == 0) {
            if (loadForChange(sessionsPath(dataDir), sessions) == Reg::Bad) { failed = true; return false; }
            keepSession = holdsCredential(ops, sessions, name, requester);
        }
        if (!endCredentialsLocked(dataDir, name, false, nullptr, keepSession ? &sessions : nullptr)) {
            failed = true; return false;
        }
        if (keepSession) {
            if (storeSession(dataDir, sessions, name, sessionTok, nullptr, nullptr).empty()) {
                failed = true; return false;
            }
            signedIn = true;
        }
        Json entry = {{"id", id},
                      {"role", role},
                      {"hash", sha::sha256Hex(tok)},
                      {"created", getTimestampString("%Y-%m-%d")}};
        if (!scope.empty()) entry["scope"] = scope;
        // Preserve an existing scope when replacing without an explicit new one.
        else if (ops.contains(name) && ops[name].is_object() && ops[name].contains("scope"))
            entry["scope"] = ops[name]["scope"];
        ops[name] = entry;
        return true;
    }, true, true, Durability::Durable);
    if (failed) r = Stored::Failed;
    if (r == Stored::Ok && signedIn) *session = sessionTok;
    if (how) *how = r;
    return r == Stored::Ok ? tok : "";
}

Stored revokeOperator(const string& dataDir, const string& name) {
    resetChange();
    return changeOperators(dataDir, [&](Json& ops) {
        if (!ops.contains(name)) return false;
        endCredentialsLocked(dataDir, name, true);
        ops.erase(name);
        return true;
    }, false, true);
}

// Re-mint an existing operator's token, keeping its role + scope unchanged (so a
// recovery can't accidentally change the role). Empty if the operator is unknown.
string renewOperator(const string& dataDir, const string& name, Stored* how) {
    resetChange();
    string tok = mintToken("op-");
    Stored r = changeOperators(dataDir, [&](Json& ops) {
        if (!ops.contains(name) || !ops[name].is_object()) return false;
        // The same person with a new token: the id stays, and with it the AI
        // clients they connected.
        ops[name]["hash"] = sha::sha256Hex(tok);
        ops[name]["created"] = getTimestampString("%Y-%m-%d");
        return true;
    }, false, false, Durability::Durable);
    if (how) *how = r;
    return r == Stored::Ok ? tok : "";
}

Stored setOperatorScope(const string& dataDir, const string& name,
                        const vector<string>& scope) {
    resetChange();
    return changeOperators(dataDir, [&](Json& ops) {
        if (!ops.contains(name) || !ops[name].is_object()) return false;
        if (scope.empty()) ops[name].erase("scope");
        else ops[name]["scope"] = scope;
        return true;
    });
}

Stored bindOperatorOidc(const string& dataDir, const string& name,
                        const string& iss, const string& sub, bool replace) {
    return bindOperatorOidcImpl(dataDir, name, iss, sub, replace);
}

Stored unbindOperatorOidc(const string& dataDir, const string& name, bool* tokenWorks) {
    return unbindOperatorOidcImpl(dataDir, name, nullptr, nullptr, tokenWorks);
}

Json listOperators(const string& dataDir, bool* unreadable) {
    if (unreadable) *unreadable = false;
    Json ops;
    if (loadOperators(dataDir, ops) == Reg::Bad) {
        if (unreadable) *unreadable = true;
        return Json::array();
    }
    Json out = Json::array();
    for (auto& [name, e] : ops.items()) {
        auto op = operatorFrom(dataDir, name, e);
        out.push_back({{"name", name},
                       {"role", jsafe::str(e, "role", "viewer")},
                       {"created", jsafe::str(e, "created")},
                       {"scope", op.scope}});
        if (op.scopeInvalid) out.back()["scopeInvalid"] = true;
        if (e.contains("oidc") && e["oidc"].is_object() &&
            !jsafe::str(e["oidc"], "iss").empty() && !jsafe::str(e["oidc"], "sub").empty())
            out.back()["oidc"] = {{"iss", e["oidc"]["iss"]}, {"sub", e["oidc"]["sub"]}};
    }
    return out;
}

// --- app groups ---

Json loadGroups(const string& dataDir) {
    // {app-id: group} view assembled from the merged roster.
    auto view = appsView(dataDir);
    const Json& apps = *view;
    Json out = Json::object();
    for (auto& [id, e] : apps.items()) {
        string g = jsafe::str(e, "group");
        if (!g.empty()) out[id] = g;
    }
    return out;
}

string groupOf(const string& dataDir, const string& appId, bool* unreadable) {
    if (unreadable) *unreadable = false;
    bool bad = false;
    auto view = unreadable ? appsAccessView(dataDir, &bad) : appsView(dataDir);
    auto it = view->find(appId);
    if (it != view->end() && it->is_object()) return jsafe::str(*it, "group");
    if (unreadable) *unreadable = bad;
    return "";
}

bool groupsUsable(const string& dataDir) {
    bool expired = false;
    appsView(dataDir, nullptr, &expired);
    return !expired;
}

bool setGroup(const string& dataDir, const string& appId, const string& group) {
    RegistryLock lock(appsGate, fs::path(dataDir) / "apps.lock");
    if (lock.state() != Stored::Ok) { logError("anchorbolt") << lock.problem(); return false; }
    bool bad = false;
    Json apps = loadApps(dataDir, &bad);
    if (bad) return false;
    if (group.empty()) {
        if (apps.contains(appId) && apps[appId].is_object()) apps[appId].erase("group");
        pruneAppEntry(apps, appId);
    } else {
        if (!apps[appId].is_object()) apps[appId] = Json::object();
        apps[appId]["group"] = group;
    }
    return saveApps(dataDir, apps);
}

// --- hidden flag (wall visibility; admin-set, so it lives in config) ---

bool setHidden(const string& dataDir, const string& appId, bool hidden) {
    RegistryLock lock(appsGate, fs::path(dataDir) / "apps.lock");
    if (lock.state() != Stored::Ok) { logError("anchorbolt") << lock.problem(); return false; }
    bool bad = false;
    Json apps = loadApps(dataDir, &bad);
    if (bad) return false;
    if (hidden) {
        if (!apps[appId].is_object()) apps[appId] = Json::object();
        apps[appId]["hidden"] = true;
    } else {
        if (apps.contains(appId) && apps[appId].is_object()) apps[appId].erase("hidden");
        pruneAppEntry(apps, appId);
    }
    return saveApps(dataDir, apps);
}

Json hiddenApps(const string& dataDir) {
    auto view = appsView(dataDir);
    const Json& apps = *view;
    Json out = Json::array();
    for (auto& [id, e] : apps.items())
        if (e.is_object() && jsafe::boolean(e, "hidden")) out.push_back(id);
    return out;
}

// --- description ---

bool setDescription(const string& dataDir, const string& appId, const string& text) {
    RegistryLock lock(appsGate, fs::path(dataDir) / "apps.lock");
    if (lock.state() != Stored::Ok) { logError("anchorbolt") << lock.problem(); return false; }
    bool bad = false;
    Json apps = loadApps(dataDir, &bad);
    if (bad) return false;
    if (text.empty()) {
        if (apps.contains(appId) && apps[appId].is_object()) apps[appId].erase("description");
        pruneAppEntry(apps, appId);
    } else {
        if (!apps[appId].is_object()) apps[appId] = Json::object();
        apps[appId]["description"] = text;
    }
    return saveApps(dataDir, apps);
}

Json descriptions(const string& dataDir) {
    auto view = appsView(dataDir);
    Json out = Json::object();
    for (auto& [id, e] : view->items()) {
        string text = jsafe::str(e, "description");
        if (!text.empty()) out[id] = text;
    }
    return out;
}

// --- scheduled hours ---

bool setScheduledHours(const string& dataDir, const string& appId, const Json& hours) {
    RegistryLock lock(appsGate, fs::path(dataDir) / "apps.lock");
    if (lock.state() != Stored::Ok) { logError("anchorbolt") << lock.problem(); return false; }
    bool bad = false;
    Json apps = loadApps(dataDir, &bad);
    if (bad) return false;
    if (hours.is_null()) {
        if (apps.contains(appId) && apps[appId].is_object()) apps[appId].erase("scheduledHours");
        pruneAppEntry(apps, appId);
    } else {
        if (!apps[appId].is_object()) apps[appId] = Json::object();
        apps[appId]["scheduledHours"] = hours;
    }
    return saveApps(dataDir, apps);
}

Json scheduledHours(const string& dataDir) {
    auto view = appsView(dataDir);
    Json out = Json::object();
    for (auto& [id, e] : view->items()) {
        if (!e.is_object()) continue;
        auto it = e.find("scheduledHours");
        if (it != e.end() && it->is_object()) out[id] = jsafe::object(e, "scheduledHours");
    }
    return out;
}

// --- sessions ---

namespace {
template <class F>
string checkedSession(const string& dataDir, const OidcSession* oidc, Operator* who,
                      Stored* how, F select) {
    resetChange();
    RegistryLocks locks(dataDir, true, true, false);
    if (how) *how = locks.state();
    if (locks.state() != Stored::Ok) return "";
    if (how) *how = Stored::Failed;
    Json ops, sessions;
    if (loadOperators(dataDir, ops, true) == Reg::Bad ||
        loadForChange(sessionsPath(dataDir), sessions) == Reg::Bad) return "";
    auto op = select(ops, sessions);
    if (!op) { if (how) *how = Stored::NotFound; return ""; }
    string tok = storeSession(dataDir, sessions, op->name, mintToken("os-"), oidc, how);
    if (!tok.empty() && who) *who = *op;
    return tok;
}
} // namespace

string mintSession(const string& dataDir, const string& name, const OidcSession* oidc, Stored* how) {
    return checkedSession(dataDir, oidc, nullptr, how, [&](const Json& ops, const Json&) -> optional<Operator> {
        auto it = ops.find(name);
        if (it == ops.end() || !it->is_object() ||
            (oidc && !hasOidcPair(*it, oidc->iss, oidc->sub))) return nullopt;
        return operatorFrom(dataDir, name, *it);
    });
}

string sessionForCredential(const string& dataDir, const string& credential, Operator* who, Stored* how) {
    return checkedSession(dataDir, nullptr, who, how, [&](const Json& ops, const Json& sessions) -> optional<Operator> {
        if (credential.rfind("op-", 0) != 0) return nullopt;
        for (auto& [name, entry] : ops.items())
            if (holdsCredential(ops, sessions, name, credential)) return operatorFrom(dataDir, name, entry);
        return nullopt;
    });
}

string mintOidcSession(const string& dataDir, const OidcSession& oidc, Operator* who, Stored* how) {
    return checkedSession(dataDir, &oidc, who, how, [&](const Json& ops, const Json&) -> optional<Operator> {
        if (oidc.iss.empty() || oidc.sub.empty()) return nullopt;
        optional<Operator> found;
        for (auto& [name, entry] : ops.items()) {
            if (!hasOidcPair(entry, oidc.iss, oidc.sub)) continue;
            if (found) return nullopt;
            found = operatorFrom(dataDir, name, entry);
        }
        return found;
    });
}

bool revokeSession(const string& dataDir, const string& tok, NoChange noChange, Stored* how) {
    resetChange();
    if (how) *how = Stored::NotFound;
    if (tok.empty()) return false;
    RegistryLocks locks(dataDir, false, true, false);
    if (how) *how = locks.state();
    if (locks.state() != Stored::Ok) return false;
    if (how) *how = Stored::Failed;
    Json sessions;
    if (loadForChange(sessionsPath(dataDir), sessions) == Reg::Bad) return false;
    if (!sessions.erase(sha::sha256Hex(tok))) {
        if (!syncRegistryDirectory(sessionsPath(dataDir), noChange)) return false;
        if (how) *how = Stored::NotFound;
        return false;
    }
    if (!saveForChange(dataDir, sessionsPath(dataDir), sessions, Durability::DurableEnd)) return false;
    if (how) *how = Stored::Ok;
    return true;
}

int revokeSessionsOf(const string& dataDir, const string& name) {
    resetChange();
    RegistryLocks locks(dataDir, false, true, false);
    if (locks.state() != Stored::Ok) return -1;
    Json sessions;
    if (loadForChange(sessionsPath(dataDir), sessions) == Reg::Bad) return -1;
    int count = revokeSessionsLocked(sessions, name);
    if (!(count ? saveForChange(dataDir, sessionsPath(dataDir), sessions, Durability::DurableEnd)
                : syncRegistryDirectory(sessionsPath(dataDir)))) return -1;
    return count;
}

// --- 6-digit codes ---

// Drop expired entries in-place; returns whether anything changed.
static bool pruneCodes(Json& codes, int64_t now) {
    bool changed = false;
    for (auto it = codes.begin(); it != codes.end();) {
        if (!it->is_object() || jsafe::i64(*it, "expires") < now) {
            it = codes.erase(it);
            changed = true;
        } else ++it;
    }
    return changed;
}

namespace {
enum class CodeFor { Pair, Own, Admin, Unchecked };

string mintCode(const string& dataDir, CodeFor mode, const string& subject,
                int ttlSec, const string& credential, Stored* how, bool* denied = nullptr) {
    resetChange();
    if (denied) *denied = false;
    bool login = mode != CodeFor::Pair;
    if ((mode == CodeFor::Own || mode == CodeFor::Admin) && credential.empty()) {
        if (denied) *denied = mode == CodeFor::Admin;
        if (how) *how = Stored::NotFound;
        return "";
    }
    RegistryLocks locks(dataDir, login, login, true);
    if (how) *how = locks.state();
    if (locks.state() != Stored::Ok) return "";
    if (how) *how = Stored::Failed;
    Json ops, sessions, codes;
    if (login) {
        if (loadOperators(dataDir, ops, true) == Reg::Bad ||
            loadForChange(sessionsPath(dataDir), sessions) == Reg::Bad) return "";
        if (mode == CodeFor::Admin) {
            bool admin = false;
            for (auto& [name, entry] : ops.items()) {
                if (jsafe::str(entry, "role") == "admin" && holdsCredential(ops, sessions, name, credential)) {
                    admin = true;
                    break;
                }
            }
            if (!admin) {
                if (denied) *denied = true;
                if (how) *how = Stored::NotFound;
                return "";
            }
        }
        if (!ops.contains(subject) || !ops[subject].is_object() ||
            (mode == CodeFor::Own && !holdsCredential(ops, sessions, subject, credential))) {
            if (how) *how = Stored::NotFound;
            return "";
        }
    }
    if (loadForChange(codesPath(dataDir), codes) == Reg::Bad) return "";
    int64_t now = (int64_t)time(nullptr);
    bool pruned = pruneCodes(codes, now);
    string code;
    do {
        char buf[8];
        snprintf(buf, sizeof(buf), "%06u", (unsigned)osrandom::uniform(1000000));
        code = buf;
    } while (codes.contains(code));
    codes[code] = {{"kind", login ? "login" : "pair"}, {"subject", subject}, {"expires", now + ttlSec}};
    if (!saveForChange(dataDir, codesPath(dataDir), codes,
                       pruned ? Durability::Durable : Durability::NotDurable)) return "";
    if (how) *how = Stored::Ok;
    return code;
}

} // namespace

string mintPairCode(const string& dataDir, const string& appId, int ttlSec, Stored* how) {
    return mintCode(dataDir, CodeFor::Pair, appId, ttlSec, "", how);
}

string mintOwnLoginCode(const string& dataDir, const string& name, int ttlSec,
                        const string& credential, Stored* how) {
    return mintCode(dataDir, CodeFor::Own, name, ttlSec, credential, how);
}

string mintLoginCodeAsAdmin(const string& dataDir, const string& name, int ttlSec,
                            const string& adminCredential, Stored* how, bool* denied) {
    return mintCode(dataDir, CodeFor::Admin, name, ttlSec, adminCredential, how, denied);
}

string mintLoginCodeUnchecked(const string& dataDir, const string& name, int ttlSec, Stored* how) {
    return mintCode(dataDir, CodeFor::Unchecked, name, ttlSec, "", how);
}

static optional<pair<string, string>> consumeCode(Json& codes, const string& code, bool& changed) {
    int64_t now = (int64_t)time(nullptr);
    changed = pruneCodes(codes, now);
    optional<pair<string, string>> result;
    auto it = codes.find(code);
    if (it != codes.end()) {
        // Single-use: consume regardless of kind.
        result = make_pair(jsafe::str(*it, "kind"), jsafe::str(*it, "subject"));
        codes.erase(it);
        changed = true;
    }
    return result;
}

optional<pair<string, string>> redeemCode(const string& dataDir, const string& code, Stored* how) {
    resetChange();
    RegistryLocks locks(dataDir, false, false, true);
    if (how) *how = locks.state();
    if (locks.state() != Stored::Ok) return nullopt;
    if (how) *how = Stored::Failed;
    Json codes;
    if (loadForChange(codesPath(dataDir), codes) == Reg::Bad) return nullopt;
    bool changed;
    auto result = consumeCode(codes, code, changed);
    if (changed && !saveForChange(dataDir, codesPath(dataDir), codes)) return nullopt;
    if (how) *how = result ? Stored::Ok : Stored::NotFound;
    return result;
}

bool codeMayBeLive(const string& dataDir, const string& code) {
    Json codes;
    Reg read = loadRegistryEx(codesPath(dataDir), codes);
    if (read == Reg::Bad) return true;
#ifdef _WIN32
    if (read == Reg::Missing) return true;
#endif
    auto it = codes.find(code);
    return it != codes.end() && it->is_object() && jsafe::i64(*it, "expires") >= (int64_t)time(nullptr);
}

string loginWithCode(const string& dataDir, const string& code, const string& sessionToken,
                     string& name, Stored* how) {
    resetChange();
    name.clear();
    RegistryLocks locks(dataDir, true, true, true);
    if (how) *how = locks.state();
    if (locks.state() != Stored::Ok) return "";
    if (how) *how = Stored::Failed;
    Json ops, sessions, codes;
    if (loadOperators(dataDir, ops, true) == Reg::Bad ||
        loadForChange(sessionsPath(dataDir), sessions) == Reg::Bad ||
        loadForChange(codesPath(dataDir), codes) == Reg::Bad) return "";
    bool changed;
    auto result = consumeCode(codes, code, changed);
    // A code must be gone before its session can be saved.
    if (changed && !saveForChange(dataDir, codesPath(dataDir), codes)) return "";
    if (!result || result->first != "login" || !ops.contains(result->second) ||
        !ops[result->second].is_object()) {
        if (how) *how = Stored::NotFound;
        return "";
    }
    string tok = storeSession(dataDir, sessions, result->second, sessionToken, nullptr, how);
    if (!tok.empty()) name = result->second;
    return tok;
}

int revokeLoginCodesOf(const string& dataDir, const string& name) {
    resetChange();
    RegistryLocks locks(dataDir, false, false, true);
    if (locks.state() != Stored::Ok) return -1;
    Json codes;
    if (loadForChange(codesPath(dataDir), codes) == Reg::Bad) return -1;
    bool changed = pruneCodes(codes, (int64_t)time(nullptr));
    int count = revokeLoginCodesLocked(codes, name);
    if (!(changed || count ? saveForChange(dataDir, codesPath(dataDir), codes, Durability::DurableEnd)
                          : syncRegistryDirectory(codesPath(dataDir)))) return -1;
    return count;
}

} // namespace token

namespace {

// The CLI's error for a change of operators.json that was not saved.
int operatorsNotSaved(const string& dataDir, Stored how) {
    if (how == Stored::Busy)
        cerr << "anchorbolt-server token: "
             << (g_lockNotHad.empty() ? token::operatorsLockPath(dataDir) : g_lockNotHad).string()
             << " is held by another command - nothing was changed, try again" << endl;
    else {
        string problem = token::lastRegistryProblem();
        cerr << "anchorbolt-server token: "
             << (problem.empty() ? "cannot write operator registry" : problem) << " - ";
        if (token::lastRegistrySyncFailed()) { cerr << "retry to confirm the change" << endl; }
        else if (g_sessionsEnded || g_codesEnded)
            cerr << "the operator registry was not changed, but " << g_sessionsEnded
                 << " session" << (g_sessionsEnded == 1 ? "" : "s") << " and " << g_codesEnded
                 << " login code" << (g_codesEnded == 1 ? "" : "s") << " of '"
                 << token::exactText(g_endedName) << "' had already been ended" << endl;
        else cerr << "nothing was changed" << endl;
        if (g_problemPath == sessionsPath(dataDir) || g_problemPath == codesPath(dataDir))
            cerr << "  (" << g_problemPath.string() << " holds only "
                 << (g_problemPath == sessionsPath(dataDir) ? "dashboard sessions" : "login codes")
                 << "; removing it " << (g_problemPath == sessionsPath(dataDir) ? "signs people out" : "cancels codes")
                 << ", nothing else)" << endl;
    }
    return 1;
}

} // namespace

int cmdToken(const vector<string>& args) {
    for (auto& a : args) if (a == "-h" || a == "--help") return usage(true);
    string dataDir;
    string role;
    string scopeArg;
    string issuer;
    string subject;
    bool replace = false;
    vector<string> rest;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--data" && i + 1 < args.size()) dataDir = args[++i];
        else if (args[i] == "--role" && i + 1 < args.size()) role = args[++i];
        else if (args[i] == "--scope" && i + 1 < args.size()) scopeArg = args[++i];
        else if (args[i] == "--issuer" && i + 1 < args.size()) issuer = args[++i];
        else if (args[i] == "--subject" && i + 1 < args.size()) subject = args[++i];
        else if (args[i] == "--replace") replace = true;
        else rest.push_back(args[i]);
    }
    if (rest.empty()) return usage();
    // One resolver for every CLI verb (see DataDir.h): --data >
    // ./anchorbolt-data > the running serve's runtime pointer. Minting verbs
    // may create an explicitly passed dir; without any resolution we stop
    // rather than silently minting into a fresh registry in the wrong cwd.
    {
        string err;
        dataDir = datadir::resolveDataDir(dataDir, &err);
        if (dataDir.empty()) { cerr << err << endl; return 1; }
    }

    string problem = token::dataDirProblem(dataDir);
    if (!problem.empty()) {
        cerr << "anchorbolt-server token: " << problem << endl;
        return 1;
    }

    if (Stored how = oauth::repairIdentifiers(dataDir).status; how != Stored::Ok) {
        cerr << "anchorbolt-server token: cannot save identifier repairs"
             << (how == Stored::Busy ? " (a registry lock is held by another command)" : "")
             << " - command stopped, try again" << endl;
        return 1;
    }

    // token renew <operator-name> — re-mint keeping role + scope.
    if (rest[0] == "renew") {
        if (rest.size() < 2) {
            cerr << "usage: anchorbolt-server token renew <operator-name>" << endl;
            return 1;
        }
        Stored how = Stored::Ok;
        string tok = token::renewOperator(dataDir, rest[1], &how);
        if (!tok.empty() && token::lastRegistrySyncFailed()) cerr << "warning: " << token::newTokenWarning << endl;
        if (how == Stored::Busy || how == Stored::Failed) return operatorsNotSaved(dataDir, how);
        if (tok.empty()) {
            cerr << "no operator named '" << rest[1] << "'. Create one with:\n"
                 << "  anchorbolt-server token operator new " << rest[1]
                 << " --role viewer|operator|admin" << endl;
            return 1;
        }
        cout << "renewed operator '" << rest[1] << "' (role + scope unchanged):\n\n  "
             << tok << "\n\nshown once - paste it into the dashboard login." << endl;
        // The one who runs this after a leak must not think it ended those too.
        size_t clients = oauth::grantsOf(dataDir, rest[1]);
        if (clients > 0)
            cout << "\n" << clients << " AI client" << (clients == 1 ? "" : "s") << " that '" << rest[1]
                 << "' connected over OAuth stay" << (clients == 1 ? "s" : "") << " connected\n"
                    "(see: anchorbolt-server token oauth list). If the old token leaked, end them\n"
                    "too, giving the same --role and --scope again: anchorbolt-server token operator new "
                 << rest[1] << endl;
        return 0;
    }

    // token oauth list | revoke <id> — AI clients connected from a browser.
    if (rest[0] == "oauth")
        return oauth::cmdOauth(dataDir, vector<string>(rest.begin() + 1, rest.end()));

    // token list — both classes in one view.
    if (rest[0] == "list") {
        bool appsUnreadable = false, unreadable = false;
        Json agents = token::listAgents(dataDir, &appsUnreadable);
        Json ops = token::listOperators(dataDir, &unreadable);
        Json clients;
        bool clientsRead = oauth::listGrants(dataDir, clients);
        if (appsUnreadable || unreadable || !clientsRead) {
            if (appsUnreadable) cerr << "the app registry cannot be read" << endl;
            if (unreadable) cerr << "the operator registry cannot be read" << endl;
            if (!clientsRead) cerr << "the registry of AI clients cannot be read" << endl;
            return 1;
        }
        if (agents.empty() && ops.empty()) {
            cout << "no tokens registered (venues cannot connect without one; the\n"
                    "dashboard answers nobody until an operator is created, unless serve\n"
                    "runs with --open)" << endl;
            return 0;
        }
        if (!agents.empty()) {
            cout << "agents (publish-only):" << endl;
            for (auto& a : agents) {
                cout << "  " << jsafe::str(a, "id", "?")
                     << "  sha256:" << jsafe::str(a, "hashPrefix", "") << "..." << endl;
            }
        } else {
            cout << "agents: none (a venue needs an agent token to connect)" << endl;
        }
        if (!ops.empty()) {
            cout << "operators (dashboard login):" << endl;
            for (auto& e : ops) {
                cout << "  " << jsafe::str(e, "name", "?") << "  " << jsafe::str(e, "role", "?");
                auto sc = jsafe::array(e, "scope");
                if (jsafe::boolean(e, "scopeInvalid")) {
                    cout << "  scope=invalid - no apps";
                } else if (!sc.empty()) {
                    cout << "  scope=";
                    for (size_t i = 0; i < sc.size(); ++i)
                        cout << (i ? "," : "") << sc[i].get<string>();
                } else {
                    cout << "  scope=all";
                }
                cout << "  since " << jsafe::str(e, "created", "?");
                if (e.contains("oidc"))
                    cout << "  oidc=" << token::exactText(jsafe::str(e["oidc"], "iss"))
                         << " " << token::exactText(jsafe::str(e["oidc"], "sub"));
                cout << endl;
            }
        } else {
            cout << "operators: none (serve lets nobody into the dashboard until one is created, unless it runs with --open)" << endl;
        }
        if (!clients.empty())
            cout << "AI clients (OAuth): " << clients.size()
                 << " connected - see: anchorbolt-server token oauth list" << endl;
        return 0;
    }

    if (rest.size() < 3) return usage();
    const string& type = rest[0];
    const string& verb = rest[1];
    const string& id = rest[2];

    if (type == "agent") {
        if (verb == "new") {
            // The same rule as pairing and ingest; revoke stays open so an
            // id minted before this check can still be removed.
            if (!proto::validId(id)) {
                cerr << "anchorbolt-server token agent new: invalid app id '" << id
                     << "' (use 1-64 of A-Z a-z 0-9 . _ -, not . or ..)" << endl;
                return 1;
            }
            Json before = token::listAgents(dataDir);
            bool replacing = false;
            for (auto& a : before) if (jsafe::str(a, "id", "") == id) replacing = true;
            string tok = token::mintAgent(dataDir, id);
            if (!tok.empty() && token::lastRegistrySyncFailed()) cerr << "warning: " << token::newTokenWarning << endl;
            if (tok.empty()) {
                cerr << "anchorbolt-server token: cannot lock or write app roster" << endl;
                return 1;
            }
            cout << (replacing ? "replaced agent token for '" : "new agent token for '")
                 << id << "':\n\n  " << tok << "\n\n"
                 << "shown once - only its hash is stored. On the venue machine:\n"
                 << "  anchorbolt start <app> --server <url> --token " << tok << "\n"
                 << "  anchorbolt start <app> --server <url> --token-file <path>   (a file with the token)\n"
                 << "the id ('" << id << "') is derived from the token - no --id needed." << endl;
            return 0;
        }
        if (verb == "revoke") {
            Stored how;
            if (!token::revokeAgent(dataDir, id, &how)) {
                if (how == Stored::NotFound) cerr << "no agent token registered for '" << id << "'" << endl;
                else cerr << "anchorbolt-server token: " << token::lastRegistryProblem() << endl;
                return 1;
            }
            bool unreadable = false;
            Json remaining = token::listAgents(dataDir, &unreadable);
            cout << "revoked agent '" << id << "'"
                 << (!unreadable && remaining.empty()
                        ? " - no agent tokens left, venues need a new one to connect" : "")
                 << endl;
            return 0;
        }
        return usage();
    }

    if (type == "operator") {
        if (verb == "bind-oidc") {
            string problem;
            int ended = 0;
            bool replaced = false;
            size_t clients = oauth::grantsOf(dataDir, id);
            Stored how = bindOperatorOidcImpl(dataDir, id, issuer, subject, replace, &problem, &ended, &replaced);
            if (!problem.empty()) {
                cerr << "anchorbolt-server token operator bind-oidc: " << problem << endl;
                return 1;
            }
            if (how == Stored::Busy || how == Stored::Failed) return operatorsNotSaved(dataDir, how);
            if (how != Stored::Ok) {
                cerr << "no operator named '" << token::exactText(id) << "'" << endl;
                return 1;
            }
            cout << "bound '" << token::exactText(id) << "' to " << token::exactText(issuer)
                 << " " << token::exactText(subject) << " (" << ended << " sessions ended";
            if (replaced && clients)
                cout << ", " << clients << " AI client" << (clients == 1 ? "" : "s") << " disconnected";
            cout << ")" << endl;
            return 0;
        }
        if (verb == "unbind-oidc") {
            bool had = false, tokenWorks = false;
            int ended = 0;
            size_t clients = oauth::grantsOf(dataDir, id);
            Stored how = unbindOperatorOidcImpl(dataDir, id, &had, &ended, &tokenWorks);
            if (how == Stored::Busy || how == Stored::Failed) return operatorsNotSaved(dataDir, how);
            if (how != Stored::Ok) {
                cerr << "no operator named '" << token::exactText(id) << "'" << endl;
                return 1;
            }
            if (had) {
                cout << "unbound '" << token::exactText(id) << "' (" << ended << " sessions ended";
                if (clients) cout << ", " << clients << " AI client" << (clients == 1 ? "" : "s") << " disconnected";
                cout << ")" << endl;
            }
            else cout << "('" << token::exactText(id) << "' had no binding)" << endl;
            if (tokenWorks)
                cout << "operator token of '" << token::exactText(id)
                     << "' still works; 'anchorbolt-server token renew " << token::exactText(id)
                     << "' replaces it, 'anchorbolt-server token operator revoke " << token::exactText(id)
                     << "' removes the operator" << endl;
            return 0;
        }
        if (verb == "new") {
            if (!validRole(role)) {
                cerr << "anchorbolt-server token operator new: --role viewer|operator|admin is required" << endl;
                return 1;
            }
            vector<string> scope = parseScopeArg(scopeArg);
            bool unreadable = false;
            Json before = token::listOperators(dataDir, &unreadable);
            if (unreadable) { cerr << "the operator registry cannot be read" << endl; return 1; }
            bool replacing = false;
            for (auto& e : before) if (jsafe::str(e, "name", "") == id) replacing = true;
            // Asked before: replacing them takes these away.
            size_t clients = oauth::grantsOf(dataDir, id);
            Stored how = Stored::Ok;
            string tok = token::mintOperator(dataDir, id, role, scope, &how);
            if (!tok.empty() && token::lastRegistrySyncFailed()) cerr << "warning: " << token::newTokenWarning << endl;
            if (tok.empty()) return operatorsNotSaved(dataDir, how);
            cout << (replacing ? "replaced operator '" : "new operator '")
                 << id << "' (" << role;
            if (!scope.empty()) {
                cout << ", scope ";
                for (size_t i = 0; i < scope.size(); ++i) cout << (i ? "," : "") << scope[i];
            }
            cout << "):\n\n  " << tok << "\n\n"
                 << "shown once - only its hash is stored. Paste it into the dashboard\n"
                 << "sign-in box. No server restart is needed. With an operator registered,\n"
                 << "a sign-in is required even when serve runs with --open." << endl;
            if (clients > 0)
                cout << "\nThis also disconnected " << clients << " AI client" << (clients == 1 ? "" : "s")
                     << " that '" << id << "' had connected\nover OAuth. (To replace only the token, use: "
                        "anchorbolt-server token renew " << id << ")" << endl;
            return 0;
        }
        if (verb == "revoke") {
            Stored how = token::revokeOperator(dataDir, id);
            if (how == Stored::Busy || how == Stored::Failed) return operatorsNotSaved(dataDir, how);
            if (how != Stored::Ok) {
                cerr << "no operator named '" << id << "'" << endl;
                return 1;
            }
            cout << "revoked operator '" << id << "'" << endl;
            bool unreadable = false;
            Json remaining = token::listOperators(dataDir, &unreadable);
            if (unreadable) { cerr << "the operator registry cannot be read" << endl; return 1; }
            if (remaining.empty()) cout << "no operators left: serve lets nobody into the dashboard until one is created, unless it runs with --open" << endl;
            return 0;
        }
        return usage();
    }

    return usage();
}
