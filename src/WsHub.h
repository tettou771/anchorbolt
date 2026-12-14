#pragma once

#include <TrussC.h>

#include <functional>
#include <map>
#include <mutex>
#include <cstdint>
#include <string>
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

    // Raise the frame size limit for a connection that has proved who it is
    // (a valid hello). Until then only small frames are accepted.
    void allowLargeFrames(int clientId);

    // Size limits (bytes). A connection exceeding one is closed.
    static constexpr size_t kMaxHandshakeBytes = 16 * 1024;         // HTTP upgrade request
    static constexpr uint64_t kMaxFrameBytesUnverified = 64 * 1024; // before hello
    // After hello: live frames and tool results. A full-size PNG screenshot
    // travels as base64 text, so this is generous on purpose.
    static constexpr uint64_t kMaxFrameBytes = 64 * 1024 * 1024;

private:
    struct Conn {
        bool open = false;              // handshake completed
        bool large = false;             // allowed frames up to kMaxFrameBytes
        std::vector<char> buf;          // bytes not yet consumed
    };

    void handleReceive(int clientId, const char* data, size_t size);
    void handleReceiveImpl(int clientId, const char* data, size_t size);
    // 1 = completed, 0 = need more bytes, -1 = malformed (caller closes)
    int tryHandshake(int clientId, Conn& c);

    tc::TcpServer server_;
    tc::EventListener recvL_, discL_, connL_;
    std::map<int, Conn> conns_;
    std::mutex mutex_;
};
