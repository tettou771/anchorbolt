#include "ConfigKeys.h"
#include "RemoteRefusal.h"
#include "StartInternal.h"
#include "StartProcess.h"
#include "CommandChannel.h"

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

string autostartInformation(const AutostartMissing& entry) {
    string file = refusalText(entry.file.string()), config = refusalText(entry.config.string());
    if (!entry.changed.empty())
        return "the autostart entry " + file + " was changed by hand (" + entry.changed +
               "); what it carries over is not known here";
    if (!entry.invalidReason.empty())
        return "the autostart entry " + file + " could not start this app now: " + config +
               " is not valid (" + entry.invalidReason + ")";
    bool single = entry.options.size() == 1;
    return "the autostart entry " + file + " does not carry " + optionFlags(entry.options) +
           ": started from it, this app would run without " + (single ? "it" : "them") +
           "; to keep " + (single ? "it" : "them") + ", write " + optionKeys(entry.options) + " in " + config;
}

} // namespace

string refusalKeyOfFlag(const string& flag) {
    for (const auto& option : refusalOptions) if (flag == option.flag) return option.key;
    return "";
}

vector<MissingOption> missingRefusalOptions(const RefusalSettings& settings, const Json& config) {
    bool valid = config.is_object();
    for (const auto& option : refusalOptions)
        if (config.contains(option.key) && !config[option.key].is_boolean()) valid = false;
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
    fs::path p = startResolveApp(app, tried);
    if (p.empty()) return false;
    fs::path resolved = fs::weakly_canonical(p, ec);
    return !ec && resolved == self;
}

vector<AutostartMissing> autostartMissingOptions(const RefusalSettings& settings, const string& app,
                                                const vector<AutostartEntry>& entries) {
    vector<AutostartMissing> missing;
    if (app.empty() || refusalConfig(settings).empty()) return missing;
    for (const auto& entry : entries) {
        if (!autostartEntryCoversApp(entry.app, app)) continue;
        auto choice = findConfig(entry.app);
        fs::path path = choice.file;
        Json config;
        string invalidReason;
        try {
            error_code ec;
            if (!fs::is_regular_file(path, ec)) {
                if (choice.found || !choice.error.empty()) invalidReason = "cannot open file";
            } else {
                string text;
                invalidReason = readConfigFile(path, text);
                if (invalidReason.empty()) {
                    auto result = parseConfig(text);
                    config = std::move(result.json);
                    invalidReason = result.reason();
                }
            }
        } catch (const exception&) { invalidReason = "parse error"; }
        auto options = missingRefusalOptions(settings, invalidReason.empty() ? config : Json());
        if (!options.empty() || !entry.changed.empty())
            missing.push_back({entry.file, path, std::move(options), std::move(invalidReason), entry.changed});
    }
    return missing;
}

vector<AutostartMissing> autostartMissingOptions(const StartOptions& opt) {
    return autostartMissingOptions(refusalSettings(opt), opt.runPath, autostartEntries());
}

void reportAutostartOptions(const StartOptions& opt) {
    for (const auto& entry : autostartMissingOptions(opt)) {
        string text = autostartInformation(entry);
        logNotice("anchorbolt") << text;
        eventLog(text);
    }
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
    return "commands refused here: " + (note.empty() ? string("none") : note) +
           "; config file: " + (opt.configPath.empty() ? string("none") : opt.configPath);
}

