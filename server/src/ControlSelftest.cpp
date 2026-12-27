// =============================================================================
// anchorbolt-server control-selftest
// =============================================================================

#include "ServeInternal.h"
#include "Serve.h"
#include "HttpTaskQueue.h"

#include <climits>
#include <iostream>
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

// A fixed, repeatable sequence of small numbers to vary the stress cases.
struct Sequence {
    uint32_t state;
    uint32_t below(uint32_t bound) {
        state = state * 1664525u + 1013904223u;
        return (state >> 16) % bound;
    }
};

struct ObservedPool : httplib::TaskQueue {
    unique_ptr<httplib::TaskQueue> pool;
    function<void()> admitted;
    ObservedPool(size_t base, size_t held, function<void()> observe)
        : pool(makeHttpPool(base, base + held)), admitted(std::move(observe)) {}
    bool enqueue(function<void()> job) override {
        admitted();
        return pool->enqueue(std::move(job));
    }
    void shutdown() override { pool->shutdown(); }
};

struct ObservedQueue : HttpTaskQueue {
    using HttpTaskQueue::HttpTaskQueue;
    // Called by the pool at admission, under the queue's lock.
    bool withinRoom() const { return running_ <= baseWorkers_ + min(credits_, maxHeld_); }
};

struct QueueTest {
    mutex mutex_;
    condition_variable changed;
    set<int> started, ended;
    map<int, int> actions, completed;
    bool release = false, shut = false;
    atomic<bool> stopping{false}, valid{true};
    atomic<int> admitted{0};
    unique_ptr<ObservedQueue> queue;

