#pragma once

#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <utility>

// One line per minute per key, including the pending count on the next line.
class LogThrottle {
public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;
    explicit LogThrottle(Clock now = [] { return std::chrono::steady_clock::now(); })
        : now_(std::move(now)) {}

    size_t record(const std::string& key) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto now = now_();
        auto it = windows_.find(key);
        if (it == windows_.end()) {
            if (windows_.size() == 64) {
                auto oldest = std::min_element(windows_.begin(), windows_.end(),
                    [](const auto& a, const auto& b) { return a.second.last < b.second.last; });
                windows_.erase(oldest);
            }
            windows_.emplace(key, Window{now, 0});
            return 1;
        }
        auto& w = it->second;
        ++w.count;
        if (now - w.last < std::chrono::minutes(1)) return 0;
        size_t count = w.count;
        w.count = 0;
        w.last = now;
        return count;
    }

    static std::string countNote(size_t count) {
        return count > 1 ? " (" + std::to_string(count) + " times since the last such line)" : "";
    }

private:
    struct Window {
        std::chrono::steady_clock::time_point last;
        size_t count;
    };
    Clock now_;
    std::mutex mutex_;
    std::map<std::string, Window> windows_;
};

// Shared by all registry readers in this process.
inline LogThrottle& registryLogThrottle() {
    static LogThrottle throttle;
    return throttle;
}