// Invoked by deny-selftest, which CI runs on Linux, macOS and Windows.
static int updateFirstRunSelftest(const fs::path& root, const function<void(const string&, bool)>& expect) {
    int skipped = 0;
    for (const auto& [said, name] : vector<pair<string, string>>{
             {"", ""}, {"1a2b3c4\n", "1a2b3c4"}, {"1a2b3c4\r\n", "1a2b3c4"}, {"1a2b3c4 \t\n", "1a2b3c4"},
             {"1a2b3c4\nsecond\nthird\n", "1a2b3c4"}, {"\nsecond\n", ""},
             {string(63, 'a') + "\n", string(63, 'a')}, {string(70000, 'b'), string(63, 'b')},
             {string(62, 'c') + "  \n", string(62, 'c')}})
        expect("commit name is one short line (" + to_string(said.size()) + " bytes)", commitName(said) == name);
    for (int grace : {0, 20, 120, 299, 300, 301, 600, 2147483647})
        expect("update wait seconds for grace " + to_string(grace),
            updateWaitSec(grace) == (grace <= 300 ? 600 : 2 * int64_t(grace)));
    g_rebootPending = true;
    auto refused = startUpdateJob(StartOptions{});
    expect("update rechecks pending reboot without starting", !refused.ok &&
        refused.text == "a reboot is in progress; try again after it" && !g_updateRunning && !g_updateWaiting);
    g_rebootPending = false;
    auto skip = [&](int count, const string& why) {
        skipped += count;
        cout << "SKIP " << count << " update backup " << why << endl;
    };
    for (bool pending : {false, true}) for (bool healthy : {false, true})
        for (bool backup : {false, true}) {
            const vector<pair<FirstRunEnd, FirstRunDecision>> cases{
                {FirstRunEnd::Exited, backup ? FirstRunDecision::Rollback : FirstRunDecision::NoBackup},
                {FirstRunEnd::Signaled, backup ? FirstRunDecision::Rollback : FirstRunDecision::NoBackup},
                {FirstRunEnd::CannotStart, backup ? FirstRunDecision::Rollback : FirstRunDecision::NoBackup},
                {FirstRunEnd::Restarted, FirstRunDecision::Pending},
                {FirstRunEnd::RebootFailed, FirstRunDecision::Pending}};
            for (const auto& [end, decision] : cases)
                expect("first run " + to_string(pending) + to_string(healthy) + to_string(backup) +
                    " end " + to_string((int)end), firstRunDecision(pending, healthy, end, backup) ==
                    (!pending || healthy ? FirstRunDecision::Nothing : decision));
        }
    fs::path dir = root / "backup";
    fs::create_directory(dir);
    fs::path binary = dir / "app", prev = dir / "app.prev", tmp = dir / "app.prev.new";
    auto write = [](const fs::path& path, const string& data) {
        ofstream out(path, ios::binary);
        out << data;
        out.close();
        if (!out) throw runtime_error("cannot write backup fixture");
    };
    auto read = [](const fs::path& path) {
        ifstream in(path, ios::binary);
        return string(istreambuf_iterator<char>(in), istreambuf_iterator<char>());
    };
    auto reset = [&] {
        fs::remove_all(dir);
        fs::create_directory(dir);
        write(binary, "current");
    };
    auto keepCurrentBinary = [](const fs::path& path) {
        auto backup = stageCurrentBinary(path);
        if (backup.status == BackupStatus::Kept) backup = commitCurrentBinary(path);
        dropCurrentBinary(path);
        return backup;
    };
    for (bool havePrev : {false, true}) {
        reset();
        if (havePrev) write(prev, "previous");
        const auto mode = fs::status(binary).permissions();
        fs::last_write_time(binary, fs::file_time_type::clock::now() - chrono::hours(1));
        const auto time = fs::last_write_time(binary);
        auto staged = stageCurrentBinary(binary);
        expect("backup stage leaves binary and older prev " + to_string(havePrev),
            staged.status == BackupStatus::Kept && staged.reason.empty() && read(binary) == "current" &&
            (havePrev ? read(prev) == "previous" : !fs::exists(prev)));
        expect("backup stage has finished copy and mode", read(tmp) == "current" && fs::status(tmp).permissions() == mode);
        expect("backup stage keeps last write time", fs::last_write_time(tmp) == time);
        dropCurrentBinary(binary);
        expect("backup drop leaves binary and older prev " + to_string(havePrev),
            read(binary) == "current" && fs::status(binary).permissions() == mode && !fs::exists(tmp) &&
            (havePrev ? read(prev) == "previous" : !fs::exists(prev)));
        staged = stageCurrentBinary(binary);
        expect("backup restages " + to_string(havePrev), staged.status == BackupStatus::Kept);
        expect("backup commit replaces older prev and keeps mode " + to_string(havePrev),
            commitCurrentBinary(binary).status == BackupStatus::Kept && read(prev) == "current" &&
            fs::status(prev).permissions() == mode && !fs::exists(tmp));
        expect("backup leaves running path and time", read(binary) == "current" &&
            fs::last_write_time(binary) == time && fs::last_write_time(prev) == time);
        reset();
        if (havePrev) write(prev, "previous");
        fs::remove(binary);
        auto kept = keepCurrentBinary(binary);
        expect("backup missing binary " + to_string(havePrev),
            kept.status == BackupStatus::NothingToKeep && kept.reason.empty() &&
            (havePrev ? read(prev) == "previous" : !fs::exists(prev)) &&
            !fs::exists(binary) && !fs::exists(tmp) && kept.reason.find(dir.string()) == string::npos);
    }
    reset(); write(prev, "previous");
    fs::remove(binary); fs::create_directory(binary);
    auto invalid = keepCurrentBinary(binary);
    expect("backup directory fails without touching prev", invalid.status == BackupStatus::Failed &&
        !invalid.reason.empty() && read(prev) == "previous" && fs::is_directory(binary) && !fs::exists(tmp));
    auto absent = keepCurrentBinary(dir / "missing" / "app");
    expect("backup missing parent", absent.status == BackupStatus::NothingToKeep && absent.reason.empty());
#ifdef _WIN32
    Proc neverStarted;
    closeProc(neverStarted);
    expect("failed launch has no process or job to close", !neverStarted.valid() &&
        neverStarted.job == nullptr && neverStarted.pid == 0);
    skip(9, "POSIX mode, link, and directory flush cases");
#else
    skip(1, "Windows process handle case");
    const auto mode = fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec;
    reset(); fs::permissions(binary, mode);
    expect("backup stage keeps executable mode", stageCurrentBinary(binary).status == BackupStatus::Kept &&
        fs::status(tmp).permissions() == mode);
    expect("backup commit keeps executable mode", commitCurrentBinary(binary).status == BackupStatus::Kept &&
        fs::status(prev).permissions() == mode);
#endif
    reset(); fs::create_directory(prev); write(prev / "older", "previous");
    expect("backup stages before commit failure", stageCurrentBinary(binary).status == BackupStatus::Kept);
    auto failedCommit = commitCurrentBinary(binary);
    expect("backup failed commit preserves binary and prev", failedCommit.status == BackupStatus::Failed &&
        !failedCommit.reason.empty() && failedCommit.reason.find(dir.string()) == string::npos &&
        read(binary) == "current" && read(prev / "older") == "previous");
    dropCurrentBinary(binary);
    expect("backup failed commit drops staged copy", !fs::exists(tmp) && read(binary) == "current" &&
        read(prev / "older") == "previous");
    reset(); write(tmp, "leftover");
    expect("backup replaces leftover staging file", keepCurrentBinary(binary).status == BackupStatus::Kept &&
        read(binary) == "current" && read(prev) == "current" && !fs::exists(tmp));
#ifndef _WIN32
    reset(); write(prev, "previous"); write(dir / "untouched", "untouched");
    fs::create_symlink("untouched", tmp);
    expect("backup removes staging link", keepCurrentBinary(binary).status == BackupStatus::Kept &&
        read(binary) == "current" && read(prev) == "current" && read(dir / "untouched") == "untouched" &&
        !fs::exists(tmp));
    reset(); fs::path link = dir / "link"; fs::create_symlink("app", link);
    expect("backup reads binary through link", keepCurrentBinary(link).status == BackupStatus::Kept && fs::is_symlink(link) &&
        read(binary) == "current" && read(dir / "link.prev") == "current" && !fs::exists(prev));
    for (bool havePrev : {false, true}) {
        reset(); fs::remove(binary); fs::create_symlink("missing", binary);
        if (havePrev) write(prev, "previous");
        auto kept = keepCurrentBinary(binary);
        expect("backup dangling binary link " + to_string(havePrev),
            kept.status == BackupStatus::NothingToKeep && kept.reason.empty() && fs::is_symlink(binary) &&
            (havePrev ? read(prev) == "previous" : !fs::exists(prev)) && !fs::exists(tmp));
    }
    reset(); write(prev, "previous");
    if (geteuid() != 0) {
        fs::permissions(dir, fs::perms::owner_read | fs::perms::owner_exec);
        auto kept = keepCurrentBinary(binary);
        fs::permissions(dir, fs::perms::owner_all);
        expect("backup unwritable directory unchanged", kept.status == BackupStatus::Failed &&
            kept.reason == make_error_code(errc::permission_denied).message() && read(binary) == "current" &&
            read(prev) == "previous" && !fs::exists(tmp));
    } else skip(1, "unwritable directory (root bypasses it)");
    {
        struct SyncOverride {
            decltype(fileutil::detail::directorySyncForTest) before = fileutil::detail::directorySyncForTest;
            ~SyncOverride() { fileutil::detail::directorySyncForTest = std::move(before); }
        } sync;
        reset(); write(prev, "previous");
        int calls = 0;
        fileutil::detail::directorySyncForTest = [&](const fs::path&) { ++calls; errno = EIO; return false; };
        expect("backup directory flush failure keeps committed backup", keepCurrentBinary(binary).status == BackupStatus::Kept &&
            read(binary) == "current" && read(prev) == "current" && !fs::exists(tmp));
        expect("backup directory flushed only after rename", calls == 1);
    }
#endif
    return skipped;
}

