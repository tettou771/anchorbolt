// anchorbolt start: connections to the app's MCP server and the tool calls on them.
#pragma once
#include "StartInternal.h"

namespace startimpl {

extern const char* const kAppMcpHost;   // defined in AppMcp.cpp

// At most this many connections from start to the app's MCP server at once.
// Older TrussC MCP servers have 4 workers, v0.9.2 has 8. A kept
// connection holds a worker even while idle; 3 leaves room for other clients.
constexpr int kMaxAppConnections = 3;

// False until this app launch's health reply identifies TrussC v0.9.2 or later.
bool captureKeepsConnections();

// Cancels a wait for a slot (stop, live stopped). Must not take a lock
// that is held while calling into the budget (Core::mu): atomics only.
using AppConnCancel = function<bool()>;

// The slots of kMaxAppConnections. The health poll and the command runner
// take one and wait for it; live captures take what is left and give theirs
// back (claimYield) as soon as one of the others waits. Waits look at their
// cancel every 50 ms, so stop and relaunch never wait out a full timeout.
class AppConnBudget {
public:
    // Health poll, command runner: a slot, waiting up to `wait` for one.
    bool acquire(chrono::milliseconds wait, const AppConnCancel& cancel) {
        unique_lock<mutex> lock(m_);
        ++waiting_;
        bool ok = waitFor(lock, wait, cancel, [&] { return used_ < kMaxAppConnections; });
        --waiting_;
        if (ok) ++used_;
        cv_.notify_all();   // a capture held back by this waiter may go now
        return ok;
    }
    // A live capture: a slot only while nobody else waits for one.
    bool acquireCapture(chrono::milliseconds wait, const AppConnCancel& cancel) {
        unique_lock<mutex> lock(m_);
        bool ok = waitFor(lock, wait, cancel,
                          [&] { return used_ < kMaxAppConnections && waiting_ == 0; });
        if (ok) {
            ++used_;
            ++captures_;
        }
        return ok;
    }
    void release(bool capture, bool yielded = false) {
        lock_guard<mutex> lock(m_);
        --used_;
        if (capture) --captures_;
        if (yielded) --yielding_;
        cv_.notify_all();
    }
    // True when the health poll or the runner waits for a slot and none is
    // free or on its way: the capture that asked closes its connection now
    // and releases with yielded = true. One capture per waiter: the others
    // keep theirs.
    bool claimYield() {
        lock_guard<mutex> lock(m_);
        if (waiting_ <= yielding_ || used_ - yielding_ < kMaxAppConnections) return false;
        ++yielding_;
        return true;
    }
    // Slots neither held (by anyone: captures of an earlier live run too)
    // nor waited for. A live run may have this many captures waiting for a
    // slot on top of the ones it holds.
    int freeSlots() {
        lock_guard<mutex> lock(m_);
        return kMaxAppConnections - used_ - waiting_;
    }

private:
    template <class Pred>
    bool waitFor(unique_lock<mutex>& lock, chrono::milliseconds wait, const AppConnCancel& cancel, Pred pred) {
        auto until = chrono::steady_clock::now() + wait;
        while (!pred()) {
            if (cancel && cancel()) return false;
            auto now = chrono::steady_clock::now();
            if (now >= until) return false;
            cv_.wait_for(lock, min<chrono::steady_clock::duration>(until - now, chrono::milliseconds(50)));
        }
        return true;
    }

    mutex m_;
    condition_variable cv_;
    int used_ = 0, waiting_ = 0, captures_ = 0;
    int yielding_ = 0;   // captures closing for a waiter, slot not released yet
};
extern AppConnBudget g_appConns;   // defined in Start.cpp

// Capture clients may retry a failed reused connection; all their calls are read-only.
struct AppClient : httplib::Client {
    AppClient(int port, bool retry) : httplib::Client(kAppMcpHost, port), retry(retry) {
        set_socket_options([this](socket_t) { freshSocket = true; });
    }
    httplib::Result post(const httplib::Headers& headers, const string& body);

    bool retry;
    bool freshSocket = false;
    int readSec = 0;
};

// One keep-alive connection to the app's MCP server and its slot in
// g_appConns. Requests on it reuse the connection until close() (or the
// app's keep-alive timeout, after which the next request reconnects). The
// client object outlives close(): a reference from cli() stays valid, and
// after open() again its next request connects anew.
class AppLink {
public:
    AppLink(int port, bool capture) : port_(port), capture_(capture) {}
    ~AppLink() { close(); }
    AppLink(const AppLink&) = delete;
    AppLink& operator=(const AppLink&) = delete;

    // Take a slot (no-op when holding one). false = none came free in time,
    // or cancel said stop.
    bool open(chrono::milliseconds wait, const AppConnCancel& cancel = {}) {
        if (held_) return true;
        if (!(capture_ ? g_appConns.acquireCapture(wait, cancel) : g_appConns.acquire(wait, cancel)))
            return false;
        held_ = true;
        if (!cli_) {
            cli_ = make_unique<AppClient>(port_, capture_);
            cli_->set_keep_alive(true);   // httplib's default sends Connection: close per request
            // httplib writes a request's headers and body in two sends. On a
            // reused connection Nagle holds the body until the app ACKs the
            // headers, which its delayed ACK puts off (40 ms on Linux, up to
            // 200 ms on Windows) per call. A new connection hid that.
            cli_->set_tcp_nodelay(true);
            cli_->set_connection_timeout(2, 0);
        }
        return true;
    }
    // Close the connection and free the slot (yielded: for a waiter, after
    // g_appConns.claimYield()).
    void close(bool yielded = false) {
        if (!held_) return;
        cli_->stop();   // no request in flight here: closes the socket
        held_ = false;
        g_appConns.release(capture_, yielded);
    }
    bool isOpen() const { return held_; }
    // Only while open. The read timeout is per caller: set it before a call.
    AppClient& cli(int readSec) {
        cli_->readSec = readSec;
        cli_->set_read_timeout(readSec, 0);
        return *cli_;
    }

private:
    int port_;
    bool capture_;
    bool held_ = false;
    unique_ptr<AppClient> cli_;
};

// Called only by the supervision loop, after a healthy reply.
void noteAppVersion(const string& version);

// App discovery is shared by the poll, live view and command threads.
struct AppTools {
    mutex mtx;
    uint64_t launch = 0;
    optional<appreply::ToolSet> tools;
    int listWindows = -1;
    vector<int64_t> windows;
    chrono::steady_clock::time_point windowsAt{};

    void syncLaunch() {   // mtx held
        uint64_t now = g_appLaunch;
        if (launch == now) return;
        launch = now;
        tools.reset();
        listWindows = -1;
        windows.clear();
        windowsAt = {};
    }
};

// AppMcp.cpp
void setAppMcpToken(const string& tok);
string appMcpToken();
chrono::milliseconds healthSlotWait();
optional<Json> callRpc(AppClient& cli, const string& method);
AppTools& appTools();
void logReplyProblems(const appreply::Problems& problems);
optional<Json> callTool(AppClient& cli, const string& name,
                        const Json& arguments = Json::object(),
                        const function<bool()>& beforeRetry = {},
                        bool* toolError = nullptr, string* errorText = nullptr);
bool isImageTool(const string& name);
extern const char* const kNoScreenshotsError;

} // namespace startimpl
