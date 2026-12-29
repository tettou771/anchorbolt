// =============================================================================
// anchorbolt-server serve — record ingest (Records.h) and server-made events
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

constexpr size_t kMaxImagesPerApp = 32;

int64_t messageSteadyMs(chrono::steady_clock::time_point now) {
    return max<int64_t>(1, chrono::duration_cast<chrono::milliseconds>(now.time_since_epoch()).count());
}

string messageSummaryText(const msglimit::Summary& sum, int64_t now) {
    string today = localStampMs(now, "%Y-%m-%d");
    bool madeToday = localStampMs(sum.madeFirstMs, "%Y-%m-%d") == today &&
                     localStampMs(sum.madeLastMs, "%Y-%m-%d") == today;
    const char* madeFormat = madeToday ? "%H:%M:%S" : "%Y-%m-%d %H:%M:%S";
    return to_string(sum.alerts + sum.notes) + " messages not shown (limit " +
           to_string(g_messagesPerMin) + "/min): " + to_string(sum.alerts) + " alert, " +
           to_string(sum.notes) + " note; received " +
           localStampMs(sum.receivedFirstMs, "%H:%M:%S") + "-" +
           localStampMs(sum.receivedLastMs, "%H:%M:%S") + ", made " +
           localStampMs(sum.madeFirstMs, madeFormat) + "-" + localStampMs(sum.madeLastMs, madeFormat);
}

// Record kinds this server knows; any other kind is kept as opaque files
// (other/<kind>/) under these caps, never notified.
constexpr size_t kMaxOtherKindsPerApp = 16;

// Tool name as people know it.
string rdToolName(const string& tool) {
    if (tool == rdesk::kRustDesk) return "RustDesk";
    if (tool == rdesk::kAnyDesk) return "AnyDesk";
    if (tool == rdesk::kTeamViewer) return "TeamViewer";
    if (tool == rdesk::kChromeRd) return "Chrome Remote Desktop";
    return tool;
}

// Event texts for IDs that differ from the last valid ID seen for the same
// tool (a report in between without an ID does not reset it); `lastIds` is
// updated. A tool seen with an ID for the first time is not a change. The
// text names no ID: events reach the event log, the fleet MCP and
// notification sinks, the IDs only the remote desktop panel.
vector<string> rdIdChanges(map<string, string>& lastIds, const Json& report) {
    vector<string> out;
    for (auto& a : report) {
        string tool = jsafe::str(a, "tool"), id = jsafe::str(a, "id");
        if (id.empty()) continue;
        string& last = lastIds[tool];
        if (!last.empty() && last != id)
            out.push_back(rdToolName(tool) + " ID changed; see the app's remote desktop panel"
                          " (a machine made from the same disk image gets a new RustDesk ID;"
                          " if nobody expected this, check the machine before connecting)");
        last = id;
    }
    return out;
}

// Caller holds ing.m.
void logGoneSeqs(const string& id, RecIngest& ing, int64_t steadyMs, bool flush) {
    if (auto g = ing.goneLog.take(steadyMs, flush))
        logWarning("anchorbolt") << "'" << id << "': the venue declared " << g->count << " seq(s) in " << g->lo
                                 << ".." << g->hi << " as gone; they count as settled without a record";
    if (auto text = ing.omittedLog.take(steadyMs, flush))
        logWarning("anchorbolt") << "'" << id << "': " << *text;
}

