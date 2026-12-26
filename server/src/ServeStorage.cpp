// =============================================================================
// anchorbolt-server serve — data dir layout, daily files, ingest positions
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


shared_ptr<LogIngest> logIngestFor(const string& id) {
    lock_guard<mutex> lock(g_logIngestMutex);
    auto& p = g_logIngest[id];
    if (!p) p = make_shared<LogIngest>();
    return p;
}

// ---- data-dir layout (v0.8.1) ---------------------------------------------
// config/ = human-set (kept on cleanup), state/ = machine-made (safe to wipe),
// apps/<id>/ = per-app content (logs/screenshots; delete per client). A dir
// without config/ is the legacy flat layout: serve migrates it at startup
// (migrateDataDir); these helpers keep addressing the legacy spots until then
// so the `approvals` CLI works against an un-migrated dir too.
bool newLayout(const fs::path& dataDir) { return fs::exists(dataDir / "config"); }

fs::path appContentDir(const fs::path& dataDir, const string& id) {
    return newLayout(dataDir) ? dataDir / "apps" / id : dataDir / id;
}

// Newest-first list of an app's daily JSONL days with the given prefix, as
// `<prefix>YYYY-MM-DD.jsonl` paths. A day stored compressed
// (`.jsonl.lz4`, see retention) is listed under its plain name too; read a
// day with lz4file::readDay(), never by opening the path directly.
vector<fs::path> dailyFiles(const fs::path& dataDir, const string& app, const string& prefix) {
    set<fs::path> days;
    error_code ec;
    for (auto& e : fs::directory_iterator(appContentDir(dataDir, app), ec)) {
        string n = e.path().filename().string();
        if (n.rfind(prefix, 0) != 0) continue;
        if (n.size() > 10 && n.compare(n.size() - 10, 10, ".jsonl.lz4") == 0) n.resize(n.size() - 4);
        else if (n.size() <= 6 || n.compare(n.size() - 6, 6, ".jsonl") != 0) continue;
        days.insert(e.path().parent_path() / n);
    }
    return vector<fs::path>(days.rbegin(), days.rend());
}

fs::path approvalsPath(const fs::path& dataDir) {
    return newLayout(dataDir) ? dataDir / "state" / "approvals.json"
                              : dataDir / "approvals.json";
}

fs::path decisionsDir(const fs::path& dataDir) {
    return newLayout(dataDir) ? dataDir / "state" / "approval-decisions"
                              : dataDir / "approval-decisions";
}
const vector<string> kRecDayPrefixes = {"heartbeat-", "alert-"};
const vector<string> kLogDayPrefixes = {"log-"};

// The plain daily files (YYYY-MM-DD.jsonl) starting with one of `prefixes`,
// name -> size. `ok` is cleared when the folder or a file size cannot be read
// (the map then misses those files).
map<string, uint64_t> plainDaySizes(const fs::path& appDir, const vector<string>& prefixes, bool& ok) {
    map<string, uint64_t> out;
    error_code ec;
    fs::directory_iterator it(appDir, ec), end;
    if (ec) {
        if (ec != errc::no_such_file_or_directory) ok = false;
        return out;
    }
    for (; it != end; it.increment(ec)) {
        if (ec) break;
        string n = it->path().filename().string();
        size_t ps = dailyPrefixLen(n);
        if (ps == 0 || n.size() != ps + 16) continue;   // plain only
        if (find(prefixes.begin(), prefixes.end(), n.substr(0, ps)) == prefixes.end()) continue;
        error_code e2;
        uint64_t sz = it->file_size(e2);
        if (e2) ok = false;
        else out[n] = sz;
    }
    if (ec) ok = false;
    return out;
}

Json sizesJson(const map<string, uint64_t>& sizes) {
    Json j = Json::object();
    for (auto& [n, sz] : sizes) j[n] = sz;
    return j;
}

