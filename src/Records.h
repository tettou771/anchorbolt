#pragma once

// Record protocol 3: the wire shape shared by `start` (venue spool) and
// `serve` (ingest). Every heartbeat, event, thumbnail and status image is a
// record with a sequence number and the venue time it was made; the venue
// spools it on disk before sending and deletes it once the server holds it.
//
//   POST /api/records/<id>   JSON records, batched:
//     {"proto":3, "spool":"<id>", "from":<oldest seq the venue still has>,
//      "sentAt":<venue unix ms>, "records":[{"seq","at","kind","data"}]}
//     kind "heartbeat": data = health JSON; kind "event": data = {event, text}
//   POST /api/thumb/<id>, /api/image/<id>/<name>   one raw JPEG per request,
//     the record fields in the headers below.
//
// Reply (200, or 507 when the server could not store everything):
//   {"ok", "proto":3, "spool", "seq":<every seq up to this is stored>,
//    "ahead":[[a,b],...] (stored ranges past seq), "refused":[seq...],
//    "wsConnected"}
// The server deduplicates by (spool, seq), so a resend is harmless.

#include <TrussC.h>  // tc::Json

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace records {

constexpr int kProto = 3;

inline const char* const kHdrProto  = "X-Anchorbolt-Proto";
inline const char* const kHdrSpool  = "X-Anchorbolt-Spool";
inline const char* const kHdrSeq    = "X-Anchorbolt-Seq";
inline const char* const kHdrAt     = "X-Anchorbolt-At";
inline const char* const kHdrSentAt = "X-Anchorbolt-Sent-At";
inline const char* const kHdrFrom   = "X-Anchorbolt-From";

// What either side says when the other speaks a different protocol.
inline const char* const kVersionHint =
    "run AnchorBolt 0.9.0 or later for both `anchorbolt start` and `anchorbolt serve`";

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
        r.push_back({a, b});
        std::sort(r.begin(), r.end());
        std::vector<std::pair<uint64_t, uint64_t>> out;
        for (auto& x : r) {
            if (!out.empty() && x.first <= out.back().second + 1)
                out.back().second = std::max(out.back().second, x.second);
            else
                out.push_back(x);
        }
        r.swap(out);
    }
    void add(uint64_t s) { add(s, s); }
    void clear() { r.clear(); }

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
