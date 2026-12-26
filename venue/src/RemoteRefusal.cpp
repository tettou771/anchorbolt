#include "RemoteRefusal.h"
#include "StartInternal.h"

#include <stdexcept>
#include <utility>

namespace startimpl {

string commandRefusal(const StartOptions& opt, const string& action) {
    string group;
    if (action == "call" && (opt.denyCall || opt.monitorOnly)) group = "call";
    else if (action == "restart" && (opt.denyRestart || opt.monitorOnly)) group = "restart";
    else if ((action == "update" || action == "rollback") && (opt.denyUpdate || opt.monitorOnly)) group = "update";
    else if (action == "reboot" && (opt.denyReboot || opt.monitorOnly)) group = "reboot";
    if (group.empty()) return "";
    return "blocked by supervisor: this app was started with " +
           (opt.monitorOnly ? string("--monitor-only") : "--deny-" + group);
}

namespace {

struct RefusalOption {
    const char* flag;
    const char* key;
    bool StartOptions::*value;
};
const RefusalOption refusalOptions[] = {
    {"--deny-call", "denyCall", &StartOptions::denyCall},
    {"--deny-restart", "denyRestart", &StartOptions::denyRestart},
    {"--deny-update", "denyUpdate", &StartOptions::denyUpdate},
    {"--deny-reboot", "denyReboot", &StartOptions::denyReboot},
    {"--monitor-only", "monitorOnly", &StartOptions::monitorOnly},
    {"--no-screenshots", "noScreenshots", &StartOptions::noScreenshots}
};

} // namespace

string refusalConfigError(const Json& config) {
    if (!config.is_object()) return string("config must be an object (got ") + config.type_name() + ")";
    for (const auto& option : refusalOptions)
        if (config.contains(option.key) && !config[option.key].is_boolean())
            return string("\"") + option.key + "\" must be true or false (got a " + config[option.key].type_name() + ")";
    return "";
}

namespace {

string optionFlags(const vector<MissingOption>& options) {
    string text;
    for (const auto& option : options) {
        if (!text.empty()) text += ", ";
        text += option.flag;
    }
    return text;
}

string optionKeys(const vector<MissingOption>& options) {
    string text;
    for (const auto& option : options) {
        if (!text.empty()) text += ", ";
        text += "\"" + option.key + "\": true";
    }
    return text;
}

string changedEntryText(const AutostartMissing& entry, bool reboot) {
    string path = refusalText(entry.app), file = refusalText(entry.file.string());
    string text = "the autostart entry " + file + " was changed by hand (" + entry.changed + "), so ";
    const string otherProgram = "it runs another program: ";
    if (entry.changed.rfind(otherProgram, 0) == 0)
        return "the autostart entry " + file + " runs another program (" + entry.changed.substr(otherProgram.size()) +
            ") than this start, so " + (reboot ? "a reboot could start this app without its refusals" :
            "what it refuses after a reboot is unknown") +
            "; start the app with that program, or run autostart on -p " + path + " with this one" +
            (reboot ? " to allow reboots" : "");
    if (entry.changed == "it has drop-in files")
        return text + (reboot ? "a reboot could start " +
            (entry.subject.empty() ? string("this app") : refusalText(entry.subject)) + " without its refusals; " :
            "what it refuses after a reboot is unknown; ") + "remove the files in " + file + ".d" +
            (reboot ? " to allow reboots" : "");
    if (reboot)
        return text + "a reboot could start " + (entry.subject.empty() ? string("this app") : refusalText(entry.subject)) +
            " without its refusals; run anchorbolt autostart on -p " + path + " to allow reboots";
    string folder = refusalText(entry.config.parent_path().string());
    return text + "what it refuses after a reboot is unknown; anchorbolt autostart on -p " + path +
           " writes it as start expects: start -p " + path + " in " + folder + ", settings in " +
           refusalText(entry.config.string());
}

string autostartWarning(const vector<AutostartMissing>& missing) {
    string text;
    for (const auto& entry : missing) {
        if (!text.empty()) text += "; ";
        if (!entry.changed.empty()) { text += changedEntryText(entry, false); continue; }
        if (!entry.invalidReason.empty()) {
            text += "the autostart entry " + entry.file.string() + " cannot start this app: " +
                    entry.config.string() + " is not valid (" + entry.invalidReason + "); fix it";
            continue;
        }
        vector<MissingOption> refusals;
        bool images = false;
        for (const auto& option : entry.options) {
            if (option.key == "noScreenshots") images = true;
            else refusals.push_back(option);
        }
        text += "the autostart entry " + entry.file.string() + " starts this app without " +
                optionFlags(entry.options) + ": after a reboot ";
        if (!refusals.empty()) text += refusals.size() == 1 ? "it is not refused any more" : "they are not refused any more";
        if (images) text += (refusals.empty() ? string() : "; ") + "images would be sent";
        text += "; write " + optionKeys(entry.options) + " in " + entry.config.string();
    }
    return text;
}

} // namespace

vector<MissingOption> missingRefusalOptions(const RefusalSettings& settings, const Json& config) {
    bool valid = refusalConfigError(config).empty();
    auto on = [&](const char* key) { return valid && config.value(key, false); };
    auto current = refusalConfig(settings);
    bool monitor = current.value("monitorOnly", false);
    vector<MissingOption> missing;
    bool groupMissing = false;
    for (int i = 0; i < 4; ++i) {
        const auto& option = refusalOptions[i];
        if (!(current.value(option.key, false) || monitor) || on(option.key) || on("monitorOnly")) continue;
        groupMissing = true;
        if (!monitor) missing.push_back({option.flag, option.key});
    }
    if (monitor && groupMissing) missing.push_back({"--monitor-only", "monitorOnly"});
    if (current.value("noScreenshots", false) && !on("noScreenshots")) missing.push_back({"--no-screenshots", "noScreenshots"});
    return missing;
}

vector<MissingOption> missingRefusalOptions(const StartOptions& opt, const Json& config) {
    return missingRefusalOptions(refusalSettings(opt), config);
}

bool autostartEntryCoversApp(const string& app, const string& runPath) {
    error_code ec;
    fs::path self = fs::weakly_canonical(runPath, ec);
    if (ec) return false;
    vector<string> tried;
    fs::path p = resolveApp(app, tried);
    if (p.empty()) return false;
    fs::path resolved = fs::weakly_canonical(p, ec);
    return !ec && resolved == self;
}

// For what a reboot would start: also the project an entry starts when its
// build now names another binary than the one running (an update renamed it).
static bool autostartEntryStarts(const string& app, const string& runPath) {
    if (autostartEntryCoversApp(app, runPath)) return true;
    error_code ec;
    if (!fs::is_directory(app, ec)) return false;
    fs::path bin = fs::weakly_canonical(fs::path(app) / "bin", ec);
    if (ec) return false;
    fs::path rel = fs::weakly_canonical(runPath, ec).lexically_relative(bin);
    return !ec && !rel.empty() && *rel.begin() != "..";
}

bool autostartCoversApp(const string& runPath) {
    for (const auto& entry : autostartEntries())
        if (autostartEntryCoversApp(entry.app, runPath)) return true;
    return false;
}

vector<AutostartMissing> autostartMissingOptions(const RefusalSettings& settings, const string& app,
                                                const vector<AutostartEntry>& entries) {
    vector<AutostartMissing> missing;
    if (app.empty() || refusalConfig(settings).empty()) return missing;
    for (const auto& entry : entries) {
        if (!autostartEntryStarts(entry.app, app)) continue;
        fs::path path = entry.workDir / "anchorbolt.json";
        Json config;
        string invalidReason;
        try {
            error_code ec;
            if (!fs::is_regular_file(path, ec)) {
                if (fs::exists(path, ec) || ec) invalidReason = "cannot open file";
            } else {
                ifstream in(path);
                if (!in) invalidReason = "cannot open file";
                else {
                    config = jsafe::parseOrThrow(in, jsafe::kMaxNesting, true);
                    invalidReason = refusalConfigError(config);
                }
            }
        } catch (const exception&) { invalidReason = "parse error"; }
        auto options = missingRefusalOptions(settings, config);
        if (!options.empty() || !entry.changed.empty())
            missing.push_back({entry.file, path, std::move(options), std::move(invalidReason), entry.changed, entry.app});
    }
    return missing;
}

vector<AutostartMissing> autostartMissingOptions(const StartOptions& opt) {
    if (opt.runPath.empty()) return {};
    auto entries = autostartEntries();
    for (auto& entry : entries) {
        if (!autostartEntryStarts(entry.app, opt.runPath) || entry.program.empty()) continue;
        if (entry.changed.empty() || entry.changed == "the command line differs") {
            string changed = autostartProgramChange(entry);
            if (!changed.empty()) entry.changed = std::move(changed);
        }
    }
    auto missing = autostartMissingOptions(refusalSettings(opt), opt.runPath, entries);
    return missing;
}

vector<AutostartMissing> cachedAutostartMissingOptions(const StartOptions& opt, bool force) {
    auto& cache = *opt.refusalCache;
    lock_guard<mutex> lock(cache.mutex);
    auto now = chrono::steady_clock::now();
    if (force || cache.checked == chrono::steady_clock::time_point{} || now - cache.checked >= chrono::seconds(10)) {
        retryRefusalRecord();
        cache.missing = autostartMissingOptions(opt);
        cache.otherReboot = otherStartRebootRefusal(opt);
        cache.checked = now;
        string warning = autostartWarning(cache.missing);
        if (!warning.empty() && warning != cache.warning) {
            logWarning("anchorbolt") << warning;
            eventLog(warning);
        }
        cache.warning = std::move(warning);
    }
    return cache.missing;
}

string cachedOtherStartRebootRefusal(const StartOptions& opt) {
    cachedAutostartMissingOptions(opt);
    lock_guard<mutex> lock(opt.refusalCache->mutex);
    return opt.refusalCache->otherReboot;
}

string autostartRebootRefusal(const vector<AutostartMissing>& missing, string* reason) {
    string text;
    if (reason) reason->clear();
    for (const auto& entry : missing) {
        const auto& options = entry.options;
        if (options.empty() && entry.changed.empty()) continue;
        string why, fix;
        string app = entry.subject.empty() ? "this app" : refusalText(entry.subject);
        if (!entry.changed.empty()) {
            why = changedEntryText(entry, true);
        } else if (!entry.invalidReason.empty()) {
            why = "after a reboot autostart could not start " + app + ": " + refusalText(entry.config.string()) +
                  " is not valid (" + entry.invalidReason + ")";
            fix = "; fix it to allow reboots";
        } else {
            why = "a reboot would start " + app + " without " + optionFlags(options);
            fix = "; write " + optionKeys(options) + " in " + entry.config.string() + " to allow reboots";
        }
        if (!text.empty()) text += "; ";
        text += why + fix;
        if (reason) {
            if (!reason->empty()) *reason += "; ";
            *reason += why;
        }
    }
    return text;
}

void warnAutostartOptions(const StartOptions& opt) {
    if (autostartSupported()) { cachedAutostartMissingOptions(opt); return; }
    vector<MissingOption> options;
    for (const auto& option : refusalOptions) {
        auto it = opt.refusalSources.find(option.key);
        if (it != opt.refusalSources.end() && it->second.commandLine && !it->second.config)
            options.push_back({option.flag, option.key});
    }
    if (options.empty()) return;
    string message = "anchorbolt writes no autostart entry on this OS, so whatever starts it after a reboot"
                     " has to give " + optionFlags(options) + " too, or write " + optionKeys(options) + " in " +
                     (opt.configPath.empty() ? string("anchorbolt.json in the folder start runs in") : opt.configPath);
    logWarning("anchorbolt") << message;
    eventLog(message);
}

Json refusedGroups(const StartOptions& opt, bool rebootBlocked) {
    rebootBlocked = rebootBlocked || !autostartRebootRefusal(cachedAutostartMissingOptions(opt)).empty() ||
                    !cachedOtherStartRebootRefusal(opt).empty();
    Json groups = Json::array();
    for (const char* group : {"restart", "update", "call", "reboot"})
        if (!commandRefusal(opt, group).empty() || (string(group) == "reboot" && rebootBlocked) ||
            (string(group) == "update" && !acceptedRebootRefusal().empty())) groups.push_back(group);
    return groups;
}

Json commandCaps(const StartOptions& opt, bool hasControlTools, bool canReboot,
                 const string& mcpState, bool rebootBlocked) {
    rebootBlocked = rebootBlocked || !autostartRebootRefusal(cachedAutostartMissingOptions(opt)).empty() ||
                    !cachedOtherStartRebootRefusal(opt).empty();
    bool call = commandRefusal(opt, "call").empty();
    return {{"control", hasControlTools && call},
            {"update", commandRefusal(opt, "update").empty() && acceptedRebootRefusal().empty()},
            {"reboot", canReboot && !rebootBlocked && commandRefusal(opt, "reboot").empty()},
            {"screenshots", !opt.noScreenshots}, {"mcp", mcpState},
            {"call", call}, {"restart", commandRefusal(opt, "restart").empty()}};
}

string refusalNote(const StartOptions& opt) {
    string note;
    for (int i = 0; i < 4; ++i) {
        string group = string(refusalOptions[i].flag).substr(7);
        if (commandRefusal(opt, group).empty()) continue;
        string sources;
        for (int j : {i, 4}) {
            const auto& option = refusalOptions[j];
            auto it = opt.refusalSources.find(option.key);
            if (it == opt.refusalSources.end()) continue;
            auto add = [&](const string& source) { if (!sources.empty()) sources += "; "; sources += source; };
            if (it->second.commandLine) add(option.flag);
            if (it->second.config) add(string("config \"") + option.key + "\": true");
        }
        if (!note.empty()) note += ", ";
        note += group + " (" + sources + ")";
    }
    if (!note.empty()) note += "; config file: " + (opt.configPath.empty() ? string("none") : opt.configPath);
    return note;
}

int cmdDenySelftest(const vector<string>&) {
    int checks = 0, fails = 0;
    auto expect = [&](const string& what, bool ok) {
        ++checks;
        if (!ok) { ++fails; cerr << "FAIL " << what << endl; }
    };
    auto items = [](const vector<MissingOption>& options) {
        Json out = Json::array();
        for (const auto& option : options) out.push_back({option.flag, option.key});
        return out;
    };
    auto check = [&](const StartOptions& opt, const Json& refused, const string& label) {
        expect(label + " groups", refusedGroups(opt) == refused);
        for (const string action : {"call", "restart", "update", "rollback", "reboot", "list_tools", "unknown"}) {
            string group = action == "rollback" ? "update" : action;
            bool denied = find(refused.begin(), refused.end(), group) != refused.end();
            string expected = denied ? "blocked by supervisor: this app was started with " +
                (opt.monitorOnly ? string("--monitor-only") : "--deny-" + group) : "";
            expect(label + " " + action, commandRefusal(opt, action) == expected);
        }
        for (bool control : {false, true}) for (bool reboot : {false, true}) for (bool dropped : {false, true}) {
            Json expected = {{"control", control}, {"update", true}, {"reboot", reboot && !dropped},
                             {"screenshots", !opt.noScreenshots}, {"mcp", "Control"},
                             {"call", true}, {"restart", true}};
            for (auto& group : refused) expected[group.get<string>()] = false;
            if (expected["call"] == false) expected["control"] = false;
            expect(label + " caps", commandCaps(opt, control, reboot, "Control", dropped) == expected);
            Json groups = refused;
            if (dropped && find(groups.begin(), groups.end(), "reboot") == groups.end()) groups.push_back("reboot");
            expect(label + " reboot groups", refusedGroups(opt, dropped) == groups);
        }
    };
    StartOptions defaults;
    expect("empty args", parseArgs({}, defaults));
    check(defaults, Json::array(), "defaults");
    expect("default note", refusalNote(defaults).empty());
    StartOptions appArgs;
    expect("app args parse", parseArgs({"--", "--deny-call"}, appArgs));
    check(appArgs, Json::array(), "app args");
    expect("app args preserved", appArgs.appArgs == vector<string>{"--deny-call"});

    struct TempDir {
        fs::path path;
        ~TempDir() { if (!path.empty()) { error_code ec; fs::remove_all(path, ec); } }
    } temp;
    try {
        for (int i = 0; i < 10 && temp.path.empty(); ++i) {
            fs::path candidate = fs::temp_directory_path() / ("anchorbolt-deny-selftest-" + randomId());
            if (fs::create_directory(candidate)) temp.path = candidate;
        }
        if (temp.path.empty()) throw runtime_error("cannot create temp directory");
        fs::path config = temp.path / "anchorbolt.json";
        auto write = [&](const fs::path& path, const string& content) {
            ofstream out(path);
            out << content;
            if (!out) throw runtime_error("cannot write fixture");
        };
        auto load = [&](const Json& json, StartOptions& opt) {
            write(config, json.dump());
            return loadConfig(config, opt);
        };
        for (int i = 0; i < 6; ++i) {
            const auto& option = refusalOptions[i];
            string key = option.key, flag = option.flag;
            for (int source = 1; source <= 3; ++source) {
                bool fromFlag = source & 1, fromConfig = source & 2;
                StartOptions opt;
                if (fromConfig) expect(key + " load", load({{key, true}}, opt));
                expect(key + " parse", parseArgs(fromFlag ? vector<string>{flag} : vector<string>{}, opt));
                auto provenance = opt.refusalSources.at(key);
                expect(key + " sources", provenance.commandLine == fromFlag && provenance.config == fromConfig);
                Json groups = Json::array();
                if (i < 4) groups.push_back(flag.substr(7));
                else if (i == 4) groups = {"restart", "update", "call", "reboot"};
                check(opt, groups, key);
                string sourceText = fromFlag ? flag : "";
                if (fromConfig) sourceText += (fromFlag ? "; " : "") + string("config \"") + key + "\": true";
                string note;
                for (const string group : {"call", "restart", "update", "reboot"}) {
                    if (find(groups.begin(), groups.end(), group) == groups.end()) continue;
                    if (!note.empty()) note += ", ";
                    note += group + " (" + sourceText + ")";
                }
                if (!note.empty()) note += "; config file: " + (fromConfig ? fs::absolute(config).string() : "none");
                expect(key + " note", refusalNote(opt) == note);
                if (i == 4) expect("monitor expansion", opt.denyCall && opt.denyRestart && opt.denyUpdate && opt.denyReboot);
                Json entry = fromConfig ? Json{{key, true}} : Json::object();
                expect(key + " missing", items(missingRefusalOptions(opt, entry)) ==
                    (fromConfig ? Json::array() : Json::array({Json::array({flag, key})})));
            }
            StartOptions off;
            expect(key + " false", load({{key, false}}, off) && parseArgs({}, off) &&
                   !off.refusalSources[key].config && !(off.*(option.value)));
            for (const Json& wrong : {Json("yes"), Json(1), Json(), Json::array()}) {
                StartOptions opt;
                ostringstream errors;
                auto* old = cerr.rdbuf(errors.rdbuf());
                bool ok = load({{key, wrong}}, opt);
                cerr.rdbuf(old);
                string message = errors.str();
                expect(key + " wrong type", !ok && message.find(config.string()) != string::npos &&
                       message.find("\"" + key + "\" must be true or false") != string::npos &&
                       message.find(wrong.type_name()) != string::npos);
            }
        }
        StartOptions array;
        ostringstream errors;
        auto* old = cerr.rdbuf(errors.rdbuf());
        bool loadedArray = load(Json::array(), array);
        cerr.rdbuf(old);
        expect("top level array", !loadedArray && errors.str().find(config.string()) != string::npos &&
               errors.str().find("must be an object (got array)") != string::npos);
        StartOptions combined;
        expect("combined config", load({{"denyCall", false}, {"denyRestart", true}}, combined) &&
               parseArgs({"--deny-call", "--deny-update"}, combined));
        expect("combined note", refusalNote(combined) ==
               "call (--deny-call), restart (config \"denyRestart\": true), update (--deny-update); config file: " +
               fs::absolute(config).string());
        StartOptions monitor, call, images;
        parseArgs({"--monitor-only"}, monitor);
        parseArgs({"--deny-call"}, call);
        parseArgs({"--no-screenshots"}, images);
        expect("partial monitor config", items(missingRefusalOptions(monitor, {{"denyCall", true}})) ==
               Json::array({Json::array({"--monitor-only", "monitorOnly"})}));
        expect("entry monitor covers call", missingRefusalOptions(call, {{"monitorOnly", true}}).empty());
        expect("all groups cover monitor", missingRefusalOptions(monitor, {{"denyCall", true}, {"denyRestart", true},
               {"denyUpdate", true}, {"denyReboot", true}}).empty());
        expect("no screenshots refuses reboot", autostartRebootRefusal({{{}, config, missingRefusalOptions(images, Json())}}) ==
               "a reboot would start this app without --no-screenshots; write \"noScreenshots\": true in " +
               config.string() + " to allow reboots");
        expect("persisted no screenshots permits reboot",
               missingRefusalOptions(images, Json{{"noScreenshots", true}}).empty());
        StartOptions both;
        parseArgs({"--deny-call", "--no-screenshots"}, both);
        expect("refusal and images named together", autostartRebootRefusal({{{}, config, missingRefusalOptions(both, Json())}}) ==
               "a reboot would start this app without --deny-call, --no-screenshots; write \"denyCall\": true, "
               "\"noScreenshots\": true in " + config.string() + " to allow reboots");
        for (const Json& broken : {Json(), Json::array(), Json{{"denyCall", true}, {"noScreenshots", "yes"}}})
            expect("broken entry covers nothing", items(missingRefusalOptions(call, broken)) ==
                   Json::array({Json::array({"--deny-call", "denyCall"})}));
        StartOptions elsewhere;
        expect("elsewhere config", load({{"denyCall", true}}, elsewhere) && parseArgs({}, elsewhere));
        expect("elsewhere is not entry config", !missingRefusalOptions(elsewhere, Json::object()).empty());
        expect("reboot text", autostartRebootRefusal({{{}, config, missingRefusalOptions(call, Json())}}) ==
               "a reboot would start this app without --deny-call; write \"denyCall\": true in " + config.string() + " to allow reboots");
#ifdef __linux__
        struct ConfigHome {
            optional<string> state;
            optional<string> previous;
            ConfigHome(const fs::path& path) {
                if (const char* value = getenv("XDG_CONFIG_HOME")) previous = value;
                if (const char* value = getenv("XDG_STATE_HOME")) state = value;
                setenv("XDG_STATE_HOME", path.c_str(), 1);
                setenv("XDG_CONFIG_HOME", path.c_str(), 1);
            }
            ~ConfigHome() {
                if (state) setenv("XDG_STATE_HOME", state->c_str(), 1);
                else unsetenv("XDG_STATE_HOME");
                if (previous) setenv("XDG_CONFIG_HOME", previous->c_str(), 1);
                else unsetenv("XDG_CONFIG_HOME");
            }
        } home(temp.path / "xdg");
        fs::path units = temp.path / "xdg/systemd/user", desktops = temp.path / "xdg/autostart";
        fs::create_directories(units);
        fs::create_directories(desktops);
        fs::path appDir = temp.path / "app % space;\\dir";
        fs::create_directory(appDir);
        fs::path binary = appDir / "app";
        write(binary, "fixture");
        write(units / "anchorbolt-unit.service", autostartContent(binary, fs::read_symlink("/proc/self/exe"), true));
        write(desktops / "anchorbolt-desktop.desktop", autostartContent(binary, fs::read_symlink("/proc/self/exe"), false));
        write(units / "anchorbolt-fallback.service", autostartContent(binary, fs::read_symlink("/proc/self/exe"), true));
        write(desktops / "anchorbolt-dir.desktop", autostartContent(appDir, fs::read_symlink("/proc/self/exe"), false));
        write(units / "anchorbolt-unit.service.bak", "X-AnchorBolt-App=" + binary.string() + "\n");
        write(desktops / "anchorbolt-desktop.desktop.bak", "X-AnchorBolt-App=" + binary.string() + "\n");
        write(units / "anchorbolt-wrong.desktop", "X-AnchorBolt-App=" + binary.string() + "\n");
        write(desktops / "anchorbolt-wrong.service", "X-AnchorBolt-App=" + binary.string() + "\n");
        auto entries = autostartEntries();
        expect("entry count ignores backups and wrong extensions", entries.size() == 4 && autostartApps().size() == 4);
        for (const auto& entry : entries)
            expect("entry working directory " + entry.file.filename().string(), entry.workDir == appDir);
        fs::path renamed = temp.path / "renamed";
        fs::create_directories(renamed / "bin");
        write(renamed / "bin/old", "fixture");
        write(renamed / "bin/renamed", "fixture");
        expect("entry of a project whose binary was renamed", autostartEntryStarts(renamed.string(), (renamed / "bin/old").string()) &&
               !autostartEntryCoversApp(renamed.string(), (renamed / "bin/old").string()) &&
               !autostartEntryStarts(renamed.string(), binary.string()));
        fs::path project = temp.path / "project";
        fs::create_directories(project / "bin");
        write(project / "bin/project", "fixture");
        write(desktops / "anchorbolt-project.desktop", autostartContent(project, fs::read_symlink("/proc/self/exe"), false));
        StartOptions projectCall;
        parseArgs({"--deny-call"}, projectCall);
        projectCall.runPath = (project / "bin/project").string();
        auto projectMissing = autostartMissingOptions(projectCall);
        expect("project directory resolves bin/name", autostartCoversApp(projectCall.runPath) &&
               projectMissing.size() == 1 && projectMissing.front().config == project / "anchorbolt.json");
        call.runPath = binary.string();
        expect("entry matches app", autostartCoversApp(call.runPath));
        expect("missing entry config", autostartMissingOptions(call).size() == 3);
        fs::path entryConfig = appDir / "anchorbolt.json";
        vector<pair<string, string>> invalidConfigs = {
            {"{broken", "parse error"}, {"[]", "config must be an object (got array)"}
        };
        for (const auto& option : refusalOptions)
            invalidConfigs.push_back({Json{{option.key, "yes"}}.dump(),
                string("\"") + option.key + "\" must be true or false (got a string)"});
        for (const auto& [content, shortReason] : invalidConfigs) {
            write(entryConfig, content);
            auto missing = cachedAutostartMissingOptions(call, true);
            expect("invalid entry count", missing.size() == 3);
            if (missing.empty()) continue;
            const auto& entry = missing.front();
            string detail = entryConfig.string() + " is not valid (" + shortReason + ")";
            expect("invalid entry warning", autostartWarning({entry}) ==
                   "the autostart entry " + entry.file.string() + " cannot start this app: " + detail + "; fix it");
            string reason;
            expect("invalid entry reboot text", autostartRebootRefusal({entry}, &reason) ==
                   "after a reboot autostart could not start this app: " + detail + "; fix it to allow reboots");
            expect("invalid entry log reason retains semicolon", reason ==
                   "after a reboot autostart could not start this app: " + detail);
            expect("invalid entry refuses reboot", commandCaps(call, true, true, "Control")["reboot"] == false &&
                   refusedGroups(call) == Json::array({"call", "reboot"}));
        }
        write(entryConfig, "{\"denyCall\":true}");
        expect("entry config reread", cachedAutostartMissingOptions(call, true).empty());
        fs::path desktop = desktops / "anchorbolt-desktop.desktop";
        write(desktop, autostartContent(binary, "/another/anchorbolt", false));
        auto changed = autostartMissingOptions(call);
        expect("own program mismatch refuses even with config key", changed.size() == 1 &&
            changed[0].changed == "it runs another program: /another/anchorbolt" &&
            autostartRebootRefusal(changed).find("runs another program (/another/anchorbolt) than this start") != string::npos);
        expect("other app program only checks filename", autostartMissingOptions(refusalSettings(call), call.runPath, autostartEntries()).empty());
        write(desktop, autostartContent(binary, fs::read_symlink("/proc/self/exe"), false));
        fs::path unit = units / "anchorbolt-unit.service", drop = unit.string() + ".d";
        fs::create_directory(drop);
        write(drop / "override.conf", "[Service]\n");
        changed = autostartMissingOptions(call);
        string warningFix = autostartWarning(changed);
        expect("drop-in warning asks to remove files", warningFix.find("remove the files in " + drop.string()) != string::npos &&
            warningFix.find("autostart on") == string::npos);
        fs::remove_all(drop);
        expect("entry config restores caps", commandCaps(call, true, true, "Control")["reboot"] == true);
        fs::remove(entryConfig);
        expect("cached config held", commandCaps(call, true, true, "Control")["reboot"] == true);
        call.refusalCache->checked -= chrono::seconds(10);
        expect("cached config refreshed", commandCaps(call, true, true, "Control")["reboot"] == false);
        expect("cached reboot group", refusedGroups(call) == Json::array({"call", "reboot"}));
        string warning = call.refusalCache->warning;
        expect("cached warning unchanged", !cachedAutostartMissingOptions(call).empty() && call.refusalCache->warning == warning);
        write(entryConfig, "{\"denyCall\":true}");
        expect("fresh reboot refreshes cache", autostartRebootRefusal(cachedAutostartMissingOptions(call, true)).empty());
        expect("cached reboot restored", commandCaps(call, true, true, "Control")["reboot"] == true &&
               refusedGroups(call) == Json::array({"call"}));
        write(entryConfig, "{}");
        expect("fresh reboot sees removed key", !autostartRebootRefusal(cachedAutostartMissingOptions(call, true)).empty());
        expect("removed key updates caps and refuses immediately", commandCaps(call, true, true, "Control")["reboot"] == false &&
               refusedGroups(call) == Json::array({"call", "reboot"}));
        images.runPath = binary.string();
        write(entryConfig, "{\"noScreenshots\":true}");
        expect("persisted images have no warning", cachedAutostartMissingOptions(images, true).empty());
        write(entryConfig, "{}");
        expect("fresh image check refuses reboot", !autostartRebootRefusal(cachedAutostartMissingOptions(images, true)).empty());
        expect("lost image setting in caps and refuses", commandCaps(images, true, true, "Control")["reboot"] == false &&
               refusedGroups(images) == Json::array({"reboot"}));
        expect("fresh image check records warning", images.refusalCache->warning.find("images would be sent") != string::npos);
#else
        cout << "SKIP autostart entry parsing (Linux only)" << endl;
#endif
    } catch (const exception& e) {
        expect(string("config fixture: ") + e.what(), false);
    }
    refusalRecordSelftest(expect);
    cout << "deny-selftest: " << checks - fails << " passed, " << fails << " failed" << endl;
    return fails ? 1 : 0;
}

} // namespace startimpl