// The copy to recover from: one without a generation (from an older serve,
// see above) if there is one, else the readable copy with the higher
// generation; null if neither is readable. `found` tells whether either file
// exists.
Json loadPosCopies(const fs::path& appDir, const string& name, bool& found) {
    Json best, legacy;
    int64_t bestGen = -1;
    for (const string& f : {name + ".checkpoint.json", name + ".json"}) {
        ifstream in(appDir / f);
        if (!in) continue;
        found = true;
        Json j = jsafe::parse(in);
        if (!j.is_object()) continue;
        if (!j.contains("gen")) { legacy = std::move(j); continue; }
        int64_t g = jsafe::i64(j, "gen");
        if (g > bestGen) { best = std::move(j); bestGen = g; }
    }
    return legacy.is_object() ? legacy : best;
}

// Write both copies (the checkpoint only with sync, or when one is owed). `j`
// holds the positions; the generation and the sizes are added here. Caller
// holds the ingest lock.
bool savePosCopies(const fs::path& appDir, const string& name, Json j, PosFiles& pf, PosSync sync) {
    if (pf.owed) sync = PosSync::Dir;
    j["gen"] = ++pf.gen;
    j["sizes"] = sizesJson(pf.sizes);
    // The record spool id is venue-controlled (an image record's header can
    // carry invalid UTF-8): replace, never throw.
    string data = j.dump(-1, ' ', false, Json::error_handler_t::replace) + "\n";
    bool ok = true;
    if (sync != PosSync::None) {
        ok = fileutil::writeAtomic(appDir / (name + ".checkpoint.json"), data);
        if (ok && sync == PosSync::Dir) ok = fileutil::syncPath(appDir, true);
        if (ok) pf.sinceCheckpoint = 0;
        pf.owed = !ok;
    }
    if (!fileutil::writeAtomic(appDir / (name + ".json"), data, false)) ok = false;
    pf.any = true;
    return ok;
}

// Read back the rows appended to the plain daily files past the sizes in
// `known` (a copy's "sizes"; a file it does not list, or lists bigger than it
// is now, was created after it and is read whole). Each line goes to `row`
// in order: the parsed row, or nullptr for a line that does not parse; a
// nullptr also starts each file. A torn last line (a power loss mid-append,
// never acknowledged) is cut off; files read back are fsynced. Returns the
// sizes covered now. A file that cannot be read in full keeps the size it
// had in `known` (it is read again next time) and clears `complete`, as does
// a folder that cannot be listed. `known` not an object (a copy from an older
// serve): nothing is read.
map<string, uint64_t> readBackRows(const fs::path& appDir, const vector<string>& prefixes,
                                   const Json& known, const function<void(const Json*)>& row,
                                   bool& complete) {
    bool listed = true;
    map<string, uint64_t> cur = plainDaySizes(appDir, prefixes, listed);
    if (!listed) {
        complete = false;
        logWarning("anchorbolt") << "cannot list the day files in " << appDir.string();
        if (known.is_object())   // keep what the copy covers for the files missed
            for (auto& [n, v] : known.items())
                if (v.is_number_unsigned() && !cur.count(n)) cur[n] = v.get<uint64_t>();
    }
    if (!known.is_object()) return cur;
    for (auto& [name, size] : cur) {
        uint64_t from = 0;
        auto k = known.find(name);
        if (k != known.end() && k->is_number_unsigned()) from = k->get<uint64_t>();
        if (from > size) from = 0;
        if (from == size) continue;
        fs::path p = appDir / name;
        string buf;
        bool readOk = false;
        {
            ifstream in(p, ios::binary);
            if (in) {
                in.seekg((streamoff)from);
                buf.resize((size_t)(size - from));
                in.read(buf.data(), (streamsize)buf.size());
                readOk = in.gcount() == (streamsize)buf.size();
            }
        }
        if (!readOk) {
            logWarning("anchorbolt") << "cannot read " << p.string()
                                     << " back; its rows are read again on the next start";
            complete = false;
            size = from;
            continue;
        }
        size_t nl = buf.rfind('\n');
        size_t keep = nl == string::npos ? 0 : nl + 1;
        if (keep < buf.size()) {
            error_code ec;
            fs::resize_file(p, from + keep, ec);
            logWarning("anchorbolt") << "cut " << buf.size() - keep << " byte(s) of a torn last line off "
                                     << p.string();
            if (ec) complete = false;
            size = from + keep;
        }
        row(nullptr);
        size_t a = 0;
        while (a < keep) {
            size_t b = buf.find('\n', a);
            Json j = jsafe::parse(string_view(buf.data() + a, b - a), jsafe::kMaxStoredNesting);
            row(j.is_object() ? &j : nullptr);
            a = b + 1;
        }
        if (!fileutil::syncPath(p)) {
            logWarning("anchorbolt") << "could not fsync " << p.string();
            complete = false;
        }
    }
    return cur;
}

