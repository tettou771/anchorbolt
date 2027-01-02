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
#include <iomanip>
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

fs::path appContentDir(const fs::path& dataDir, const string& id) {
    return dataDir / "apps" / id;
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
    return dataDir / "state" / "approvals.json";
}

fs::path decisionsDir(const fs::path& dataDir) {
    return dataDir / "state" / "approval-decisions";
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
    ing.cap = logcap::fromJson(j.value("day", Json()));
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
        if (r->contains("cap")) {
            run = 0; runSrc.clear();
            tm time{};
            time.tm_isdst = -1;
            istringstream stamp(jsafe::str(jsafe::object(*r, "cap"), "day") + " " + jsafe::str(*r, "at"));
            stamp >> get_time(&time, "%Y-%m-%d %H:%M:%S");
            logcap::readMarker(ing.cap, *r, stamp.fail() ? 0 : (int64_t)mktime(&time));
            return;
        }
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
    Json day = logcap::toJson(ing.cap);
    if (!day.is_null()) j["day"] = std::move(day);
    return savePosCopies(appDir, "logpos", j, ing.files, sync);
}

// A stored log row as text: one line (line breaks, control characters but the tab,
// and the direction marks and zero-width characters msgtext::clean removes become
// spaces, so that a text cannot be shown ahead of its tag), tagged [server] for the server's own rows (only they have
// "cap"); a venue's row is always [app] or [sup].
string logRowText(const Json& row) {
    string text = jsafe::str(row, "text");
    string src = jsafe::str(row, "src", "app");
    if (row.contains("cap")) {
        src = "server";
        if (text.rfind("[server] ", 0) == 0) text.erase(0, 9);
    }
    string input = "[" + src + "] " + text, out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size();) {
        unsigned char ch = (unsigned char)input[i];
        auto at = [&](size_t k) { return i + k < input.size() ? (unsigned char)input[i + k] : 0; };
        size_t control = 0;
        if ((ch < 0x20 && ch != '\t') || ch == 0x7f) control = 1;
        else if (ch == 0xc2 && at(1) >= 0x80 && at(1) <= 0x9f) control = 2;      // C1
        else if (ch == 0xd8 && at(1) == 0x9c) control = 2;                       // U+061C
        else if (ch == 0xe2 && at(1) == 0x80 &&                                  // U+200B, 200E/F, 2028-202E
                 (at(2) == 0x8b || at(2) == 0x8e || at(2) == 0x8f || (at(2) >= 0xa8 && at(2) <= 0xae))) control = 3;
        else if (ch == 0xe2 && at(1) == 0x81 && at(2) >= 0xa6 && at(2) <= 0xa9) control = 3;   // U+2066-2069
        else if (ch == 0xef && at(1) == 0xbb && at(2) == 0xbf) control = 3;      // U+FEFF
        if (control) { out += ' '; i += control; }
        else out += input[i++];
    }
    return out;
}

namespace {
// Caller holds the app's ingest lock. Only possible marker rows need parsing.
LogClear countTodaysLog(const fs::path& appDir, const string& date) {
    LogClear out;
    out.day = date;
    fs::path path = appDir / ("log-" + date + ".jsonl");
    auto count = [&](istream& in) {
        string line;
        while (getline(in, line)) {
            out.bytes += line.size() + (in.eof() ? 0 : 1);
            if (line.empty()) continue;
            if (line.find("\"cap\"") != string::npos) {
                Json row = jsafe::parse(line, jsafe::kMaxStoredNesting);
                if (row.is_object() && row.contains("cap")) continue;
            }
            ++out.lines;
        }
        return !in.bad();
    };
    error_code ec;
    bool packed = fs::exists(path.string() + ".lz4", ec);
    bool ok = !ec;
    if (ok && packed) {
        istringstream in(lz4file::readDay(path));
        ok = count(in);
    } else if (ok) {
        bool exists = fs::exists(path, ec);
        ok = !ec;
        if (ok && exists) {
            ifstream in(path, ios::binary);
            ok = in && count(in);
        }
    }
    if (!ok) { out.status = 500; out.error = "could not read today's log"; }
    if (!out.lines) out.bytes = 0;
    return out;
}

bool knownLogApp(const string& id, LogClear& out) {
    lock_guard<mutex> lock(g_appsMutex);
    if (g_apps.count(id)) return true;
    out.status = 404;
    out.error = "unknown app '" + id + "'";
    return false;
}
}

