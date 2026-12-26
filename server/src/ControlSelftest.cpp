// =============================================================================
// anchorbolt-server control-selftest
// =============================================================================

#include "ServeInternal.h"
#include "Serve.h"

#include <climits>
#include <iostream>
#include <random>
#include <stdexcept>
#include <thread>

using namespace std;
using namespace tc;
using namespace serveimpl;

namespace {
using End = AgentChannel::End;
using Contact = AgentChannel::Contact;
using Ticket = AgentChannel::Ticket;
using HoldResult = AgentChannel::HoldResult;

struct FinishThreads {
    function<void()> finish;
    ~FinishThreads() { finish(); }
};

struct ChannelTest {
    AgentChannel channel;
    atomic<int64_t> ms{60000};
    mutex signalMutex;
    condition_variable changed;
    int64_t checkedAt = -1;
    uint64_t checkCount = 0;
    vector<thread> threads;

    ChannelTest() {
        channel.maxHeld = 4;
        channel.heldCheck = chrono::milliseconds(1);
        channel.epoch = "test";
        channel.clock = [this] { return chrono::steady_clock::time_point(chrono::milliseconds(ms.load())); };
    }
    void join() {
        channel.stopHolding();
        for (auto& t : threads) if (t.joinable()) t.join();
    }
    ~ChannelTest() { join(); }
    template<class F> auto start(F fn) {
        packaged_task<decltype(fn())()> task(std::move(fn));
        auto result = task.get_future();
        threads.emplace_back(std::move(task));
        return result;
    }
    template<class T> T get(future<T>& result) {
        if (result.wait_for(chrono::seconds(5)) != future_status::ready) {
            channel.stopHolding();
            throw runtime_error("worker did not finish within 5 s");
        }
        return result.get();
    }
    Ticket poll(const string& app = "a", const string& run = "r") {
        Ticket t;
        channel.poll(app, run, -1, "test", {}, Json::array(), false, &t);
        return t;
    }
    future<HoldResult> hold(const Ticket& t, const string& app = "a", int seconds = 25,
                            function<bool()> closed = {}) {
        return start([this, t, app, seconds, closed] {
            return channel.hold(app, t, seconds, [this, closed] {
                bool done = closed && closed();
                {
                    lock_guard<mutex> lock(signalMutex);
                    checkedAt = ms.load();
                    ++checkCount;
                    changed.notify_all();
                }
                return done;
            });
        });
    }
    template<class F> void await(F condition) {
        unique_lock<mutex> lock(signalMutex);
        if (!changed.wait_for(lock, chrono::seconds(5), condition))
            throw runtime_error("condition not reached within 5 s");
    }
    void held(const string& app = "a") {
        await([&] { return channel.contact(app) == Contact::Held; });
    }
    void queued(const string& app = "a") {
        unique_lock<mutex> lock(channel.mutex_);
        auto& a = channel.apps.at(app);
        if (!a.cv.wait_for(lock, chrono::seconds(5), [&] { return !a.outbox.empty(); }))
            throw runtime_error("command not queued within 5 s");
    }
    int count() {
        lock_guard<mutex> lock(channel.mutex_);
        return channel.heldPolls;
    }
    Json input(const string& app = "a") {
        return channel.input(app, {{"tc_key_down", Json{{"key", "a"}}}});
    }
    Json take(const Ticket& t, const string& app = "a") {
        auto cmds = channel.take(app, t, -1);
        if (!cmds) throw runtime_error("unexpected supersession");
        return std::move(*cmds);
    }
    // Answers cmds; returns what that request was handed in turn.
    Json handled(const Json& cmds, const string& app = "a", const string& run = "r") {
        Json results = Json::array();
        vector<string> acks;
        for (const auto& cmd : cmds) {
            string id = jsafe::str(cmd, "id");
            acks.push_back(id);
            results.push_back({{"id", id}, {"ok", true}});
        }
        return channel.poll(app, run, -1, "", acks, results, false);
    }
};
} // namespace