// The stored log chain position (see LogIngest). Caller holds ing.m.
void loadLogPos(const fs::path& appDir, const string& id, LogIngest& ing) {
    if (ing.loaded) return;
    bool found = false;
    Json j = loadPosCopies(appDir, "logpos", found);
    PosFiles files;
    files.any = found;
    map<string, pair<string, int64_t>> pos;
    if (!j.is_object()) {
        if (found)
            logWarning("anchorbolt") << "log position file " << (appDir / "logpos.json").string()
                                     << " is unreadable; the next batch from '" << id
                                     << "' restarts the chain";
        bool ok = true;
        files.sizes = plainDaySizes(appDir, kLogDayPrefixes, ok);
        ing.files = std::move(files);
        ing.loaded = true;
        return;
    }
    files.gen = (uint64_t)max<int64_t>(0, jsafe::i64(j, "gen"));
    for (const char* src : {"app", "sup"}) {
        const Json& s = jsafe::object(j, src);
        string f = jsafe::str(s, "file");
        if (!f.empty()) pos[src] = {f, jsafe::i64(s, "end")};
    }
    // The newest batch marker per source past the copy, taken only when all
    // the batch's lines are there before it (consecutive parseable rows of
    // that source). The later of two rows with the same generation wins (a
    // leftover of an append whose cut-back failed, then the real one).
    const Json known = j.contains("sizes") ? j["sizes"] : Json();
    map<string, pair<uint64_t, pair<string, int64_t>>> newer;   // src -> (gen, pos)
    uint64_t top = files.gen;
    string runSrc;
    int64_t run = 0;
    bool complete = true;
    files.sizes = readBackRows(appDir, kLogDayPrefixes, known, [&](const Json* r) {
        if (!r) { run = 0; runSrc.clear(); return; }
        string src = jsafe::str(*r, "src", "app");
        if (src != runSrc) { run = 0; runSrc = src; }
        ++run;
        const Json& p = jsafe::object(*r, "pos");
        string f = jsafe::str(p, "file");
        uint64_t n = (uint64_t)max<int64_t>(0, jsafe::i64(p, "n"));
        int64_t lines = jsafe::i64(p, "lines");
        if (f.empty() || n <= files.gen || (src != "app" && src != "sup")) return;
        if (lines < 1 || run < lines) {
            logWarning("anchorbolt") << "'" << id << "': a stored log batch ending at " << f << " @ "
                                     << jsafe::i64(p, "end") << " misses lines; its position is not used";
            return;
        }
        auto it = newer.find(src);
        if (it == newer.end() || n >= it->second.first) newer[src] = {n, {f, jsafe::i64(p, "end")}};
        top = max(top, n);
    }, complete);
    for (auto& [src, np] : newer) {
        logNotice("anchorbolt") << "'" << id << "': " << src << " log position recovered from the stored lines ("
                                << np.second.first << " @ " << np.second.second << ")";
        pos[src] = np.second;
    }
    files.gen = top;
    bool changed = !known.is_object() || known != sizesJson(files.sizes);
    ing.pos = std::move(pos);
    ing.files = std::move(files);
    ing.loaded = true;
    if (complete && changed && !saveLogPos(appDir, ing, PosSync::File))
        logWarning("anchorbolt") << "could not write " << (appDir / "logpos.checkpoint.json").string();
}

bool saveLogPos(const fs::path& appDir, LogIngest& ing, PosSync sync) {
    Json j = Json::object();
    for (auto& [src, p] : ing.pos) j[src] = {{"file", p.first}, {"end", p.second}};
    return savePosCopies(appDir, "logpos", j, ing.files, sync);
}