// What a clear would delete now.
LogClear todaysLog(const fs::path& dataDir, const string& id) {
    LogClear out;
    if (!knownLogApp(id, out)) return out;
    auto ing = logIngestFor(id);
    lock_guard<mutex> lock(ing->m);
    return countTodaysLog(appContentDir(dataDir, id), localStampMs(nowUnixMs(), "%Y-%m-%d"));
}

// Replace today's stored log by one row that says who cleared it. The venue's
// position stays, so it sends nothing again.
LogClear clearTodaysLog(const fs::path& dataDir, const string& id, const string& day, const string& by) {
    LogClear out;
    if (!knownLogApp(id, out)) return out;
    auto ing = logIngestFor(id);
    unique_lock<mutex> lock(ing->m);
    fs::path dir = appContentDir(dataDir, id);
    loadLogPos(dir, id, *ing);
    int64_t now = nowUnixMs();
    out.day = localStampMs(now, "%Y-%m-%d");
    string at = localStampMs(now, "%H:%M:%S");
    finishLogDay(dir, id, *ing, out.day);
    if (day != out.day) { out.status = 409; out.error = "day_changed"; return out; }
    out = countTodaysLog(dir, out.day);
    if (out.status != 200 || (!out.lines && !ing->cap.day.app.full && !ing->cap.day.sup.full)) return out;

    string name = "log-" + out.day + ".jsonl";
    fs::path path = dir / name;
    error_code ec;
    auto perms = fs::status(path, ec).permissions();
    if (ec && ec != errc::no_such_file_or_directory) {
        out.status = 500; out.error = "could not read today's log permissions"; return out;
    }
    auto old = ing->cap;
    auto fail = [&](const string& error) {
        ing->cap = old;
        if (!saveLogPos(dir, *ing, PosSync::Dir))
            logWarning("anchorbolt") << "could not write " << (dir / "logpos.json").string();
        out.status = 500; out.error = error;
        return out;
    };
    logcap::reopen(ing->cap.day);
    Json row = logcap::cleared(ing->cap.day, at, by, out.bytes, out.lines);
    string data = dumpSafeRow(row);
    if (!saveLogPos(dir, *ing, ing->files.any ? PosSync::File : PosSync::Dir))
        return fail("could not checkpoint log positions before clearing");
    // A crash leaves the positions and open cap checkpointed. Before replacement,
    // remaining plain rows may close the cap again; after it, replaying the clear
    // row changes neither. A packed part moved aside is hidden from readers, and a
    // leftover goes with the stale temp files of packDailyFiles, which finds it by
    // the ".jsonl.lz4.tmp" in its name: keep that part of the name.
    fs::path packed = path.string() + ".lz4", aside = packed.string() + ".tmpclear";
    bool hasPacked = fs::exists(packed, ec);
    if (ec) return fail("could not check today's packed log");
    if (hasPacked) {
        fs::rename(packed, aside, ec);
        if (ec) return fail("could not move today's packed log before clearing");
    }
    if (!fileutil::writeAtomic(path, data)) {
        if (hasPacked) {
            fs::rename(aside, packed, ec);
            if (ec) logWarning("anchorbolt") << "could not restore " << packed.string() << " after failed clear";
        }
        return fail("could not clear today's log");
    }
    if (perms != fs::perms::unknown) {
        fs::permissions(path, perms, ec);
        if (ec) logWarning("anchorbolt") << "could not restore permissions on " << path.string();
    }
    if (hasPacked) {
        fs::remove(aside, ec);
        if (ec) logWarning("anchorbolt") << "could not remove " << aside.string() << " after clearing";
    }
    ing->files.sizes[name] = data.size();
    if (!saveLogPos(dir, *ing, PosSync::Dir))
        logWarning("anchorbolt") << "could not write " << (dir / "logpos.json").string();
    {
        lock_guard<mutex> appsLock(g_appsMutex);
        auto it = g_apps.find(id);
        if (it != g_apps.end()) {
            it->second.logs.clear();
            it->second.preloaded = true;
            appendLogRing(it->second, {row});
            copyLogCap(it->second, *ing, out.day);
        }
    }
    uint64_t dropped = logcap::totals(ing->cap.day).lines;
    out.cleared = true;
    lock.unlock();
    string text = "today's log cleared by " + by + ": " + logcap::amountText(out.bytes) + ", " +
                  logcap::countText(out.lines) + (out.lines == 1 ? " line" : " lines");
    if (dropped) text += " (" + logcap::countText(dropped) +
                         (dropped == 1 ? " line had not been stored)" : " lines had not been stored)");
    logNotice("anchorbolt") << "'" << id << "': " << text;
    serveEvent(dataDir, id, "log-clear", text);
    return out;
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
                                      j.value("src", "app"), j.value("text", ""), "", j.value("cap", Json())});
        } catch (...) {}
    }
}