int cmdControlSelftest(const vector<string>& args) {
    if (!args.empty()) {
        cerr << "usage: anchorbolt-server control-selftest" << endl;
        return 2;
    }
    int checks = 0, fails = 0;
    auto expect = [&](bool ok, const string& what) {
        ++checks;
        if (!ok) { ++fails; cerr << "FAIL " << what << endl; }
    };
    auto test = [&](const string& name, auto fn) {
        try {
            ChannelTest f;
            fn(f);
            expect(f.count() == 0, name + ": no held slots left");
        } catch (const exception& e) {
            expect(false, name + ": " + e.what());
        }
    };

    test("command", [&](ChannelTest& f) {
        auto ticket = f.poll();
        auto held = f.hold(ticket);
        f.held();
        auto command = f.start([&] { return f.channel.command("a", {{"action", "restart"}}, 5); });
        auto end = f.get(held);
        expect(end.end == End::Woken && end.waitSec == 25, "command wakes held poll");
        Json cmds = f.take(ticket);
        expect(cmds.size() == 1 && jsafe::str(cmds[0], "action") == "restart", "take hands over command");
        expect(f.take(ticket) == cmds, "unacknowledged command is resent");
        f.handled(cmds);
        expect(jsafe::boolean(f.get(command), "ok") && f.take(ticket).empty(), "handled command is not resent");
    });
    test("input", [&](ChannelTest& f) {
        auto ticket = f.poll();
        auto held = f.hold(ticket);
        f.held();
        expect(jsafe::boolean(f.input(), "ok"), "input accepted");
        expect(f.get(held).end == End::Woken, "input wakes held poll");
        Json cmds = f.take(ticket);
        expect(cmds.size() == 1, "input handed over");
        vector<string> acks;
        for (const auto& cmd : cmds) acks.push_back(jsafe::str(cmd, "id"));
        f.channel.poll("a", "r", -1, "", acks, Json::array(), false);
        expect(f.take(ticket).empty(), "ack removes input without a result");
    });
    test("wake before hold", [&](ChannelTest& f) {
        f.channel.wake("unknown");
        expect(f.channel.apps.empty(), "wake does not create an app");
        auto ticket = f.poll();
        f.channel.wake("a");
        auto end = f.channel.hold("a", ticket, 4, {});
        expect(end.end == End::Woken && end.waitSec == 4, "wake between poll and hold is retained");
        expect(f.take(ticket).empty(), "plain wake has no commands");
        ticket = f.poll();
        auto command = f.start([&] { return f.channel.command("a", {{"action", "restart"}}, 5); });
        f.queued();
        end = f.channel.hold("a", ticket, 4, {});
        expect(end.end == End::Woken && end.waitSec == 4, "queued command before hold is retained");
        auto cmds = f.take(ticket);
        expect(cmds.size() == 1, "take finds command queued before hold");
        f.handled(cmds);
        expect(jsafe::boolean(f.get(command), "ok"), "command before hold answered");
    });
    test("expiry", [&](ChannelTest& f) {
        auto ticket = f.poll();
        auto held = f.hold(ticket, "a", 100);
        f.held();
        f.ms = 60000 + 24999;
        f.await([&] { return f.checkedAt == f.ms.load(); });
        uint64_t checked;
        { lock_guard<mutex> lock(f.signalMutex); checked = f.checkCount; }
        f.await([&] { return f.checkCount > checked; });
        expect(held.wait_for(chrono::milliseconds(0)) != future_status::ready && f.count() == 1,
               "not expired before granted time");
        f.ms = 60000 + 25000;
        auto end = f.get(held);
        expect(end.end == End::Expired && end.waitSec == 25, "expires exactly at granted cap");
        expect(f.take(ticket).empty(), "expired empty poll takes nothing");
    });
    for (const string nextRun : {"r", "other"}) {
        test("superseded " + nextRun, [&](ChannelTest& f) {
            f.channel.maxHeld = 1;
            auto old = f.poll();
            mutex gateMutex;
            condition_variable gate;
            bool entered = false, release = false;
            FinishThreads finish{[&] {
                { lock_guard<mutex> lock(gateMutex); release = true; gate.notify_all(); }
                f.join();
            }};
            // Keep the old worker outside the channel lock while the new one takes its slot.
            auto first = f.hold(old, "a", 25, [&] {
                unique_lock<mutex> lock(gateMutex);
                entered = true;
                gate.notify_all();
                return !gate.wait_for(lock, chrono::seconds(5), [&] { return release; });
            });
            {
                unique_lock<mutex> lock(gateMutex);
                if (!gate.wait_for(lock, chrono::seconds(5), [&] { return entered; })) {
                    release = true;
                    gate.notify_all();
                    throw runtime_error("connection check did not start");
                }
            }
            auto newer = f.poll("a", nextRun);
            expect(f.count() == 0, "new control request gives up old slot immediately");
            auto second = f.hold(newer);
            f.held();
            expect(f.count() == 1, "new request holds with maxHeld 1");
            {
                lock_guard<mutex> lock(gateMutex);
                release = true;
                gate.notify_all();
            }
            auto end = f.get(first);
            expect(end.end == End::Superseded && end.waitSec == 25 &&
                   end.superseded == (nextRun == "r" ? "run" : "other"), "superseded run classification");
            expect(f.count() == 1, "old worker cannot release new slot");
            f.channel.wake("a");
            expect(f.get(second).end == End::Woken, "new holder still wakes");
            auto stale = f.channel.hold("a", old, 3, {});
            expect(stale.end == End::Superseded && stale.waitSec == 3 &&
                   stale.superseded == end.superseded, "supersession before hold is retained");
        });
    }
    test("stale take", [&](ChannelTest& f) {
        auto old = f.poll();
        f.channel.wake("a");
        expect(f.channel.hold("a", old, 2, {}).end == End::Woken, "old request woken before later arrival");
        auto newer = f.poll("a", "new");
        auto command = f.start([&] { return f.channel.command("a", {{"action", "restart"}}, 5); });
        f.queued();
        auto cmds = f.take(newer);
        expect(cmds.size() == 1, "command handed to newer run");
        string superseded;
        expect(!f.channel.take("a", old, -1, &superseded) && superseded == "other", "older take rejected under lock");
        expect(command.wait_for(chrono::milliseconds(0)) != future_status::ready && f.take(newer) == cmds,
               "old take neither settles nor consumes newer run's command");
        f.handled(cmds, "a", "new");
        expect(jsafe::boolean(f.get(command), "ok"), "newer run answers its command");
        auto sameRun = f.poll("a", "new");
        expect(!f.channel.take("a", newer, -1, &superseded) && superseded == "run", "stale take same run classification");
        expect(f.take(sameRun).empty(), "no command left after handling");
    });
    test("limit and reuse", [&](ChannelTest& f) {
        f.channel.maxHeld = 1;
        auto a = f.poll();
        auto first = f.hold(a);
        f.held();
        auto b = f.poll("b");
        auto refused = f.channel.hold("b", b, 2, {});
        expect(refused.end == End::NotHeld && refused.waitSec == 0 && f.count() == 1, "full limit refuses hold");
        f.channel.wake("a");
        expect(f.get(first).end == End::Woken, "first slot freed");
        auto next = f.hold(b, "b");
        f.held("b");
        expect(f.count() == 1, "freed slot reused");
        f.channel.wake("b");
        expect(f.get(next).end == End::Woken, "reused slot freed");
    });
    test("closed", [&](ChannelTest& f) {
        auto t = f.poll();
        atomic<int> calls{0};
        FinishThreads finish{[&] { f.join(); }};
        auto held = f.hold(t, "a", 25, [&] {
            lock_guard<mutex> lock(f.channel.mutex_);
            ++calls;
            return true;
        });
        auto end = f.get(held);
        expect(end.end == End::Closed && end.waitSec == 25 && calls == 1,
               "closed check runs without channel lock and ends on first check");
    });
    test("stop", [&](ChannelTest& f) {
        f.channel.maxHeld = 12;
        vector<future<HoldResult>> waiting;
        for (int i = 0; i < 12; ++i) {
            string app = to_string(i);
            auto t = f.poll(app);
            waiting.push_back(f.hold(t, app));
            f.held(app);
        }
        expect(f.count() == 12, "many apps held");
        f.channel.stopHolding();
        for (auto& held : waiting) expect(f.get(held).end == End::Stopped, "stop releases holder");
        auto t = f.poll();
        auto end = f.channel.hold("a", t, 25, {});
        expect(end.end == End::NotHeld && end.waitSec == 0, "stop refuses new holds");
    });
    test("disabled", [&](ChannelTest& f) {
        auto t = f.poll();
        for (int sec : {0, -1}) {
            auto end = f.channel.hold("a", t, sec, {});
            expect(end.end == End::NotHeld && end.waitSec == 0, "nonpositive wait not held");
        }
        f.channel.maxHeld = 0;
        auto end = f.channel.hold("a", t, 25, {});
        expect(end.end == End::NotHeld && end.waitSec == 0, "maxHeld 0 disables holding");
    });
    test("live frame", [&](ChannelTest& f) {
        auto t = f.poll();
        auto held = f.hold(t);
        f.held();
        f.channel.poll("a", "r", -1, "", {}, Json::array(), false);
        {
            lock_guard<mutex> lock(f.channel.mutex_);
            expect(f.channel.apps.at("a").arrival == t.arrival && f.channel.heldPolls == 1,
                   "live frame changes neither arrival nor slot");
        }
        expect(held.wait_for(chrono::milliseconds(0)) != future_status::ready, "live frame does not release hold");
        f.channel.wake("a");
        expect(f.get(held).end == End::Woken, "live frame leaves holder wakeable");
    });
    test("contact", [&](ChannelTest& f) {
        expect(f.channel.contact("a") == Contact::Gone && !f.channel.live("a"), "unknown app gone");
        auto t = f.poll();
        expect(f.channel.contact("a") == Contact::Polling && f.channel.live("a"), "poll makes venue reachable");
        auto held = f.hold(t);
        f.held();
        f.ms += 20000;
        expect(f.channel.contact("a") == Contact::Held && f.channel.live("a"), "held beyond reachable poll age");
        f.channel.wake("a");
        expect(f.get(held).end == End::Woken && f.channel.contact("a") == Contact::Polling, "reply refreshes contact");
        f.ms += 9999;
        expect(f.channel.contact("a") == Contact::Polling, "polling until 10 s after reply");
        f.ms += 1;
        expect(f.channel.contact("a") == Contact::Gone && !f.channel.live("a"), "gone at 10 s after reply");
    });
    test("collection", [&](ChannelTest& f) {
        auto t = f.poll();
        for (int i = 0; i < control::kMaxCmdsPerReply + 1; ++i) f.input();
        auto first = f.take(t);
        expect(first.size() == control::kMaxCmdsPerReply && f.channel.pollsFast("a"), "take caps reply and starts fast phase");
        {
            lock_guard<mutex> lock(f.channel.mutex_);
            const auto& e = f.channel.apps.at("a").outbox.front();
            expect(e.run == "r" && e.handedAt == f.channel.clock(), "take records run and handover time");
        }
        f.handled(first);
        // The acknowledging frame hands over the remaining command, which is resent until handled.
        auto rest = f.take(t);
        expect(rest.size() == 1, "next collection resends remaining command");
        f.handled(rest);
        expect(f.take(t).empty(), "all inputs handled");
        f.input();
        f.ms += (AgentChannel::kInputExpireSec + 1) * 1000;
        expect(f.take(t).empty(), "take drops expired input");
    });

    const pair<int, int> waits[] = {
        {INT_MIN, 0}, {-1, 0}, {0, 0}, {1, 0}, {4, 0}, {5, 0}, {6, 0}, {7, 1},
        {53, 24}, {54, 24}, {55, 25}, {56, 25}, {60, 25}, {INT_MAX, 25}
    };
    for (auto [offline, wait] : waits)
        expect(maxControlWaitSec(offline) == wait, "max wait for offline " + to_string(offline));

    // Each run has concurrent pollers and callers. The clock stays fixed so
    // only wake, supersession and stop end holds; real time bounds the load.
    for (int appCount : {1, 8}) {
        test("stress " + to_string(appCount), [&](ChannelTest& f) {
            f.channel.maxHeld = 16;
            for (int i = 0; i < appCount; ++i) f.poll(to_string(i));
            atomic<bool> done{false}, valid{true};
            atomic<int> serial{0};
            mutex seenMutex;
            set<int> sent, seen;
            auto deadline = chrono::steady_clock::now() + chrono::milliseconds(500);
            vector<future<bool>> pollers, callers;
            auto observeCount = [&] {
                lock_guard<mutex> lock(f.channel.mutex_);
                int count = 0;
                for (const auto& [id, app] : f.channel.apps) if (app.held) ++count;
                if (count != f.channel.heldPolls || count < 0 || count > f.channel.maxHeld) valid = false;
            };
            FinishThreads finish{[&] { done = true; f.join(); }};
            for (int i = 0; i < 16; ++i) {
                pollers.push_back(f.start([&, i] {
                    mt19937 random(1234 + i);
                    while (!done) {
                        string app = to_string(random() % appCount);
                        string run = "r" + to_string(random() % 3);
                        Ticket ticket;
                        Json cmds = f.channel.poll(app, run, -1, "", {}, Json::array(), false, &ticket);
                        if (cmds.empty()) {
                            if (random() % 3 == 0) f.channel.wake(app);
                            auto end = f.channel.hold(app, ticket, 25, [&] { observeCount(); return done.load(); });
                            if (end.end == End::Woken || end.end == End::Expired) {
                                auto taken = f.channel.take(app, ticket, -1);
                                if (taken) cmds = std::move(*taken);
                            }
                        }
                        observeCount();
                        while (!cmds.empty()) {
                            {
                                lock_guard<mutex> lock(seenMutex);
                                for (const auto& cmd : cmds)
                                    seen.insert((int)jsafe::i64(jsafe::object(cmd, "args"), "serial", -1));
                            }
                            cmds = f.handled(cmds, app, run);
                        }
                        this_thread::yield();
                    }
                    return true;
                }));
            }
            for (int i = 0; i < 4; ++i) {
                callers.push_back(f.start([&, i] {
                    mt19937 random(5678 + i);
                    do {
                        int number = serial++;
                        { lock_guard<mutex> lock(seenMutex); sent.insert(number); }
                        string app = to_string(random() % appCount);
                        auto reply = f.channel.command(app, {{"action", "call"}, {"tool", "test"},
                                                              {"args", {{"serial", number}}}}, 4);
                        string error = jsafe::str(reply, "error");
                        if (error == "agent not connected" || error.find("timed out") != string::npos) valid = false;
                        f.channel.wake(app);
                    } while (chrono::steady_clock::now() < deadline);
                    return true;
                }));
            }
            for (auto& caller : callers) expect(f.get(caller), "stress caller finished");
            done = true;
            f.channel.stopHolding();
            for (auto& poller : pollers) expect(f.get(poller), "stress poller finished");
            expect(valid && f.count() == 0, "stress held count bounded and consistent");
            expect(!sent.empty() && sent == seen, "stress every command handed over at least once");
        });
    }
    if (fails) {
        cerr << "control-selftest: " << fails << " of " << checks << " checks failed" << endl;
        return 1;
    }
    cout << "control-selftest: all " << checks << " checks passed" << endl;
    return 0;
}