// After a serve restart the in-memory log ring is empty, but the agent keeps its
// own cursor and won't re-ship history — so the detail panel would show nothing
// until fresh lines arrive. On an app's first contact this session, seed the ring
// from the tail of its most recent on-disk log-YYYY-MM-DD.jsonl. Done per-app on
// contact (not for every dir at boot) so long-gone apps aren't resurrected.
// Caller holds g_appsMutex.
void preloadAppLogs(const fs::path& dataDir, const string& id, AppState& st) {
    if (st.preloaded) return;
    st.preloaded = true;
    auto days = dailyFiles(dataDir, id, "log-");
    if (days.empty()) return;
    istringstream in(lz4file::readDay(days[0]));
    deque<string> tail;
    string ln;
    while (getline(in, ln)) {
        if (ln.empty()) continue;
        tail.push_back(std::move(ln));
        if (tail.size() > kLogRingSize) tail.pop_front();
    }
    for (auto& line : tail) {
        try {
            Json j = jsafe::parseOrThrow(line, jsafe::kMaxStoredNesting);
            st.logs.push_back(LogLine{st.nextLogSeq++, j.value("at", ""),
                                      j.value("src", "app"), j.value("text", "")});
        } catch (...) {}
    }
}

shared_ptr<RecIngest> recIngestFor(const string& id) {
    lock_guard<mutex> lock(g_recIngestMutex);
    auto& p = g_recIngest[id];
    if (!p) p = make_shared<RecIngest>();
    return p;
}

// The spool a record row belongs to, as stored on the row ("sp"): 8 hex
// digits of FNV-1a. Read-back counts a row only for the spool of the copy.
string spoolTag(const string& spool) {
    uint32_t h = 2166136261u;
    for (unsigned char c : spool) { h ^= c; h *= 16777619u; }
    char buf[9];
    snprintf(buf, sizeof(buf), "%08x", h);
    return buf;
}

bool saveRecPos(const fs::path& appDir, RecIngest& ing, PosSync sync);

// Caller holds ing.m.
void loadRecPos(const fs::path& appDir, const string& id, RecIngest& ing) {
    if (ing.loaded) return;
    bool found = false;
    Json j = loadPosCopies(appDir, "recpos", found);
    PosFiles files;
    files.any = found;
    if (!j.is_object()) {
        if (found)
            logWarning("anchorbolt") << "record position file " << (appDir / "recpos.json").string()
                                     << " is unreadable; records from '" << id
                                     << "' are taken as new (resends may be stored twice)";
        bool ok = true;
        files.sizes = plainDaySizes(appDir, kRecDayPrefixes, ok);
        ing.files = std::move(files);
        ing.loaded = true;
        return;
    }
    string spool = jsafe::str(j, "spool");
    records::RangeSet have = records::RangeSet::fromJson(j.contains("have") ? j["have"] : Json());
    files.gen = (uint64_t)max<int64_t>(0, jsafe::i64(j, "gen"));
    const Json known = j.contains("sizes") ? j["sizes"] : Json();
    const string tag = spoolTag(spool);
    uint64_t back = 0;
    bool complete = true;
    files.sizes = readBackRows(appDir, kRecDayPrefixes, known, [&](const Json* r) {
        if (!r) return;
        auto it = r->find("seq");
        if (it == r->end() || !it->is_number_unsigned()) return;
        if (jsafe::str(*r, "sp") != tag) return;   // another spool's row
        uint64_t seq = it->get<uint64_t>();
        if (seq == 0 || have.contains(seq)) return;
        have.add(seq);
        ++back;
    }, complete);
    if (back > 0)
        logNotice("anchorbolt") << "'" << id << "': " << back
                                << " stored record(s) recovered from the data files";
    bool changed = !known.is_object() || known != sizesJson(files.sizes);
    ing.spool = std::move(spool);
    ing.have = std::move(have);
    ing.files = std::move(files);
    ing.loaded = true;
    if (complete && changed && !saveRecPos(appDir, ing, PosSync::File))
        logWarning("anchorbolt") << "could not write " << (appDir / "recpos.checkpoint.json").string();
}

