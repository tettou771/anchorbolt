#pragma once

#include <TrussC.h>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <map>
#include <string>
#include <vector>

namespace startimpl {

struct StartOptions;
class PushSender;
struct OptionSource {
    bool commandLine = false;
    bool config = false;
};
using RefusalSettings = std::map<std::string, OptionSource>;
struct RefusalRecord {
    std::string app, config;
    int64_t pid = 0, written = 0;
    RefusalSettings settings;
    bool updating = false, rebooting = false;
};
struct RecordRead {
    RefusalRecord record;
    bool exists = false;
    std::string error;
    bool usable() const { return exists && error.empty(); }
};
using StartLive = std::function<bool(const std::filesystem::path&, int64_t)>;
struct LiveStart {
    std::filesystem::path folder;
    int64_t pid = 0;
    RecordRead read;
};

std::string refusalText(const std::string& text);
RefusalSettings refusalSettings(const StartOptions& opt);
tc::Json refusalConfig(const RefusalSettings& settings);
RecordRead readRefusalRecord(const std::filesystem::path& file);
bool writeRefusalRecord(const std::filesystem::path& file, const RefusalRecord& record, bool durable = false);
bool supervisorLive(const std::filesystem::path& lock, int64_t pid);
std::vector<LiveStart> liveStarts(const std::filesystem::path& base, const std::filesystem::path& own,
                                const StartLive& live = supervisorLive);
std::string lostRefusals(const RefusalSettings& before, const RefusalSettings& after,
                         const std::filesystem::path& config);
void beginRefusalRecord(const StartOptions& opt, PushSender* push);
std::string otherStartRebootRefusal(const StartOptions& opt);
std::string beginRefusalUpdate(const StartOptions& opt);
void endRefusalUpdate();
std::string setRefusalRebooting(bool on);
void retryRefusalRecord();
void acceptRefusalReboot();
std::string acceptedRebootRefusal();
void printRefusalPlan(std::ostream& out, const std::filesystem::path& app,
                      const std::filesystem::path& config);
void refusalRecordsForWhere(std::ostream& out, const std::filesystem::path& base);
void refusalRecordSelftest(const std::function<void(const std::string&, bool)>& expect);

} // namespace startimpl
