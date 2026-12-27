#pragma once

// Records: the wire shape shared by `start` (venue spool) and `serve`
// (ingest); protocol ranges and errors are in Proto.h, the framing in
// Frames.h, the whole wire in docs/PROTOCOL.md. Every heartbeat, event,
// thumbnail, status image and remote desktop report is a record with a
// sequence number and the venue time it was made; the venue spools it on
// disk before sending and deletes it once the server has stored or settled
// it.
//
//   POST /api/v/<app>/records   Content-Type: application/vnd.anchorbolt.frames
//     item 0: {"proto", "protoMin", "protoMax", "version", "spool", "from",
//              "sentAt", "gone"?}, no body; gone: [[a,b],...] inclusive holes
//     item n: {"seq", "at", "kind", "name"?, "event"?, "responding"?,
//              "screenshots"?, "refuses"?, "omitted"?, "size"?} + the record's body:
//       heartbeat       JSON {"app", "venue"}: the app's health reply (minus
//                       threadCpuSeconds) and the venue's own fields; no
//                       "app" while the app does not answer
//       event           JSON {"text"}; the event type is the header's "event"
//       thumb / image   the JPEG ("name": the status image's name); an empty
//                       body with omitted: "too_large", size: JPEG bytes
//                       settles an image the venue gave up sending
//       remote-desktop  the remote desktop report JSON (array)
//       anything else   stored as opaque bytes, never notified
//
// Reply (200, or 507 when the server could not store everything):
//   {"ok", "proto", "protoMin", "protoMax", "spool",
//    "seq":<every seq up to this is stored or settled>,
//    "ahead":[[a,b],...] (stored or settled ranges past seq),
//    "refused":[seq...]}
// Settled without being stored: a refused record, a seq below "from", or "gone".
// The server deduplicates by (spool, seq), so a resend is harmless.

#include <TrussC.h>  // tc::Json

#include "common/Proto.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace records {

constexpr size_t kMaxRanges = 4096;  // separate ranges of received seqs the server keeps per app

// Limits of one records request. The venue packs at most kMaxBatchRecords
// records, kMaxJsonBytes of JSON bodies and kMaxRequestBytes in all (the
// first record always goes, so one image of up to kMaxImageBytes fits);
// serve takes bodies up to its 16 MiB payload cap.
constexpr size_t kMaxGoneRanges   = 64;
constexpr size_t kMaxBatchRecords = 500;
constexpr size_t kMaxJsonBytes    = 512 * 1024;
constexpr size_t kMaxRequestBytes = 8 * 1024 * 1024;
constexpr size_t kMaxImageBytes   = 4 * 1024 * 1024;   // one thumb / image / other body

// A set of sequence numbers as sorted, merged, inclusive ranges. Mostly one
// range; a second one appears while the newest records are sent ahead of a
// backlog.
struct RangeSet {
    std::vector<std::pair<uint64_t, uint64_t>> r;

    bool contains(uint64_t s) const {
        auto it = std::upper_bound(r.begin(), r.end(), std::make_pair(s, UINT64_MAX));
        return it != r.begin() && std::prev(it)->second >= s;
    }

    void add(uint64_t a, uint64_t b) {
        if (a > b) return;
        auto first = std::lower_bound(r.begin(), r.end(), a, [](const auto& x, uint64_t s) {
            return x.first < s;
        });
        if (first != r.begin()) {
            auto prev = std::prev(first);
            if (prev->second == UINT64_MAX || prev->second + 1 >= a) first = prev;
        }
        auto last = first;
        while (last != r.end() && (b == UINT64_MAX || last->first <= b + 1)) {
            a = std::min(a, last->first);
            b = std::max(b, last->second);
            ++last;
        }
        if (first == last) r.insert(first, {a, b});
        else {
            *first = {a, b};
            r.erase(std::next(first), last);
        }
    }
    void add(uint64_t s) { add(s, s); }
    void clear() { r.clear(); }

    // How many of the seqs a..b (inclusive) are in the set.
    uint64_t countIn(uint64_t a, uint64_t b) const {
        uint64_t n = 0;
        for (auto& x : r) {
            uint64_t lo = std::max(a, x.first), hi = std::min(b, x.second);
            if (lo <= hi) n += hi - lo + 1;
        }
        return n;
    }

    uint64_t highest() const { return r.empty() ? 0 : r.back().second; }

    // Every seq from 1 up to this one is in the set (0 = not even 1).
    uint64_t contiguous() const {
        return (!r.empty() && r.front().first <= 1) ? r.front().second : 0;
    }

    // The ranges past contiguous(), as [[a,b],...].
    tc::Json aheadJson() const {
        tc::Json a = tc::Json::array();
        for (size_t i = contiguous() ? 1 : 0; i < r.size(); ++i)
            a.push_back(tc::Json::array({r[i].first, r[i].second}));
        return a;
    }

    tc::Json toJson() const {
        tc::Json a = tc::Json::array();
        for (auto& x : r) a.push_back(tc::Json::array({x.first, x.second}));
        return a;
    }

    // From [[a,b],...]; malformed entries are skipped.
    static RangeSet fromJson(const tc::Json& j) {
        RangeSet s;
        if (!j.is_array()) return s;
        for (auto& e : j) {
            if (!e.is_array() || e.size() != 2 || !e[0].is_number_unsigned() ||
                !e[1].is_number_unsigned()) continue;
            s.add(e[0].get<uint64_t>(), e[1].get<uint64_t>());
        }
        return s;
    }
};

} // namespace records
