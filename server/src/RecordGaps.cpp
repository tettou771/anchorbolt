#include "RecordGaps.h"
#include "common/JsonSafe.h"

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
    text += " never reached this server and ";
    text += gap.count == 1 ? "is" : "are";
    text += " no longer on the venue";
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

    const string plural = " never reached this server and are no longer on the venue";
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
    check(m.take(600001, true) == optional<string>("up to 1 record (seq 51) never reached this server and is no longer on the venue"), "flush singular");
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
    cout << "record-gaps-selftest: " << checks - fails << "/" << checks << " checks passed" << endl;
    return fails ? 1 : 0;
}

}  // namespace recgaps
