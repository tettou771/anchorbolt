#pragma once

#include "Autostart.h"
#include <TrussC.h>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <map>
#include <string>

namespace startimpl {

using namespace std;

struct StartOptions;
class PushSender;
struct OptionSource {
    bool commandLine = false;
    bool config = false;
};
using RefusalSettings = std::map<std::string, OptionSource>;
struct RefusalRecord {
    std::string app, config;
    int64_t written = 0;
    RefusalSettings settings;
};
struct RecordRead {
    RefusalRecord record;
    bool exists = false;
    std::string error;
    bool usable() const { return exists && error.empty(); }
};
std::string refusalText(const std::string& text);
RefusalSettings refusalSettings(const StartOptions& opt);
tc::Json refusalConfig(const RefusalSettings& settings);
RecordRead readRefusalRecord(const std::filesystem::path& file);
bool writeRefusalRecord(const std::filesystem::path& file, const RefusalRecord& record);
std::string lostRefusals(const RefusalSettings& before, const RefusalSettings& after,
                         const std::filesystem::path& config);
std::filesystem::path refusalConfigFile(const StartOptions& opt, const std::vector<AutostartEntry>& entries);
void beginRefusalRecord(const StartOptions& opt, PushSender* push);
void printRefusalPlan(std::ostream& out, const std::filesystem::path& app,
                      const std::filesystem::path& config);
void refusalRecordsForWhere(std::ostream& out, const std::filesystem::path& base);
int refusalRecordSelftest(const function<void(const string&, bool)>& expect);

} // namespace startimpl
