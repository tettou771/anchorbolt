#pragma once

#include <TrussC.h>

#include <functional>
#include <map>
#include <mutex>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

// Minimal WebSocket server (RFC 6455) on top of tc::TcpServer — the serve
// side of the agent command channel. Deliberately narrow: text frames only,
// no fragmentation (our peer is anchorbolt's own client), masked client
// frames, ping answered with pong. Callbacks fire on TcpServer's
// per-connection threads; guard your own state.
class WsHub {
public:
    // message(clientId, text). closed(clientId) fires on disconnect after a
    // completed handshake.
    std::function<void(int, const std::string&)> onMessage;
    std::function<void(int)> onClosed;

    // bindAddress: IPv4 literal to listen on; empty = all interfaces.
    bool start(int port, const std::string& bindAddress = "");
    void stop();

    bool sendText(int clientId, const std::string& text);
    void closeClient(int clientId);

    ~WsHub() { stop(); }

    // Mark a connection as verified (it sent a valid hello). Until then only
    // small frames are accepted and the connection is closed after
    // kHelloTimeoutSec.
    void markVerified(int clientId);

    // Size limits (bytes). A connection exceeding one is closed.
    static constexpr int kHelloTimeoutSec = 10;
    static constexpr size_t kMaxHandshakeBytes = 16 * 1024;         // HTTP upgrade request
    static constexpr uint64_t kMaxFrameBytesUnverified = 64 * 1024; // before hello
    // After hello: live frames and tool results. A full-size PNG screenshot
    // travels as base64 text, so this is generous on purpose.
    static constexpr uint64_t kMaxFrameBytes = 64 * 1024 * 1024;

private:
    struct Conn {
        bool open = false;              // handshake completed
        bool verified = false;          // sent a valid hello: frames up to kMaxFrameBytes
        bool closing = false;           // being closed by the reaper
        std::chrono::steady_clock::time_point connectedAt{};
        std::vector<char> buf;          // bytes not yet consumed
    };

    void handleReceive(int clientId, const char* data, size_t size);
    void handleReceiveImpl(int clientId, const char* data, size_t size);
    // 1 = completed, 0 = need more bytes, -1 = malformed (caller closes)
    int tryHandshake(int clientId, Conn& c);

    void reaperLoop();

    tc::TcpServer server_;
    std::thread reaper_;
    std::atomic<bool> reaperStop_{false};
    tc::EventListener recvL_, discL_, connL_;
    std::map<int, Conn> conns_;
    std::mutex mutex_;
};