bool saveRecPos(const fs::path& appDir, RecIngest& ing, PosSync sync) {
    Json j = {{"spool", ing.spool}, {"have", ing.have.toJson()}};
    return savePosCopies(appDir, "recpos", j, ing.files, sync);
}

int64_t nowUnixMs() {
    return chrono::duration_cast<chrono::milliseconds>(
        chrono::system_clock::now().time_since_epoch()).count();
}

// Server-local time of a unix-ms instant (file names and stored "at").
string localStampMs(int64_t ms, const char* fmt) {
    time_t t = (time_t)(ms / 1000);
    tm local{};
#ifdef _WIN32
    if (localtime_s(&local, &t) != 0) return "";
#else
    if (!localtime_r(&t, &local)) return "";
#endif
    char buf[40];
    size_t n = strftime(buf, sizeof(buf), fmt, &local);
    if (n == 0) return "";
    return string(buf, n);
}

// A stored server-local "YYYY-MM-DD?HH:MM:SS" with its UTC offset added
// ("...+09:00"), for readers that cannot know this server's timezone.
// Anything else comes back as it is.
string withUtcOffset(const string& stamp) {
    tm t{};
    if (stamp.size() != 19 ||
        sscanf(stamp.c_str(), "%4d-%2d-%2d%*c%2d:%2d:%2d", &t.tm_year, &t.tm_mon, &t.tm_mday,
               &t.tm_hour, &t.tm_min, &t.tm_sec) != 6) return stamp;
    t.tm_year -= 1900;
    t.tm_mon -= 1;
    t.tm_isdst = -1;
    time_t at = mktime(&t);
    if (at == (time_t)-1) return stamp;
    string z = localStampMs((int64_t)at * 1000, "%z");   // "+0900"
    if (z.size() != 5) return stamp;
    return stamp + z.substr(0, 3) + ":" + z.substr(3);
}

// One JSONL row; venue text can carry invalid UTF-8 (U+FFFD, never a throw).
string dumpSafeRow(const Json& j) {
    return j.dump(-1, ' ', false, Json::error_handler_t::replace) + "\n";
}

// Parse a thumbnail name "YYYYMMDD-HHMMSS..." to a unix time (local), 0 on fail.
int64_t parseStampName(const string& n) {
    if (n.size() < 15 || n[8] != '-') return 0;
    try {
        struct tm t{};
        t.tm_year = stoi(n.substr(0, 4)) - 1900;
        t.tm_mon  = stoi(n.substr(4, 2)) - 1;
        t.tm_mday = stoi(n.substr(6, 2));
        t.tm_hour = stoi(n.substr(9, 2));
        t.tm_min  = stoi(n.substr(11, 2));
        t.tm_sec  = stoi(n.substr(13, 2));
        t.tm_isdst = -1;
        return (int64_t)mktime(&t);
    } catch (...) { return 0; }
}

