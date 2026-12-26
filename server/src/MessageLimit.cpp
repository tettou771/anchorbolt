#include "MessageLimit.h"
#include "ServeInternal.h"

#include <algorithm>
#include <iostream>

using namespace std;

namespace msglimit {
namespace {

void add(Summary& to, const Summary& from) {
    if (from.empty()) return;
    if (to.empty()) {
        to = from;
        return;
    }
    to.alerts += from.alerts;
    to.notes += from.notes;
    to.receivedFirstMs = min(to.receivedFirstMs, from.receivedFirstMs);
    to.receivedLastMs = max(to.receivedLastMs, from.receivedLastMs);
    to.madeFirstMs = min(to.madeFirstMs, from.madeFirstMs);
    to.madeLastMs = max(to.madeLastMs, from.madeLastMs);
}

void close(State& st) {
    add(st.pending, st.counted);
    st.windowStartMs = 0;
    st.admitted = 0;
    st.counted = {};
}

struct Check {
    int checks = 0, fails = 0;
    void expect(bool ok, const string& what) {
        ++checks;
        if (!ok) {
            ++fails;
            cerr << "FAIL " << what << endl;
        }
    }
};

}  // namespace

bool isMessage(const string& kind, const string& event) {
    return kind == "event" && (event == "alert" || event == "note");
}

bool admit(State& st, const string& kind, const string& event,
           int limit, int64_t windowMs, int64_t steadyMs, int64_t receivedMs, int64_t madeMs) {
    if (!isMessage(kind, event) || limit == 0) return true;
    if (st.windowStartMs == 0 || steadyMs - st.windowStartMs >= windowMs) {
        close(st);
        st.windowStartMs = steadyMs;
    }
    if (st.admitted < (uint64_t)limit) {
        ++st.admitted;
        return true;
    }
    Summary one;
    if (event == "alert") one.alerts = 1;
    else one.notes = 1;
    one.receivedFirstMs = one.receivedLastMs = receivedMs;
    one.madeFirstMs = one.madeLastMs = madeMs;
    add(st.counted, one);
    return false;
}

void unadmit(State& st, int64_t windowStartMs) {
    if (windowStartMs != 0 && st.windowStartMs == windowStartMs && st.admitted > 0)
        --st.admitted;
}

optional<Summary> take(State& st, int64_t windowMs, int64_t steadyMs, bool flush) {
    if (st.windowStartMs != 0 && (flush || steadyMs - st.windowStartMs >= windowMs)) close(st);
    if (st.pending.empty()) return nullopt;
    Summary out = st.pending;
    st.pending = {};
    return out;
}

int cmdSelftest(const vector<string>& args) {
    if (!args.empty()) {
        cerr << "usage: anchorbolt-server message-limit-selftest" << endl;
        return 2;
    }
    Check c;
    constexpr int64_t window = 60000, start = 1000;
    {
        serveimpl::ServeOptions opt;
        c.expect(opt.messagesPerMin == 1000, "default option is 1000 messages per app per minute");
        State st;
        bool all = true;
        for (int i = 1; i <= 1000; ++i)
            all = admit(st, "event", i % 2 ? "alert" : "note", opt.messagesPerMin,
                        window, start + i, i, i) && all;
        c.expect(all && st.admitted == 1000 && st.counted.empty(), "default admits messages through 1000");
        c.expect(!admit(st, "event", "alert", opt.messagesPerMin, window, start + 1001, 1001, 1001) &&
                 st.admitted == 1000 && st.counted.alerts == 1 && st.counted.notes == 0,
                 "default counts message 1001");
    }
    auto message = [&](State& st, const string& ev, int64_t now, int64_t received = 0,
                       int64_t made = 0, int limit = 2) {
        return admit(st, "event", ev, limit, window, now, received, made);
    };
    auto cleared = [](const State& st) {
        const auto& a = st.counted;
        const auto& b = st.pending;
        return st.windowStartMs == 0 && st.admitted == 0 && a.empty() && b.empty() &&
               a.receivedFirstMs == 0 && a.receivedLastMs == 0 && a.madeFirstMs == 0 && a.madeLastMs == 0 &&
               b.receivedFirstMs == 0 && b.receivedLastMs == 0 && b.madeFirstMs == 0 && b.madeLastMs == 0;
    };

    State lone;
    c.expect(message(lone, "note", start), "lone message admitted immediately");
    c.expect(lone.windowStartMs == start && lone.admitted == 1, "lone message opens window");
    c.expect(!take(lone, window, start + window - 1), "window stays open before boundary");
    c.expect(lone.windowStartMs == start, "take before boundary preserves window");
    c.expect(!take(lone, window, start + window), "no counted messages means no summary");
    c.expect(cleared(lone), "empty expired window cleared");

    State retry;
    c.expect(message(retry, "note", start), "message admitted before failed write");
    unadmit(retry, start);
    c.expect(retry.windowStartMs == start && retry.admitted == 0,
             "failed write restores admission in the same window");
    unadmit(retry, start);
    c.expect(retry.admitted == 0, "unadmit cannot underflow");
    c.expect(message(retry, "note", start + 1), "resent message admitted");
    c.expect(message(retry, "alert", start + 2), "full limit still admitted after failed write");
    c.expect(!message(retry, "note", start + 3), "limit still enforced after unadmit");
    c.expect(message(retry, "alert", start + window), "retry window rolls over");
    unadmit(retry, start);
    c.expect(retry.windowStartMs == start + window && retry.admitted == 1,
             "unadmit from an old window leaves the new window alone");
    c.expect(message(retry, "note", start + window + 1), "remaining new-window slot admitted");
    c.expect(!message(retry, "note", start + window + 2), "old unadmit does not extend new limit");
    take(retry, window, start + 2 * window);
    unadmit(retry, start + window);
    unadmit(retry, 0);
    c.expect(cleared(retry), "unadmit leaves a closed window alone");

    State mixed;
    c.expect(message(mixed, "alert", start, 100, 50), "first of N admitted");
    c.expect(message(mixed, "note", start + 1, 110, 40), "Nth admitted");
    c.expect(!message(mixed, "note", start + 2, 300, 900), "N+1 counted");
    c.expect(!message(mixed, "alert", start + 3, 200, 1000), "overflow alert counted");
    c.expect(!message(mixed, "note", start + 4, 400, 800), "another overflow note counted");
    c.expect(mixed.admitted == 2, "counted messages do not increase admitted");
    c.expect(!take(mixed, window, start + window - 1), "counts held until window ends");
    auto sum = take(mixed, window, start + window);
    c.expect(sum && sum->alerts == 1 && sum->notes == 2, "one summary with mixed counts");
    c.expect(sum && sum->receivedFirstMs == 200 && sum->receivedLastMs == 400,
             "arrival range covers only counted messages, including clock changes");
    c.expect(sum && sum->madeFirstMs == 800 && sum->madeLastMs == 1000,
             "record range covers only counted messages, including out-of-order records");
    c.expect(sum && string(sum->type()) == "alert", "mixed summary is an alert");
    c.expect(cleared(mixed), "taking summary clears expired state and ranges");
    c.expect(!take(mixed, window, start + 2 * window), "summary returned only once");

    State boundary;
    message(boundary, "note", start);
    message(boundary, "note", start + 1);
    message(boundary, "note", start + 2, 500, 600);
    c.expect(message(boundary, "alert", start + window), "exact boundary closes old window and admits");
    c.expect(boundary.windowStartMs == start + window && boundary.admitted == 1 && boundary.counted.empty(),
             "exact boundary opens fresh window");
    sum = take(boundary, window, start + window);
    c.expect(sum && sum->notes == 1 && sum->alerts == 0 && string(sum->type()) == "note",
             "note-only summary stays a note even when next admitted message is an alert");
    c.expect(boundary.admitted == 1 && boundary.windowStartMs == start + window,
             "taking pending summary leaves current window alone");
    c.expect(message(boundary, "note", start + 6 * window), "quiet five minutes then admitted at once");
    c.expect(boundary.admitted == 1 && boundary.windowStartMs == start + 6 * window,
             "quiet interval opens a fresh window");

    State consecutive;
    message(consecutive, "note", start);
    message(consecutive, "note", start + 1);
    message(consecutive, "alert", start + 2, 400, 900);
    message(consecutive, "note", start + 3, 500, 800);
    message(consecutive, "note", start + window);
    message(consecutive, "note", start + window + 1);
    message(consecutive, "note", start + window + 2, 600, 700);
    message(consecutive, "alert", start + window + 3, 700, 1000);
    message(consecutive, "alert", start + window + 4, 800, 600);
    c.expect(message(consecutive, "note", start + 2 * window), "third window admitted before any take");
    c.expect(consecutive.pending.alerts == 3 && consecutive.pending.notes == 2,
             "two overflowing windows accumulate in pending");
    sum = take(consecutive, window, start + 2 * window);
    c.expect(sum && sum->alerts == 3 && sum->notes == 2, "accumulated counts returned together");
    c.expect(sum && sum->receivedFirstMs == 400 && sum->receivedLastMs == 800 &&
             sum->madeFirstMs == 600 && sum->madeLastMs == 1000, "accumulated ranges span both windows");
    c.expect(sum && string(sum->type()) == "alert", "accumulated alert summary type");
    c.expect(!take(consecutive, window, start + 3 * window) && cleared(consecutive),
             "no duplicate summary after pending was taken");

    State unlimited;
    bool all = true;
    for (int i = 0; i < 10001; ++i)
        all = message(unlimited, i % 2 ? "alert" : "note", start + i, i, i, 0) && all;
    c.expect(all && cleared(unlimited), "limit zero always admits without tracking");
    c.expect(!take(unlimited, window, start + 10 * window), "unlimited produces no summary");

    State other;
    bool untouched = true;
    for (const string ev : {"restart", "up", "down", "update", "stop", "remote-desktop", "", "Alert"})
        untouched = admit(other, "event", ev, 1, window, start, 1, 1) && cleared(other) && untouched;
    for (const string kind : {"heartbeat", "log", "other"})
        untouched = admit(other, kind, "alert", 1, window, start, 1, 1) && cleared(other) && untouched;
    c.expect(untouched, "non-message records are not handled by limiter");
    message(other, "note", start);
    c.expect(admit(other, "event", "restart", 1, window, start + window, 1, 1) &&
             other.windowStartMs == start && other.admitted == 1, "non-message leaves open window alone");

    State shutdown;
    message(shutdown, "note", start);
    message(shutdown, "note", start + 1);
    message(shutdown, "alert", start + 2, 100, 200);
    message(shutdown, "note", start + window);
    message(shutdown, "note", start + window + 1);
    message(shutdown, "note", start + window + 2, 300, 400);
    sum = take(shutdown, window, start + window + 3, true);
    c.expect(sum && sum->alerts == 1 && sum->notes == 1, "shutdown flush combines pending and open counts");
    c.expect(cleared(shutdown), "shutdown flush clears state");
    c.expect(!take(shutdown, window, start + window + 3, true), "shutdown flush only once");

    if (c.fails) {
        cerr << "message-limit-selftest: " << c.fails << " of " << c.checks << " checks failed" << endl;
        return 1;
    }
    cout << "message-limit-selftest: all " << c.checks << " checks passed" << endl;
    return 0;
}

}  // namespace msglimit
