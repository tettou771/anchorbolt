#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httpsfetch {

struct Policy {
    long connectTimeoutMs = 5000;
    long totalTimeoutMs = 5000;
    size_t maxResponseBytes = 64 * 1024;
    std::string caFile;  // Empty uses system trust; a PEM file replaces it.
};

struct Request {
    std::string method = "GET";
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::string contentType;
};

struct Response {
    bool ok = false;
    long status = 0;
    std::string contentType;
    std::string body;
    std::string error;
};

Response fetch(const Request& req, const Policy& policy);
// The scheme must be literal lowercase https://; hosts are ASCII DNS, IPv4 or [IPv6].
bool isHttpsUrl(std::string_view url);
std::string originOf(std::string_view url);

class Gate {
    struct State;
public:
    explicit Gate(int max);
    Gate(const Gate&) = delete;
    Gate& operator=(const Gate&) = delete;

    class Slot {
    public:
        Slot() = default;
        ~Slot();
        Slot(const Slot&) = delete;
        Slot& operator=(const Slot&) = delete;
        Slot(Slot&& other) noexcept;
        Slot& operator=(Slot&& other) noexcept;
        explicit operator bool() const { return bool(state_); }
    private:
        friend class Gate;
        explicit Slot(std::shared_ptr<State> state);
        std::shared_ptr<State> state_;
    };

    Slot tryEnter();
    int inUse() const;
private:
    std::shared_ptr<State> state_;
};

std::string formEncode(std::string_view s);
std::string base64Encode(std::string_view s);
int cmdSelftest(const std::vector<std::string>& args);

}  // namespace httpsfetch
