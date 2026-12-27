#pragma once

#include "common/Sink.h"
#include <filesystem>
#include <functional>

using namespace std;

namespace startimpl {
struct StartOptions;
enum class ConfigState { Current, Retired, Alias };
struct ConfigKey {
    string path;
    ConfigType type;
    bool ignoredType;
    ConfigState state = ConfigState::Current;
    function<void(const tc::Json&, StartOptions&, const filesystem::path&)> apply = {};
};
struct ConfigResult {
    tc::Json json;
    string error;
    vector<string> warnings;
    bool unparsed = false;   // use a generic parse error in autostart information
    string reason() const { return unparsed ? "parse error" : error; }
};
const vector<ConfigKey>& configKeys();
string readConfigFile(const filesystem::path& path, string& text);
ConfigResult parseConfig(const string& text);
void applyConfig(const tc::Json& json, StartOptions& opt, const filesystem::path& path);
void configWarning(StartOptions& opt, const string& warning);
vector<string> unreadConfigWarning(const filesystem::path& app, const string& loaded);
string configTemplate();
int cmdConfigSelftest(const vector<string>& args);
} // namespace startimpl
