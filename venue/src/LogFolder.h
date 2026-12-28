#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace startimpl {
struct PortLock;
// A log folder belongs to one app. Its user is named by the state folder,
// <binary>-<hash>, in last-user.json; in-use.lock is held while start runs.
enum class FolderLock { Held, Busy, Unknown };
FolderLock lockLogFolder(const std::filesystem::path& folder, PortLock& lock);
std::string logFolderWarning(const std::filesystem::path& folder, const std::string& self,
                             bool ownLogDir, PortLock& lock);
int cmdLogFolderSelftest(const std::vector<std::string>& args);
} // namespace startimpl
