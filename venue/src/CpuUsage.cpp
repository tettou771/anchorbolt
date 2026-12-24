#include "CpuUsage.h"

#include <cmath>
#include <iostream>

using namespace std;
using tc::Json;

namespace cpuusage {

namespace {

optional<double> number(const Json& j, const char* key) {
    if (!j.is_object()) return nullopt;
    auto it = j.find(key);
    if (it == j.end() || !it->is_number()) return nullopt;
    double v = it->get<double>();
    if (!isfinite(v) || v < 0) return nullopt;
    return v;
}

double round1(double v) { return round(v * 10) / 10; }

}  // namespace

Percent update(Reading& last, const Json& health, int64_t pid, double nowSec) {
    Percent out;
    auto cpu = number(health, "cpuSeconds");
    if (!cpu) {
        last = Reading{};   // an app without CPU times: nothing to compare later
        return out;
    }
    Reading now;
    now.valid = true;
    now.pid = pid;
    now.atSec = nowSec;
    now.cpuSeconds = *cpu;
    auto tl = health.find("threadCpuSeconds");
    if (tl != health.end() && tl->is_array()) {
        for (const auto& t : *tl) {
            if (!t.is_object()) continue;
            auto id = t.find("id");
            if (id == t.end() || !id->is_number_integer()) continue;
            if (!id->is_number_unsigned() && id->get<int64_t>() < 0) continue;
            auto s = number(t, "cpuSeconds");
            if (!s) continue;
            now.threads[id->get<uint64_t>()] = *s;
        }
    }
    // A new pid or a process counter going backwards is a new app run: its
    // first reply only becomes the reference.
    const double dt = nowSec - last.atSec;
    if (last.valid && last.pid == pid && dt > 0 && *cpu >= last.cpuSeconds) {
        out.total = round1((*cpu - last.cpuSeconds) / dt * 100);
        // A thread first seen in this reply has no interval yet; one whose
        // counter went backwards (a reused id) is skipped.
        for (const auto& [id, s] : now.threads) {
            auto prev = last.threads.find(id);
            if (prev == last.threads.end() || s < prev->second) continue;
            double p = (s - prev->second) / dt * 100;
            if (!out.threadMax || p > *out.threadMax) out.threadMax = p;
        }
        if (out.threadMax) out.threadMax = round1(*out.threadMax);
    }
    last = std::move(now);
    return out;
}

void apply(Json& health, Json& venue, Reading& last, int64_t pid, double nowSec) {
    if (!health.is_object()) return;
    Percent p = update(last, health, pid, nowSec);
    health.erase("threadCpuSeconds");
    if (p.total) venue["cpuPercent"] = *p.total;
    if (p.threadMax) venue["cpuThreadMaxPercent"] = *p.threadMax;
}

// ---- selftest ----

namespace {

Json reply(optional<double> cpu, const vector<pair<Json, Json>>& threads = {}, bool withThreads = true) {
    Json h = {{"fps", 60}, {"pid", 100}};
    if (cpu) h["cpuSeconds"] = *cpu;
    if (withThreads) {
        Json a = Json::array();
        for (const auto& [id, s] : threads) a.push_back({{"id", id}, {"cpuSeconds", s}});
        h["threadCpuSeconds"] = a;
    }
    return h;
}

}  // namespace

int cmdSelftest(const vector<string>&) {
    int checks = 0, fails = 0;
    auto expect = [&](const string& what, optional<double> got, optional<double> want) {
        ++checks;
        bool ok = got.has_value() == want.has_value() && (!got || fabs(*got - *want) < 1e-9);
        if (!ok) {
            ++fails;
            cerr << "FAIL " << what << ": got " << (got ? to_string(*got) : "nothing")
                 << ", want " << (want ? to_string(*want) : "nothing") << endl;
        }
    };
    using T = vector<pair<Json, Json>>;

    {   // first reply: nothing; second: process and busiest thread
        Reading r;
        auto p = update(r, reply(10.0, T{{1, 4.0}, {2, 1.0}}), 100, 50.0);
        expect("first reply total", p.total, nullopt);
        expect("first reply thread", p.threadMax, nullopt);
        // 2 s later: process +2.7 s (135 %), thread 1 +1.0 s (50 %), thread 2
        // +0.1 s, thread 3 new (not counted however large).
        p = update(r, reply(12.7, T{{1, 5.0}, {2, 1.1}, {3, 99.0}}), 100, 52.0);
        expect("total over one core", p.total, 135.0);
        expect("busiest thread", p.threadMax, 50.0);
        // Rounding to one decimal: +0.02 s over 3 s = 0.666... %.
        p = update(r, reply(12.72, T{{1, 5.0}, {2, 1.1}, {3, 99.0}}), 100, 55.0);
        expect("rounded total", p.total, 0.7);
        expect("idle threads", p.threadMax, 0.0);
    }
    {   // no cpuSeconds (older TrussC): nothing, and the next reply starts over
        Reading r;
        update(r, reply(1.0), 100, 0.0);
        auto p = update(r, reply(nullopt, {}, false), 100, 1.0);
        expect("no cpuSeconds total", p.total, nullopt);
        expect("no cpuSeconds thread", p.threadMax, nullopt);
        p = update(r, reply(2.0), 100, 2.0);
        expect("after a reply without cpuSeconds", p.total, nullopt);
        p = update(r, reply(2.5), 100, 3.0);
        expect("then counted again", p.total, 50.0);
        expect("empty thread list", p.threadMax, nullopt);
    }
    {   // threadCpuSeconds missing (threads not supported): total only
        Reading r;
        update(r, reply(1.0, {}, false), 100, 0.0);
        auto p = update(r, reply(1.25, {}, false), 100, 1.0);
        expect("total without threads", p.total, 25.0);
        expect("thread without threads", p.threadMax, nullopt);
    }
    {   // restart: new pid, or the counter going backwards
        Reading r;
        update(r, reply(30.0, T{{1, 30.0}}), 100, 0.0);
        auto p = update(r, reply(30.5, T{{1, 30.5}}), 200, 1.0);
        expect("new pid total", p.total, nullopt);
        expect("new pid thread", p.threadMax, nullopt);
        p = update(r, reply(31.0, T{{1, 31.0}}), 200, 2.0);
        expect("new pid, second reply", p.total, 50.0);
        p = update(r, reply(0.2, T{{1, 0.2}}), 200, 3.0);
        expect("counter backwards total", p.total, nullopt);
        expect("counter backwards thread", p.threadMax, nullopt);
        p = update(r, reply(0.4, T{{1, 0.3}}), 200, 4.0);
        expect("after counter backwards", p.total, 20.0);
        expect("after counter backwards thread", p.threadMax, 10.0);
    }
    {   // no time passed: nothing
        Reading r;
        update(r, reply(1.0), 100, 5.0);
        auto p = update(r, reply(1.1), 100, 5.0);
        expect("zero interval", p.total, nullopt);
    }
    {   // a reused thread id with a smaller counter, malformed entries
        Reading r;
        update(r, reply(1.0, T{{1, 0.9}, {2, 0.5}}), 100, 0.0);
        auto p = update(r, reply(2.0, T{{1, 0.1}, {2, 0.8}, {"x", 5.0}, {-3, 5.0}, {4, "y"}}), 100, 1.0);
        expect("reused id skipped", p.threadMax, 30.0);
    }
    {   // apply(): fields set, raw thread list dropped, cpuSeconds kept
        Reading r;
        Json h = reply(1.0, T{{1, 1.0}});
        Json venue = Json::object();
        apply(h, venue, r, 100, 0.0);
        ++checks;
        if (venue.contains("cpuPercent") || venue.contains("cpuThreadMaxPercent") ||
            h.contains("cpuPercent") || h.contains("cpuThreadMaxPercent") ||
            h.contains("threadCpuSeconds") || !h.contains("cpuSeconds")) {
            ++fails;
            cerr << "FAIL apply on first reply: " << h.dump() << ", venue: " << venue.dump() << endl;
        }
        h = reply(1.5, T{{1, 1.4}});
        venue = Json::object();
        apply(h, venue, r, 100, 1.0);
        ++checks;
        if (venue.value("cpuPercent", -1.0) != 50.0 || venue.value("cpuThreadMaxPercent", -1.0) != 40.0 ||
            h.contains("cpuPercent") || h.contains("cpuThreadMaxPercent") ||
            h.contains("threadCpuSeconds") || !h.contains("cpuSeconds")) {
            ++fails;
            cerr << "FAIL apply: " << h.dump() << ", venue: " << venue.dump() << endl;
        }
        h = reply(nullopt, {}, false);
        venue = Json::object();
        apply(h, venue, r, 100, 2.0);
        ++checks;
        if (venue.contains("cpuPercent") || venue.contains("cpuThreadMaxPercent") ||
            h.contains("cpuPercent") || h.contains("cpuThreadMaxPercent")) {
            ++fails;
            cerr << "FAIL apply without cpuSeconds: " << h.dump() << ", venue: " << venue.dump() << endl;
        }
    }

    if (fails) {
        cerr << "cpu-selftest: " << fails << " of " << checks << " checks failed" << endl;
        return 1;
    }
    cout << "cpu-selftest: all " << checks << " checks passed" << endl;
    return 0;
}

}  // namespace cpuusage
