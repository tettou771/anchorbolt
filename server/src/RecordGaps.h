#pragma once

#include "common/Records.h"

#include <optional>

namespace recgaps {

using namespace std;
using tc::Json;

using Ranges = vector<pair<uint64_t, uint64_t>>;
constexpr int kMissingNoteSec = 600;
constexpr int kGoneLogSec = 60;

// The batch header's `gone`: ranges of seqs the venue does not have and will
// never send (docs/PROTOCOL.md). True with no ranges when it is absent; false
// with the reason when it breaks a rule. seqs: those of the request's records.
bool parseGone(const Json& header, uint64_t from, const vector<uint64_t>& seqs,
               Ranges& out, string& err);
// Every range ends below highest, a seq this spool has shown.
bool belowKnown(const Ranges& ranges, uint64_t highest, string& err);

// The range cap; ANCHORBOLT_TEST_MAX_RANGES can lower it for tests only.
size_t maxRanges();
// The seqs of a request that cannot be taken (ascending): those that would
// start a range past limit. One that fills or extends a range, also through
// others of the request, is always taken.
vector<uint64_t> overLimit(const records::RangeSet& have, vector<uint64_t> seqs, size_t limit);
// Settling gone (after from) leaves at most limit ranges, or no more than before.
bool gapsFit(const records::RangeSet& have, uint64_t from, const Ranges& gone,
             size_t limit, string& err);

// Seqs settled without having been received: how many, in how many ranges,
// and where they lie.
struct Gap {
    uint64_t count = 0, ranges = 0, lo = 0, hi = 0;
    void add(const Gap& g);
};

// Settle lo..hi (lo > 0); what `have` did not hold yet is added to gap.
void settle(records::RangeSet& have, uint64_t lo, uint64_t hi, Gap& gap);

// The pending `note` event about seqs below `from` that were never received,
// per app (g_appsMutex). Times are on one monotonic clock.
struct Missing {
    void add(const string& spool, const Gap& gap);
    // The text when there is something to say and the last one is
    // kMissingNoteSec ago, or on flush (a clean stop); what came meanwhile is
    // added up.
    optional<string> take(int64_t steadyMs, bool flush = false);

private:
    Gap gap;
    string spool;
    bool severalSpools = false;
    optional<int64_t> lastMs;
};

// The server log's line about declared seqs, per app (its ingest lock): the
// first at once, then what came meanwhile added up, at most once a minute.
struct GoneLog {
    void add(const Gap& gap) { pending.add(gap); }
    optional<Gap> take(int64_t steadyMs, bool flush = false);

private:
    Gap pending;
    optional<int64_t> lastMs;
};

struct OmittedLog {
    void add(uint64_t size);
    optional<string> take(int64_t steadyMs, bool flush = false);

private:
    uint64_t count = 0, largest = 0;
    optional<int64_t> lastMs;
};

int cmdSelftest(const vector<string>& args);

}  // namespace recgaps