IngestReply ingestRecords(const fs::path& dataDir, const string& id, const string& spool,
                          uint64_t from, int64_t sentAtMs, vector<InRecord>& recs,
                          const recgaps::Ranges& gone, uint64_t highestSeq) {
    const int64_t arrival = nowUnixMs();
    const auto steadyNow = chrono::steady_clock::now();
    const fs::path dir = appContentDir(dataDir, id);

    // One app's records are serialized here; g_appsMutex is taken only for
    // the in-memory state, never across the disk work.
    auto ing = recIngestFor(id);
    lock_guard<mutex> ingLock(ing->m);
    error_code ec;
    fs::create_directories(dir, ec);
    loadRecPos(dir, id, *ing);
    // `gone` must end below a seq this spool has shown; refused before
    // anything of the request counts, a new spool included.
    uint64_t highest = max(highestSeq, ing->spool == spool ? ing->have.highest() : 0);
    const size_t rangeLimit = recgaps::maxRanges();
    const records::RangeSet empty;
    string err;
    if (!recgaps::belowKnown(gone, highest, err) ||
        !recgaps::gapsFit(ing->spool == spool ? ing->have : empty,
                         from, gone, rangeLimit, err)) {
        IngestReply out;
        out.status = 400;
        out.body = {{"message", err}};
        return out;
    }
    bool hadSpool = ing->spool == spool && ing->have.highest() > 0;
    bool posDirty = false;
    bool noRow = false;   // a seq settled that no data row tells (see "ingest positions")
    if (ing->spool != spool) {
        if (!ing->spool.empty())
            logNotice("anchorbolt") << "'" << id << "' sends records from a new spool (" << spool
                                    << ", was " << ing->spool << "); its sequence starts over";
        ing->spool = spool;
        ing->have.clear();
        // Durable before the new spool's first row: rows read back after a
        // crash must never be counted against the old spool.
        if (!saveRecPos(dir, *ing, PosSync::Dir))
            logWarning("anchorbolt") << "could not write " << (dir / "recpos.checkpoint.json").string();
    }
    // What the venue says it does not have counts as settled: only seqs not
    // held yet are added, nothing stored changes.
    recgaps::Gap declared, dropped;   // settled here without having been received
    for (auto& [a, b] : gone) recgaps::settle(ing->have, a, b, declared);
    if (declared.count > 0) posDirty = noRow = true;
    ing->goneLog.add(declared);
    logGoneSeqs(id, *ing, messageSteadyMs(steadyNow));
    // Seqs below `from` are gone from the venue: nothing more will come for
    // them, so count them as settled (keeps the set one range).
    if (from > 1 && ing->have.contiguous() < from - 1) {
        uint64_t c = ing->have.contiguous();
        if (c > 0)
            logWarning("anchorbolt") << "'" << id << "': records " << c + 1 << ".." << from - 1
                                     << " are not counted as received here, and the venue does not send them any more";
        recgaps::settle(ing->have, 1, from - 1, dropped);
        posDirty = noRow = true;
    }

    // Records that would start one range too many are left out of the request.
    vector<uint64_t> seqs;
    for (auto& r : recs) if (r.seq > 0) seqs.push_back(r.seq);
    const auto leftOut = recgaps::overLimit(ing->have, std::move(seqs), rangeLimit);

    struct Todo { InRecord* r; int64_t t; };
    vector<Todo> todo;
    vector<uint64_t> refused;
    uint64_t omitted = 0;
    records::RangeSet batch;   // seqs taken from this request (a seq twice = once)
    // The per-app caps count what this request adds too (new image names,
    // new unknown kinds), not only what is stored already.
    set<string> newNames, newKinds;
    {
        // Unknown kinds stored before this serve started count toward the
        // cap: read once per app from other/<kind>/ (count = files there,
        // atMs 0 = not known).
        lock_guard<mutex> lock(g_appsMutex);
        auto& st = g_apps[id];
        if (!st.otherSeeded) {
            st.otherSeeded = true;
            for (auto& k : fs::directory_iterator(dir / "other", ec)) {
                string kind = k.path().filename().string();
                if (!k.is_directory(ec) || !validAppId(kind)) continue;
                uint64_t n = 0;
                for (auto& f : fs::directory_iterator(k.path(), ec)) { (void)f; ++n; }
                if (n == 0) continue;
                auto& o = st.otherKinds[kind];
                o.second += n;
            }
        }
    }
    for (auto& r : recs) {
        if (binary_search(leftOut.begin(), leftOut.end(), r.seq)) continue;
        if (r.seq == 0 || ing->have.contains(r.seq) || batch.contains(r.seq)) continue;
        batch.add(r.seq);
        int64_t t = arrival - max<int64_t>(0, sentAtMs - r.atMs);
        string why;
        if (r.kind == "heartbeat") {
            if (!r.data.is_object()) why = "heartbeat without a health object";
            else {
                // The remote desktop report is a record of its own (kind
                // remote-desktop) and never reaches the heartbeat history,
                // even from rows an older venue build spooled.
                r.data.erase("remoteDesktop");
                if (auto v = r.data.find("venue"); v != r.data.end() && v->is_object())
                    v->erase("remoteDesktop");
            }
        } else if (r.kind == "event") {
            string ev = jsafe::str(r.data, "event");
            if (ev.empty() || ev.size() > 32 || !validAppId(ev)) why = "invalid event type";
            else if (jsafe::str(r.data, "text").empty()) why = "event without text";
        } else if (r.kind == "remote-desktop") {
            if (!r.data.is_array()) why = "remote desktop report is not a JSON array";
            // Kept (checked) only while links are shown; never written to
            // history.
            else r.data = rdesk::sanitize(r.data);
        } else if (r.kind == "thumb" || r.kind == "image") {
            if (r.size == 0) why = "empty image";
            else if (r.size > kMaxImageBytes)
                why = to_string(r.size) + " bytes exceeds the " + to_string(kMaxImageBytes) + " byte limit";
            else if (r.kind == "image" && !validAppId(r.name))
                why = "invalid image name";
            else if (r.kind == "image") {
                lock_guard<mutex> lock(g_appsMutex);
                auto& st = g_apps[id];
                if (!st.images.count(r.name) && !newNames.count(r.name)) {
                    if (st.images.size() + newNames.size() >= kMaxImagesPerApp)
                        why = "the app already has " + to_string(kMaxImagesPerApp) + " named images";
                    else
                        newNames.insert(r.name);
                }
            }
        } else {
            // A kind this server does not know: kept as an opaque file.
            if (!validAppId(r.kind)) why = "invalid kind name";
            else if (r.size > kMaxImageBytes)
                why = to_string(r.size) + " bytes exceeds the " + to_string(kMaxImageBytes) + " byte limit";
            else {
                lock_guard<mutex> lock(g_appsMutex);
                auto& st = g_apps[id];
                if (!st.otherKinds.count(r.kind) && !newKinds.count(r.kind)) {
                    if (st.otherKinds.size() + newKinds.size() >= kMaxOtherKindsPerApp)
                        why = "the app already has " + to_string(kMaxOtherKindsPerApp) + " unknown kinds";
                    else
                        newKinds.insert(r.kind);
                }
            }
        }
        if (!why.empty()) {
            // Never acceptable: settled as refused so the venue moves on.
            // kind and name come from the venue: printable ASCII only in the log.
            auto clean = [](const string& v) {
                string o;
                for (unsigned char c : v.substr(0, 64)) o += (c >= 0x20 && c < 0x7f) ? (char)c : '?';
                return o;
            };
            if (r.size == 0 && (r.kind == "thumb" || r.kind == "image") && r.omitted == "too_large") {
                ++omitted;
                ing->omittedLog.add(r.omittedSize);
            } else logWarning("anchorbolt") << "record " << r.seq << " (" << clean(r.kind)
                                     << (r.name.empty() ? string() : " '" + clean(r.name) + "'")
                                     << ") from '" << id << "' refused: " << why;
            refused.push_back(r.seq);
            continue;
        }
        todo.push_back({&r, t});
    }

    logGoneSeqs(id, *ing, messageSteadyMs(steadyNow));
    records::RangeSet stored;
    vector<pair<uint64_t, int64_t>> admittedMessages;   // seq -> admission window
    optional<msglimit::Summary> messageSummary;
    optional<string> missingNote;
    {
        // Over-limit messages are settled without a row, so the venue can
        // discard them. Preserve request order and checkpoint their seqs.
        lock_guard<mutex> lock(g_appsMutex);
        auto& st = g_apps[id];
        int64_t now = messageSteadyMs(steadyNow);
        todo.erase(remove_if(todo.begin(), todo.end(), [&](const Todo& d) {
            const InRecord& r = *d.r;
            string ev = jsafe::str(r.data, "event");
            if (msglimit::admit(st.messages, r.kind, ev,
                               g_messagesPerMin, g_messageWindowMs, now, arrival, d.t)) {
                if (g_messagesPerMin > 0 && msglimit::isMessage(r.kind, ev))
                    admittedMessages.emplace_back(r.seq, st.messages.windowStartMs);
                return false;
            }
            stored.add(r.seq);
            noRow = true;
            return true;
        }), todo.end());
        messageSummary = msglimit::take(st.messages, g_messageWindowMs, now);
        // Declared seqs were never records: counted, no note. The first request
        // of a spool says nothing about what this server missed.
        st.settledGone.add(declared);
        st.settledOmitted += min(omitted, UINT64_MAX - st.settledOmitted);
        if (hadSpool) {
            st.settledFrom.add(dropped);
            st.missing.add(spool, dropped);
        }
        missingNote = st.missing.take(now);
    }

    // Rows per daily file (named by the corrected time), then the images.
    map<fs::path, pair<string, vector<uint64_t>>> rows;
    const string tag = spoolTag(ing->spool);
    vector<Todo> images;
    for (auto& d : todo) {
        const InRecord& r = *d.r;
        string at = localStampMs(d.t, "%Y-%m-%dT%H:%M:%S");
        string day = localStampMs(d.t, "%Y-%m-%d");
        if (r.kind == "heartbeat") {
            auto& g = rows[dir / ("heartbeat-" + day + ".jsonl")];
            g.first += dumpSafeRow(Json{{"at", at}, {"seq", r.seq}, {"sp", tag}, {"health", r.data}});
            g.second.push_back(r.seq);
        } else if (r.kind == "event") {
            auto& g = rows[dir / ("alert-" + day + ".jsonl")];
            Json row = {{"at", at}, {"seq", r.seq}, {"sp", tag},
                        {"event", jsafe::str(r.data, "event")}, {"text", jsafe::str(r.data, "text")}};
            string origin = jsafe::str(r.data, "origin");
            if (!origin.empty()) row["origin"] = origin;
            g.first += dumpSafeRow(row);
            g.second.push_back(r.seq);
        } else if (r.kind == "remote-desktop") {
            stored.add(r.seq);   // in memory only (persisted with the registry)
            noRow = true;
        } else {
            images.push_back(d);   // thumb / image / other kinds: one file each
        }
    }
    bool failed = false;
    auto writeFailed = [&](const fs::path& p) {
        failed = true;
        if (!ing->writeFailing) {
            ing->writeFailing = true;
            logError("anchorbolt") << "records from '" << id << "' NOT stored: cannot write "
                                   << p.string() << " (disk full or not writable);"
                                   << " the venue keeps them and sends them again";
        }
    };
    for (auto& [path, g] : rows) {
        uintmax_t end = 0;
        if (!fileutil::appendDurable(path, g.first, &end)) { writeFailed(path); break; }
        ing->files.sizes[path.filename().string()] = end;
        ing->files.sinceCheckpoint += g.first.size();
        for (uint64_t s : g.second) stored.add(s);
    }
    // Images: a frame byte-identical to the newest one we hold and newer than
    // it is a static screen; it is acknowledged without a new file (the
    // scrubber holds the previous frame across the gap). Older frames (a
    // backlog) are always written.
    for (auto& d : images) {
        if (failed) break;
        const InRecord& r = *d.r;
        if (r.kind != "thumb" && r.kind != "image") {
            // Another kind: other/<kind>/<stamp>-<seq>.bin, opaque.
            fs::path odir = dir / "other" / r.kind;
            fs::create_directories(odir, ec);
            fs::path p = odir / (localStampMs(d.t, "%Y%m%d-%H%M%S") + "-" + to_string(r.seq) + ".bin");
            if (!fileutil::writeAtomic(p, string(r.bytes ? r.bytes : "", r.size))) { writeFailed(p); break; }
            stored.add(r.seq);
            noRow = true;
            continue;
        }
        bool dup = false;
        {
            lock_guard<mutex> lock(g_appsMutex);
            auto& st = g_apps[id];
            const vector<unsigned char>* last = &st.thumb;
            int64_t lastMs = st.thumbMs;
            if (r.kind == "image") {
                auto it = st.images.find(r.name);
                last = it != st.images.end() ? &it->second.jpeg : nullptr;
                lastMs = it != st.images.end() ? it->second.atMs : 0;
            }
            dup = last && d.t >= lastMs && last->size() == r.size &&
                  memcmp(last->data(), r.bytes, r.size) == 0;
        }
        if (!dup) {
            fs::path idir = r.kind == "thumb" ? dir / "thumbs" : dir / "images" / r.name;
            fs::create_directories(idir, ec);
            fs::path p = idir / (localStampMs(d.t, "%Y%m%d-%H%M%S") + ".jpg");
            if (!fileutil::writeAtomic(p, string(r.bytes, r.size))) { writeFailed(p); break; }
        }
        stored.add(r.seq);
        noRow = true;
    }
    if (!failed && ing->writeFailing) {
        ing->writeFailing = false;
        logNotice("anchorbolt") << "records from '" << id << "' are being stored again";
    }
    for (auto& x : stored.r) ing->have.add(x.first, x.second);
    for (uint64_t s : refused) ing->have.add(s);
    if (!refused.empty()) noRow = true;
    if (!stored.r.empty() || !refused.empty()) posDirty = true;
    // A checkpoint that could not be written is tried again, also when this
    // request settles nothing new (the same `from` or `gone` sent once more).
    if (!failed && ing->files.owed) posDirty = true;
    // The records are on disk, so they are acknowledged even if the position
    // file cannot be written: a stale position costs duplicates, never loss.
    // Rows are read back after a crash, so only what has none needs the
    // fsynced checkpoint.
    PosSync sync = noRow || ing->files.sinceCheckpoint >= kCheckpointBytes ? PosSync::File
                                                                          : PosSync::None;
    if (posDirty && !saveRecPos(dir, *ing, sync))
        logWarning("anchorbolt") << "could not write " << (dir / "recpos.json").string();

    const uint64_t contiguous = ing->have.contiguous();
    const uint64_t missing = contiguous == UINT64_MAX ? UINT64_MAX : contiguous + 1;
    const int64_t steadyMs = messageSteadyMs(steadyNow);
    auto logDue = [&](optional<int64_t>& last) {
        if (last && steadyMs - *last < 3600 * 1000) return false;
        last = steadyMs;
        return true;
    };
    if (ing->have.r.size() > rangeLimit / 2 && logDue(ing->rangesLogMs))
        logWarning("anchorbolt") << "'" << id << "': received records are in " << ing->have.r.size()
                                 << " separate ranges (at most " << rangeLimit << "); the lowest missing seq is "
                                 << missing << ": the venue has records it has not delivered";
    if (!leftOut.empty() && logDue(ing->rangeLimitLogMs))
        logWarning("anchorbolt") << "'" << id << "': " << leftOut.size()
                                 << " record(s) not stored: the limit of " << rangeLimit
                                 << " separate ranges is reached; the lowest missing seq is " << missing;

    // In-memory state and notifications for what was stored.
    vector<pair<string, string>> notifyNow;   // (event, text)
    vector<string> rdEvents;
    {
        lock_guard<mutex> lock(g_appsMutex);
        auto& st = g_apps[id];
        st.settledRanges = ing->have.r.size();
        // Failed and unattempted rows will be resent. Never charge them
        // twice, or undo an admission in a newer window.
        for (auto& [seq, window] : admittedMessages)
            if (!stored.contains(seq)) msglimit::unadmit(st.messages, window);
        preloadAppLogs(dataDir, id, st);   // seed the log ring on first contact
        if (sentAtMs > 0) st.clockSkewSec = (int)((sentAtMs - arrival) / 1000);
        for (auto& d : todo) {
            const InRecord& r = *d.r;
            if (!stored.contains(r.seq)) continue;
            if (d.t > st.aliveMs) {
                st.aliveMs = d.t;
                st.lastSeenUnix = d.t / 1000;
                st.lastSeen = steadyNow - chrono::milliseconds(arrival - d.t);
                st.offlineUntilReport = false;   // a report: a restored offline may end now
            }
            const unsigned char* b = (const unsigned char*)r.bytes;
            if (r.kind == "heartbeat") {
                if (d.t >= st.healthMs) {
                    st.health = r.data;
                    st.healthMs = d.t;
                    st.responding = r.responding;
                    st.screenshots = r.screenshots;
                    st.refuses = r.refuses;
                }
            } else if (r.kind == "remote-desktop") {
                if (g_rdLinks && d.t >= st.remoteDesktopMs) {
                    for (auto& t : rdIdChanges(st.rdLastIds, r.data)) rdEvents.push_back(t);
                    st.remoteDesktop = r.data;
                    st.remoteDesktopMs = d.t;
                }
            } else if (r.kind == "thumb") {
                // A duplicate frame (a static screen, not stored again) counts
                // as received too: it moves thumbMs and adds a gap.
                if (d.t >= st.thumbMs) {
                    if (st.thumbSessMs > 0 && d.t > st.thumbSessMs) {
                        st.thumbGaps.push_back(d.t - st.thumbSessMs);
                        if (st.thumbGaps.size() > kThumbGapsKept) st.thumbGaps.pop_front();
                    }
                    st.thumbSessMs = d.t;
                    if (st.thumb.size() != r.size || memcmp(st.thumb.data(), b, r.size) != 0) {
                        st.thumb.assign(b, b + r.size);
                        ++st.thumbSeq;
                    }
                    st.thumbMs = d.t;
                }
            } else if (r.kind == "image") {
                auto& slot = st.images[r.name];
                if (d.t >= slot.atMs) {
                    if (slot.jpeg.size() != r.size || memcmp(slot.jpeg.data(), b, r.size) != 0) {
                        slot.jpeg.assign(b, b + r.size);
                        ++slot.seq;
                    }
                    slot.atMs = d.t;
                }
            } else if (r.kind != "event") {   // another kind: counted, never notified
                auto& o = st.otherKinds[r.kind];
                o.first = max(o.first, d.t);
                ++o.second;
            } else {   // event
                // LogLine.src carries the event type (restart/up/down/update/
                // stop/alert/note). Only incidents bump the wall badge — recoveries
                // and clean stops are list-only, or a normal day would glow red.
                string ev = jsafe::str(r.data, "event", "alert");
                string text = jsafe::str(r.data, "text");
                string origin = jsafe::str(r.data, "origin");
                st.alerts.push_back(LogLine{st.nextAlertSeq++,
                                            localStampMs(d.t, "%Y-%m-%dT%H:%M:%S"), ev, text, origin});
                if (st.alerts.size() > 100) st.alerts.pop_front();
                // A restart someone asked for is not an incident.
                bool asked = ev == "restart" && text.rfind("remote restart requested", 0) == 0;
                if ((ev == "restart" && !asked) || ev == "down" || ev == "alert") ++st.unackedAlerts;
                // A clean 'stop' announces the silence that follows: remember
                // it so the offline watcher can tell a planned shutdown from
                // a power cut.
                if (ev == "stop") st.lastStopUnix = max(st.lastStopUnix, d.t / 1000);
                if (ev == "note") continue;   // list-only, including old notes
                if (arrival - d.t <= (int64_t)g_notifyWithinSec * 1000) {
                    notifyNow.push_back({ev, ev == "alert" && origin == "cli" ? "send-message: " + text : text});
                } else {
                    // Too old to page about: counted into one summary per burst.
                    if (st.lateEvents.empty() || d.t < st.lateFirstMs) st.lateFirstMs = d.t;
                    if (st.lateEvents.empty() || d.t > st.lateLastMs) st.lateLastMs = d.t;
                    ++st.lateEvents[ev];
                    st.lateArrived = steadyNow;
                }
            }
        }
    }
    // Fan out to serve-side sinks too (fleet-wide notify config); the app's
    // own sinks fire independently — both configured = both deliver.
    for (auto& [ev, text] : notifyNow) serveNotify(dataDir, id, ev, text);

    IngestReply out;
    out.status = failed || !leftOut.empty() ? 507 : 200;
    out.body = {{"ok", out.status == 200}, {"spool", ing->spool},
                {"seq", contiguous}, {"ahead", ing->have.aheadJson()}};
    if (!refused.empty()) out.body["refused"] = refused;
    if (out.status == 507) {   // the error shape (Proto.h) plus what did get stored
        out.body["error"] = proto::kErrStorageFull;
        out.body["message"] = failed ? "the server could not store every record (disk full or not writable)" :
            to_string(leftOut.size()) + " record(s) not stored: this server keeps at most " +
            to_string(rangeLimit) + " separate ranges of received numbers per app; "
            "send the records that fill the gaps, from seq " + to_string(missing);
        out.body["version"] = kAnchorboltVersion;
    }
    out.rdEvents = std::move(rdEvents);
    out.messageSummary = std::move(messageSummary);
    out.missingNote = std::move(missingNote);
    return out;
}

