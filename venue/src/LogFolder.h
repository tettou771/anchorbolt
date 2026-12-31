#pragma once
#include "common/JsonSafe.h"
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace startimpl {
struct PortLock;
enum class FolderLock { Held, Busy, Unknown };
FolderLock lockLogFolder(const std::filesystem::path& folder, PortLock& lock);
void releaseLogFolder(PortLock& lock);

// Identity is independent of the app id, which is added only after acceptance.
tc::Json logFolderMark(const std::string& server, const std::string& token);
// All binaries using one token share the server's last accepted spool ids.
std::filesystem::path lastLogFolderPath(const std::filesystem::path& stateBase, const tc::Json& mark);
tc::Json readLogFolderMark(const std::filesystem::path& folder);
int logFolderNumber(const std::string& name, bool local);
struct LogFolderResult {
    std::filesystem::path folder;
    std::string error;
    std::string notice;
};
LogFolderResult openLogFolder(const std::filesystem::path& parent, const tc::Json& wanted,
                             PortLock& lock, bool belowLogDir = false) noexcept;
bool maySend(const tc::Json& mark, const tc::Json& now);
std::optional<tc::Json> openOlderLogFolder(const std::filesystem::path& folder, const std::filesystem::path& logDir, PortLock& lock);
bool setLogFolderJoined(const std::filesystem::path& folder);
bool setLogFolderId(const std::filesystem::path& folder, const std::string& id);
namespace detail {
// Returning false simulates a stop; BeforeMark simulates a failed mark write.
enum class LogFolderStep { ParentCreated, BeforeCreate, Created, Locked, BeforeRead, BeforeMark, Marked };
inline thread_local std::function<bool(LogFolderStep, const std::filesystem::path&)> logFolderForTest;
#ifndef _WIN32
// The checked --log-dir, opened folder, and owner probe, respectively.
inline thread_local std::function<void(const char* what, struct stat&)> logFolderStatForTest;
#endif
}
int cmdLogFolderSelftest(const std::vector<std::string>& args);
} // namespace startimpl
