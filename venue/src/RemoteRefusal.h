#pragma once

#include <TrussC.h>
#include "RefusalRecord.h"
#include "Autostart.h"
#include <string>
#include <filesystem>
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
    std::string changed;
};
// The config key of an option that refuses something ("" for another option).
std::string refusalKeyOfFlag(const std::string& flag);
std::vector<MissingOption> missingRefusalOptions(const RefusalSettings& settings, const tc::Json& config);
std::vector<AutostartMissing> autostartMissingOptions(const RefusalSettings& settings, const std::string& app,
    const std::vector<AutostartEntry>& entries);
std::vector<MissingOption> missingRefusalOptions(const StartOptions& opt, const tc::Json& config);
bool autostartEntryCoversApp(const std::string& app, const std::string& runPath);
std::vector<AutostartMissing> autostartMissingOptions(const StartOptions& opt);
void reportAutostartOptions(const StartOptions& opt);

std::string commandRefusal(const StartOptions& opt, const std::string& action);
tc::Json refusedGroups(const StartOptions& opt);
tc::Json commandCaps(const StartOptions& opt, bool hasControlTools, bool canReboot,
                     const std::string& mcpState);
std::string refusalNote(const StartOptions& opt);
int cmdDenySelftest(const std::vector<std::string>& args);

} // namespace startimpl
