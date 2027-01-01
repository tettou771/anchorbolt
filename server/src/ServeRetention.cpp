// =============================================================================
// anchorbolt-server serve — retention (thinning, packing, pruning)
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

constexpr size_t kMaxOtherFilesPerKind = 1000;   // the newest are kept (pruneData)

// Thumbnail/statusImage thinning in one JPEG directory (names are
// YYYYMMDD-HHMMSS.jpg): the configured full window stays complete, older shots
// thin to the first per hour, and past the image cutoff they go entirely.
int thinJpegs(const fs::path& dir, const string& hourlyBefore, const string& dropBefore) {
    error_code ec;
    vector<string> names;
    for (auto& e : fs::directory_iterator(dir, ec)) {
        string n = e.path().filename().string();
        if (n.size() == 19 && n.compare(15, 4, ".jpg") == 0) names.push_back(n);
    }
    sort(names.begin(), names.end());
    int removed = 0;
    string keptHour;
    for (const auto& n : names) {
        bool drop = false;
        if (!dropBefore.empty() && n < dropBefore) {
            drop = true;
        } else if (n < hourlyBefore) {  // Empty hourlyBefore means no thinning.
            string hour = n.substr(0, 11);  // YYYYMMDD-HH
            if (hour == keptHour) drop = true;
            else keptHour = hour;
        }
        if (drop && fs::remove(dir / n, ec)) ++removed;
    }
    return removed;
}

constexpr int kPlainHistoryHours = 24;

bool validAppId(const string& id);

// Pack or drop (`op`) plain day files of one app. Each runs under the lock its
// appender holds (records for heartbeat/alert days, the log ingest lock for
// log days), so a resent row written at the same moment either lands in the
// plain file before `op` or in a fresh plain file after it. The positions are
// checkpointed before (covering every row in those files) and after (no longer
// listing them); see "ingest positions".
void retirePlainDays(const fs::path& appDir, const vector<fs::path>& files,
                     const function<void(const fs::path&)>& op) {
    string id = appDir.filename().string();
    vector<fs::path> recDays, logDays;
    for (auto& p : files)
        (p.filename().string().rfind("log-", 0) == 0 ? logDays : recDays).push_back(p);
    // Without the checkpoint before, rows covered only by the unsynced copy
    // could end up only in a .lz4 after a power loss: skip this app this
    // pass. A failed checkpoint after is owed (the next save writes it); the
    // plain copy written with it already leaves the retired files out.
    auto retire = [&](const vector<fs::path>& days, PosFiles& pf, const function<bool(PosSync)>& save) {
        if (pf.any && !save(PosSync::File)) {
            logWarning("anchorbolt") << "retention: could not checkpoint the positions of '" << id
                                     << "'; its old day files are left for the next pass";
            return;
        }
        for (auto& p : days) {
            op(p);
            error_code ec;
            if (!fs::exists(p, ec)) pf.sizes.erase(p.filename().string());
        }
        if (pf.any && !save(PosSync::Dir))
            logWarning("anchorbolt") << "retention: could not checkpoint the positions of '" << id
                                     << "'; retried on the next save";
    };
    if (!recDays.empty()) {
        auto ing = recIngestFor(id);
        lock_guard<mutex> lock(ing->m);
        loadRecPos(appDir, id, *ing);
        retire(recDays, ing->files, [&](PosSync s) { return saveRecPos(appDir, *ing, s); });
    }
    if (!logDays.empty()) {
        auto ing = logIngestFor(id);
        lock_guard<mutex> lock(ing->m);
        loadLogPos(appDir, id, *ing);
        retire(logDays, ing->files, [&](PosSync s) { return saveLogPos(appDir, *ing, s); });
    }
}

// Compress an app's plain day files dated before `packBefore` (YYYY-MM-DD).
// Each day is packed through retirePlainDays (under its appender's lock).
void packDailyFiles(const fs::path& appDir, const string& packBefore, lz4file::PackStats& st) {
    string id = appDir.filename().string();
    if (!validAppId(id)) return;
    error_code ec;
    vector<fs::path> plain, stale;
    for (auto& e : fs::directory_iterator(appDir, ec)) {
        string n = e.path().filename().string();
        size_t tmp = n.find(".jsonl.lz4.tmp");
        if (tmp != string::npos) {
            // Temp file of a pack that was interrupted: never renamed, so
            // its rows are still in the plain file. Only this thread packs.
            // Also a leftover ".jsonl.lz4.tmpclear" of clearTodaysLog.
            if (dailyPrefixLen(n.substr(0, tmp + 10)) > 0) stale.push_back(e.path());
            continue;
        }
        size_t ps = dailyPrefixLen(n);
        if (ps == 0 || n.size() != ps + 10 + 6) continue;   // plain only
        if (n.compare(ps, 10, packBefore) < 0) plain.push_back(e.path());
    }
    for (auto& p : stale) fs::remove(p, ec);
    sort(plain.begin(), plain.end());
    retirePlainDays(appDir, plain, [&](const fs::path& p) { lz4file::packDay(p, st); });
}

bool retentionDaysDiffer(const limits::Retention& r) {
    return r.logDays != r.keepDays || r.heartbeatDays != r.keepDays ||
           r.eventDays != r.keepDays || r.imageDays != r.keepDays;
}

