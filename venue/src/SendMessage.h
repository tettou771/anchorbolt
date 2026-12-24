#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <system_error>
#include <vector>

int cmdSendMessage(const std::vector<std::string>& args);
int cmdMessageSelftest(const std::vector<std::string>& args);

namespace msginbox {

// Shared with start: owner-only directory and completed message names.
bool create(const std::filesystem::path& dir, std::error_code& ec);
bool isMessageFile(const std::string& name);
// Lenient UTF-8 for display/matching; keep the native path for filesystem I/O.
std::string pathText(const std::filesystem::path& path) noexcept;
std::vector<std::filesystem::path> take(const std::filesystem::path& inbox, std::int64_t nowMs,
                                      const std::function<void(const std::string&)>& log);
// Bounded read of a regular file, without following a replacement symlink.
bool read(const std::filesystem::path& file, std::string& raw, std::string& why);

} // namespace msginbox

namespace msgtime {

// Spool intake times must not remain in the future after a clock rollback.
inline std::int64_t clampStoredAt(std::int64_t at, std::int64_t now) {
    return at > now ? now : at;
}

} // namespace msgtime
