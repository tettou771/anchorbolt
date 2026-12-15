#include "WsHub.h"
#include "Sha.h"

#include <cstring>

using namespace std;
using namespace tc;

namespace {

const char* kWsGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

// Header field, case-insensitive name, trimmed value.
string headerValue(const string& head, const string& name) {
    string lower = head;
    for (char& c : lower) c = (char)tolower((unsigned char)c);
    string key = name + ":";
    for (char& c : key) c = (char)tolower((unsigned char)c);
    size_t pos = lower.find(key);
    if (pos == string::npos) return "";
    size_t start = pos + key.size();
    size_t end = head.find("\r\n", start);
    if (end == string::npos) end = head.size();
    string v = head.substr(start, end - start);
    while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(v.begin());
    while (!v.empty() && (v.back() == ' ' || v.back() == '\r')) v.pop_back();
    return v;
}

// Server frames are never masked. FIN always set (no fragmentation).
vector<char> encodeFrame(uint8_t opcode, const string& payload) {
    vector<char> f;
    f.push_back((char)(0x80 | opcode));
    size_t n = payload.size();
    if (n < 126) {
        f.push_back((char)n);
    } else if (n <= 0xFFFF) {
        f.push_back(126);
        f.push_back((char)((n >> 8) & 0xFF));
        f.push_back((char)(n & 0xFF));
    } else {
        f.push_back(127);
        for (int i = 7; i >= 0; --i) f.push_back((char)((uint64_t)n >> (i * 8) & 0xFF));
    }
    f.insert(f.end(), payload.begin(), payload.end());
    return f;
}

} // namespace

bool WsHub::start(int port, const string& bindAddress) {
    if (!bindAddress.empty()) server_.setBindAddress(bindAddress);
    recvL_ = server_.onReceive.listen([this](TcpServerReceiveEventArgs& e) {
        handleReceive(e.clientId, e.data.data(), e.data.size());
    });
    connL_ = server_.onClientConnect.listen([this](TcpClientConnectEventArgs& e) {
        lock_guard<mutex> lock(mutex_);
        Conn c;
        c.connectedAt = chrono::steady_clock::now();
        conns_[e.clientId] = std::move(c);
    });
    discL_ = server_.onClientDisconnect.listen([this](TcpClientDisconnectEventArgs& e) {
        bool wasOpen = false;
        {
            lock_guard<mutex> lock(mutex_);
            auto it = conns_.find(e.clientId);
            if (it != conns_.end()) {
                wasOpen = it->second.open;
                conns_.erase(it);
            }
        }
        if (wasOpen && onClosed) {
            try {
                onClosed(e.clientId);
            } catch (...) {
                logWarning("anchorbolt") << "ws: close handler failed";
            }
        }
    });
    if (!server_.start(port, 64)) return false;
    reaperStop_ = false;
    reaper_ = thread([this] { reaperLoop(); });
    return true;
}

void WsHub::stop() {
    reaperStop_ = true;
    if (reaper_.joinable()) reaper_.join();
    server_.stop();
    lock_guard<mutex> lock(mutex_);
    conns_.clear();
}

// A connection that has not sent a valid hello within kHelloTimeoutSec is
// dropped, so idle sockets do not hold a slot.
void WsHub::reaperLoop() {
    while (!reaperStop_) {
        this_thread::sleep_for(chrono::milliseconds(200));
        vector<pair<int, bool>> expired;   // (clientId, handshake completed)
        {
            lock_guard<mutex> lock(mutex_);
            auto now = chrono::steady_clock::now();
            for (auto& [id, c] : conns_) {
                if (c.verified || c.closing) continue;
                if (now - c.connectedAt > chrono::seconds(kHelloTimeoutSec)) {
                    c.closing = true;
                    expired.push_back({id, c.open});
                }
            }
        }
        for (auto& [id, open] : expired) {
            logWarning("anchorbolt") << "ws: closing connection " << id << ": no hello within "
                                     << kHelloTimeoutSec << "s";
            if (open) closeClient(id);
            else server_.disconnectClient(id);
        }
    }
}

bool WsHub::sendText(int clientId, const string& text) {
    return server_.send(clientId, encodeFrame(0x1, text));
}

void WsHub::closeClient(int clientId) {
    server_.send(clientId, encodeFrame(0x8, ""));
    server_.disconnectClient(clientId);
}

void WsHub::markVerified(int clientId) {
    lock_guard<mutex> lock(mutex_);
    auto it = conns_.find(clientId);
    if (it != conns_.end()) it->second.verified = true;
}

