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
enum class ConfigMistakeKind { Hint, TopLevel, DifferentValues, Unknown };
struct ConfigMistake {
    string key;                  // spelling from the file, never a value
    string parent;               // container path (last 40 bytes for unknown objects), including indices
    ConfigMistakeKind kind;
    string suggestion;           // schema key for Hint only
    size_t additional = 0;       // unlisted unknown-object findings, carried by the last retained one
    bool parentTruncated = false;
};
struct ConfigResult {
    tc::Json json;
    string error;
    vector<string> warnings;
    vector<ConfigMistake> mistakes;
    bool unparsed = false;   // use a generic parse error in autostart information
    string reason() const { return unparsed ? "parse error" : error; }
};
const vector<ConfigKey>& configKeys();
string readConfigFile(const filesystem::path& path, string& text);
ConfigResult parseConfig(const string& text);
string configMistakeNote(const vector<ConfigMistake>& mistakes);
void applyConfig(const tc::Json& json, StartOptions& opt, const filesystem::path& path);
void configWarning(StartOptions& opt, const string& warning);
// The anchorbolt.json that counts for `start -p <app>`, or the one in the current folder
// when `app` is empty. Without a file it is where one would be read from.
struct ConfigChoice {
    filesystem::path file;   // absolute
    bool found = false;
    string error;            // why its folder cannot be looked into
};
ConfigChoice findConfig(const filesystem::path& app);
// inCurrent gets the line about the file in the current folder, if that one is not read.
vector<string> unreadConfigWarning(const filesystem::path& app, const string& loaded, string* inCurrent = nullptr);
string configTemplate();
int cmdConfigSelftest(const vector<string>& args);
} // namespace startimpl
