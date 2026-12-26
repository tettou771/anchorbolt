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

Json refusedGroups(const StartOptions& opt) {
    Json groups = Json::array();
    for (const char* group : {"restart", "update", "call", "reboot"})
        if (!commandRefusal(opt, group).empty()) groups.push_back(group);
    return groups;
}

Json commandCaps(const StartOptions& opt, bool hasControlTools, bool canReboot,
                 const string& mcpState) {
    bool call = commandRefusal(opt, "call").empty();
    return {{"control", hasControlTools && call},
            {"update", commandRefusal(opt, "update").empty()},
            {"reboot", canReboot && commandRefusal(opt, "reboot").empty()},
            {"screenshots", !opt.noScreenshots}, {"mcp", mcpState},
            {"call", call}, {"restart", commandRefusal(opt, "restart").empty()}};
}

string refusalNote(const StartOptions& opt) {
    string note;
    if (opt.monitorOnly) {
        note = "call, restart, update, reboot (--monitor-only; config \"monitorOnly\": true)";
    } else {
        const pair<const char*, const char*> groups[] = {
            {"call", "denyCall"}, {"restart", "denyRestart"},
            {"update", "denyUpdate"}, {"reboot", "denyReboot"}};
        for (auto [group, key] : groups) {
            if (commandRefusal(opt, group).empty()) continue;
            if (!note.empty()) note += ", ";
            note += string(group) + " (--deny-" + group + "; config \"" + key + "\": true)";
        }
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
    const vector<string> groups = {"restart", "update", "call", "reboot"};
    const vector<string> keys = {"denyRestart", "denyUpdate", "denyCall", "denyReboot"};
    auto check = [&](const StartOptions& opt, const Json& refused, const string& label) {
        expect(label + " groups", refusedGroups(opt) == refused);
        for (const string action : {"call", "restart", "update", "rollback", "reboot", "list_tools", "unknown"}) {
            string group = action == "rollback" ? "update" : action;
            bool denied = find(refused.begin(), refused.end(), group) != refused.end();
            string expected = denied ? "blocked by supervisor: this app was started with " +
                (opt.monitorOnly ? string("--monitor-only") : "--deny-" + group) : "";
            expect(label + " " + action, commandRefusal(opt, action) == expected);
        }
        for (bool control : {false, true}) for (bool reboot : {false, true}) {
            Json expected = {{"control", control}, {"update", true}, {"reboot", reboot},
                             {"screenshots", !opt.noScreenshots}, {"mcp", "Control"},
                             {"call", true}, {"restart", true}};
            for (auto& group : refused) expected[group.get<string>()] = false;
            if (expected["call"] == false) expected["control"] = false;
            expect(label + " caps", commandCaps(opt, control, reboot, "Control") == expected);
        }
    };
    StartOptions defaults;
    expect("empty args", parseArgs({}, defaults));
    check(defaults, Json::array(), "defaults");
    expect("default note", refusalNote(defaults).empty());
    for (size_t i = 0; i < groups.size(); ++i) {
        StartOptions opt;
        expect("parse " + groups[i], parseArgs({"--deny-" + groups[i]}, opt));
        check(opt, Json::array({groups[i]}), groups[i]);
        expect("note " + groups[i], refusalNote(opt) == groups[i] + " (--deny-" + groups[i] +
               "; config \"" + keys[i] + "\": true); config file: none");
    }
    StartOptions appArgs;
    expect("app args parse", parseArgs({"--", "--deny-call"}, appArgs));
    check(appArgs, Json::array(), "app args");
    expect("app args preserved", appArgs.appArgs == vector<string>{"--deny-call"});
    const Json all = groups;
    auto checkMonitor = [&](const StartOptions& opt, const string& label) {
        check(opt, all, label);
        expect(label + " expansion", opt.monitorOnly && opt.denyCall && opt.denyRestart && opt.denyUpdate && opt.denyReboot);
        expect(label + " note", refusalNote(opt) ==
               "call, restart, update, reboot (--monitor-only; config \"monitorOnly\": true); config file: " +
               (opt.configPath.empty() ? string("none") : opt.configPath));
    };
    for (const vector<string>& args : {vector<string>{"--monitor-only"},
                                       vector<string>{"--monitor-only", "--", "app", "--deny-call"}}) {
        StartOptions opt;
        expect("monitor parse", parseArgs(args, opt));
        checkMonitor(opt, "monitor flag");
        if (args.size() > 1) expect("monitor app args", opt.appArgs == vector<string>({"app", "--deny-call"}));
    }
    StartOptions images;
    images.noScreenshots = true;
    check(images, Json::array(), "no screenshots");

    // Each invocation owns its config directory, including cleanup on failure.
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
        auto load = [&](const Json& json, StartOptions& opt) {
            { ofstream out(config); out << json.dump(); if (!out) throw runtime_error("cannot write config"); }
            return loadConfig(config, opt);
        };
        for (size_t i = 0; i < groups.size(); ++i) {
            StartOptions opt;
            expect("config " + keys[i], load(Json{{keys[i], true}}, opt) && parseArgs({}, opt));
            check(opt, Json::array({groups[i]}), "config " + keys[i]);
            expect("config path note", refusalNote(opt) == groups[i] + " (--deny-" + groups[i] +
                   "; config \"" + keys[i] + "\": true); config file: " + fs::absolute(config).string());
        }
        StartOptions combined;
        expect("config and flags", load({{"denyCall", false}, {"denyRestart", true}}, combined) &&
               parseArgs({"--deny-call", "--deny-update"}, combined));
        check(combined, Json::array({"restart", "update", "call"}), "combined");
        expect("combined note", refusalNote(combined) ==
               "call (--deny-call; config \"denyCall\": true), restart (--deny-restart; config \"denyRestart\": true), "
               "update (--deny-update; config \"denyUpdate\": true); config file: " + fs::absolute(config).string());
        for (bool inConfig : {false, true}) {
            StartOptions opt;
            expect("monitor config load", load({{"monitorOnly", inConfig}, {"denyCall", false},
                   {"denyRestart", false}, {"denyUpdate", false}, {"denyReboot", false}}, opt));
            expect("monitor config parse", parseArgs(inConfig ? vector<string>{} : vector<string>{"--monitor-only"}, opt));
            checkMonitor(opt, "monitor config and flags");
        }
        StartOptions off;
        expect("false config", load({{"denyCall", false}, {"denyRestart", false}, {"denyUpdate", false},
               {"denyReboot", false}, {"monitorOnly", false}}, off) && parseArgs({}, off));
        check(off, Json::array(), "false config");
        expect("false config note", refusalNote(off).empty());
    } catch (const exception& e) {
        expect(string("config fixture: ") + e.what(), false);
    }
    cout << "deny-selftest: " << checks - fails << " passed, " << fails << " failed" << endl;
    return fails ? 1 : 0;
}

} // namespace startimpl
