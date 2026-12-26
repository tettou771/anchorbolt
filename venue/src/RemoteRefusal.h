#pragma once

#include <TrussC.h>
#include <string>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <vector>

namespace startimpl {

struct StartOptions;

struct MissingOption {
    std::string flag, key;
};
struct AutostartMissing {
    std::filesystem::path file, config;
    std::vector<MissingOption> options;
    std::string invalidReason;
};
struct AutostartRefusalCache {
    std::mutex mutex;
    std::chrono::steady_clock::time_point checked{};
    std::vector<AutostartMissing> missing;
    std::string warning;
};

std::vector<MissingOption> missingRefusalOptions(const StartOptions& opt, const tc::Json& config);
bool autostartEntryCoversApp(const std::string& app, const std::string& runPath);
bool autostartCoversApp(const std::string& runPath);
std::vector<AutostartMissing> autostartMissingOptions(const StartOptions& opt);
std::vector<AutostartMissing> cachedAutostartMissingOptions(const StartOptions& opt, bool force = false);
std::string autostartRebootRefusal(const std::vector<AutostartMissing>& missing, std::string* reason = nullptr);
void warnAutostartOptions(const StartOptions& opt);

std::string commandRefusal(const StartOptions& opt, const std::string& action);
tc::Json refusedGroups(const StartOptions& opt, bool rebootBlocked = false);
tc::Json commandCaps(const StartOptions& opt, bool hasControlTools, bool canReboot,
                     const std::string& mcpState, bool rebootBlocked = false);
std::string refusalNote(const StartOptions& opt);
int cmdDenySelftest(const std::vector<std::string>& args);

} // namespace startimpl