    QueueTest(size_t base = 2, size_t held = 1, size_t queued = 2) {
        auto pool = make_unique<ObservedPool>(base, held, [this] {
            if (!stopping && !queue->withinRoom()) valid = false;
            ++admitted;
        });
        queue = make_unique<ObservedQueue>(base, held, queued, std::move(pool), [this] {
            stopping = true;
            lock_guard<mutex> lock(mutex_);
            release = true;
            changed.notify_all();
        });
    }
    ~QueueTest() { shutdown(); }
    void shutdown() {
        if (shut) return;
        queue->shutdown();
        shut = true;
    }
    template<class F> void await(F condition) {
        unique_lock<mutex> lock(mutex_);
        if (!changed.wait_for(lock, chrono::seconds(5), condition))
            throw runtime_error("queue condition not reached within 5 s");
    }
    bool add(int id) {
        return queue->enqueue([this, id] {
            unique_lock<mutex> lock(mutex_);
            started.insert(id);
            changed.notify_all();
            while (!release) {
                changed.wait(lock, [&] { return release || actions[id] != 0; });
                if (release) break;
                int action = actions[id];
                actions[id] = 0;
                lock.unlock();
                if (action == 1) {
                    HttpTaskQueue::takeCredit({});
                    HttpTaskQueue::takeCredit({});
                }
                lock.lock();
                completed[id] = action;
                changed.notify_all();
                if (action == 3) break;
            }
            ended.insert(id);
            changed.notify_all();
        });
    }
    void act(int id, int action) {
        {
            lock_guard<mutex> lock(mutex_);
            actions[id] = action;
            completed[id] = 0;
            changed.notify_all();
        }
        await([&] { return completed[id] == action; });
    }
    bool pending(int id) {
        unique_lock<mutex> lock(mutex_);
        return !changed.wait_for(lock, chrono::milliseconds(20), [&] { return started.count(id); });
    }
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
    // For a hold without the connection check, which signals nothing.
    void waitHeld(const string& app = "a") {
        auto until = chrono::steady_clock::now() + chrono::seconds(5);
        while (channel.contact(app) != Contact::Held) {
            if (chrono::steady_clock::now() > until) throw runtime_error("poll not held within 5 s");
            this_thread::yield();
        }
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
            f.channel.maxHeld = 2;
            auto old = f.poll();
            mutex gateMutex;
            condition_variable gate;
            bool entered = false, release = false;
            FinishThreads finish{[&] {
                { lock_guard<mutex> lock(gateMutex); release = true; gate.notify_all(); }
                f.join();
            }};
            // Keep the old worker outside the channel lock while the new one is held.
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
            expect(f.count() == 1, "the old poll's slot stays in use until it is done");
            auto second = f.hold(newer);
            f.held();
            expect(f.count() == 2, "new request holds beside the ending one");
            {
                lock_guard<mutex> lock(gateMutex);
                release = true;
                gate.notify_all();
            }
            auto end = f.get(first);
            expect(end.end == End::Superseded && end.waitSec == 25 &&
                   end.superseded == (nextRun == "r" ? "run" : "other"), "superseded run classification");
            expect(f.count() == 1, "old worker frees only its own slot");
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
        expect(!f.channel.take("a", old, -1, &superseded) && superseded == "other",
               "older take rejected under lock");
        expect(command.wait_for(chrono::milliseconds(0)) != future_status::ready && f.take(newer) == cmds,
               "old take neither settles nor consumes newer run's command");
        f.handled(cmds, "a", "new");
        expect(jsafe::boolean(f.get(command), "ok"), "newer run answers its command");
        auto sameRun = f.poll("a", "new");
        expect(!f.channel.take("a", newer, -1, &superseded) && superseded == "run",
               "stale take same run classification");
        expect(f.take(sameRun).empty(), "no command left after handling");
    });
    test("give back", [&](ChannelTest& f) {
        auto ticket = f.poll();
        auto command = f.start([&] { return f.channel.command("a", {{"action", "restart"}}, 5); });
        f.queued();
        expect(f.channel.hold("a", ticket, 2, {}).end == End::Woken, "queued command wakes old poll");
        expect(f.take(ticket).size() == 1, "command taken");
        f.channel.giveBack("a", ticket);
        {
            lock_guard<mutex> lock(f.channel.mutex_);
            const auto& box = f.channel.apps.at("a").outbox;
            expect(box.size() == 1 && box.front().run.empty() && !box.front().acked, "command given back waits again");
        }
        auto cmds = f.channel.poll("a", "new", -1, "", {}, Json::array(), false);
        expect(cmds.size() == 1 && command.wait_for(chrono::milliseconds(0)) != future_status::ready,
               "newer run receives a command given back");
        f.channel.giveBack("a", ticket);
        {
            lock_guard<mutex> lock(f.channel.mutex_);
            expect(f.channel.apps.at("a").outbox.front().run == "new", "an older request gives back nothing of a newer one");
        }
        f.handled(cmds, "a", "new");
        expect(jsafe::boolean(f.get(command), "ok"), "newer run answers it");
    });
    test("resent is not given back", [&](ChannelTest& f) {
        auto ticket = f.poll();
        auto command = f.start([&] { return f.channel.command("a", {{"action", "restart"}}, 5); });
        f.queued();
        auto cmds = f.channel.poll("a", "r", -1, "", {}, Json::array(), false);   // handed over by a live frame
        expect(cmds.size() == 1 && f.take(ticket) == cmds, "take resends what the run already has");
        f.channel.giveBack("a", ticket);
        {
            lock_guard<mutex> lock(f.channel.mutex_);
            expect(f.channel.apps.at("a").outbox.front().run == "r", "a resent command stays with its run");
        }
        auto second = f.start([&] { return f.channel.command("a", {{"action", "update"}}, 5); });
        {
            unique_lock<mutex> lock(f.channel.mutex_);
            auto& app = f.channel.apps.at("a");
            if (!app.cv.wait_for(lock, chrono::seconds(5), [&] { return app.outbox.size() == 2; }))
                throw runtime_error("second command not queued within 5 s");
        }
        expect(f.take(ticket).size() == 2, "second command taken");
        cmds = f.channel.poll("a", "r", -1, "", {}, Json::array(), false);   // and sent with a live frame
        f.channel.giveBack("a", ticket);
        {
            lock_guard<mutex> lock(f.channel.mutex_);
            expect(f.channel.apps.at("a").outbox.back().run == "r", "a command sent after take() stays with its run");
        }
        f.handled(cmds);
        expect(jsafe::boolean(f.get(command), "ok") && jsafe::boolean(f.get(second), "ok"), "its run answers both");
    });
    test("held callback", [&](ChannelTest& f) {
        f.channel.maxHeld = 1;
        atomic<int> calls{0};
        auto a = f.poll(), b = f.poll("b");
        auto held = f.start([&] { return f.channel.hold("a", a, 25, {}, [&] {
            lock_guard<mutex> lock(f.channel.mutex_);   // called without the channel lock
            ++calls;
            return true;
        }); });
        auto until = chrono::steady_clock::now() + chrono::seconds(5);
        while (calls == 0 && chrono::steady_clock::now() < until) this_thread::yield();
        expect(calls == 1 && f.count() == 1, "called once the poll is held");
        expect(f.channel.hold("b", b, 25, {}, [&] { ++calls; return true; }).end == End::NotHeld && calls == 1, "not called when refused");
        f.channel.wake("a");
        expect(f.get(held).end == End::Woken && calls == 1, "called once");
        expect(f.count() == 1 && f.channel.contact("a") == Contact::Polling, "the slot stays in use while the connection closes");
        expect(f.channel.hold("b", b, 25, {}).end == End::NotHeld, "a closing connection counts against the limit");
        f.channel.connectionEnded("a");
        expect(f.count() == 0, "the slot is free when the connection has ended");
        bool thrown = false;
        try { f.channel.hold("b", b, 25, {}, []() -> bool { throw runtime_error("no worker"); }); }
        catch (const runtime_error&) { thrown = true; }
        expect(thrown && f.count() == 0 && f.channel.contact("b") == Contact::Polling, "a failed callback leaves no slot in use");
    });
    test("slots per app", [&](ChannelTest& f) {
        auto keep = [] { return true; };
        vector<future<HoldResult>> holds;
        auto start = [&](const Ticket& t) {
            holds.push_back(f.start([&f, t, keep] { return f.channel.hold("a", t, 25, {}, keep); }));
        };
        start(f.poll());
        f.waitHeld();
        auto second = f.poll();
        expect(f.get(holds[0]).end == End::Superseded, "first released");
        start(second);
        f.waitHeld();
        expect(f.count() == 2, "one held beside one closing");
        auto third = f.poll();
        expect(f.get(holds[1]).end == End::Superseded, "second released by the third request");
        auto refused = f.channel.hold("a", third, 25, {}, keep);
        expect(refused.end == End::NotHeld && refused.waitSec == 0 && f.count() == 2,
               "a third request is not held while two connections close");
        auto other = f.poll("b");
        auto b = f.hold(other, "b");
        f.held("b");
        f.channel.connectionEnded("a");
        start(f.poll());
        f.waitHeld();
        expect(f.count() == 3, "held again once one has ended");
        f.channel.wake("a");
        f.channel.wake("b");
        expect(f.get(holds[2]).end == End::Woken && f.get(b).end == End::Woken, "released");
        f.channel.connectionEnded("a");
        f.channel.connectionEnded("a");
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
    for (bool woken : {false, true}) {
        test(woken ? "live frame after wake" : "live frame supersedes hold", [&](ChannelTest& f) {
            auto ticket = f.poll("a", "A");
            mutex gateMutex;
            condition_variable gate;
            bool entered = false, release = false;
            FinishThreads finish{[&] {
                { lock_guard<mutex> lock(gateMutex); release = true; gate.notify_all(); }
                f.join();
            }};
            auto held = f.hold(ticket, "a", 25, [&] {
                if (woken) return false;
                unique_lock<mutex> lock(gateMutex);
                entered = true;
                gate.notify_all();
                return !gate.wait_for(lock, chrono::seconds(5), [&] { return release; });
            });
            if (woken) f.held();
            else {
                unique_lock<mutex> lock(gateMutex);
                if (!gate.wait_for(lock, chrono::seconds(5), [&] { return entered; }))
                    throw runtime_error("live frame gate did not start");
            }
            auto caller = f.start([&] { return f.channel.command("a", {{"action", "restart"}}, 5); });
            f.queued();
            if (woken) expect(f.get(held).end == End::Woken, "old poll woken before live frame");
            auto cmds = f.channel.poll("a", "B", -1, "", {}, Json::array(), false);
            expect(cmds.size() == 1 && f.channel.contact("a") == Contact::Polling, "other run live frame takes command and ends the hold");
            {
                lock_guard<mutex> lock(gateMutex);
                release = true;
                gate.notify_all();
            }
            if (!woken) {
                auto end = f.get(held);
                expect(end.end == End::Superseded && end.superseded == "other",
                       "other run live frame supersedes holder");
            }
            string superseded;
            expect(!f.channel.take("a", ticket, -1, &superseded) && superseded == "other",
                   "old take rejected after other run live frame");
            expect(caller.wait_for(chrono::milliseconds(0)) != future_status::ready,
                   "old take does not settle live frame command");
            expect(f.channel.poll("a", "B", -1, "", {}, Json::array(), false) == cmds,
                   "command remains with live frame run");
            f.handled(cmds, "a", "B");
            expect(jsafe::boolean(f.get(caller), "ok"), "live frame run result reaches caller");
        });
    }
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
            map<int, string> runs;
            atomic<bool> oneRun{true};
            auto deadline = chrono::steady_clock::now() + chrono::milliseconds(500);
            vector<future<bool>> pollers, callers;
            auto observeCount = [&] {
                lock_guard<mutex> lock(f.channel.mutex_);
                int count = 0;
                for (const auto& [id, app] : f.channel.apps) {
                    count += app.slots;
                    if (app.slots < (app.held ? 1 : 0) || app.slots > AgentChannel::kMaxSlotsPerApp) valid = false;
                }
                if (count != f.channel.heldPolls || count < 0 || count > f.channel.maxHeld) valid = false;
            };
            FinishThreads finish{[&] { done = true; f.join(); }};
            for (int i = 0; i < 16; ++i) {
                pollers.push_back(f.start([&, i] {
                    Sequence pick{1234u + i};
                    while (!done) {
                        string app = to_string(pick.below(appCount));
                        string run = "r" + to_string(pick.below(3));
                        Ticket ticket;
                        Json cmds = f.channel.poll(app, run, -1, "", {}, Json::array(), false, &ticket);
                        if (cmds.empty()) {
                            if (pick.below(3) == 0) f.channel.wake(app);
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
                                for (const auto& cmd : cmds) {
                                    int number = (int)jsafe::i64(jsafe::object(cmd, "args"), "serial", -1);
                                    seen.insert(number);
                                    auto [it, inserted] = runs.emplace(number, run);
                                    if (!inserted && it->second != run) oneRun = false;
                                }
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
                    Sequence pick{5678u + i};
                    do {
                        int number = serial++;
                        { lock_guard<mutex> lock(seenMutex); sent.insert(number); }
                        string app = to_string(pick.below(appCount));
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
            expect(oneRun, "stress each command handed to only one run");
            expect(!sent.empty() && sent == seen, "stress every command handed over at least once");
        });
    }
    expect(!HttpTaskQueue::takeCredit({}), "no credit outside a job");   // outside a job: nothing happens
    try {
        QueueTest q;
        expect(q.add(0) && q.add(1), "queue accepts base jobs");
        q.await([&] { return q.started.size() == 2; });
        expect(q.add(2) && q.pending(2), "base plus one waits");
        q.act(0, 1);
        q.await([&] { return q.started.count(2); });
        expect(q.add(3) && q.add(4), "queue accepts waiting jobs");
        q.act(1, 1);
        expect(q.pending(3) && q.pending(4), "credits above held add no room");
        expect(!q.add(5), "queue bound refuses");
        q.act(0, 3);
        q.await([&] { return q.started.count(3); });
        expect(q.pending(4), "ending one job starts only the next");
        q.act(1, 3);
        expect(q.pending(4), "a job ending with its credit starts nothing beyond the base");
        q.act(2, 3);
        q.await([&] { return q.started.count(4); });
        expect(q.add(5) && q.pending(5), "job waits before shutdown");
        q.shutdown();
        expect(q.stopping && q.ended.size() == 6 && q.admitted == 6 && q.valid,
               "shutdown releases holders, runs waiting jobs and joins");
        expect(!q.add(6), "shutdown refuses new jobs");
    } catch (const exception& e) {
        expect(false, string("worker queue: ") + e.what());
    }
    try {
        QueueTest q(1, 2, 2);
        expect(q.add(0), "queue accepts credit owner");
        q.await([&] { return q.started.count(0); });
        expect(q.add(1) && q.add(2), "queue accepts credit waiters");
        q.act(0, 1);
        q.await([&] { return q.started.count(1); });
        expect(q.pending(2), "taking credit twice adds only one worker");
        q.act(0, 3);
        expect(q.pending(2), "job exit returns its credit before draining");
        q.act(1, 3);
        q.await([&] { return q.started.count(2); });
        q.shutdown();
        expect(q.valid && q.ended.size() == 3, "credit cleanup preserves base limit");
    } catch (const exception& e) {
        expect(false, string("worker credit cleanup: ") + e.what());
    }
    // The channel and the queue together: polls of a few apps supersede each
    // other and their connections take a moment to close.
    try {
        AgentChannel channel;
        channel.maxHeld = 4;
        channel.heldCheck = chrono::milliseconds(1);
        channel.epoch = "test";
        struct SlotQueue : HttpTaskQueue {
            using HttpTaskQueue::HttpTaskQueue;
            size_t credits() const { return credits_; }
        };
        SlotQueue* queue = nullptr;
        atomic<bool> valid{true};
        atomic<int> ran{0}, held{0};
        auto pool = make_unique<ObservedPool>(3, 4, [&] { if (queue && queue->credits() > 4) valid = false; });
        SlotQueue q(3, 4, 4000, std::move(pool), [&] { channel.stopHolding(); });
        queue = &q;
        auto observe = [&] {
            lock_guard<mutex> lock(channel.mutex_);
            int count = 0;
            for (const auto& [id, a] : channel.apps) {
                count += a.slots;
                if (a.slots > AgentChannel::kMaxSlotsPerApp) valid = false;
            }
            if (count != channel.heldPolls || count > channel.maxHeld) valid = false;
        };
        for (int n = 0; n < 400; ++n) {
            bool accepted = q.enqueue([&, n] {
                string app = to_string(n % 5);
                Ticket ticket;
                channel.poll(app, "r" + to_string(n % 7), -1, "", {}, Json::array(), false, &ticket);
                auto end = channel.hold(app, ticket, 25, {}, [&, app] {
                    return HttpTaskQueue::takeCredit([&, app] { channel.connectionEnded(app); });
                });
                if (end.end != End::NotHeld) ++held;
                observe();
                this_thread::sleep_for(chrono::microseconds(200));   // the connection closes
                observe();
                ++ran;
            });
            if (!accepted) valid = false;
        }
        auto until = chrono::steady_clock::now() + chrono::seconds(20);
        // Holders left at the end have no successor.
        while (ran < 400 && chrono::steady_clock::now() < until) {
            for (int i = 0; i < 5; ++i) channel.wake(to_string(i));
            this_thread::sleep_for(chrono::milliseconds(1));
        }
        q.shutdown();
        expect(ran == 400 && valid && held > 0, "credits and slots stay within the limit while connections close");
        expect(channel.heldPolls == 0 && q.credits() == 0, "no slot or credit left");
    } catch (const exception& e) {
        expect(false, string("slots and credits: ") + e.what());
    }
    try {
        QueueTest q(3, 2, 2000);
        atomic<int> ran{0};
        atomic<bool> accepted{true};
        vector<thread> producers;
        FinishThreads finish{[&] {
            for (auto& t : producers) if (t.joinable()) t.join();
            q.shutdown();
        }};
        for (int i = 0; i < 6; ++i) {
            producers.emplace_back([&, i] {
                for (int n = 0; n < 200; ++n) {
                    if (!q.queue->enqueue([&, n, i] {
                        if ((n + i) % 3) HttpTaskQueue::takeCredit({});
                        this_thread::yield();
                        {
                            lock_guard<mutex> lock(q.mutex_);
                            ++ran;
                            q.changed.notify_all();
                        }
                    })) accepted = false;
                }
            });
        }
        for (auto& t : producers) t.join();
        q.await([&] { return ran == 1200; });
        q.shutdown();
        expect(accepted && q.valid && q.admitted == 1200, "concurrent queue admissions stay within room; all jobs run");
    } catch (const exception& e) {
        expect(false, string("worker queue stress: ") + e.what());
    }
    if (fails) {
        cerr << "control-selftest: " << fails << " of " << checks << " checks failed" << endl;
        return 1;
    }
    cout << "control-selftest: all " << checks << " checks passed" << endl;
    return 0;
}
