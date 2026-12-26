#pragma once

#include <impl/httplib.h>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace serveimpl {

using namespace std;

httplib::SocketOptions serveSocketOptions();   // ServeRoutes.cpp

struct ListenAddress {
    string host;
    int family = AF_UNSPEC;
};

// serve's HTTP server. httplib listens with a backlog fixed when it is compiled;
// this one takes it per call. The first listen() has to carry it: on Windows a
// second one on the same socket does not change it.
class ServeListener : public httplib::Server {
public:
    bool listenInOrder(const vector<ListenAddress>& addresses, int port, int backlog,
                       const atomic<bool>& stopRequested, const function<void()>& beforeRetry) {
        for (size_t i = 0; i < addresses.size(); ++i) {
            if (i) {
                {
                    lock_guard<mutex> lock(mutex_);
                    if (stopRequested || stopped_) return false;
                }
                beforeRetry();
            }
            const auto& address = addresses[i];
            if (listen(address.host, port, backlog, address.family)) return true;
        }
        return false;
    }

    bool listen(const string& host, int port, int backlog, int family = AF_UNSPEC) {
        {
            lock_guard<mutex> lock(mutex_);
            if (stopped_ || !is_valid()) return false;
        }
        auto sock = httplib::detail::create_socket(
            host, string(), port, family, 0, true, CPPHTTPLIB_IPV6_V6ONLY,
            serveSocketOptions(),
            [backlog](auto sock, addrinfo& ai, bool&) {
                return ::bind(sock, ai.ai_addr, static_cast<socklen_t>(ai.ai_addrlen)) == 0 &&
                       ::listen(sock, backlog) == 0;
            });
        if (sock == INVALID_SOCKET) return false;
        {
            lock_guard<mutex> lock(mutex_);
            if (stopped_) {
                httplib::detail::close_socket(sock);
                return false;
            }
            svr_sock_ = sock;
        }
        // Release any socket left on failure and clear httplib's decommissioned
        // state for the IPv4 retry. Only the watcher makes stop terminal.
        auto cleanup = httplib::detail::scope_exit([this] { httplib::Server::stop(); });
        return listen_after_bind();
    }

    void stop() noexcept {
        lock_guard<mutex> lock(mutex_);
        // Serialize with socket publication; a stop before listen also persists.
        stopped_ = true;
        httplib::Server::stop();
    }

private:
    mutex mutex_;
    bool stopped_ = false;
};

} // namespace serveimpl