// Append stored rows to the bounded ring; caller holds g_appsMutex.
void appendLogRing(AppState& st, const vector<Json>& rows) {
    for (const auto& row : rows) {
        st.logs.push_back(LogLine{st.nextLogSeq++, jsafe::str(row, "at"), jsafe::str(row, "src"),
                                 jsafe::str(row, "text"), "", row.value("cap", Json())});
        if (st.logs.size() > kLogRingSize) st.logs.pop_front();
    }
}

// Refresh the app's read-only view; caller holds ingest and app locks.
void copyLogCap(AppState& st, const LogIngest& ing, const string& date) {
    st.logCap.date = date;
    auto size = ing.files.sizes.find("log-" + date + ".jsonl");
    st.logCap.bytes = size == ing.files.sizes.end() ? 0 : size->second;
    st.logCap.state = ing.cap;
    st.logCap.venueKeeps.reset();
    for (auto& [src, pos] : ing.pos) {
        if (!st.logCap.venueKeeps) st.logCap.venueKeeps = true;
        if (pos.first.rfind(src == "app" ? "app-mem-" : "anchorbolt-mem-", 0) == 0)
            st.logCap.venueKeeps = false;
    }
}

// Startup only: read the position copy and today's size without recovery or writes.
void seedLogCaps(const fs::path& dataDir) {
    string date = getTimestampString("%Y-%m-%d");
    for (auto& [id, st] : g_apps) {
        auto dir = appContentDir(dataDir, id);
        bool found = false;
        Json j = loadPosCopies(dir, "logpos", found);
        LogIngest ing;
        if (j.is_object()) {
            ing.cap = logcap::fromJson(j.value("day", Json()));
            for (const char* src : {"app", "sup"}) {
                string file = jsafe::str(jsafe::object(j, src), "file");
                if (!file.empty()) ing.pos[src] = {file, 0};
            }
        }
        error_code ec;
        string name = "log-" + date + ".jsonl";
        uint64_t size = fs::file_size(dir / name, ec);
        if (!ec) ing.files.sizes[name] = size;
        copyLogCap(st, ing, date);
    }
}

namespace {
time_t nextLocalMidnight(time_t wall) {
    tm next{};
#ifdef _WIN32
    localtime_s(&next, &wall);
#else
    localtime_r(&wall, &next);
#endif
    ++next.tm_mday;
    next.tm_hour = next.tm_min = next.tm_sec = 0;
    next.tm_isdst = -1;
    return mktime(&next);
}
}

// The time zone in force at that moment, for a text: "JST". Windows' zone names
// are long and localized, so no name there.
static string zoneTextAt(int64_t ms) {
    string abbreviation;
#ifndef _WIN32
    abbreviation = localStampMs(ms, "%Z");
#endif
    return logcap::zoneText(abbreviation, localStampMs(ms, "%z"));
}

// The time zone of a local date ("YYYY-MM-DD"), by its noon.
string dayZoneText(const string& day) {
    tm noon{};
    if (sscanf(day.c_str(), "%4d-%2d-%2d", &noon.tm_year, &noon.tm_mon, &noon.tm_mday) != 3)
        return logcap::zoneText("", "");
    noon.tm_year -= 1900;
    --noon.tm_mon;
    noon.tm_hour = 12;
    noon.tm_isdst = -1;
    time_t t = mktime(&noon);
    return t == (time_t)-1 ? logcap::zoneText("", "") : zoneTextAt((int64_t)t * 1000);
}