string retentionDaysText(const limits::Retention& r) {
    auto days = [](int n) { return n == 0 ? string("forever") : to_string(n) + (n == 1 ? " day" : " days"); };
    return "logs " + days(r.logDays) + ", heartbeats " + days(r.heartbeatDays) +
           ", events " + days(r.eventDays) + ", images " + days(r.imageDays);
}

void pruneData(const fs::path& dataDir, const limits::Retention& retention) {
    auto now = chrono::system_clock::now();
    map<string, string> dropDates;
    for (const string prefix : {"log-", "heartbeat-", "alert-"})
        dropDates[prefix] = limits::dropDate(now, limits::daysForPrefix(prefix, retention));
    bool dropDays = retention.logDays > 0 || retention.heartbeatDays > 0 || retention.eventDays > 0;
    string dropStamp = limits::dropStamp(now, retention.imageDays);
    string hourlyBefore = limits::hourlyBefore(now, retention.thumbFullHours);
    // A day file is compressed once all of it is past the plain window.
    string packBefore = fmtTimePoint(now - chrono::hours(kPlainHistoryHours), "%Y-%m-%d");

    error_code ec;
    int removed = 0;
    lz4file::PackStats packed;
    fs::path contentRoot = dataDir / "apps";
    for (auto& appDir : fs::directory_iterator(contentRoot, ec)) {
        error_code e2;
        if (!appDir.is_directory(e2)) continue;
        pruneLogCap(appDir.path());
        if (dropDays) {
            // Daily JSONL (heartbeat-YYYY-MM-DD.jsonl / log-... / alert-...,
            // plain or .lz4): compare the date embedded in the name against
            // the cutoff.
            vector<fs::path> plainDrops;
            for (auto& e : fs::directory_iterator(appDir.path(), e2)) {
                string n = e.path().filename().string();
                size_t ps = dailyPrefixLen(n);
                if (ps == 0) continue;
                const string& dropDate = dropDates.at(n.substr(0, ps));
                if (!dropDate.empty() && n.compare(ps, 10, dropDate) < 0) {
                    if (n.size() == ps + 16 && validAppId(appDir.path().filename().string())) {
                        plainDrops.push_back(e.path());   // plain: under the appender's lock
                        continue;
                    }
                    error_code e3;
                    if (fs::remove(e.path(), e3)) ++removed;
                }
            }
            retirePlainDays(appDir.path(), plainDrops, [&](const fs::path& p) {
                error_code e3;
                if (fs::remove(p, e3)) ++removed;
            });
        }
        packDailyFiles(appDir.path(), packBefore, packed);
        removed += thinJpegs(appDir.path() / "thumbs", hourlyBefore, dropStamp);
        // Records of kinds this server does not know (other/<kind>/
        // <stamp>-<seq>.bin): past imageDays they go, and only the newest
        // kMaxOtherFilesPerKind of a kind stay.
        for (auto& k : fs::directory_iterator(appDir.path() / "other", e2)) {
            if (!k.is_directory(e2)) continue;
            vector<string> names;
            for (auto& f : fs::directory_iterator(k.path(), e2)) {
                string n = f.path().filename().string();
                if (n.size() > 20 && n.compare(n.size() - 4, 4, ".bin") == 0) names.push_back(n);
            }
            sort(names.begin(), names.end());
            for (size_t i = 0; i < names.size(); ++i) {
                bool tooMany = names.size() - i > kMaxOtherFilesPerKind;
                if (!tooMany && (dropStamp.empty() || names[i].substr(0, 15) >= dropStamp)) continue;
                error_code e3;
                if (fs::remove(k.path() / names[i], e3)) ++removed;
            }
            // A kind with nothing left: its dir goes, and so does its slot
            // (kMaxOtherKindsPerApp). Under g_appsMutex, which the ingest's
            // cap check takes too. A write racing this (the ingest made the
            // dir just before it went) fails and is answered 507, and the
            // venue sends the record again, so nothing is lost.
            lock_guard<mutex> lock(g_appsMutex);
            error_code e3;
            if (fs::is_empty(k.path(), e3) && !e3 && fs::remove(k.path(), e3)) {
                auto it = g_apps.find(appDir.path().filename().string());
                if (it != g_apps.end()) it->second.otherKinds.erase(k.path().filename().string());
            }
        }
        for (auto& e : fs::directory_iterator(appDir.path() / "images", e2)) {
            if (e.is_directory(e2)) removed += thinJpegs(e.path(), hourlyBefore, dropStamp);
        }
    }
    if (removed > 0) {
        logNotice("anchorbolt") << "retention: removed " << removed << " stored file(s)"
                                << (retentionDaysDiffer(retention) ? " (" + retentionDaysText(retention) + ")"
                                    : retention.keepDays > 0 ? " (keep " + to_string(retention.keepDays) + " days)" : "");
    }
    if (packed.files > 0) {
        logNotice("anchorbolt") << "retention: compressed " << packed.files
                                << " day file(s) older than " << kPlainHistoryHours << "h to .lz4 ("
                                << packed.before / 1024 << " KB -> " << packed.after / 1024 << " KB)";
    }
}

} // namespace serveimpl
