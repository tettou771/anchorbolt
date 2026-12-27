#include "ServeInternal.h"
#include "ServeListener.h"

#include <climits>
#include <cstdlib>
#include <iostream>
#include <thread>

#ifndef _WIN32
#include <sys/resource.h>
#endif

namespace serveimpl {
namespace {

using Check = function<void(const string&, bool)>;
using Options = map<string, optional<int64_t>>;

int socketPort(socket_t sock, bool peer = false) {
    sockaddr_storage addr{};
    socklen_t size = sizeof(addr);
    int result = peer ? getpeername(sock, reinterpret_cast<sockaddr*>(&addr), &size)
                      : getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &size);
    if (result != 0) return -1;
    if (addr.ss_family == AF_INET)
        return ntohs(reinterpret_cast<sockaddr_in*>(&addr)->sin_port);
    if (addr.ss_family == AF_INET6)
        return ntohs(reinterpret_cast<sockaddr_in6*>(&addr)->sin6_port);
    return -1;
}

struct PortReservation {
    socket_t sock = INVALID_SOCKET;
    int port = -1;

    explicit PortReservation(bool ipv6 = false) {
        sock = socket(ipv6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
        if (sock == INVALID_SOCKET) return;
#ifdef _WIN32
        httplib::set_socket_opt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#endif
        sockaddr_in v4{};
        v4.sin_family = AF_INET;
        v4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sockaddr_in6 v6{};
        v6.sin6_family = AF_INET6;
        v6.sin6_addr = in6addr_loopback;
        auto* addr = ipv6 ? reinterpret_cast<sockaddr*>(&v6) : reinterpret_cast<sockaddr*>(&v4);
        if (::bind(sock, addr, ipv6 ? sizeof(v6) : sizeof(v4)) == 0 && ::listen(sock, 1) == 0)
            port = socketPort(sock);
    }

    void release() {
        if (sock != INVALID_SOCKET) httplib::detail::close_socket(sock);
        sock = INVALID_SOCKET;
    }
    ~PortReservation() { release(); }
};

// A failed startup or shutdown must fail the test instead of blocking join().
struct Running {
    function<void()> stop;
    future<bool> result;
    thread worker;

    Running(function<bool()> listen, function<void()> stop) : stop(std::move(stop)) {
        packaged_task<bool()> task(std::move(listen));
        result = task.get_future();
        worker = thread(std::move(task));
    }
    bool started(const atomic<bool>& ready) {
        auto deadline = chrono::steady_clock::now() + chrono::seconds(30);
        while (!ready && chrono::steady_clock::now() < deadline) {
            if (result.wait_for(chrono::milliseconds(0)) == future_status::ready) break;
            this_thread::sleep_for(chrono::milliseconds(1));
        }
        return ready;
    }
    void shutdown() {
        if (!worker.joinable()) return;
        stop();
        if (result.wait_for(chrono::seconds(30)) != future_status::ready) {
            cerr << "FAIL listener selftest did not finish within 30 seconds" << endl;
            _Exit(1);
        }
        worker.join();
    }
    bool finish() { shutdown(); return result.get(); }
    ~Running() { shutdown(); }
};

struct TestEnv {
    string name;
    optional<string> saved;

