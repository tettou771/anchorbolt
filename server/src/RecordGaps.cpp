#include "RecordGaps.h"
#include "StoreLimits.h"
#include "common/JsonSafe.h"

#include <cstdlib>
#include <iostream>

using namespace std;

namespace recgaps {

bool parseGone(const Json& header, uint64_t from, const vector<uint64_t>& seqs,
               Ranges& out, string& err) {
    out.clear();
    err.clear();
    auto it = header.find("gone");
    if (it == header.end()) return true;
    if (!it->is_array() || it->size() > records::kMaxGoneRanges) {
        err = "gone must be an array of at most " + to_string(records::kMaxGoneRanges) + " ranges";
        return false;
    }
    Ranges parsed;
    for (auto& r : *it) {
        auto positive = [](const Json& n) {
            return n.is_number_integer() &&
                   (n.is_number_unsigned() ? n.get<uint64_t>() > 0 : n.get<int64_t>() > 0);
        };
        if (!r.is_array() || r.size() != 2 || !positive(r[0]) || !positive(r[1])) {
            err = "gone ranges need exactly two positive JSON integers";
            return false;
        }
        uint64_t a = r[0].get<uint64_t>(), b = r[1].get<uint64_t>();
        if (a > b || (!parsed.empty() && a <= parsed.back().second)) {
            err = "gone ranges must be ascending and non-overlapping, with start <= end";
            return false;
        }
        if (a <= from) {
            err = "gone ranges must lie above from";
            return false;
        }
        for (uint64_t seq : seqs) {
            if (seq >= a && seq <= b) {
                err = "gone range contains a record seq in this request";
                return false;
            }
        }
        parsed.push_back({a, b});
    }
    out = std::move(parsed);
    return true;
}

bool belowKnown(const Ranges& ranges, uint64_t highest, string& err) {
    err.clear();
    if (!ranges.empty() && ranges.back().second >= highest) {
        err = "gone ranges must end below a known seq of this spool";
        return false;
    }
    return true;
}

size_t maxRanges() {
    static const size_t limit = [] {
        const char* v = getenv("ANCHORBOLT_TEST_MAX_RANGES");
        int n = 0;
        if (v && limits::parseCount(v, 1, records::kMaxRanges, n)) return (size_t)n;
        return records::kMaxRanges;
    }();
    return limit;
}

vector<uint64_t> overLimit(const records::RangeSet& have, vector<uint64_t> seqs, size_t limit) {
    if (have.r.size() + seqs.size() <= limit) return {};
    // Past the limit already (a loaded file, or a request of which only a part
    // could be written): only what touches a range held now, so that no part
    // of the request on its own adds one.
    const bool over = have.r.size() > limit;
    records::RangeSet taken = have;
    sort(seqs.begin(), seqs.end());
    seqs.erase(unique(seqs.begin(), seqs.end()), seqs.end());
    auto take = [&](uint64_t s) {
        auto it = lower_bound(taken.r.begin(), taken.r.end(), s, [](const auto& r, uint64_t n) {
            return r.second < n;
        });
        bool touches = s == 1 ||   // the sequence begins there: the lowest missing seq always fits
                       (it != taken.r.end() && (it->first <= s || (s != UINT64_MAX && it->first == s + 1))) ||
                       (s > 0 && it != taken.r.begin() && prev(it)->second == s - 1);
        if (!touches && taken.r.size() >= limit) return false;
        if (!over) taken.add(s);
        return true;
    };
    vector<uint64_t> left, out;
    for (uint64_t s : seqs) if (!take(s)) left.push_back(s);
    for (auto it = left.rbegin(); it != left.rend(); ++it)
        if (!take(*it)) out.push_back(*it);
    reverse(out.begin(), out.end());
    return out;
}

bool gapsFit(const records::RangeSet& have, uint64_t from, const Ranges& gone,
             size_t limit, string& err) {
    err.clear();
    if (gone.empty()) return true;
    records::RangeSet settled = have;
    if (from > 1) settled.add(1, from - 1);   // never refused: at most one range, at the start
    const size_t before = settled.r.size();
    for (auto& [a, b] : gone) settled.add(a, b);
    if (settled.r.size() > limit && settled.r.size() > before) {
        err = "gone would exceed the limit of " + to_string(limit) + " separate ranges";
        return false;
    }
    return true;
}

void Gap::add(const Gap& g) {
    if (g.count == 0) return;
    lo = count ? min(lo, g.lo) : g.lo;
    hi = max(hi, g.hi);
    count += min(g.count, UINT64_MAX - count);
    ranges += g.ranges;
}

void settle(records::RangeSet& have, uint64_t lo, uint64_t hi, Gap& gap) {
    if (lo == 0 || lo > hi) return;
    uint64_t next = lo;
    bool more = true;   // next..hi still to be looked at
    for (auto& r : have.r) {
        if (r.second < next) continue;
        if (r.first > hi) break;
        if (r.first > next) gap.add({r.first - next, 1, next, r.first - 1});
        if (r.second >= hi) { more = false; break; }
        next = r.second + 1;
    }
    if (more) gap.add({hi - next + 1, 1, next, hi});
    have.add(lo, hi);
}

void Missing::add(const string& from, const Gap& g) {
    if (g.count == 0) return;
    if (gap.count == 0) spool = from;
    else if (spool != from) severalSpools = true;
    gap.add(g);
}

optional<string> Missing::take(int64_t steadyMs, bool flush) {
    if (gap.count == 0 || (!flush && lastMs && steadyMs - *lastMs < kMissingNoteSec * 1000))
        return nullopt;
    string text = "up to " + to_string(gap.count) + (gap.count == 1 ? " record" : " records");
    if (!severalSpools) {
        text += " (";
        if (gap.ranges > 1) text += to_string(gap.ranges) + " ranges in ";
        text += "seq " + to_string(gap.lo);
        if (gap.hi != gap.lo) text += ".." + to_string(gap.hi);
        text += ")";
    }
    text += gap.count == 1 ? " is" : " are";
    text += " not counted as received here, and the venue does not send ";
    text += gap.count == 1 ? "it" : "them";
    text += " any more";
    gap = {};
    severalSpools = false;
    lastMs = steadyMs;
    return text;
}

optional<Gap> GoneLog::take(int64_t steadyMs, bool flush) {
    if (pending.count == 0 || (!flush && lastMs && steadyMs - *lastMs < kGoneLogSec * 1000))
        return nullopt;
    lastMs = steadyMs;
    return exchange(pending, Gap{});
}

void OmittedLog::add(uint64_t size) {
    if (count < UINT64_MAX) ++count;
    largest = max(largest, min(size, uint64_t(1) << 53));
}

optional<string> OmittedLog::take(int64_t steadyMs, bool flush) {
    if (!count || (!flush && lastMs && steadyMs - *lastMs < kGoneLogSec * 1000)) return nullopt;
    string text = "the venue did not deliver " + to_string(count) +
        " image(s), too large for the path to this server (largest " + to_string(largest) + " bytes)";
    count = largest = 0;
    lastMs = steadyMs;
    return text;
}

int cmdSelftest(const vector<string>& args) {
    if (!args.empty()) {
        cerr << "usage: anchorbolt-server record-gaps-selftest" << endl;
        return 2;
    }
    int checks = 0, fails = 0;
    auto check = [&](bool ok, const string& what) {
        ++checks;
        if (!ok) { ++fails; cerr << "FAIL " << what << endl; }
    };
    Ranges out;
    string err;
    auto parse = [&](const string& text, uint64_t from = 0, vector<uint64_t> seqs = {}) {
        return parseGone(jsafe::parse(text), from, seqs, out, err);
    };
    check(parse("{}") && out.empty(), "absent");
    check(parseGone(Json{{"gone", Json::array({Json::array({int64_t(1), int64_t(2)})})}},
                    0, {}, out, err), "positive signed JSON integers");
    check(parse("{\"gone\":[]}") && out.empty(), "empty");
    for (const string value : {"true", "1", "{}", "null", "\"ranges\"", "[1]", "[{}]", "[null]", "[\"range\"]",
                               "[[1]]", "[[1,2,3]]", "[[true,2]]", "[[null,2]]", "[[{},2]]", "[[[],2]]", "[[1.0,2]]", "[[1,2.0]]", "[[-1,2]]",
                               "[[1,-2]]", "[[0,2]]", "[[1,0]]", "[[\"1\",2]]", "[[1,\"2\"]]",
                               "[[3,2]]", "[[3,4],[1,2]]", "[[1,4],[3,5]]", "[[1,2],[2,3]]"})
        check(!parse("{\"gone\":" + value + "}") && out.empty() && !err.empty(), "shape " + value);
    Json many = Json::array();
    for (uint64_t i = 1; i <= 64; ++i) many.push_back(Json::array({i, i}));
    check(parseGone(Json{{"gone", many}}, 0, {}, out, err) && out.size() == 64, "64 ranges");
    many.push_back(Json::array({65, 65}));
    check(!parseGone(Json{{"gone", many}}, 0, {}, out, err) && out.empty(), "65 ranges");
    check(parse("{\"gone\":[[1,2],[3,4]]}"), "adjacent ranges");
    check(!parse("{\"gone\":[[3,4]]}", 3), "at from");
    check(!parse("{\"gone\":[[3,4]]}", 4), "below from");
    check(parse("{\"gone\":[[3,4]]}", 2), "from plus one");
    for (uint64_t seq : {3, 4, 5})
        check(!parse("{\"gone\":[[3,5]]}", 0, {seq}), "record inside or at edge");
    check(parse("{\"gone\":[[3,5]]}", 0, {0, 2, 6}), "records beside range");
    check(!belowKnown(out, 5, err), "end at highest");
    check(belowKnown(out, 6, err), "end below highest");
    check(!belowKnown(out, 0, err), "highest zero");
    check(belowKnown({}, 0, err), "no ranges and highest zero");
    check(parse("{\"gone\":[[18446744073709551614,18446744073709551615]]}"), "uint64 max");
    check(!belowKnown(out, UINT64_MAX, err), "max cannot be below highest");
    check(!parse("{\"gone\":[[18446744073709551615,18446744073709551615]]}", UINT64_MAX), "max from");
    check(!parse("{\"gone\":[[18446744073709551615,18446744073709551615]]}", 0, {UINT64_MAX}), "max record");
    check(parse("{\"gone\":[[18446744073709551614,18446744073709551614]]}") &&
          belowKnown(out, UINT64_MAX, err), "max minus one");
    check(!parse("{\"gone\":[[1,18446744073709551616]]}"), "beyond uint64");
    records::RangeSet have;
    auto settled = [&](uint64_t lo, uint64_t hi) { Gap g; settle(have, lo, hi, g); return g.count; };
    check(have.highest() == 0, "empty highest");
    have.add(1, 3); have.add(10, 12);
    check(settled(4, 9) == 6 && have.contiguous() == 12 && have.r.size() == 1, "middle merges");
    have.add(15); have.add(17);
    check(settled(13, 18) == 4 && have.contiguous() == 18, "overlap counts only new");
    check(settled(13, 18) == 0, "resend counts zero");
    have.add(UINT64_MAX); have.add(UINT64_MAX - 1); have.add(UINT64_MAX);
    check(have.highest() == UINT64_MAX && have.r.size() == 2, "max merging does not wrap");
    check(settled(19, UINT64_MAX) == UINT64_MAX - 20 && have.contiguous() == UINT64_MAX,
          "settle through max");
    check(settled(UINT64_MAX, UINT64_MAX) == 0, "max resend");

    records::RangeSet inserted;
    Ranges reference;
    auto addChecked = [&](uint64_t a, uint64_t b) {
        inserted.add(a, b);
        if (a <= b) {
            reference.push_back({a, b});
            sort(reference.begin(), reference.end());
            Ranges merged;
            for (auto& r : reference) {
                if (!merged.empty() && (merged.back().second == UINT64_MAX ||
                                        r.first <= merged.back().second + 1))
                    merged.back().second = max(merged.back().second, r.second);
                else merged.push_back(r);
            }
            reference = std::move(merged);
        }
        check(inserted.r == reference, "sorted insert matches reference");
    };
    for (auto [a, b] : Ranges{{0, 0}, {UINT64_MAX, UINT64_MAX}, {2, 2}, {1, 1},
                              {UINT64_MAX - 2, UINT64_MAX - 1}, {4, 8}, {5, 6},
                              {8, 12}, {3, 4}, {12, UINT64_MAX - 3}, {9, 8},
                              {0, UINT64_MAX}, {UINT64_MAX, UINT64_MAX}})
        addChecked(a, b);
    uint64_t state = 0x6a09e667f3bcc909ULL;
    auto nextValue = [&] {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    };
    for (int round = 0; round < 64; ++round) {
        inserted.clear();
        reference.clear();
        for (int i = 0; i < 256; ++i) {
            uint64_t a = nextValue() % 4096, width = nextValue() % 16;
            if (round % 3 == 1) a = UINT64_MAX - a;
            if (round % 3 == 2) a = nextValue();
            uint64_t b = a + min(width, UINT64_MAX - a);
            if (i % 7 == 0) swap(a, b);
            addChecked(a, b);
            if (i % 11 == 0) addChecked(a, b);
        }
    }

    auto admission = [&](const Ranges& ranges, vector<uint64_t> seqs, size_t limit,
                         const vector<uint64_t>& left, const string& what) {
        records::RangeSet held;
        held.r = ranges;
        check(overLimit(held, std::move(seqs), limit) == left && held.r == ranges, what);
    };
    admission({}, {30, 10, 20}, 3, {}, "admit at limit");
    admission({}, {30, 10, 20}, 2, {30}, "one over limit");
    admission({{10, 10}, {20, 20}}, {30}, 2, {30}, "full set rejects new range");
    admission({{10, 12}}, {11, 11, 10, 12}, 1, {}, "held seqs and duplicates");
    admission({{10, 10}}, {9, 11}, 1, {}, "extend down and up");
    admission({{10, 10}}, {7, 8, 9, 11, 12, 13}, 1, {}, "chains both directions");
    admission({{10, 10}}, {7, 7, 8, 9, 30, 30}, 1, {30}, "duplicate chain and rejection");
    admission({{10, 10}, {12, 12}}, {11, 30}, 2, {}, "merge frees a range ascending");
    admission({{10, 10}, {12, 12}}, {2, 11}, 2, {}, "merge frees a range descending");
    admission({{10, 10}, {14, 14}}, {2, 11, 12, 13, 30}, 2, {2}, "ascending gets freed range first");
    admission({{10, 10}, {20, 20}, {30, 30}}, {2, 11, 19, 21, 29, 31, 40},
              2, {2, 40}, "over-full set extends only");
    admission({{10, 10}, {12, 12}, {14, 14}}, {2, 11}, 2, {2}, "over-full merge reaches limit");
    admission({{10, 10}, {12, 12}, {14, 14}}, {2, 11, 13}, 2, {2}, "over-full merges make room for the next request");
    admission({{10, 10}, {20, 20}}, {1, 2, 3, 5}, 2, {5}, "the start of the sequence fits a full set");
    admission({{10, 10}, {20, 20}, {30, 30}}, {1, 2, 3}, 2, {2, 3}, "and an over-full one");
    admission({{10, 10}, {20, 20}, {30, 30}}, {11, 12, 19, 32, 33}, 2, {12, 32, 33},
              "over-full set takes no chains");
    // However little of each request is written, the set stays near the limit.
    {
        records::RangeSet part;
        for (uint64_t i = 1; i <= 10; ++i) part.add(2 * i);
        size_t most = 0;
        for (uint64_t next = 21; next < 400; next += 2) {
            auto left = overLimit(part, {next, next + 1}, 10);
            if (!binary_search(left.begin(), left.end(), next + 1)) part.add(next + 1);   // next failed
            most = max(most, part.r.size());
        }
        check(most == 11, "partly written requests do not add up");
    }
    admission({{0, 0}, {UINT64_MAX, UINT64_MAX}}, {0, 1, 3, UINT64_MAX - 1, UINT64_MAX},
              2, {3}, "admission at integer edges");
    admission({{UINT64_MAX, UINT64_MAX}}, {0}, 1, {0}, "max does not touch zero");
    admission({{0, 0}}, {UINT64_MAX}, 1, {UINT64_MAX}, "zero does not touch max");
    records::RangeSet full;
    vector<uint64_t> batchSeqs;
    for (uint64_t i = 0; i < records::kMaxRanges; ++i) full.add(4 * i + 2);
    for (uint64_t i = 0; i < records::kMaxBatchRecords; ++i) batchSeqs.push_back(4 * i + 3);
    check(overLimit(full, batchSeqs, records::kMaxRanges).empty(), "500 extensions of 4096 ranges");
    batchSeqs.back() = 4 * records::kMaxRanges + 2;
    check(overLimit(full, batchSeqs, records::kMaxRanges) == vector<uint64_t>{4 * records::kMaxRanges + 2},
          "4096 ranges reject another");

    auto fits = [&](const Ranges& ranges, uint64_t from, const Ranges& gone, size_t limit,
                    bool expected, const string& what) {
        records::RangeSet held;
        held.r = ranges;
        bool ok = gapsFit(held, from, gone, limit, err);
        check(ok == expected && err.empty() == expected && held.r == ranges, what);
    };
    fits({}, 0, {{10, 10}, {20, 20}}, 2, true, "gone at limit");
    fits({}, 0, {{10, 10}, {20, 20}, {30, 30}}, 2, false, "gone one over");
    fits({{10, 10}, {20, 20}}, 0, {{30, 30}}, 2, false, "gone adds at limit");
    fits({{10, 10}, {20, 20}}, 21, {{30, 30}}, 2, true, "from makes room for gone");
    fits({{10, 10}, {20, 20}}, 5, {}, 2, true, "from alone is not limited");
    fits({{10, 10}, {20, 20}}, 5, {{11, 12}}, 2, true, "gone extends beside a from that adds a range");
    fits({{10, 10}, {20, 20}}, 5, {{15, 16}}, 2, false, "gone adds beside a from that adds a range");
    fits({{10, 10}, {20, 20}}, 0, {{11, 19}}, 2, true, "gone fills gaps");
    fits({{10, 10}, {20, 20}, {30, 30}}, 0, {}, 2, true, "over-full unchanged");
    fits({{10, 10}, {20, 20}, {30, 30}}, 0, {{11, 11}}, 2, true, "over-full extends");
    fits({{10, 10}, {20, 20}, {30, 30}}, 0, {{40, 40}}, 2, false, "over-full cannot grow");
    fits({{10, 10}, {20, 20}, {30, 30}}, 0, {{11, 19}, {40, 40}}, 2, true,
         "over-full merge offsets new range");
    fits({{10, 10}, {20, 20}, {30, 30}}, 31, {{40, 40}}, 2, true, "from reduces over-full set");
    fits({{UINT64_MAX, UINT64_MAX}}, UINT64_MAX, {}, 1, true, "from at max");

    const string plural = " are not counted as received here, and the venue does not send them any more";
    Missing m;
    m.add("s", Gap{0, 1, 1, 1});
    check(!m.take(0, true), "zero adds nothing");
    m.add("s", Gap{1049, 1, 51, 1099});
    check(m.take(0) == optional<string>("up to 1049 records (seq 51..1099)" + plural), "first at once");
    m.add("s", Gap{6, 1, 51, 56});
    m.add("other", Gap{0, 1, 1, 1});
    check(!m.take(1), "second waits");
    m.add("s", Gap{5, 1, 100, 104}); m.add("s", Gap{1, 1, 1099, 1099});
    check(!m.take(599999), "before ten minutes");
    check(m.take(600000) == optional<string>("up to 12 records (3 ranges in seq 51..1099)" + plural), "summed at ten minutes");
    check(!m.take(1200000), "taken only once");
    m.add("s", Gap{1, 1, 51, 51});
    check(m.take(600001, true) == optional<string>("up to 1 record (seq 51) is not counted as received here, and the venue does not send it any more"), "flush singular");
    check(!m.take(600002, true), "flush only once");
    m.add("s", Gap{6, 1, 51, 56}); m.add("t", Gap{6, 1, 1094, 1099});
    check(m.take(600003, true) == optional<string>("up to 12 records" + plural), "two spools");
    m.add("s", Gap{UINT64_MAX, 1, 1, UINT64_MAX}); m.add("s", Gap{1, 1, 1, 1});
    check(m.take(600004, true) == optional<string>("up to 18446744073709551615 records (2 ranges in seq 1..18446744073709551615)" + plural), "saturating sum");
    have.clear(); have.add(1, 3); have.add(6); have.add(8);
    Gap g;
    settle(have, 4, 9, g);
    m.add("s", g);
    check(m.take(600005, true) == optional<string>("up to 4 records (3 ranges in seq 4..9)" + plural), "held seqs excluded from note");
    settle(have, 12, 14, g = {});
    check(g.count == 3 && g.ranges == 1 && g.lo == 12 && g.hi == 14, "declared range counted");
    settle(have, 1, 15, g = {});
    check(g.count == 3 && g.ranges == 2 && g.lo == 10 && g.hi == 15, "from does not count declared and held seqs again");
    GoneLog lines;
    check(!lines.take(0, true), "nothing declared, no line");
    lines.add({6, 1, 4, 9});
    auto line = lines.take(0);
    check(line && line->count == 6 && line->lo == 4 && line->hi == 9, "first line at once");
    lines.add({2, 1, 12, 13}); lines.add({3, 1, 20, 22});
    check(!lines.take(59999), "second line waits a minute");
    line = lines.take(60000);
    check(line && line->count == 5 && line->ranges == 2 && line->lo == 12 && line->hi == 22, "added up after a minute");
    check(!lines.take(120000), "a line only for something new");
    lines.add({1, 1, 30, 30});
    check(lines.take(60001, true).has_value(), "flush");
    OmittedLog images;
    check(!images.take(0, true), "no omitted line without images");
    images.add(1500);
    check(images.take(0) == optional<string>("the venue did not deliver 1 image(s), too large for the path to this server (largest 1500 bytes)"), "first omitted line");
    images.add(1000); images.add(2000);
    check(!images.take(59999), "omitted line waits a minute");
    check(images.take(60000) == optional<string>("the venue did not deliver 2 image(s), too large for the path to this server (largest 2000 bytes)"), "omitted count and largest");
    check(!images.take(60001, true), "omitted flush empty");
    images.add(UINT64_MAX);
    check(images.take(60001, true) == optional<string>("the venue did not deliver 1 image(s), too large for the path to this server (largest 9007199254740992 bytes)"), "omitted flush clamps size");
    cout << "record-gaps-selftest: " << checks - fails << "/" << checks << " checks passed" << endl;
    return fails ? 1 : 0;
}

}  // namespace recgaps
