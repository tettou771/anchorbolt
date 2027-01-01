// anchorbolt remote-desktop-selftest (not in the help): what RemoteDesktopParse.h
// makes of each tool's answer, and the scan's log line. No tool is run.
#include "RemoteDesktop.h"
#include "common/OsRandom.h"

#include <fstream>
#include <iostream>
#include <stdexcept>
#include <utility>

using namespace std;
using tc::Json;
namespace fs = std::filesystem;

namespace rdesk {

namespace {
struct Scratch {
    fs::path path = fs::temp_directory_path() / ("anchorbolt-remote-desktop-selftest-" + osrandom::hex(8));
    Scratch() {
        if (!fs::create_directory(path)) throw runtime_error("scratch folder");
    }
    ~Scratch() { error_code ec; fs::remove_all(path, ec); }
};

string cleanField(const string& tool, const string& field, const string& value) {
    Json report = sanitize(Json::array({{{"tool", tool}, {field, value}}}));
    return report[0].value(field, string());
}
} // namespace

int cmdSelftest(const vector<string>&) {
    int checks = 0, fails = 0;
    auto expect = [&](const string& name, bool ok) {
        ++checks;
        if (!ok) { ++fails; cerr << "FAIL " << name << endl; }
    };
    const RunResult ok{RunResult::Exited, 0};
    const vector<RunResult> failedRuns = {
        {RunResult::Exited, 1}, {RunResult::TimedOut, 0}, {RunResult::Signaled, 9}
    };
    struct Answer { string name, out, want; };
    const vector<Answer> numeric = {
        {"LF", "123456789\n", "123456789"},
        {"CRLF", "123456789\r\n", "123456789"},
        {"leading blank lines", "\n \t\r\n123456789\n", "123456789"},
        {"multiple lines", "123456789\n987654321\n", "123456789"},
        {"empty", "", ""}, {"blank only", " \t\n\r\n", ""},
        {"100000 digits", string(100000, '9'), ""},
        {"control byte", "123\x01" "456789", ""},
        {"NUL byte", string("123\0" "456789", 10), ""},
        {"ESC sequence", "123\x1b[0m456789", ""},
        {"semicolon", "123;rm", ""}, {"space", "1 2", ""},
        {"URL", "x://y", ""},
        {"full-width digits", "\xef\xbc\x91\xef\xbc\x92\xef\xbc\x93\xef\xbc\x94\xef\xbc\x95\xef\xbc\x96", ""},
        {"5 digits", "12345", ""}, {"6 digits", "123456", "123456"},
        {"12 digits", "123456789012", "123456789012"},
        {"13 digits", "1234567890123", ""}, {"zero", "0", ""},
        {"service not running", "SERVICE_NOT_RUNNING", ""}
    };
    for (const string tool : {kRustDesk, kAnyDesk}) {
        for (const auto& a : numeric)
            expect(toolName(tool) + " --get-id " + a.name,
                   cleanField(tool, "id", answerLine(ok, a.out)) == a.want);
        for (const auto& result : failedRuns)
            expect(toolName(tool) + " --get-id " + noIdReason(result, ""),
                   cleanField(tool, "id", answerLine(result, "123456789\n")).empty());
    }
    for (const auto& a : vector<Answer>{
            {"custom ID", "Studio_1-a\n", "Studio_1-a"},
            {"16 characters", "a" + string(15, '1'), "a" + string(15, '1')},
            {"17 characters", "a" + string(16, '1'), ""},
            {"first non-empty only", "bad\n123456789\n", ""}})
        expect("RustDesk --get-id " + a.name, cleanField(kRustDesk, "id", answerLine(ok, a.out)) == a.want);
    expect("AnyDesk --get-id letters", cleanField(kAnyDesk, "id", answerLine(ok, "abc123456")).empty());
    const vector<Answer> aliases = {
        {"alias", "name@ad\n", "name@ad"},
        {"CRLF", "name@ad\r\n", "name@ad"},
        {"leading blank lines", "\n\t\r\nname@ad", "name@ad"},
        {"without @", "name", ""}, {"two @", "name@ad@ad", ""},
        {"HTML", "name<b>@ad", ""},
        {"long name", string(49, 'a') + "@ad", ""},
        {"long namespace", "name@" + string(33, 'a'), ""},
        {"maximum lengths", string(48, 'a') + "@" + string(32, 'b'), string(48, 'a') + "@" + string(32, 'b')},
        {"multiple lines", "name@ad\nother@ad", "name@ad"},
        {"first non-empty only", "bad\nname@ad", ""},
        {"control byte", "na\x01me@ad", ""},
        {"NUL byte", string("na\0me@ad", 8), ""},
        {"ESC sequence", "na\x1b[0mme@ad", ""},
        {"zero", "0", ""}, {"service not running", "SERVICE_NOT_RUNNING", ""},
        {"empty", "", ""}, {"blank only", " \t\r\n", ""}
    };
    for (const auto& a : aliases)
        expect("AnyDesk --get-alias " + a.name, cleanField(kAnyDesk, "alias", answerLine(ok, a.out)) == a.want);
    for (const auto& result : failedRuns)
        expect("AnyDesk --get-alias " + noIdReason(result, ""),
               cleanField(kAnyDesk, "alias", answerLine(result, "name@ad")).empty());

    struct Registry { string name; unsigned long type; uint32_t value; string raw, id; };
    for (const auto& r : vector<Registry>{
            {"DWORD", 4, 123456789, "123456789", "123456789"},
            {"zero", 4, 0, "", ""},
            {"maximum DWORD", 4, UINT32_MAX, "4294967295", "4294967295"},
            {"short ID", 4, 12345, "12345", ""},
            {"REG_SZ", 1, 123456789, "", ""},
            {"REG_QWORD", 11, 123456789, "", ""}}) {
        string id = teamViewerRegistryId(r.type, r.value);
        expect("TeamViewer registry " + r.name, id == r.raw && cleanField(kTeamViewer, "id", id) == r.id);
    }
    struct Info { string name, out, id, version, cleanId; };
    for (const auto& t : vector<Info>{
            {"coloured", "\x1b[1mTeamViewer                           15.60.3  (DEB)\x1b[0m\n\n \x1b[1mTeamViewer ID:\x1b[0m       1122334455\n",
             "1122334455", "15.60.3", "1122334455"},
            {"uncoloured", "TeamViewer  15.60.3 (DEB)\nTeamViewer ID: 123456789\n", "123456789", "15.60.3", "123456789"},
            {"CRLF", "TeamViewer 15.60.3\r\nTeamViewer ID: 123456789\r\n", "123456789", "15.60.3", "123456789"},
            {"blank ID", "TeamViewer ID: \n", "", "", ""},
            {"missing ID", "TeamViewer 15.60.3\n", "", "15.60.3", ""},
            {"text after ID", "TeamViewer ID: 123456789 extra\n", "123456789 extra", "", ""},
            {"long line", "TeamViewer ID: " + string(100000, '7'), string(100000, '7'), "", ""},
            {"unterminated ESC", "TeamViewer ID: 123456789\x1b[123;", "123456789", "", "123456789"},
            {"two IDs", "TeamViewer ID: 123456789\nTeamViewer ID: 987654321\n", "987654321", "", "987654321"},
            {"last ID blank", "TeamViewer ID: 123456789\nTeamViewer ID:\n", "", "", ""},
            {"other label", "TeamViewer-ID: 123456789\n", "", "", ""},
            {"no version", "TeamViewer ID: 123456789", "123456789", "", "123456789"},
            {"version without number", "TeamViewer unknown\n", "", "", ""},
            {"first version wins", "TeamViewer 15.60.3\nTeamViewer 16.0.0\n", "", "15.60.3", ""},
            {"later version after no number", "TeamViewer unknown\nTeamViewer 15.60.3\n", "", "15.60.3", ""}}) {
        TeamViewerInfo info = parseTeamViewerInfo(t.out);
        expect("TeamViewer info " + t.name, info.id == t.id && info.version == t.version &&
               cleanField(kTeamViewer, "id", info.id) == t.cleanId);
    }
    for (const auto& a : vector<Answer>{
            {"number", "123456789\n", "123456789"}, {"empty", "", ""},
            {"zero", "0\n", ""}, {"error text", "Could not extract value\n", ""}})
        expect("TeamViewer plist " + a.name, cleanField(kTeamViewer, "id", answerLine(ok, a.out)) == a.want);
    expect("TeamViewer plist non-zero exit",
           cleanField(kTeamViewer, "id", answerLine({RunResult::Exited, 1}, "123456789")).empty());

    expect("RunResult default", RunResult{}.kind == RunResult::NotStarted && RunResult{}.code == 0 && !RunResult{}.ok());
    expect("RunResult success", ok.ok());
    struct Reason { RunResult result; string want; };
    const vector<Reason> reasons = {
        {{RunResult::Exited, 0}, "no valid ID in its output"},
        {{RunResult::Exited, 1}, "exit status 1"},
        {{RunResult::Exited, -1073741515}, "exit status 0xC0000135"},
        {{RunResult::Signaled, 9}, "ended by signal 9"},
        {{RunResult::TimedOut, 0}, "timed out"},
        {{RunResult::NotExecutable, 13}, "not executable by this user"},
        {{RunResult::NotStarted, 5}, "could not be started (error 5)"},
        {{RunResult::NotStarted, 0}, "could not be started"},
        {{RunResult::NoWorkDir, 0}, "no scratch folder to run it in"}
    };
    const string marker = "PRIVATE-OUTPUT-MARKER";
    for (const auto& r : reasons) {
        expect("noIdReason " + r.want, noIdReason(r.result, marker) == r.want);
        for (const auto& output : vector<string>{marker, "\x1b[1m" + marker, string("\0", 1) + marker}) {
            string reason = noIdReason(r.result, output);
            expect("noIdReason private " + r.want, reason.find(marker) == string::npos);
            expect("scanSummary private " + r.want,
                   scanSummary({{kRustDesk, true, false, reason}}).find(marker) == string::npos);
        }
    }
    expect("noIdReason empty", noIdReason(ok, "") == "no output");
    const string capped(kRunOutputCap, '7');
    expect("noIdReason output at the cap", noIdReason(ok, capped) == "more output than expected" &&
           noIdReason({RunResult::TimedOut, 0}, capped) == "more output than expected");
    expect("noIdReason output below the cap", noIdReason(ok, capped.substr(1)) == "no valid ID in its output" &&
           noIdReason({RunResult::TimedOut, 0}, capped.substr(1)) == "timed out");
    expect("noIdReason failed run at the cap", noIdReason({RunResult::Exited, 1}, capped) == "exit status 1");
    expect("noIdReason blank", noIdReason(ok, "\n \t\r\n") == "no output");
    expect("scanSummary mixed", scanSummary({
               {kRustDesk, true, true, "ignored"}, {kAnyDesk, false, false, "ignored"},
               {kTeamViewer, true, false, "exit status 1"}, {kChromeRd, true, false, "ignored"}}) ==
           "remote desktop scan: RustDesk found; AnyDesk not found; TeamViewer found, but its ID could not be read: exit status 1; Chrome Remote Desktop found");
    expect("Chrome Remote Desktop summary absent", scanSummary({{kChromeRd, false, false, "ignored"}}) ==
           "remote desktop scan: Chrome Remote Desktop not found");
    for (const auto& names : vector<pair<string, string>>{
            {kRustDesk, "RustDesk"}, {kAnyDesk, "AnyDesk"}, {kTeamViewer, "TeamViewer"},
            {kChromeRd, "Chrome Remote Desktop"}, {"unknown", "unknown"}})
        expect("toolName " + names.first, toolName(names.first) == names.second);

    try {
        Scratch temp;
        Env env;
        env.testRoot = temp.path.string();
        // No workDir: even a dummy tool found here can never run.
        vector<fs::path> paths;
#ifdef _WIN32
        for (const auto* pf : {"ProgramFiles", "ProgramFiles(x86)", "ProgramW6432"}) {
            env.dirs[pf] = temp.path / pf;
            paths.push_back(env.dirs[pf] / "Google" / "Chrome Remote Desktop");
        }
        const bool directory = true;
#elif defined(__APPLE__)
        paths.push_back(temp.path / "Library/PrivilegedHelperTools/ChromeRemoteDesktopHost.app");
        const bool directory = true;
#else
        paths.push_back(temp.path / "opt/google/chrome-remote-desktop/chrome-remote-desktop");
        const bool directory = false;
#endif
        auto chrome = [&](const string& name, bool present) {
            vector<Finding> findings;
            Json report = scan(env, &findings);
            bool hasChrome = false, correct = true;
            for (const auto& e : report) {
                if (e["tool"] != kChromeRd) continue;
                hasChrome = true;
                correct = e == Json{{"tool", kChromeRd}};
            }
            expect("Chrome Remote Desktop " + name, hasChrome == present && correct &&
                   findings.size() == 4 && findings[3].tool == kChromeRd &&
                   findings[3].found == present && !findings[3].hasId && findings[3].reason.empty());
        };
        chrome("absent", false);
        for (size_t i = 0; i < paths.size(); ++i) {
            const auto& path = paths[i];
            fs::create_directories(path.parent_path());
            if (directory) fs::create_directory(path);
            else { ofstream file(path); file << "dummy"; if (!file) throw runtime_error("fixture"); }
            chrome("present " + to_string(i), true);
            fs::remove_all(path);
            if (directory) { ofstream file(path); file << "dummy"; if (!file) throw runtime_error("fixture"); }
            else fs::create_directory(path);
            chrome("wrong kind " + to_string(i), false);
            fs::remove_all(path);
        }
#ifndef _WIN32
#ifdef __APPLE__
        fs::path rustdesk = temp.path / "Applications/RustDesk.app/Contents/MacOS/RustDesk";
#else
        fs::path rustdesk = temp.path / "usr/bin/rustdesk";
#endif
        fs::create_directories(rustdesk.parent_path());
        { ofstream file(rustdesk); file << "dummy"; if (!file) throw runtime_error("fixture"); }
        vector<Finding> findings;
        Json report = scan(env, &findings);
        expect("RustDesk scan without scratch folder", report == Json::array({{{"tool", kRustDesk}}}) &&
               findings.size() == 4 && findings[0].tool == kRustDesk && findings[0].found &&
               !findings[0].hasId && findings[0].reason == "no scratch folder to run it in");
        expect("scan finding order", findings.size() == 4 && findings[1].tool == kAnyDesk &&
               findings[2].tool == kTeamViewer && findings[3].tool == kChromeRd);
        expect("scan absent reasons", findings.size() == 4 && !findings[1].found && findings[1].reason.empty() &&
               !findings[2].found && findings[2].reason.empty());
#endif
    } catch (...) {
        expect("Chrome Remote Desktop scan fixtures", false);
    }

    if (fails) {
        cerr << "remote-desktop-selftest: " << fails << " of " << checks << " checks failed" << endl;
        return 1;
    }
    cout << "remote-desktop-selftest: all " << checks << " checks passed" << endl;
    return 0;
}

} // namespace rdesk