    static bool set(const string& name, const char* value) {
#ifdef _WIN32
        return _putenv_s(name.c_str(), value ? value : "") == 0;
#else
        return (value ? setenv(name.c_str(), value, 1) : unsetenv(name.c_str())) == 0;
#endif
    }
    TestEnv(const char* name, const char* value) : name(name) {
        if (const char* old = getenv(name)) saved = old;
        if (!set(name, value)) throw runtime_error("cannot set listener test environment");
    }
    ~TestEnv() {
        if (!set(name, saved ? saved->c_str() : nullptr)) {
            cerr << "FAIL cannot restore " << name << endl;
            _Exit(1);
        }
    }
};

void mountTestRoutes(httplib::Server& svr, httpauth::RouteRecorder& routes) {
    ServeOptions opt;
    opt.threads = 1;
    mountRoutes(svr, routes, opt, fs::path("auth-listener-selftest-unused"));
}

void configureClient(httplib::Client& client) {
    client.set_connection_timeout(3);
    client.set_read_timeout(3);
    client.set_write_timeout(3);
    client.set_max_timeout(chrono::seconds(3));
}

void retryTests(const Check& check, int& skipped) {
    PortReservation freePort;
    if (freePort.port <= 0) throw runtime_error("cannot reserve an IPv4 port");
    int port = freePort.port;
    freePort.release();
    ServeListener svr;
    svr.Get("/api/login/options", [](auto&, auto& res) { res.set_content("retry", "text/plain"); });
    httpauth::RouteRecorder routes(svr);
    mountTestRoutes(svr, routes);
    atomic<bool> ready{false}, stop{false};
    atomic<int> retries{0};
    svr.set_start_handler([&] { ready = true; });
    Running running([&] {
        return svr.listenInOrder({{"2001:db8::1", AF_INET6}, {"127.0.0.1", AF_INET}},
                                 port, listenBacklog(1, 0, 0), stop, [&] { ++retries; });
    }, [&] { svr.stop(); });
    bool started = running.started(ready);
    check("listener retry starts", started);
    if (started && retries == 0) {
        ++skipped;
        cout << "SKIP listener retry: host accepts 2001:db8::1" << endl;
    } else if (started) {
        check("listener retry callback once", retries == 1);
        httplib::Client client("127.0.0.1", port);
        configureClient(client);
        auto reply = client.Get("/api/login/options");
        check("listener retry answers over IPv4", reply && reply->status == 200 && reply->body == "retry");
    }
    check("listener retry stops after serving", running.finish());

    PortReservation occupied;
    if (occupied.port <= 0) throw runtime_error("cannot reserve an occupied IPv4 port");
    for (bool stopRequested : {false, true}) {
        ServeListener refused;
        httpauth::RouteRecorder refusedRoutes(refused);
        mountTestRoutes(refused, refusedRoutes);
        stop = stopRequested;
        retries = 0;
        Running failing([&] {
            return refused.listenInOrder({{"127.0.0.1", AF_INET}, {"127.0.0.1", AF_INET}},
                                         occupied.port, listenBacklog(1, 0, 0), stop, [&] { ++retries; });
        }, [&] { refused.stop(); });
        // Let both attempts complete without stopping the server to make them fail.
        bool finished = failing.result.wait_for(chrono::seconds(30)) == future_status::ready;
        check(stopRequested ? "listener stop before retry returns" : "listener both refused returns", finished);
        bool served = failing.finish();
        check(stopRequested ? "listener stop before retry: no retry" : "listener both refused: one retry",
              finished && !served && retries == (stopRequested ? 0 : 1));
    }
}

#ifndef _WIN32
// The accepted socket of a request, which httplib does not hand out.
socket_t acceptedSocket(int port, int peer) {
    rlimit limit{};
    if (getrlimit(RLIMIT_NOFILE, &limit) != 0) return INVALID_SOCKET;
    auto deadline = chrono::steady_clock::now() + chrono::seconds(2);
    auto end = min<uint64_t>(limit.rlim_cur, INT_MAX);
    for (uint64_t fd = 0; fd < end; ++fd) {
        if (chrono::steady_clock::now() >= deadline) break;
        if (socketPort((socket_t)fd) == port && socketPort((socket_t)fd, true) == peer) return (socket_t)fd;
    }
    return INVALID_SOCKET;
}
#endif

// The listening socket comes from the server object: svr_sock_ is protected.
template<class Base>
struct TestServer : Base {
    socket_t listenerSocket() const { return this->svr_sock_.load(); }
};

Options socketOptions(socket_t sock, bool ipv6) {
    Options values;
    auto integer = [&](const char* name, int level, int option) {
        int value = 0;
        socklen_t size = sizeof(value);
        values[name] = getsockopt(sock, level, option, reinterpret_cast<char*>(&value), &size) == 0
            ? optional<int64_t>(value) : nullopt;
    };
    if (ipv6) {
        integer("IPV6_V6ONLY", IPPROTO_IPV6, IPV6_V6ONLY);
        return values;
    }
    integer("SO_REUSEADDR", SOL_SOCKET, SO_REUSEADDR);
#ifdef SO_REUSEPORT
    integer("SO_REUSEPORT", SOL_SOCKET, SO_REUSEPORT);
#endif
    integer("TCP_NODELAY", IPPROTO_TCP, TCP_NODELAY);
#ifdef TCP_NOTSENT_LOWAT
    integer("TCP_NOTSENT_LOWAT", IPPROTO_TCP, TCP_NOTSENT_LOWAT);
#endif
    integer("SO_SNDBUF", SOL_SOCKET, SO_SNDBUF);
    integer("SO_KEEPALIVE", SOL_SOCKET, SO_KEEPALIVE);
    for (auto option : {make_pair("SO_RCVTIMEO", SO_RCVTIMEO), make_pair("SO_SNDTIMEO", SO_SNDTIMEO)}) {
#ifdef _WIN32
        DWORD timeout = 0;
#else
        timeval timeout{};
#endif
        socklen_t size = sizeof(timeout);
        optional<int64_t> value;
        if (getsockopt(sock, SOL_SOCKET, option.second, reinterpret_cast<char*>(&timeout), &size) == 0) {
#ifdef _WIN32
            value = (int64_t)timeout * 1000;
#else
            value = (int64_t)timeout.tv_sec * 1000000 + timeout.tv_usec;
#endif
        }
        values[option.first] = value;
    }
#ifndef _WIN32
    int flags = fcntl(sock, F_GETFD);
    values["FD_CLOEXEC"] = flags >= 0 ? optional<int64_t>((flags & FD_CLOEXEC) != 0) : nullopt;
#endif
    return values;
}

struct SocketSnapshot {
    Options listener, accepted;
};

SocketSnapshot optionRun(bool own, bool ipv6, const string& label, const Check& check) {
    PortReservation reservation(ipv6);
    if (reservation.port <= 0) throw runtime_error("cannot reserve a listener test port");
    int port = reservation.port;
    reservation.release();
    SocketSnapshot snapshot;
    TestServer<httplib::Server> plain;
    TestServer<ServeListener> custom;
    httplib::Server& svr = own ? static_cast<httplib::Server&>(custom) : plain;
    atomic<bool> ready{false};
    atomic<int> clientPort{-1};
    bool peerMatches = false;
    svr.Get("/api/login/options", [&](const auto& req, auto& res) {
        peerMatches = req.remote_port == clientPort;
#ifndef _WIN32
        snapshot.accepted = socketOptions(acceptedSocket(port, req.remote_port), false);
#endif
        res.set_content("options", "text/plain");
    });
    httpauth::RouteRecorder routes(svr);
    mountTestRoutes(svr, routes);
    svr.set_start_handler([&] {
        snapshot.listener = socketOptions(own ? custom.listenerSocket() : plain.listenerSocket(), ipv6);
        ready = true;
    });
    Running running([&] {
        return own ? custom.listen(ipv6 ? "::1" : "127.0.0.1", port, listenBacklog(1, 0, 0))
                   : plain.listen(ipv6 ? "::1" : "127.0.0.1", port);
    }, [&] { if (own) custom.stop(); else plain.stop(); });
    bool started = running.started(ready);
    check(label + " starts", started);
    if (started && !ipv6) {
        httplib::Client client("127.0.0.1", port);
        configureClient(client);
        client.set_socket_options([&](socket_t sock) {
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (::bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0)
                clientPort = socketPort(sock);
        });
        auto reply = client.Get("/api/login/options");
        check(label + " answers over IPv4", reply && reply->status == 200 && reply->body == "options");
    }
    check(label + " stops after serving", running.finish());
    if (!ipv6) check(label + " accepted the known client port", clientPort > 0 && peerMatches);
    return snapshot;
}

void compareOptions(const Options& plain, const Options& own, const string& label,
                    const Check& check, int& compared) {
    check(label + " option set", !plain.empty() && plain.size() == own.size());
    for (const auto& [name, value] : plain) {
        auto it = own.find(name);
        bool ok = value && it != own.end() && it->second && value == it->second;
        // A value neither side could read was not compared, and is a failure.
        if (value && it != own.end() && it->second) ++compared;
        check(label + " " + name, ok);
        if (!ok) cerr << "  httplib=" << (value ? to_string(*value) : "unavailable")
                      << "; serve=" << (it != own.end() && it->second ? to_string(*it->second) : "unavailable")
                      << endl;
    }
}

} // namespace

void serveListenerSelftest(const function<void(const string&, bool)>& check) {
    int compared = 0, skippedOptions = 0, skippedIPv6 = 0, skippedRetry = 0;
    try {
        retryTests(check, skippedRetry);
        for (bool hooks : {false, true}) {
            optional<TestEnv> sndbuf, lowat;
            if (hooks) {
                sndbuf.emplace("ANCHORBOLT_TEST_SNDBUF", "4096");
                lowat.emplace("ANCHORBOLT_TEST_NO_NOTSENT_LOWAT", "1");
            }
            string label = hooks ? "listener options with test hooks" : "listener options";
            auto plain = optionRun(false, false, label + " httplib", check);
            auto own = optionRun(true, false, label + " serve", check);
            compareOptions(plain.listener, own.listener, label + " listening", check, compared);
#ifdef _WIN32
            skippedOptions += (int)plain.listener.size() + 2;
#else
            compareOptions(plain.accepted, own.accepted, label + " accepted", check, compared);
#endif
#ifndef SO_REUSEPORT
            skippedOptions += 2;
#endif
#ifndef TCP_NOTSENT_LOWAT
            skippedOptions += 2;
#endif
            PortReservation ipv6(true);
            if (ipv6.port <= 0) {
                ++skippedIPv6;
                cout << "SKIP " << label << " IPV6_V6ONLY: cannot bind ::1" << endl;
            } else {
                ipv6.release();
                auto v6plain = optionRun(false, true, label + " IPv6 httplib", check);
                auto v6own = optionRun(true, true, label + " IPv6 serve", check);
                compareOptions(v6plain.listener, v6own.listener, label + " IPv6 listening", check, compared);
            }
        }
    } catch (const exception& e) {
        check(string("listener selftest: ") + e.what(), false);
    }
#ifdef _WIN32
    cout << "SKIP Windows: accepted socket options (no public accepted-socket handle), FD_CLOEXEC (POSIX only)" << endl;
#endif
    cout << "Listener sockets: " << compared << " options read on both sides and compared, " << skippedOptions
         << " not available on this system, " << skippedIPv6 << " IPv6 and " << skippedRetry
         << " retry cases skipped (auth-selftest)" << endl;
}

} // namespace serveimpl