void WsHub::handleReceive(int clientId, const char* data, size_t size) {
    // Runs on a TcpServer reader thread: nothing may throw out of here. A
    // failure drops this connection only.
    try {
        handleReceiveImpl(clientId, data, size);
    } catch (const exception& e) {
        logWarning("anchorbolt") << "ws: dropped connection " << clientId
                                 << " after an error handling its data: " << e.what();
        server_.disconnectClient(clientId);
    } catch (...) {
        logWarning("anchorbolt") << "ws: dropped connection " << clientId
                                 << " after an error handling its data";
        server_.disconnectClient(clientId);
    }
}

void WsHub::handleReceiveImpl(int clientId, const char* data, size_t size) {
    // Extract what to do under the lock, act outside it (onMessage may call
    // back into sendText).
    vector<string> messages;
    bool doClose = false;
    bool badRequest = false;
    {
        lock_guard<mutex> lock(mutex_);
        auto it = conns_.find(clientId);
        if (it == conns_.end()) return;
        Conn& c = it->second;
        bool decode = true;
        if (!c.open && c.buf.size() + size > kMaxHandshakeBytes) {
            badRequest = true;
            decode = false;
        } else {
            c.buf.insert(c.buf.end(), data, data + size);
            if (!c.open) {
                int hs = tryHandshake(clientId, c);
                if (hs < 0) badRequest = true;
                if (hs != 1) decode = false;   // more header bytes needed, or rejected
            }
        }

        // Decode complete frames.
        while (decode && c.open) {
            if (c.buf.size() < 2) break;
            uint8_t b1 = (uint8_t)c.buf[0], b2 = (uint8_t)c.buf[1];
            uint8_t opcode = b1 & 0x0F;
            bool masked = (b2 & 0x80) != 0;
            uint64_t len = b2 & 0x7F;
            size_t header = 2;
            if (len == 126) {
                if (c.buf.size() < 4) break;
                len = ((uint8_t)c.buf[2] << 8) | (uint8_t)c.buf[3];
                header = 4;
            } else if (len == 127) {
                if (c.buf.size() < 10) break;
                len = 0;
                for (int i = 0; i < 8; ++i) len = (len << 8) | (uint8_t)c.buf[2 + i];
                header = 10;
            }
            // Check the declared length before it is used in any arithmetic
            // (header + len could wrap) or any allocation.
            if (len > (c.verified ? kMaxFrameBytes : kMaxFrameBytesUnverified)) {
                logWarning("anchorbolt") << "ws: closing connection " << clientId
                                         << ": frame of " << len << " bytes exceeds the limit";
                c.buf.clear();
                doClose = true;
                break;
            }
            uint8_t mask[4] = {0, 0, 0, 0};
            if (masked) {
                if (c.buf.size() < header + 4) break;
                memcpy(mask, &c.buf[header], 4);
                header += 4;
            }
            if (c.buf.size() < header + (size_t)len) break;

            string payload(c.buf.begin() + (long)header, c.buf.begin() + (long)(header + len));
            if (masked) {
                for (size_t i = 0; i < payload.size(); ++i) payload[i] ^= (char)mask[i % 4];
            }
            c.buf.erase(c.buf.begin(), c.buf.begin() + (long)(header + len));

            if (opcode == 0x1) {          // text
                messages.push_back(std::move(payload));
            } else if (opcode == 0x9) {   // ping -> pong
                server_.send(clientId, encodeFrame(0xA, payload));
            } else if (opcode == 0x8) {   // close
                doClose = true;
                break;
            }
            // binary (0x2) and continuation (0x0) are ignored — out of contract
        }
    }
    if (badRequest) {
        server_.send(clientId, string("HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n"));
        server_.disconnectClient(clientId);
        return;
    }
    for (auto& m : messages) {
        if (!onMessage) break;
        try {
            onMessage(clientId, m);
        } catch (const exception& e) {
            logWarning("anchorbolt") << "ws: message handler failed: " << e.what();
        } catch (...) {
            logWarning("anchorbolt") << "ws: message handler failed";
        }
    }
    if (doClose) closeClient(clientId);
}

// Consume the HTTP Upgrade request once fully buffered and reply 101.
int WsHub::tryHandshake(int clientId, Conn& c) {
    string head(c.buf.begin(), c.buf.end());
    size_t end = head.find("\r\n\r\n");
    if (end == string::npos) return 0;

    string key = headerValue(head.substr(0, end), "Sec-WebSocket-Key");
    if (key.empty()) return -1;
    auto digest = sha::sha1((key + kWsGuid).data(), key.size() + strlen(kWsGuid));
    string accept = toBase64(digest.data(), digest.size());

    string resp =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
    server_.send(clientId, resp);

    c.buf.erase(c.buf.begin(), c.buf.begin() + (long)(end + 4));
    c.open = true;
    return 1;
}
