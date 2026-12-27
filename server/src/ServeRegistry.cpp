// =============================================================================
// anchorbolt-server serve — app registry and known agents
// =============================================================================

#include "ServeInternal.h"

#include "Serve.h"
#include "DashboardFiles.h"
#include "HostCheck.h"
#include "HttpAuth.h"
#include "StoreLimits.h"
#include "MessageLimit.h"
#include "OAuth.h"
#include "Oidc.h"
#include "ScheduledHours.h"
#include "Token.h"
#include "LogThrottle.h"
#include "common/Control.h"
#include "common/MessageText.h"

#include <TrussC.h>
#include <impl/httplib.h>

#include <functional>
#include <future>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <limits>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>

#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/select.h>
#include <sys/stat.h>
#endif

#include "common/DataDir.h"
#include "common/Sink.h"
#include "common/JsonSafe.h"
#include "common/FileUtil.h"
#include "common/Secret.h"
#include "Lz4File.h"
#include "common/Records.h"
#include "common/Proto.h"
#include "common/Frames.h"
#include "common/Version.h"
#include "common/RemoteDesktopIds.h"
#include <tcxCurl.h>    // sink test button: one direct delivery, outcome reported

using namespace std;
using namespace tc;
namespace fs = std::filesystem;

namespace serveimpl {


// Move a "wanted until" ahead; true when it had lapsed (from no to yes).
bool moveAhead(chrono::steady_clock::time_point& until, chrono::steady_clock::time_point now, int seconds) {
    bool lapsed = until <= now;
    until = max(until, now + chrono::seconds(seconds));
    return lapsed;
}

// wake: release the app's held poll when it was not watched before. A caller
// that queues something for the venue right after leaves it to that.
void markWatched(const string& id, bool wake) {
    lock_guard<mutex> lock(g_appsMutex);
    auto it = g_apps.find(id);
    if (it != g_apps.end() &&
        moveAhead(it->second.watchedUntil, chrono::steady_clock::now(), kWatchedSec) && wake)
        g_agents.wake(id);
}

// The health cache: id -> {lastSeen (unix), health}. Persisting it lets the
// wall survive a serve restart — apps come back as offline cards (with their
// last screenshot + last-seen) so history stays browsable. Pure machine state
// (state/apps-health.json); the admin-set hidden flag lives in the config
// roster instead. Written on a timer / at shutdown, never per heartbeat (and
// by the offline watcher when an app's announced flag changes).
fs::path appsRegistryPath(const fs::path& dataDir) {
    return dataDir / "state" / "apps-health.json";
}

vector<string> parseRefusedGroups(const Json& value) {
    vector<string> groups;
    if (!value.is_array()) return groups;
    for (const auto& v : value) if (!v.is_string()) return groups;
    // Only known groups, once each, so the stored list stays bounded.
    for (const auto& group : kCommandGroups)
        if (find(value.begin(), value.end(), group.name) != value.end())
            groups.push_back(group.name);
    return groups;
}

string venueRefuses(const string& appId, const string& group) {
    lock_guard<mutex> lock(g_appsMutex);
    auto it = g_apps.find(appId);
    if (it == g_apps.end()) return "";
    const auto& refuses = it->second.refuses;
    if (find(refuses.begin(), refuses.end(), group) == refuses.end()) return "";
    return "refused by the venue: this app was started with --deny-" + group + " or --monitor-only";
}

void flushAppRegistry(const fs::path& dataDir) {
    // Several threads flush (the timer, the offline watcher, revoke): one
    // writer at a time, so two snapshots never interleave in the file.
    static mutex writeMutex;
    lock_guard<mutex> writeLock(writeMutex);
    Json reg = Json::object();
    {
        lock_guard<mutex> lock(g_appsMutex);
        for (auto& [id, st] : g_apps) {
            if (st.lastSeenUnix == 0) continue;  // never reported
            reg[id] = {{"lastSeen", st.lastSeenUnix}, {"health", st.health},
                       {"responding", st.responding}, {"screenshots", st.screenshots},
                       {"lastStop", st.lastStopUnix},
                       {"offline", st.watchOffline}, {"announced", st.offlineAnnounced},
                       {"outside", st.offlineOutside}};
            if (!st.refuses.empty()) reg[id]["refuses"] = st.refuses;
            if (!st.remoteDesktop.empty() || !st.rdLastIds.empty())
                reg[id]["remoteDesktop"] = {{"at", st.remoteDesktopMs}, {"tools", st.remoteDesktop},
                                            {"lastIds", st.rdLastIds}};
        }
    }
    // Temp file + rename: a crash mid-write leaves the old registry, never a
    // torn one (it is written often: the watcher flushes flag changes).
    // A failure is logged when it starts and when it ends, not every flush.
    static bool lastOk = true;
    bool ok = token::createRegistryDir(appsRegistryPath(dataDir).parent_path()) &&
              fileutil::writeAtomic(appsRegistryPath(dataDir), reg.dump() + "\n", false);
    if (!ok && lastOk)
        logWarning("anchorbolt") << "could not write " << appsRegistryPath(dataDir).string()
                                 << " (offline cards and notify state may not survive a restart)";
    else if (ok && !lastOk)
        logNotice("anchorbolt") << "wrote " << appsRegistryPath(dataDir).string() << " again";
    lastOk = ok;
}

// Keep unreadable startup state aside before a later flush can replace it.
Json loadStoredObject(const fs::path& path, int nesting, const string& warning) {
    error_code ec;
    if (!fs::exists(path, ec) && !ec) return {};
    string data;
    Json reg;
    if (fileutil::readSecretFile(path, 64 * 1024 * 1024, data) == fileutil::ReadResult::Ok)
        reg = jsafe::parse(data, nesting);
    if (!reg.is_object()) {
        fs::path aside = path.string() + ".unreadable";
        fs::remove(aside, ec);
        fs::rename(path, aside, ec);
        logWarning("anchorbolt") << "cannot read " << path.string() << "; "
                                 << (ec ? "it could not be moved aside: " + ec.message() : "moved to " + aside.string())
                                 << " (" << warning << ")";
        return {};
    }
    return reg;
}

// Load the registry at startup: recreate each app as an offline entry with its
// last-seen reconstructed (so ageSec shows the real staleness) and its newest
// stored thumbnail loaded for the card. Live reports then update them in place.
int64_t parseStampName(const string& n);  // below

void loadAppRegistry(const fs::path& dataDir, int offlineAfterSec) {
    Json reg = loadStoredObject(appsRegistryPath(dataDir), jsafe::kMaxStoredNesting,
                                 "offline cards start without their last health");
    if (!reg.is_object()) return;
    error_code ec;
    auto nowSteady = chrono::steady_clock::now();
    int64_t nowUnix = (int64_t)time(nullptr);
    // When it was last flushed (for a registry from an older serve, which
    // has no offline flags), as unix seconds.
    int64_t fileTimeUnix = nowUnix;
    {
        auto wt = fs::last_write_time(appsRegistryPath(dataDir), ec);
        if (!ec)
            fileTimeUnix = nowUnix - chrono::duration_cast<chrono::seconds>(
                                         fs::file_time_type::clock::now() - wt).count();
        ec.clear();
    }
    // An app whose token was revoked can never report again — don't resurrect
    // it as an un-fulfillable card. Keep it only if it still holds a token, or
    // it was explicitly hidden (a kept-but-off-wall app; hidden is config now).
    set<string> agentIds, hiddenIds;
    for (auto& a : token::listAgents(dataDir.string()))
        agentIds.insert(jsafe::str(a, "id"));
    for (auto& h : token::hiddenApps(dataDir.string()))
        hiddenIds.insert(h.get<string>());
    lock_guard<mutex> lock(g_appsMutex);
    for (auto& [id, e] : reg.items()) {
        if (!e.is_object()) continue;
        bool hidden = hiddenIds.count(id) > 0;
        if (!hidden && !agentIds.count(id)) continue;   // revoked & not hidden -> drop
        auto& st = g_apps[id];
        string wrong;
        auto readTime = [&](const char* field) -> int64_t {
            constexpr uint64_t lastSecond = 253402300799;  // end of year 9999
            if (!e.contains(field)) return 0;
            uint64_t value = jsafe::u64(e, field, lastSecond + 1);
            if (value <= lastSecond) return (int64_t)value;
            if (!wrong.empty()) wrong += ", ";
            wrong += field;
            return 0;
        };
        st.lastSeenUnix = readTime("lastSeen");
        st.aliveMs = st.lastSeenUnix * 1000;
        st.lastStopUnix = readTime("lastStop");
        auto path = appsRegistryPath(dataDir);
        if (!wrong.empty() && registryLogThrottle().record(Json::array({path.string(), id}).dump()))
            logError("anchorbolt") << path.string() << ": the entry '" << token::plainText(id)
                << "' has invalid timestamps, which are ignored: " << wrong;
        // Where the offline watcher goes on from (hours::restore): offline
        // and announced at the last flush, or online with a grace.
        {
            hours::RestoreIn ri;
            auto off = e.find("offline"), an = e.find("announced");
            bool flags = off != e.end() && off->is_boolean() && an != e.end() && an->is_boolean();
            ri.source = flags ? hours::Source::Flags : hours::Source::OldRegistry;
            if (flags) {
                ri.storedOffline = off->get<bool>();
                ri.storedAnnounced = an->get<bool>();
                ri.storedOutside = jsafe::boolean(e, "outside", false);
            }
            ri.lastSeenUnix = st.lastSeenUnix;
            ri.lastStopUnix = st.lastStopUnix;
            ri.fileTimeUnix = fileTimeUnix;
            ri.offlineAfterSec = offlineAfterSec;
            hours::Restored r = hours::restore(ri);
            st.watchOffline = r.offline;
            st.offlineAnnounced = r.announced;
            st.offlineOutside = r.outside;
            st.graceFromStart = r.grace;
            st.offlineUntilReport = r.untilReport;
        }
        st.hidden = hidden;
        st.health = e.value("health", Json::object());
        st.healthMs = st.aliveMs;
        // The heartbeat header fields; missing means true / no refused groups.
        st.responding = jsafe::boolean(e, "responding", true);
        st.screenshots = jsafe::boolean(e, "screenshots", true);
        st.refuses = parseRefusedGroups(jsafe::array(e, "refuses"));
        if (auto rd = e.find("remoteDesktop"); rd != e.end() && rd->is_object()) {
            // Tolerant like the rest: a wrong type reads as nothing.
            st.remoteDesktop = rdesk::sanitize(rd->contains("tools") ? (*rd)["tools"] : Json());
            st.remoteDesktopMs = jsafe::i64(*rd, "at");
            // Only IDs that still pass the check (the file may be edited by hand).
            const Json& last = jsafe::object(*rd, "lastIds");
            for (auto& [tool, v] : last.items()) {
                Json one = rdesk::sanitize(Json::array({{{"tool", tool}, {"id", v}}}));
                if (!one.empty() && one[0].contains("id")) st.rdLastIds[tool] = one[0]["id"];
            }
        }
        int64_t age = nowUnix - st.lastSeenUnix;
        if (st.lastSeenUnix > 0 && age >= 0)
            st.lastSeen = nowSteady - chrono::seconds(age);   // real offline duration
        // Newest stored thumbnail (YYYYMMDD-HHMMSS.jpg) for the offline card.
        fs::path latest; string latestName;
        for (auto& f : fs::directory_iterator(appContentDir(dataDir, id) / "thumbs", ec)) {
            string n = f.path().filename().string();
            if (n.size() == 19 && n.compare(15, 4, ".jpg") == 0 && n > latestName) {
                latestName = n; latest = f.path();
            }
        }
        if (!latest.empty()) {
            ifstream tin(latest, ios::binary);
            string data((istreambuf_iterator<char>(tin)), istreambuf_iterator<char>());
            st.thumb.assign(data.begin(), data.end());
            st.thumbMs = parseStampName(latestName) * 1000;
            st.thumbSeq = 1;
        }
    }
}

// Every provisioned app (an agent token in the roster) is a known app, even
// if it hasn't reported to this build yet — so the wall matches the settings
// Apps list. Seed a g_apps entry for each; ones the registry already filled keep
// their state. For the rest, recover last-seen + the last screenshot from the
// app's own stored thumbnails (a known app, not a directory scan) so it shows
// as an offline card; an app with no history stays "waiting for first report".
void loadKnownAgents(const fs::path& dataDir) {
    Json agents = token::listAgents(dataDir.string());
    auto nowSteady = chrono::steady_clock::now();
    int64_t nowUnix = (int64_t)time(nullptr);
    error_code ec;
    lock_guard<mutex> lock(g_appsMutex);
    for (auto& a : agents) {
        string id = a.value("id", "");
        if (id.empty()) continue;
        auto& st = g_apps[id];
        if (st.lastSeenUnix != 0) continue;   // registry already gave it real state
        fs::path latest; string latestName;
        for (auto& f : fs::directory_iterator(appContentDir(dataDir, id) / "thumbs", ec)) {
            string n = f.path().filename().string();
            if (n.size() == 19 && n.compare(15, 4, ".jpg") == 0 && n > latestName) {
                latestName = n; latest = f.path();
            }
        }
        if (latest.empty()) continue;         // no history -> waiting for first report
        int64_t ts = parseStampName(latestName);
        if (ts > 0 && ts <= nowUnix) {
            st.lastSeenUnix = ts;
            st.aliveMs = ts * 1000;
            st.lastSeen = nowSteady - chrono::seconds(nowUnix - ts);
            // The watcher starts it as an offline of unknown start, not
            // announced (hours::restore, Source::Thumbnails).
            hours::RestoreIn ri;
            ri.source = hours::Source::Thumbnails;
            hours::Restored r = hours::restore(ri);
            st.watchOffline = r.offline;
            st.offlineAnnounced = r.announced;
            st.offlineOutside = r.outside;
            st.graceFromStart = r.grace;
            st.offlineUntilReport = r.untilReport;
        }
        ifstream tin(latest, ios::binary);
        string data((istreambuf_iterator<char>(tin)), istreambuf_iterator<char>());
        st.thumb.assign(data.begin(), data.end());
        st.thumbMs = ts * 1000;
        st.thumbSeq = 1;
    }
    // Hidden is admin-set config: stamp it onto (or create) the entries.
    for (auto& h : token::hiddenApps(dataDir.string()))
        g_apps[h.get<string>()].hidden = true;
}

// A venue started with --no-screenshots says screenshots=false in its
// heartbeat records' header (no heartbeat yet = images allowed). The venue
// enforces the refusal itself; the server only uses this to answer clearly
// instead of relaying a request that will be refused, and to skip stored images.
const char* const kNoScreenshotsMsg =
    "this app does not send screenshots (--no-screenshots at the venue)";

bool sendsNoImages(const AppState& st) {
    return !st.screenshots;
}

bool appSendsNoImages(const string& id) {
    lock_guard<mutex> lock(g_appsMutex);
    auto it = g_apps.find(id);
    if (it == g_apps.end()) return false;
    return sendsNoImages(it->second);
}

} // namespace serveimpl