// Late events of one app as a single notification, once its burst is over
// (nothing late for kLateQuietSec). Caller holds g_appsMutex; returns
// (event, text) or an empty event when there is nothing to send yet.
constexpr int kLateQuietSec = 10;

pair<string, string> takeLateSummary(AppState& st, chrono::steady_clock::time_point now) {
    if (st.lateEvents.empty() || now - st.lateArrived < chrono::seconds(kLateQuietSec))
        return {};
    int total = 0;
    string worst, parts;
    for (auto& [ev, n] : st.lateEvents) {
        total += n;
        if (worst.empty() || eventRank(ev) < eventRank(worst)) worst = ev;
        parts += (parts.empty() ? "" : ", ") + to_string(n) + " " + ev;
    }
    string text = to_string(total) + (total == 1 ? " event" : " events") + " from " +
                  localStampMs(st.lateFirstMs, "%Y-%m-%d %H:%M") + " to " +
                  localStampMs(st.lateLastMs, "%Y-%m-%d %H:%M") +
                  " arrived late (sent again after a connection gap) and were stored"
                  " without notifying: " + parts;
    st.lateEvents.clear();
    return {worst, text};
}

// An event the server records for an app itself (not sent by its venue): into
// the app's event list and daily event file, and out to the serve-side sinks,
// like one from the venue. "alert" counts on the wall badge.
void serveEvent(const fs::path& dataDir, const string& id, const string& ev, const string& text,
                const string& origin) {
    int64_t now = nowUnixMs();
    string at = localStampMs(now, "%Y-%m-%dT%H:%M:%S");
    fs::path dir = appContentDir(dataDir, id);
    {
        // Same file as the venue's events: append under the record lock,
        // after recovery has cut a torn last line (see "ingest positions").
        auto ing = recIngestFor(id);
        lock_guard<mutex> ingLock(ing->m);
        error_code ec;
        fs::create_directories(dir, ec);
        loadRecPos(dir, id, *ing);
        fs::path file = dir / ("alert-" + localStampMs(now, "%Y-%m-%d") + ".jsonl");
        Json data = {{"at", at}, {"event", ev}, {"text", text}};
        if (!origin.empty()) data["origin"] = origin;
        string row = dumpSafeRow(data);
        uintmax_t end = 0;
        if (fileutil::appendDurable(file, row, &end)) {
            ing->files.sizes[file.filename().string()] = end;
            ing->files.sinceCheckpoint += row.size();
        } else {
            logWarning("anchorbolt") << "could not write " << file.string();
        }
    }
    {
        lock_guard<mutex> lock(g_appsMutex);
        auto& st = g_apps[id];
        st.alerts.push_back(LogLine{st.nextAlertSeq++, at, ev, text, origin});
        if (st.alerts.size() > 100) st.alerts.pop_front();
        if (ev == "alert") ++st.unackedAlerts;
    }
    if (ev != "note")
        serveNotify(dataDir, id, ev, ev == "alert" && origin == "cli" ? "send-message: " + text : text);
}

void serveMessageSummary(const fs::path& dataDir, const string& id, const msglimit::Summary& sum) {
    serveEvent(dataDir, id, sum.type(), messageSummaryText(sum, nowUnixMs()), "server");
}

} // namespace serveimpl