// One-shot layout migration to config/ + state/ + apps/ (v0.8.1). Idempotent:
// keyed on the config/ dir existing. Runs ONLY here in serve — the CLI reads
// whichever layout is present but never migrates, so it can't race an old
// serve still writing the flat files.
// Read everything first, then stage and sync the new files before publishing
// config/ last. A failed read or write leaves the originals for another try.
// config/migrating stays until the originals are gone and the app dirs are
// moved, so a start after a crash in between finishes that part.
// Returns "" on success, or "cannot read <path>" / "cannot write <path>".
string migrateDataDir(const fs::path& dataDir) {
    // Not a valid app id: no app's directory has this name.
    const fs::path staging = dataDir / "config~new", marker = "migrating";
    // A filesystem that cannot sync a directory at all is no write failure.
    auto synced = [](const fs::path& dir) {
        errno = 0;
        return fileutil::syncPath(dir, true) || errno == EINVAL || errno == ENOTSUP;
    };
    auto finish = [&]() -> string {
        error_code ec;
        for (auto name : {"tokens.json", "groups.json", "apps.json", "operators.json", "shares.json",
                          "sinks.json", "sessions.json", "codes.json", "approvals.json"}) {
            fs::remove(dataDir / name, ec);
            if (ec) return "cannot write " + (dataDir / name).string();
        }
        // Every remaining root directory is per-app content -> apps/<id>/.
        vector<string> dirs;
        for (auto& e : fs::directory_iterator(dataDir, ec)) {
            string n = e.path().filename().string();
            if (e.is_directory() && n != "config" && n != "state" && n != "apps") dirs.push_back(n);
        }
        if (ec) return "cannot read " + dataDir.string();   // the marker stays for the next start
        for (auto& n : dirs) {
            fs::path to = dataDir / (n == "approval-decisions" ? "state" : "apps") / n;
            fs::rename(dataDir / n, to, ec);
            if (ec) return "cannot write " + to.string();
        }
        for (auto dir : {dataDir / "state", dataDir / "apps", dataDir})
            if (!synced(dir)) return "cannot write " + dir.string();
        fs::remove(dataDir / "config" / marker, ec);
        if (ec) return "cannot write " + (dataDir / "config" / marker).string();
        logNotice("anchorbolt") << "data dir migrated to config/ + state/ + apps/ ("
                                << dirs.size() << " dir(s) moved)";
        return {};
    };
    error_code ec;
    if (newLayout(dataDir)) {
        bool unfinished = fs::exists(dataDir / "config" / marker, ec);
        if (ec) return "cannot read " + (dataDir / "config" / marker).string();
        return unfinished ? finish() : string();
    }
    if (!fs::exists(dataDir)) return {};   // fresh dir: created lazily in new layout
    // An operator command run in this moment writes before the move or after it.
    RegistryLock lock(token::operatorsGate(), token::operatorsLockPath(dataDir.string()));
    if (lock.state() != Stored::Ok)
        logWarning("anchorbolt") << "cannot lock operators.lock; the data dir is migrated without it";
    // Validate the registries before creating directories or moving any files.
    Json tokens = Json::object(), groups = Json::object(), reg = Json::object();
    for (auto [name, out] : {pair{"tokens.json", &tokens}, pair{"groups.json", &groups},
                             pair{"apps.json", &reg}}) {
        fs::path path = dataDir / name;
        if (!fs::exists(path, ec) && !ec) continue;
        string data;
        if (fileutil::readSecretFile(path, 64 * 1024 * 1024, data) != fileutil::ReadResult::Ok)
            return "cannot read " + path.string();
        // apps.json also holds each app's last health.
        *out = jsafe::parse(data, out == &reg ? jsafe::kMaxStoredNesting : jsafe::kMaxNesting);
        if (!out->is_object()) return "cannot read " + path.string();
    }
    vector<pair<fs::path, string>> copies;
    for (auto [from, to] : {pair{"sessions.json", "state/sessions.json"},
                            pair{"codes.json", "state/codes.json"},
                            pair{"approvals.json", "state/approvals.json"},
                            pair{"operators.json", "config~new/operators.json"},
                            pair{"shares.json", "config~new/shares.json"},
                            pair{"sinks.json", "config~new/notify.json"}}) {
        fs::path path = dataDir / from;
        if (!fs::exists(path, ec) && !ec) continue;
        string data;
        if (fileutil::readSecretFile(path, 64 * 1024 * 1024, data) != fileutil::ReadResult::Ok)
            return "cannot read " + path.string();
        copies.emplace_back(dataDir / to, std::move(data));
    }

    // Merge tokens.json + groups.json + apps.json(hidden) -> config/apps.json,
    // and strip hidden out of the health cache on its way to state/.
    Json apps = Json::object();
    for (auto& [id, h] : tokens.items()) if (h.is_string()) apps[id]["token"] = h;
    for (auto& [id, g] : groups.items())
        if (g.is_string() && !g.get<string>().empty()) apps[id]["group"] = g;
    Json health = Json::object();
    for (auto& [id, e] : reg.items()) {
        if (!e.is_object()) continue;
        if (e.value("hidden", false)) apps[id]["hidden"] = true;
        if (e.value("lastSeen", (int64_t)0) != 0)
            health[id] = {{"lastSeen", e["lastSeen"]}, {"health", e.value("health", Json::object())}};
    }
    copies.emplace_back(dataDir / "state" / "apps-health.json", health.dump() + "\n");
    copies.emplace_back(staging / "apps.json", apps.dump(2) + "\n");
    copies.emplace_back(staging / marker, "");
    vector<fs::path> createdFiles, createdDirs;
    auto failed = [&](const fs::path& path) {
        error_code ignored;
        fs::remove_all(staging, ignored);
        for (auto& file : createdFiles) fs::remove(file, ignored);
        for (auto it = createdDirs.rbegin(); it != createdDirs.rend(); ++it)
            fs::remove(*it, ignored);   // only if empty
        return "cannot write " + path.string();
    };
    fs::remove_all(staging, ec);   // an interrupted attempt is rebuilt from the originals
    if (ec) return failed(staging);
    for (auto dir : {dataDir / "state", dataDir / "apps", staging}) {
        bool created = fs::create_directory(dir, ec);
        if (ec) return failed(dir);
        if (created && dir != staging) createdDirs.push_back(dir);
    }
    for (auto& [path, data] : copies) {
        bool existed = fs::exists(path, ec);
        if (ec || !fileutil::writeAtomic(path, data, true, true)) return failed(path);
        if (!existed && path.parent_path() != staging) createdFiles.push_back(path);
    }
    for (auto dir : {dataDir / "state", dataDir / "apps", staging})
        if (!synced(dir)) return failed(dir);
    fs::rename(staging, dataDir / "config", ec);
    if (ec) return failed(dataDir / "config");
    if (!synced(dataDir)) {
        // One rename takes config/ back; if that fails too, a later start goes on from the marker.
        fs::rename(dataDir / "config", staging, ec);
        if (!ec) return failed(dataDir);
        return "cannot write " + dataDir.string();
    }
    return finish();
}