static int rollbackSelftest(const fs::path& root, const function<void(const string&, bool)>& expect) {
    fs::path dir = root / "rollback";
    fs::create_directory(dir);
    fs::path binary = dir / "app", prev = dir / "app.prev", old = dir / "app.old", tmp = dir / "app.rollback";
    auto write = [](const fs::path& path, const string& data) {
        ofstream out(path, ios::binary);
        out << data;
        out.close();
        if (!out) throw runtime_error("cannot write rollback fixture");
    };
    auto read = [](const fs::path& path) {
        ifstream in(path, ios::binary);
        return string(istreambuf_iterator<char>(in), istreambuf_iterator<char>());
    };
    // Actual files plus injected errors: the same sequence is tested on every
    // host, including a retry after recovery also fails.
    for (int failure : {0, 1, 2, 3}) {
        write(binary, "current"); write(prev, "previous"); write(tmp, "previous"); write(old, "stale");
        vector<pair<fs::path, fs::path>> calls;
        bool oldRemoved = false;
        string reason;
        bool ok = replaceRunningBinary(tmp, binary, reason,
            [&](const fs::path& from, const fs::path& to, error_code& ec) {
                calls.emplace_back(from, to);
                size_t n = calls.size();
                if (n == 1) oldRemoved = !fs::exists(old);
                if ((failure == 1 && n == 1) || (failure >= 2 && n == 2))
                    ec = make_error_code(errc::permission_denied);
                else if (failure == 3 && n == 3)
                    ec = make_error_code(errc::device_or_resource_busy);
                else fs::rename(from, to, ec);
            });
        vector<pair<fs::path, fs::path>> wanted{{binary, old}};
        if (failure != 1) wanted.emplace_back(tmp, binary);
        if (failure >= 2) wanted.emplace_back(old, binary);
        string label = "replace running binary case " + to_string(failure);
        expect(label + " remove and rename order", oldRemoved && calls == wanted);
        expect(label + " result", ok == (failure == 0));
        expect(label + " files", failure == 0
            ? read(binary) == "previous" && !fs::exists(old) && !fs::exists(tmp) && read(prev) == "previous"
            : failure == 3
            ? !fs::exists(binary) && read(old) == "current" && read(tmp) == "previous" && read(prev) == "previous"
            : read(binary) == "current" && !fs::exists(old) && read(tmp) == "previous" && read(prev) == "previous");
        expect(label + " reason", failure == 0 ? reason.empty()
            : reason.find(make_error_code(errc::permission_denied).message()) != string::npos &&
              (failure < 2 || reason.find(tmp.string()) != string::npos) &&
              (failure != 3 || (reason.find(old.string()) != string::npos &&
                reason.find("also failed") != string::npos &&
                reason.find(make_error_code(errc::device_or_resource_busy).message()) != string::npos)));
        if (failure == 3) {
            calls.clear();
            ok = replaceRunningBinary(tmp, binary, reason,
                [&](const fs::path& from, const fs::path& to, error_code& ec) {
                    calls.emplace_back(from, to);
                    fs::rename(from, to, ec);
                });
            expect("replace running binary retry after both renames failed", ok && reason.empty() &&
                calls == vector<pair<fs::path, fs::path>>{{tmp, binary}} &&
                read(binary) == "previous" && !fs::exists(old) && !fs::exists(tmp) && read(prev) == "previous");
        }
    }
    for (bool haveOld : {false, true}) for (bool fail : {false, true}) {
        fs::remove(binary); fs::remove(old);
        write(prev, "previous"); write(tmp, "previous");
        if (haveOld) write(old, "saved current");
        vector<pair<fs::path, fs::path>> calls;
        string reason;
        bool ok = replaceRunningBinary(tmp, binary, reason,
            [&](const fs::path& from, const fs::path& to, error_code& ec) {
                calls.emplace_back(from, to);
                if (fail) ec = make_error_code(errc::permission_denied);
                else fs::rename(from, to, ec);
            });
        string label = "replace missing binary " + string(haveOld ? "with old " : "without old ") +
            (fail ? "failure" : "success");
        expect(label + " order", calls == vector<pair<fs::path, fs::path>>{{tmp, binary}});
        expect(label + " files", ok == !fail && fs::exists(binary) == !fail && fs::exists(tmp) == fail &&
            read(fail ? tmp : binary) == "previous" && fs::exists(old) == (fail && haveOld) && read(prev) == "previous");
        expect(label + " reason", !fail ? reason.empty() :
            reason.find(make_error_code(errc::permission_denied).message()) != string::npos &&
            reason.find(tmp.string()) != string::npos && reason.find(old.string()) == string::npos);
    }
    int skipped = 0;
    auto skip = [&](int count, const string& why) {
        skipped += count;
        cout << "SKIP " << count << " rollback " << why << endl;
    };
    fs::remove(tmp);
    write(binary, "current"); write(prev, "previous");
    fs::last_write_time(prev, fs::file_time_type::clock::now() - chrono::hours(1));
    const auto time = fs::last_write_time(prev);
    string restoreReason;
    expect("rollback restores copy and keeps backup", restorePreviousBinary(binary, restoreReason) &&
        restoreReason.empty() && read(binary) == "previous" && read(prev) == "previous" && !fs::exists(tmp));
    expect("rollback keeps last write time", fs::last_write_time(binary) == time && fs::last_write_time(prev) == time);
    // A directory at the binary's path: an error on every system, and nothing is touched.
    const bool hadOld = fs::exists(old);
    const string oldContents = hadOld ? read(old) : "";
    fs::remove(old);
    const auto prevMode = fs::status(prev).permissions();
    auto untouched = [&] {
        return !fs::exists(old) && read(tmp) == "untouched temp" && read(prev) == "previous" &&
            fs::last_write_time(prev) == time && fs::status(prev).permissions() == prevMode;
    };
    for (bool occupied : {false, true}) {
        fs::remove(binary);
        fs::create_directory(binary);
        if (occupied) write(binary / "kept", "occupied");
        write(tmp, "untouched temp");
        bool ok = restorePreviousBinary(binary, restoreReason);
        expect(string("rollback refuses ") + (occupied ? "an occupied" : "an empty") + " directory without changes",
            !ok && restoreReason.find("leads to a directory") != string::npos && fs::is_directory(binary) &&
            (occupied ? read(binary / "kept") == "occupied" : fs::is_empty(binary)) && untouched());
        fs::remove_all(binary);
    }
    fs::path target = dir / "directory-target";
    fs::create_directory(target);
    write(target / "kept", "occupied");
    error_code linkError;
    fs::create_directory_symlink(target.filename(), binary, linkError);
    if (!linkError) {
        write(tmp, "untouched temp");
        bool ok = restorePreviousBinary(binary, restoreReason);
        expect("rollback refuses a directory link without changes", !ok &&
            restoreReason.find("leads to a directory") != string::npos && fs::is_symlink(binary) &&
            fs::read_symlink(binary) == target.filename() && fs::is_directory(target) &&
            read(target / "kept") == "occupied" && untouched());
        fs::remove(binary);
    } else skip(1, "directory link (no symlinks)");
    fs::remove_all(target);
    fs::remove(tmp);
    write(binary, "previous");
    fs::permissions(binary, prevMode);
    fs::last_write_time(binary, time);
    if (hadOld) write(old, oldContents);
#ifndef _WIN32
    // Compare the complete file/link state with automatic rollback's copy_file.
    fs::path comparison = dir / "comparison";
    auto snapshot = [&] {
        map<string, string> state;
        for (const auto& entry : fs::recursive_directory_iterator(comparison)) {
            string name = entry.path().lexically_relative(comparison).string();
            state[name] = entry.is_symlink() ? "link:" + fs::read_symlink(entry.path()).string() :
                entry.is_directory() ? "directory" : "file:" + read(entry.path());
        }
        return state;
    };
    auto fixture = [&](const string& kind) {
        fs::remove_all(comparison);
        fs::create_directories(comparison / "links");
        fs::create_directory(comparison / "targets");
        fs::path app = comparison / "links" / "app", target = comparison / "targets" / "app";
        write(app.string() + ".prev", "previous");
        if (kind == "plain") write(app, "current");
        else if (kind == "live" || kind == "relative" || kind == "absolute") {
            fs::create_symlink(kind == "absolute" ? fs::absolute(target) : fs::path("../targets/app"), app);
            if (kind == "live") write(target, "current");
        } else if (kind == "chain") {
            fs::create_symlink("../targets/middle", app);
            fs::create_symlink("app", comparison / "targets" / "middle");
        } else if (kind == "loop") {
            fs::create_symlink("../targets/middle", app);
            fs::create_symlink("../links/app", comparison / "targets" / "middle");
        } else if (kind == "missing directory") {
            fs::create_symlink("../missing/app", app);
        } else if (kind == "directory" || kind == "directory with slash") {
            fs::create_symlink(kind == "directory" ? "../targets" : "../targets/", app);
            write(comparison / "targets" / ".rollback", "somebody's file");
            write(comparison / "targets.rollback", "somebody's file");
        }
        return app;
    };
    for (const string kind : {"plain", "missing", "live", "relative", "absolute", "chain"}) {
        fs::path app = fixture(kind);
        string reason;
        bool ok = restorePreviousBinary(app, reason);
        auto restored = snapshot();
        fixture(kind);
        error_code ec;
        fs::copy_file(app.string() + ".prev", app, fs::copy_options::overwrite_existing, ec);
        expect("rollback matches automatic rollback " + kind,
            ok && reason.empty() && !ec && read(app) == "previous" && restored == snapshot());
    }
    for (const string kind : {"loop", "missing directory"}) {
        fs::path app = fixture(kind);
        write(app.string() + ".rollback", "untouched temp");
        auto before = snapshot();
        string reason;
        bool ok = restorePreviousBinary(app, reason);
        expect("rollback rejects " + kind + " without changes", !ok && before == snapshot() &&
            reason.find(kind == "loop" ? "too many symbolic links" : "missing") != string::npos &&
            (kind == "loop" || reason.find((comparison / "links" / "../missing").string()) != string::npos));
    }
    // A path that leads to a directory: an error for both rollbacks, and
    // nothing in or beside that directory is touched.
    for (const string kind : {"directory", "directory with slash"}) {
        fs::path app = fixture(kind);
        auto before = snapshot();
        string reason;
        bool ok = restorePreviousBinary(app, reason);
        bool untouched = before == snapshot();
        error_code ec;
        fs::copy_file(app.string() + ".prev", app, fs::copy_options::overwrite_existing, ec);
        expect("rollback rejects a " + kind, !ok && untouched && ec && before == snapshot() &&
            reason.find("leads to a directory") != string::npos);
    }
    const auto mode = fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec;
    auto reset = [&] {
        fs::remove(binary); fs::remove(prev); fs::remove(tmp);
        write(binary, "current"); write(prev, "previous");
        fs::permissions(prev, mode);
    };
    string reason;
    reset(); fs::remove(prev);
    expect("rollback missing prev preserves binary", !restorePreviousBinary(binary, reason) &&
        read(binary) == "current" && !fs::exists(tmp) && reason.find("copy") != string::npos &&
        reason.find(make_error_code(errc::no_such_file_or_directory).message()) != string::npos);
    reset();
    if (geteuid() != 0) {
        fs::permissions(dir, fs::perms::owner_read | fs::perms::owner_exec);
        bool ok = restorePreviousBinary(binary, reason);
        fs::permissions(dir, fs::perms::owner_all);
        expect("rollback unwritable directory preserves binary", !ok && read(binary) == "current" &&
            read(prev) == "previous" && !fs::exists(tmp) &&
            reason.find(make_error_code(errc::permission_denied).message()) != string::npos);
    } else skip(1, "directory permissions (root bypasses them)");
    reset(); fs::remove(binary);
    expect("rollback brings a missing binary back", restorePreviousBinary(binary, reason) &&
        read(binary) == "previous" && read(prev) == "previous" && !fs::exists(tmp));
    reset(); write(tmp, "leftover");
    expect("rollback replaces leftover temp", restorePreviousBinary(binary, reason) &&
        read(binary) == "previous" && read(prev) == "previous" && !fs::exists(tmp));
    reset();
    fs::path link = dir / "link";
    fs::create_symlink(binary.filename(), link);
    write(dir / "link.prev", "link previous");
    fs::permissions(dir / "link.prev", mode);
    expect("rollback follows symlink without replacing link", restorePreviousBinary(link, reason) &&
        fs::is_symlink(link) && fs::read_symlink(link) == binary.filename() &&
        read(binary) == "link previous" && read(dir / "link.prev") == "link previous" &&
        fs::status(binary).permissions() == mode && !fs::exists(tmp) && !fs::exists(dir / "link.rollback"));
    reset(); fs::create_symlink(binary.filename(), tmp);
    expect("rollback removes stale temp symlink safely", restorePreviousBinary(binary, reason) &&
        read(binary) == "previous" && read(prev) == "previous" && !fs::exists(tmp));
    reset();
    {
        struct SyncOverride {
            decltype(fileutil::detail::directorySyncForTest) before = fileutil::detail::directorySyncForTest;
            ~SyncOverride() { fileutil::detail::directorySyncForTest = std::move(before); }
        } sync;
        fileutil::detail::directorySyncForTest = [](const fs::path&) { errno = EIO; return false; };
        expect("rollback directory flush failure is success after rename", restorePreviousBinary(binary, reason) &&
            reason.empty() && read(binary) == "previous" && !fs::exists(tmp));
    }

    struct Child {
        pid_t pid = -1;
        bool running() {
            if (pid <= 0) return false;
            int status;
            pid_t result = waitpid(pid, &status, WNOHANG);
            if (result == 0) return true;
            if (result == pid) pid = -1;
            return false;
        }
        void stop() {
            if (pid <= 0) return;
            kill(pid, SIGKILL);
            while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
            pid = -1;
        }
        ~Child() { stop(); }
    } child;
    // A shell that waits for a line on a pipe we hold: unlike sleep, which can
    // be one of many programs in a file that is told apart by its name, it runs
    // under any name and starts no process of its own. The renamed copy must
    // really exec and stay alive.
    struct Hold {
        int fds[2] = {-1, -1};
        ~Hold() { for (int fd : fds) if (fd >= 0) close(fd); }
    } hold;
    if (pipe(hold.fds) != 0 || fcntl(hold.fds[0], F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(hold.fds[1], F_SETFD, FD_CLOEXEC) < 0) throw runtime_error("rollback hold pipe failed");
    bool found = false;
    for (const char* candidate : {"/bin/bash", "/usr/bin/bash", "/usr/local/bin/bash", "/bin/dash", "/bin/sh"}) {
        error_code ec;
        fs::path source = fs::canonical(candidate, ec);
        if (ec || source.filename() == "busybox" || source.filename() == "toybox") continue;
        ifstream in(source, ios::binary);
        unsigned char magic[4] = {};
        in.read(reinterpret_cast<char*>(magic), sizeof(magic));
        bool native = (magic[0] == 0x7f && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F') ||
            (magic[0] == 0xcf && magic[1] == 0xfa && magic[2] == 0xed && magic[3] == 0xfe) ||
            (magic[0] == 0xca && magic[1] == 0xfe && magic[2] == 0xba && magic[3] == 0xbe);
        if (!native) continue;
        reset(); fs::remove(binary);
        fs::copy_file(source, binary, ec);
        if (ec) continue;
#ifdef __APPLE__
        // A copied system binary is ended at its start until it is signed
        // again (ad hoc). When that does not work the rows are skipped.
        fs::permissions(binary, fs::perms::owner_write, fs::perm_options::add, ec);
        string signing;
        if (ec || !sysutil::runCapture("/usr/bin/codesign -f -s - " + sysutil::quoteArg(binary.string()), signing))
            continue;
#endif
        int ready[2];
        if (pipe(ready) != 0) throw runtime_error("rollback probe pipe failed");
        if (fcntl(ready[1], F_SETFD, FD_CLOEXEC) < 0) {
            close(ready[0]); close(ready[1]);
            throw runtime_error("rollback probe close-on-exec failed");
        }
        child.pid = fork();
        if (child.pid == 0) {
            close(ready[0]);
            // Quiet: a copy that does not run is a SKIP below, not an error line.
            int null = open("/dev/null", O_WRONLY);
            if (null >= 0) { dup2(null, STDOUT_FILENO); dup2(null, STDERR_FILENO); }
            dup2(hold.fds[0], STDIN_FILENO);
            execl(binary.c_str(), binary.c_str(), "-c", "read line", (char*)nullptr);
            char failed = 1;
            if (::write(ready[1], &failed, 1) < 0) {}
            _exit(127);
        }
        close(ready[1]);
        char failed;
        ssize_t n;
        do { n = ::read(ready[0], &failed, 1); } while (n < 0 && errno == EINTR);
        close(ready[0]);
        if (child.pid < 0) throw runtime_error("rollback probe fork failed");
        this_thread::sleep_for(chrono::milliseconds(150));
        if (n == 0 && child.running()) { found = true; break; }
        child.stop();
    }
    if (!found) skip(6, "running executable (no shell found whose copy runs under another name)");
    else {
        expect("rollback replaces running executable", restorePreviousBinary(binary, reason) && reason.empty());
        this_thread::sleep_for(chrono::milliseconds(150));
        expect("rollback original process keeps running", child.running());
        expect("rollback binary has prev content", read(binary) == "previous");
        expect("rollback binary has prev mode", fs::status(binary).permissions() == mode);
        expect("rollback keeps prev", read(prev) == "previous" && fs::status(prev).permissions() == mode);
        expect("rollback leaves no temp", !fs::exists(tmp));
    }
#else
    skip(23, "POSIX replacement cases (POSIX only)");
#endif
    return skipped;
}

static int stepSelftest(const fs::path& root, const function<void(const string&, bool)>& expect) {
    using sysutil::StepResult;
    int skipped = 0;
    fs::path dir = root / "step";
    fs::create_directory(dir);
    auto write = [](const fs::path& path, const string& text) {
        ofstream out(path, ios::binary);
        out << text;
        out.close();
        if (!out) throw runtime_error("cannot write step fixture");
    };
    auto quoted = [](const fs::path& path) {
        auto utf8 = path.u8string();
        return sysutil::quoteArg(string(utf8.begin(), utf8.end()));
    };
    vector<string> lines;
    auto onLine = [&](const string& line) { lines.push_back(line); };
    auto deadline = chrono::steady_clock::now() + chrono::seconds(20);
    auto timeout = [&]() { return chrono::steady_clock::now() >= deadline; };
#ifdef _WIN32
    vector<string> pieces = {string(5000, 'x')};
    string command = "echo step-out&echo step-err>&2&echo " + string(5000, 'x') +
                     "&echo.&<nul set /p \"=last\"&exit /b 37";
#else
    vector<string> pieces = {string(4095, 'x'), string(905, 'x')};
    string command = "printf 'step-out\\n'; printf 'step-err\\n' >&2; printf '" + string(5000, 'x') +
                     "\\n\\nlast'; exit 37";
#endif
    auto result = sysutil::runStep(command, timeout, onLine);
    expect("runStep exit code and stdout/stderr lines", result.end == StepResult::Exited && result.code == 37 &&
           lines.size() == pieces.size() + 3 && lines[0] == "step-out" && lines[1] == "step-err");
    expect("runStep 5000 byte line pieces", lines.size() == pieces.size() + 3 &&
           equal(pieces.begin(), pieces.end(), lines.begin() + 2));
    expect("runStep last line without newline and no empty lines", lines.size() == pieces.size() + 3 && lines.back() == "last");
#ifdef _WIN32
    fs::path output = dir / "output.txt";
    write(output, string(70000, 'x'));
    lines.clear();
    result = sysutil::runStep("type " + quoted(output), timeout, onLine);
    expect("runStep 70000 byte line without newline", result.end == StepResult::Exited && result.code == 0 &&
           lines == vector<string>{string(65536, 'x'), string(4464, 'x')});
    string sjis = "\x83\x65\x83\x58\x83\x67", utf8 = "\xe3\x83\x86\xe3\x82\xb9\xe3\x83\x88";
    if (IsValidCodePage(932)) {
        expect("consoleToUtf8 CP932 Japanese", sysutil::consoleToUtf8(sjis, 932) == utf8);
        expect("consoleToUtf8 ASCII unchanged", sysutil::consoleToUtf8("ascii", 932) == "ascii");
        expect("consoleToUtf8 UTF-8 unchanged", sysutil::consoleToUtf8(utf8, 932) == utf8);
        expect("consoleToUtf8 mixed ASCII and CP932", sysutil::consoleToUtf8("test " + sjis, 932) == "test " + utf8);
        expect("consoleToUtf8 invalid bytes unchanged", sysutil::consoleToUtf8(sjis + "\x81", 932) == sjis + "\x81");
        expect("consoleToUtf8 invalid code page unchanged", sysutil::consoleToUtf8(sjis, 99999) == sjis);
    } else {
        cout << "SKIP 6 consoleToUtf8 (CP932 table is unavailable)" << endl;
        skipped += 6;
    }
    if (IsValidCodePage(932) && sysutil::consoleCodePage() == 932) {
        string long932 = "x", longUtf8 = "x";
        for (int i = 0; i < 2501; ++i) { long932 += "\x83\x65"; longUtf8 += "\xe3\x83\x86"; }
        write(output, sjis + "\r\n" + utf8 + "\r\n" + long932 + "\r\n");
        lines.clear();
        result = sysutil::runStep("type " + quoted(output), timeout, onLine);
        expect("runStep CP932 and UTF-8 lines", result.end == StepResult::Exited && result.code == 0 &&
               lines.size() == 3 && lines[0] == utf8 && lines[1] == utf8);
        expect("runStep long CP932 line stays whole", lines.size() == 3 && lines[2] == longUtf8);
    } else {
        cout << "SKIP 2 runStep CP932 lines (requires CP932 table and OEM code page 932)" << endl;
        skipped += 2;
    }
#else
    cout << "SKIP 10 consoleToUtf8 and runStep Windows line cases (Windows only)" << endl;
    skipped += 10;
#endif
    fs::path stoppedMarker = dir / "already-stopped-marker";
    lines.clear();
    result = sysutil::runStep("echo marker > " + quoted(stoppedMarker), []() { return true; }, onLine);
    expect("runStep already stopped starts nothing", result.end == StepResult::Stopped && !result.left &&
           !fs::exists(stoppedMarker) && lines.empty());
#ifdef _WIN32
    if (!sysutil::haveTool("powershell.exe")) {
        cout << "SKIP 10 runStep children (PowerShell is not installed), SIGTERM, own groups, stdin, NUL and closed pipe (POSIX only)" << endl;
        return skipped + 10;
    }
#endif
    struct Child {
        fs::path ready, go, marker;
        string launch;
    };
    auto makeChild = [&](const char* name, const string& prefix = "") {
        fs::path path = dir / name;
        fs::create_directory(path);
        Child child{path / "ready", path / "go", path / "marker", ""};
#ifdef _WIN32
        fs::path script = path / fs::path(u8"step child \u00e9.cmd");
        write(script, prefix + "@echo off\r\nset \"step_dir=%~dp0\"\r\n"
                     "powershell.exe -NoLogo -NoProfile -NonInteractive -Command \""
                     "$go = $env:step_dir + 'go'; [IO.File]::WriteAllText($env:step_dir + 'ready', 'ready'); "
                     "for ($i = 0; $i -lt 1200 -and ![IO.File]::Exists($go); $i++) { Start-Sleep -Milliseconds 100 }; "
                     "if ([IO.File]::Exists($go)) { [IO.File]::WriteAllText($env:step_dir + 'marker', 'marker') }\"\r\n");
        child.launch = "cmd.exe /d /s /c \"" + quoted(script) + "\"";
#else
        fs::path script = path / "child.sh";
        write(script, prefix + "echo ready > " + quoted(child.ready) + "; n=0\n"
                     "while [ ! -f " + quoted(child.go) + " ] && [ \"$n\" -lt 120 ]; do sleep 1; n=$((n+1)); done\n"
                     "if [ -f " + quoted(child.go) + " ]; then echo marker > " + quoted(child.marker) + "; fi\n");
        child.launch = "sh " + quoted(script);
#endif
        return child;
    };
    auto waitFor = [](const fs::path& path, chrono::milliseconds limit) {
        auto until = chrono::steady_clock::now() + limit;
        while (!fs::exists(path)) {
            if (chrono::steady_clock::now() >= until) return false;
            this_thread::sleep_for(chrono::milliseconds(20));
        }
        return true;
    };
    auto stopCheck = [&](const string& name, const Child& child, const string& command) {
        auto requested = chrono::steady_clock::now();
        auto until = requested + chrono::seconds(60);
        bool ready = false, silent = name == "silent";
        lines.clear();
        auto stopped = sysutil::runStep(command, [&]() {
            ready = fs::exists(child.ready);
            if (!ready && chrono::steady_clock::now() < until) return false;
            requested = chrono::steady_clock::now();
            return true;
        }, onLine);
        bool bounded = stopped.end == StepResult::Stopped && !stopped.left &&
                       chrono::steady_clock::now() - requested < chrono::seconds(5);
        if (!ready) expect("runStep " + name + ": child not ready before the step ended (limit 60 s)", false);
        else if (silent) expect("runStep silent stop is bounded", bounded && lines.empty());
        write(child.go, "go");
        bool marker = waitFor(child.marker, chrono::milliseconds(2500));
        if (ready) {
            if (silent) expect("runStep stopped child cannot write marker", !marker);
            else expect("runStep " + name + " is ended", bounded && !marker);
        }
    };
    auto silent = makeChild("silent");
#ifdef _WIN32
    stopCheck("silent", silent, silent.launch);
#else
    stopCheck("silent", silent, silent.launch + " & exit 0");
#endif
    auto leftover = makeChild("leftover");
    deadline = chrono::steady_clock::now() + chrono::seconds(60);
    lines.clear();
#ifdef _WIN32
    result = sysutil::runStep("echo before&start \"\" /b " + leftover.launch + " <nul >nul 2>&1 & exit /b 0", timeout, onLine);
#else
    result = sysutil::runStep(leftover.launch + " </dev/null >/dev/null 2>&1 & exit 0", timeout, onLine);
#endif
    bool returnedBeforeChild = !fs::exists(leftover.marker);
    write(leftover.go, "go");
    bool marker = waitFor(leftover.marker, chrono::seconds(60));
    expect("runStep finished shell leaves redirected child alive", result.end == StepResult::Exited &&
           result.code == 0 && returnedBeforeChild && marker);
#ifdef _WIN32
    expect("runStep finished shell output before redirected child is complete", lines == vector<string>{"before"});
#endif
#ifndef _WIN32
    auto ignoring = makeChild("ignoring-term", "trap '' TERM; ");
    stopCheck("child ignoring SIGTERM", ignoring, ignoring.launch + " & exit 0");
    if (sysutil::haveTool("bash")) {
        for (bool ignoreTerm : {false, true}) {
            auto child = makeChild(ignoreTerm ? "own-group-ignoring-term" : "own-group", ignoreTerm ? "trap '' TERM; " : "");
            stopCheck(ignoreTerm ? "own group ignoring SIGTERM" : "own group", child,
                      "bash -c " + sysutil::quoteArg("set -m; " + child.launch + " & wait"));
        }
    } else {
        cout << "SKIP 2 runStep own groups (bash is not installed)" << endl;
        skipped += 2;
    }
    deadline = chrono::steady_clock::now() + chrono::seconds(20);
    lines.clear();
    result = sysutil::runStep("cat; printf 'stdin-ended\\n'", timeout, onLine);
    expect("runStep empty stdin", result.end == StepResult::Exited && result.code == 0 &&
           lines == vector<string>{"stdin-ended"});
    lines.clear();
    result = sysutil::runStep("printf 'before\\000discarded\\r\\n\\r\\nafter\\r'", timeout, onLine);
    expect("runStep NUL and trailing CR", result.end == StepResult::Exited &&
           lines == vector<string>{"before", "after"});
    fs::path ready = dir / "closed-pipe-ready";
    deadline = chrono::steady_clock::now() + chrono::seconds(20);
    result = sysutil::runStep("exec >/dev/null 2>&1; echo ready > " + quoted(ready) + "; exec sleep 8",
        [&]() { return fs::exists(ready) || timeout(); }, onLine);
    expect("runStep stop after pipe closes", result.end == StepResult::Stopped && !result.left &&
           fs::exists(ready) && !timeout());
    return skipped;
#else
    cout << "SKIP 6 runStep SIGTERM, own groups, stdin, NUL and closed pipe (POSIX only)" << endl;
    return skipped + 6;
#endif
}

int cmdDenySelftest(const vector<string>&) {
    int checks = 0, fails = 0, skipped = 0;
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
    expect("default note", refusalNote(defaults) == "commands refused here: none; config file: none");
    StartOptions appArgs;
    expect("app args parse", parseArgs({"--", "--deny-call"}, appArgs));
    check(appArgs, Json::array(), "app args");
    expect("app args preserved", appArgs.appArgs == vector<string>{"--deny-call"});
    expect("Windows reboot command", windowsRebootCommand("C:\\Windows\\System32") ==
           "\"C:\\Windows\\System32\\shutdown.exe\" /r /f /t 0");
    expect("reboot failure of a locked PC goes by the exit code", rebootFailure("cmd", 1271, "\x83\x52(1271)") ==
           "Windows refused the restart because the PC is locked");
    expect("other reboot failure says what the command said", rebootFailure("cmd", 5, "Access is denied.(5)") ==
           "'cmd' failed: Access is denied.(5)" && rebootFailure("cmd", 1, "") == "'cmd' failed");
    expect("Windows reboot command with space", windowsRebootCommand("C:\\Windows Dir\\System32") ==
           "\"C:\\Windows Dir\\System32\\shutdown.exe\" /r /f /t 0");

#ifdef _WIN32
    {
        DWORD before = 0, beforeFlags = 0, level = 0, flags = 0;
        expect("shutdown level is readable", GetProcessShutdownParameters(&before, &beforeFlags) != 0);
        for (DWORD wanted : {kShutdownToldLast, kShutdownToldFirst, kShutdownToldLast})
            expect("shutdown level can change while running " + to_string(wanted),
                askToBeToldOfShutdown(wanted) && GetProcessShutdownParameters(&level, &flags) &&
                level == wanted && flags == SHUTDOWN_NORETRY);
        // Other applications are at 0x280.
        expect("shutdown levels lie on both sides of the default",
            kShutdownToldLast >= 0x100 && kShutdownToldLast < 0x280 && kShutdownToldFirst > 0x280 && kShutdownToldFirst <= 0x3FF);
        SetProcessShutdownParameters(before, beforeFlags);
    }
#else
    skipped += 5;
    cout << "SKIP 5 shutdown order (Windows only)" << endl;
#endif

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
        skipped += rollbackSelftest(temp.path, expect);
        skipped += updateFirstRunSelftest(temp.path, expect);
        skipped += updateMarkerSelftest(temp.path, expect);
        fs::path config = temp.path / "anchorbolt.json";
        auto write = [&](const fs::path& path, const string& content) {
            ofstream out(path, ios::binary);
            out << content;
            if (!out) throw runtime_error("cannot write fixture");
        };
#ifdef _WIN32
        {
            struct Restore {
                fs::path cwd = fs::current_path();
                optional<string> reboot;
                Restore() {
                    if (const char* c = getenv("ANCHORBOLT_REBOOT_CMD")) reboot = c;
                }
                ~Restore() {
                    error_code ec;
                    fs::current_path(cwd, ec);
                    _putenv_s("ANCHORBOLT_REBOOT_CMD", reboot ? reboot->c_str() : "");
                }
            } restore;
            if (_putenv_s("ANCHORBOLT_REBOOT_CMD", "")) throw runtime_error("cannot clear reboot override");
            string error, command = rebootCommand(&error);
            size_t end = command.find('"', 1);
            fs::path exe = command.starts_with('"') && end != string::npos
                ? fs::u8path(command.substr(1, end - 1)) : fs::path();
            bool valid = error.empty() && exe.is_absolute() && fs::is_regular_file(exe) &&
                         exe.filename() == "shutdown.exe" && command.substr(end + 1) == " /r /f /t 0";
            expect("Windows default reboot names an existing absolute file", valid);
            if (!valid) throw runtime_error("invalid default reboot command");
            // Only the quoted executable is reused; no reboot arguments can
            // reach runLimited. The cwd decoy is cmd.exe, also with help only.
            string help = command.substr(0, end + 1) + " /?", baseline, decoy, actual;
            int baselineStatus = sysutil::runLimited(help, 20, baseline);
            fs::path cwd = temp.path / "shutdown shadow";
            fs::create_directory(cwd);
            fs::copy_file(exe.parent_path() / "cmd.exe", cwd / "shutdown.exe");
            fs::current_path(cwd);
            int decoyStatus = sysutil::runLimited(".\\shutdown.exe /?", 20, decoy);
            // Whatever its exit status is, the help lists /r; a "not found" text does not.
            expect("Windows shutdown decoy differs from system help", baselineStatus != 124 && baselineStatus != -1 &&
                   baseline.find("/r") != string::npos && (decoyStatus != baselineStatus || decoy != baseline));
            int status = sysutil::runLimited(help, 20, actual);
            expect("Windows quoted shutdown bypasses current directory", status == baselineStatus && actual == baseline);
        }
#else
        skipped += 3;
        cout << "SKIP 3 Windows absolute reboot command and current-directory shadowing" << endl;
#endif
        skipped += stepSelftest(temp.path, expect);
        struct LimitedRow {
            string name, command;
            int status, limit;
        };
#ifdef _WIN32
        vector<LimitedRow> limitedRows = {
            {"stdout and stderr", "echo limited-out & echo limited-err 1>&2 & exit /b 0", 0, 20},
            {"exit status", "exit /b 37", 37, 20},
            {"large output", "for /l %i in (1,1,10000) do @echo 01234567890123456789", 0, 20},
            {"empty stdin", "set /p limited_input= & echo stdin-ended & exit /b 0", 0, 20},
            {"timeout", "powershell.exe -NoLogo -NoProfile -NonInteractive -Command \"Start-Sleep -Seconds 30\"", 124, 1}
        };
        bool haveTimeout = true;
#else
        vector<LimitedRow> limitedRows = {
            {"stdout and stderr", "printf 'limited-out\\n'; printf 'limited-err\\n' >&2", 0, 20},
            {"exit status", "exit 37", 37, 20},
            {"large output", "i=0; while [ $i -lt 10000 ]; do printf '01234567890123456789\\n'; i=$((i+1)); done", 0, 20},
            {"empty stdin", "cat; printf 'stdin-ended\\n'", 0, 20},
            {"timeout", "sleep 30", 124, 1}
        };
        bool haveTimeout = sysutil::haveTool("timeout");
#endif
        for (const auto& row : limitedRows) {
            if (row.status == 124 && !haveTimeout) {
                ++skipped;
                cout << "SKIP 1 runLimited timeout (timeout is not installed; POSIX fallback has no limit)" << endl;
                continue;
            }
            string out;
            auto began = chrono::steady_clock::now();
            int status = sysutil::runLimited(row.command, row.limit, out);
            auto elapsed = chrono::steady_clock::now() - began;
            bool ok = status == row.status && elapsed < chrono::seconds(row.limit == 1 ? 10 : 25);
            if (row.name == "stdout and stderr")
                ok = ok && out.find("limited-out") != string::npos && out.find("limited-err") != string::npos;
            if (row.name == "empty stdin") ok = ok && out.find("stdin-ended") != string::npos;
            if (row.name == "large output") {
#ifdef _WIN32
                ok = ok && out.size() == 64 * 1024;
#else
                ok = ok && out.size() == 210000;
#endif
            }
            expect("runLimited " + row.name, ok);
        }
#ifdef _WIN32
        // A .cmd path with spaces and Unicode also exercises UTF-8 command
        // conversion. Both children inherit the shell's output pipe.
        fs::path child = temp.path / fs::u8path("limited child \xc3\xa9.cmd");
        fs::path marker = temp.path / "limited-marker";
        fs::path ready = temp.path / "limited-ready";
        write(child, "@echo off\r\necho ready>\"%~dp0limited-ready\"\r\n"
                     "powershell.exe -NoLogo -NoProfile -NonInteractive -Command \"Start-Sleep -Seconds 12\"\r\n"
                     "echo marker>\"%~dp0limited-marker\"\r\n");
        auto childUtf8 = child.u8string();
        string launch = "start \"\" /b cmd.exe /d /s /c \"\"" + string(childUtf8.begin(), childUtf8.end()) + "\"\"";
        string out;
        auto began = chrono::steady_clock::now();
        int status = sysutil::runLimited(launch + " & " + limitedRows.back().command, 8, out);
        expect("runLimited child timeout", status == 124 && chrono::steady_clock::now() - began < chrono::seconds(20));
        this_thread::sleep_for(chrono::seconds(8));
        expect("runLimited timed out child cannot write marker", fs::exists(ready) && !fs::exists(marker));
        fs::remove(ready);
        // Stay open well beyond the generous return-time bound below.
        write(child, "@echo off\r\n"
                     "powershell.exe -NoLogo -NoProfile -NonInteractive -Command \"Start-Sleep -Seconds 12\"\r\n"
                     "echo marker>\"%~dp0limited-marker\"\r\n");
        began = chrono::steady_clock::now();
        // Exit 124 deliberately: an ordinary exit with that code must not
        // be mistaken for expiry when deciding whether to kill the job.
        status = sysutil::runLimited(launch + " & exit /b 124", 20, out);
        expect("runLimited returned shell does not wait for child pipe", status == 124 &&
               chrono::steady_clock::now() - began < chrono::seconds(10));
        auto markerDeadline = chrono::steady_clock::now() + chrono::seconds(15);
        while (!fs::exists(marker) && chrono::steady_clock::now() < markerDeadline)
            this_thread::sleep_for(chrono::milliseconds(50));
        expect("runLimited returned shell leaves child alive", fs::exists(marker));
#endif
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
                note = "commands refused here: " + (note.empty() ? string("none") : note) +
                    "; config file: " + (fromConfig ? fs::absolute(config).string() : "none");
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
               "commands refused here: call (--deny-call), restart (config \"denyRestart\": true), update (--deny-update); config file: " +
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
        StartOptions both;
        parseArgs({"--deny-call", "--no-screenshots"}, both);
        for (const auto* opt : {&call, &images, &both}) {
            AutostartMissing entry{temp.path / "entry", config, missingRefusalOptions(*opt, Json::object())};
            bool single = opt != &both;
            expect("missing options information", autostartInformation(entry) ==
                "the autostart entry " + entry.file.string() + " does not carry " + optionFlags(entry.options) +
                ": started from it, this app would run without " + (single ? "it" : "them") +
                "; to keep " + (single ? "it" : "them") + ", write " + optionKeys(entry.options) + " in " + config.string());
        }
        for (const Json& broken : {Json(), Json::array(), Json{{"denyCall", true}, {"noScreenshots", "yes"}}})
            expect("broken entry covers nothing", items(missingRefusalOptions(call, broken)) ==
                   Json::array({Json::array({"--deny-call", "denyCall"})}));
        StartOptions elsewhere;
        expect("elsewhere config", load({{"denyCall", true}}, elsewhere) && parseArgs({}, elsewhere));
        expect("elsewhere is not entry config", !missingRefusalOptions(elsewhere, Json::object()).empty());
        constexpr int entryChecks = 197;
#ifdef __linux__
        int entryBefore = checks;
        struct ConfigHome {
            optional<string> previous;
            ConfigHome(const fs::path& path) {
                if (const char* value = getenv("XDG_CONFIG_HOME")) previous = value;
                setenv("XDG_CONFIG_HOME", path.c_str(), 1);
            }
            ~ConfigHome() {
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
            expect("entry config " + entry.file.filename().string(), findConfig(entry.app).file == appDir / "anchorbolt.json");
        fs::path project = temp.path / "project";
        fs::create_directories(project / "bin");
        write(project / "bin/project", "fixture");
        write(desktops / "anchorbolt-project.desktop", autostartContent(project, fs::read_symlink("/proc/self/exe"), false));
        StartOptions projectCall;
        parseArgs({"--deny-call"}, projectCall);
        projectCall.runPath = (project / "bin/project").string();
        auto projectMissing = autostartMissingOptions(projectCall);
        expect("project directory resolves bin/name", projectMissing.size() == 1 && projectMissing.front().config == project / "anchorbolt.json");
        fs::path named = temp.path / "named";
        fs::create_directories(named / "bin");
        write(named / "bin/player", "fixture");
        expect("entry of a folder without an app", !autostartEntryCoversApp(named.string(), (named / "bin/player").string()));
        write(named / "anchorbolt.json", R"({"app":"bin/player"})");
        expect("entry of a folder whose config names the app", autostartEntryCoversApp(named.string(), (named / "bin/player").string()));
        call.runPath = binary.string();
        expect("missing entry config", autostartMissingOptions(call).size() == 3);
        fs::path entryConfig = appDir / "anchorbolt.json";
        vector<pair<string, string>> invalidConfigs = {
            {"{broken", "parse error"}, {"[]", "config must be an object (got array)"},
            {string("{}") + '\0' + "{broken", "parse error"}
        };
        for (const auto& option : refusalOptions)
            invalidConfigs.push_back({Json{{option.key, "yes"}}.dump(),
                string("\"") + option.key + "\" must be true or false (got a string)"});
        for (const auto& [content, shortReason] : invalidConfigs) {
            write(entryConfig, content);
            auto missing = autostartMissingOptions(call);
            expect("invalid entry count", missing.size() == 3);
            if (missing.empty()) continue;
            const auto& entry = missing.front();
            string detail = entryConfig.string() + " is not valid (" + shortReason + ")";
            expect("invalid entry information", autostartInformation(entry) ==
                   "the autostart entry " + entry.file.string() + " could not start this app now: " + detail);
            check(call, Json::array({"call"}), "invalid entry does not change refusals or caps");
            expect("invalid entry without settings", autostartMissingOptions({}, call.runPath, entries).empty());
        }
        write(entryConfig, "{\"denyCall\":true}");
        expect("entry config reread", autostartMissingOptions(call).empty());
        fs::path desktop = desktops / "anchorbolt-desktop.desktop";
        write(desktop, autostartContent(binary, "/another/anchorbolt", false));
        auto changed = autostartMissingOptions(call);
        expect("entry program is not compared", changed.empty());
        fs::path unit = units / "anchorbolt-unit.service", drop = unit.string() + ".d";
        fs::create_directory(drop);
        write(drop / "override.conf", "[Service]\n");
        changed = autostartMissingOptions(call);
        expect("changed entry information", changed.size() == 1 && autostartInformation(changed.front()) ==
            "the autostart entry " + unit.string() + " was changed by hand (it has drop-in files); what it carries over is not known here");
        expect("changed entry without settings", autostartMissingOptions({}, call.runPath, autostartEntries()).empty());
        check(call, Json::array({"call"}), "changed entry does not change refusals or caps");
        write(entryConfig, "{}");
        expect("each entry has information", autostartMissingOptions(call).size() == 3);
        check(call, Json::array({"call"}), "missing settings do not change refusals or caps");
        images.runPath = binary.string();
        check(images, Json::array(), "images do not change command refusals or caps");
        expect("no entry has no information", autostartMissingOptions(refusalSettings(call), call.runPath, {}).empty());
        fs::path pairDir = temp.path / "pair", pairBinary = pairDir / "app";
        fs::create_directory(pairDir);
        write(pairBinary, "fixture");
        const string trigger = autostartTriggerContent(pairBinary);
        size_t unitAt = trigger.find("restart ") + 8;
        const string base = trigger.substr(unitAt, trigger.find(".service", unitAt) - unitAt);
        const fs::path pairUnit = units / (base + ".service"), pairDesktop = desktops / (base + ".desktop");
        const size_t beforePair = autostartEntries().size();
        write(pairUnit, autostartContent(pairBinary, "/fixture/anchorbolt", true));
        write(pairDesktop, trigger);
        expect("pair is one entry", autostartEntries().size() == beforePair + 1);
        auto pairMissing = autostartMissingOptions(refusalSettings(call), pairBinary.string(), autostartEntries());
        expect("pair has one information", pairMissing.size() == 1 && pairMissing.front().file == pairUnit);
        ostringstream where;
        autostartListForWhere(where);
        expect("pair lists both paths", where.str().find(pairUnit.string()) != string::npos && where.str().find(pairDesktop.string()) != string::npos);
        write(pairUnit, "X-AnchorBolt-App=/another/app\n");
        expect("different app marker is ours", autostartRegistration(pairBinary.string()) == AutostartState::registered);
        write(pairUnit, "X-AnchorBolt-App=\n");
        expect("empty app marker is ours", autostartRegistration(pairBinary.string()) == AutostartState::registered);
        fs::remove(pairUnit);
        expect("lone trigger is no entry", autostartEntries().size() == beforePair);
        expect("lone trigger has no information", autostartMissingOptions(refusalSettings(call), pairBinary.string(), autostartEntries()).empty());
        write(pairUnit, autostartContent(pairBinary, "/fixture/anchorbolt", true));
        write(pairDesktop, autostartContent(pairBinary, "/fixture/anchorbolt", false));
        expect("unit and direct entry stay two", autostartEntries().size() == beforePair + 2);
        expect("unit and direct entry have two informations", autostartMissingOptions(refusalSettings(call), pairBinary.string(), autostartEntries()).size() == 2);
        write(pairUnit, autostartContent(pairBinary, "/fixture/anchorbolt", true) + "\n[Install]\nWantedBy=graphical-session.target\n");
        fs::remove(pairDesktop);
        fs::create_symlink(pairDir / "missing-desktop", pairDesktop);
        expect("old unit beside dead desktop is half registered", autostartRegistration(pairBinary.string()) == AutostartState::half);
        fs::remove(pairDesktop);
        write(pairDesktop, autostartContent(pairBinary, "/fixture/anchorbolt", false));
        fs::remove(pairUnit);
        fs::create_symlink(pairDir / "missing-unit", pairUnit);
        expect("direct entry beside dead unit is half registered", autostartRegistration(pairBinary.string()) == AutostartState::half);
        if (checks - entryBefore != entryChecks) expect("entry check count " + to_string(checks - entryBefore), false);
#else
        skipped += entryChecks;
        cout << "SKIP " << entryChecks << " autostart entry parsing and config (Linux only)" << endl;
#endif
    } catch (const exception& e) {
        expect(string("config fixture: ") + e.what(), false);
    }
    skipped += refusalRecordSelftest(expect);
    cout << "deny-selftest: " << checks - fails << " passed, " << fails << " failed, " << skipped << " skipped" << endl;
    return fails ? 1 : 0;
}

} // namespace startimpl
