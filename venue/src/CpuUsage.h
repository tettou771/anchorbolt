#pragma once

// CPU % from the app's health reply. tc_get_health reports CPU time used so
// far (cpuSeconds for the process, threadCpuSeconds per thread when asked
// with threads=true); the change between two polls over the time between
// them is the CPU share. 100 = one busy core, so a multi-threaded app can
// read above 100; one thread never goes above 100.
//
// TrussC builds that report no cpuSeconds give no CPU fields at all.

#include <TrussC.h>  // tc::Json

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace cpuusage {

// The previous poll's counters. Default = nothing seen yet.
struct Reading {
    bool valid = false;
    int64_t pid = 0;
    double atSec = 0;                     // venue monotonic clock
    double cpuSeconds = 0;
    std::map<uint64_t, double> threads;   // OS thread id -> CPU seconds
};

struct Percent {
    std::optional<double> total;          // whole process
    std::optional<double> threadMax;      // busiest thread seen in both polls
};

// Percentages for `health` (one tc_get_health reply of process `pid`, read at
// `nowSec` on a monotonic clock) against `last`, which then holds this
// reply's counters. Nothing comes out for the first reply, after a reply
// without cpuSeconds, for another pid, or when the process counter went
// backwards. Values are rounded to one decimal.
Percent update(Reading& last, const tc::Json& health, int64_t pid, double nowSec);

// What the venue does with each health reply before it leaves: sets
// cpuPercent / cpuThreadMaxPercent in `venue` when computable and drops the
// raw per-thread list (threadCpuSeconds) from `health`, only an input here.
void apply(tc::Json& health, tc::Json& venue, Reading& last, int64_t pid, double nowSec);

// `anchorbolt cpu-selftest` (not in the help): checks the arithmetic above
// without an app. Exit 0 when every check passes.
int cmdSelftest(const std::vector<std::string>& args);

}  // namespace cpuusage