// --- server-side retention ----------------------------------------------------
// Independent policy from any app's local --log-keep (deletions never
// propagate in either direction; the server typically keeps LONGER than the
// venue machine). All timestamps live in filenames, so pruning is pure string math —
// no mtime, no parsing.
//
// Daily JSONL files lying wholly more than kPlainHistoryHours in the past are
// stored compressed as <name>.jsonl.lz4 (standard LZ4 frames, `lz4cat` reads
// them; see Lz4File.h). Today and yesterday stay plain. A row that arrives
// later for a compressed day (a venue resending a backlog) is appended to a
// new plain <name>.jsonl as usual; the next pass folds it into the .lz4.
// Readers go through lz4file::readDay(), which reads both.

// Format a past time with strftime (getTimestampString only does "now").
string fmtTimePoint(chrono::system_clock::time_point t, const char* fmt) {
    time_t tt = chrono::system_clock::to_time_t(t);
    tm local{};
#ifdef _WIN32
    if (localtime_s(&local, &tt) != 0) return "";
#else
    if (!localtime_r(&tt, &local)) return "";
#endif
    char buf[40];
    if (strftime(buf, sizeof(buf), fmt, &local) == 0) return "";
    return buf;
}

// "heartbeat-YYYY-MM-DD.jsonl" / "log-..." / "alert-..." (or the same +
// ".lz4") -> the length of its prefix; 0 for any other name.
size_t dailyPrefixLen(const string& n) {
    size_t ps = 0;
    if (n.rfind("heartbeat-", 0) == 0) ps = 10;
    else if (n.rfind("log-", 0) == 0) ps = 4;
    else if (n.rfind("alert-", 0) == 0) ps = 6;
    else return 0;
    if (n.size() == ps + 10 + 6 && n.compare(ps + 10, 6, ".jsonl") == 0) return ps;
    if (n.size() == ps + 10 + 10 && n.compare(ps + 10, 10, ".jsonl.lz4") == 0) return ps;
    return 0;
}

// App ids become directory names — restrict to a safe charset.
bool validAppId(const string& id) { return proto::validId(id); }

} // namespace serveimpl