// When today's log ends, for a text: "00:00 JST".
string logDayEndText(int64_t now) {
    return "00:00 " + zoneTextAt((int64_t)nextLocalMidnight((time_t)(now / 1000)) * 1000);
}

// Describe today's cap from the app snapshot without touching disk.
Json logCapJson(const AppState& st, chrono::system_clock::time_point now) {
    string date = fmtTimePoint(now, "%Y-%m-%d");
    const auto& view = st.logCap;
    const auto& day = view.state.day;
    bool current = day.date == date;
    bool closed = current && logcap::full(day, g_maxLogBytesPerDay);
    Json j = {{"day", date}, {"bytes", view.date == date ? view.bytes : 0},
              {"limitBytes", g_maxLogBytesPerDay}, {"full", closed},
              {"resetsAt", (int64_t)nextLocalMidnight(chrono::system_clock::to_time_t(now))},
              {"resetsText", logDayEndText((int64_t)chrono::system_clock::to_time_t(now) * 1000)}};
    if (closed) {
        j["since"] = day.since;
        j["sinceText"] = localStampMs(day.since * 1000, "%H:%M") + " " + zoneTextAt(day.since * 1000);
    }
    if (current) {
        Json dropped = logcap::notStored(day);
        if (!dropped.is_null()) { dropped.erase("limitBytes"); j["notStored"] = std::move(dropped); }
    }
    if (view.venueKeeps) j["venueKeeps"] = *view.venueKeeps;
    return j;
}

// Finish and roll the day; caller holds the ingest lock with positions loaded.
void finishLogDay(const fs::path& appDir, const string& id, LogIngest& ing, const string& date) {
    vector<Json> rows;
    auto writeTotal = [&] {
        if (!ing.cap.ended) return;
        Json row = logcap::total(*ing.cap.ended);
        string name = "log-" + ing.cap.ended->date + ".jsonl";
        string data = dumpSafeRow(row);
        uintmax_t end = 0;
        if (!fileutil::appendDurable(appDir / name, data, &end)) {
            if (!ing.totalFailing)
                logWarning("anchorbolt") << "'" << id << "': cannot append daily log total to " << name << "; will retry";
            ing.totalFailing = true;
            return;
        }
        ing.totalFailing = false;
        ing.files.sizes[name] = end;
        ing.files.sinceCheckpoint += data.size();
        ing.cap.ended.reset();
        logNotice("anchorbolt") << "'" << id << "': " << jsafe::str(row, "text");
        rows.push_back(std::move(row));
    };
    writeTotal();
    if (auto lost = logcap::roll(ing.cap, date)) {
        logWarning("anchorbolt") << "'" << id << "': giving up unwritten daily log total for " << lost->date;
        ing.totalFailing = false;
    }
    writeTotal();
    if (!rows.empty() &&
        !saveLogPos(appDir, ing, ing.files.sinceCheckpoint >= kCheckpointBytes ? PosSync::File : PosSync::None))
        logWarning("anchorbolt") << "could not write " << (appDir / "logpos.json").string();
    lock_guard<mutex> lock(g_appsMutex);
    auto it = g_apps.find(id);
    if (it != g_apps.end()) {
        if (it->second.preloaded) appendLogRing(it->second, rows);
        copyLogCap(it->second, ing, date);
    }
}

// Finish quiet apps' days using a date sampled under their ingest lock.
void pruneLogCap(const fs::path& appDir) {
    string id = appDir.filename().string();
    if (!validAppId(id)) return;
    shared_ptr<LogIngest> ing;
    {
        lock_guard<mutex> lock(g_logIngestMutex);
        auto it = g_logIngest.find(id);
        if (it != g_logIngest.end()) ing = it->second;
    }
    unique_lock<mutex> lock;
    if (ing) lock = unique_lock<mutex>(ing->m);
    if (!ing || !ing->loaded) {
        bool found = false;
        Json j = loadPosCopies(appDir, "logpos", found);
        if (!j.is_object() || !j.contains("day")) return;
        if (!ing) {
            ing = logIngestFor(id);
            lock = unique_lock<mutex>(ing->m);
        }
    }
    loadLogPos(appDir, id, *ing);
    finishLogDay(appDir, id, *ing, getTimestampString("%Y-%m-%d"));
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
