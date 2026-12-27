#include "StartEnvironment.h"
#include "SysUtil.h"

#include <algorithm>
#include <iostream>
#include <set>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
extern char** environ;
#endif

using namespace std;

namespace startimpl {

namespace {
const char* const kName = "ANCHORBOLT_ENV_SELFTEST_VALUE";

// What is left of the variable in this process ("" = nothing).
string leftover() {
    string left;
    if (getenv(kName)) left = "the C runtime still has it";
#ifdef _WIN32
    char text[128];
    SetLastError(ERROR_SUCCESS);
    DWORD count = GetEnvironmentVariableA(kName, text, sizeof(text));
    DWORD error = GetLastError();
    if (count != 0 || error != ERROR_ENVVAR_NOT_FOUND) {
        if (!left.empty()) left += "; ";
        left += "the process environment still has it (length " + to_string(count) +
                ", error " + to_string(error) + ")";
    }
#endif
    return left;
}

constexpr int kChildMissing = 41, kChildEmpty = 42, kChildValue = 43, kChildLeft = 10, kChildThrew = 60;

#ifdef _WIN32
// This program again, started with the environment as it is now: what a real
// start sees at its beginning. Its exit code is one that no failing program
// ends with by itself (kChild...), plus 10 when something is left after
// takeEnvironment. -1 = did not run.
int freshProcess() {
    vector<wchar_t> exe(32768);
    DWORD length = GetModuleFileNameW(nullptr, exe.data(), (DWORD)exe.size());
    if (!length || length >= exe.size()) return -1;
    wstring line = L"\"" + wstring(exe.data(), length) + L"\" environment-selftest child";
    line.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.data(), line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &pi)) return -1;
    DWORD code = (DWORD)-1;
    if (WaitForSingleObject(pi.hProcess, 30000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 99);
    WaitForSingleObject(pi.hProcess, 5000);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
}
#endif
}

int cmdEnvironmentSelftest(const vector<string>& args) {
    if (args == vector<string>{"child"}) {
        try {
            auto value = takeEnvironment(kName);
            return (!value ? kChildMissing : value->empty() ? kChildEmpty : kChildValue) +
                   (leftover().empty() ? 0 : kChildLeft);
        } catch (...) { return kChildThrew; }
    }
    int checks = 0, failed = 0;
    auto check = [&](bool ok, const string& label) {
        ++checks;
        if (!ok) { ++failed; cerr << "FAIL: " << label << '\n'; }
    };
    auto original = takeEnvironment(kName);
    auto setValue = [&](const char* value) {
#ifdef _WIN32
        return _putenv_s(kName, value) == 0;
#else
        return setenv(kName, value, 1) == 0;
#endif
    };
    auto childValue = [&]() {
        string out;
#ifdef _WIN32
        const string command = "if defined ANCHORBOLT_ENV_SELFTEST_VALUE "
            "(echo [%ANCHORBOLT_ENV_SELFTEST_VALUE%]) else (echo [missing])";
#else
        const string command = "printf '[%s]' \"${ANCHORBOLT_ENV_SELFTEST_VALUE-missing}\"";
#endif
        if (!sysutil::runCapture(command, out)) return string("[the shell failed]");
        return sysutil::trimWs(out);
    };
    // Take the variable, then look for it everywhere: one line per case.
    auto take = [&](const string& label, const vector<optional<string>>& allowed) {
        auto value = takeEnvironment(kName);
        string wrong;
        if (find(allowed.begin(), allowed.end(), value) == allowed.end())
            wrong = value ? "took [" + *value + "]" : string("took nothing");
        for (const string& more : {leftover(), childValue()}) {
            if (more.empty() || more == "[missing]") continue;
            if (!wrong.empty()) wrong += "; ";
            wrong += more[0] == '[' ? "a child sees " + more : more;
        }
        check(wrong.empty(), "take, " + label + ": " + wrong);
    };
    const string dummy = "dummy-environment-value";

    check(setValue(dummy.c_str()) && childValue() == "[" + dummy + "]", "a child inherits the variable before it is taken");
    take("set", {dummy});
    take("missing, after set", {nullopt});
#ifdef _WIN32
    // The C runtime cannot hold an empty value it was not started with:
    // _putenv_s(name, "") removes.
    check(setValue(""), "set empty through the C runtime");
    take("empty through the C runtime", {nullopt});
    // Written past the C runtime: only a program that does this to itself gets
    // here, so what is taken does not matter, but it has to be gone.
    check(SetEnvironmentVariableA(kName, "") != FALSE, "set empty natively");
    take("empty, unknown to the C runtime", {nullopt, string()});
    take("missing, after empty", {nullopt});
    check(SetEnvironmentVariableA(kName, dummy.c_str()) != FALSE, "set natively");
    take("set, unknown to the C runtime", {nullopt, dummy});
    check(setValue(dummy.c_str()) && SetEnvironmentVariableA(kName, nullptr) != FALSE, "remove natively only");
    take("known to the C runtime only", {dummy});

    // A process that is started with the variable, as start is.
    check(SetEnvironmentVariableA(kName, dummy.c_str()) != FALSE, "set for a new process");
    int seen = freshProcess();
    check(seen == kChildValue, "new process, set: result " + to_string(seen));
    check(SetEnvironmentVariableA(kName, "") != FALSE, "set empty for a new process");
    seen = freshProcess();
    check(seen == kChildMissing || seen == kChildEmpty, "new process, empty: result " + to_string(seen));
    cout << "environment-selftest: a new process with an empty value sees it as "
         << (seen == kChildMissing ? "missing" : seen == kChildEmpty ? "empty" : "result " + to_string(seen)) << endl;
    SetEnvironmentVariableA(kName, nullptr);
    seen = freshProcess();
    check(seen == kChildMissing, "new process, missing: result " + to_string(seen));
#else
    check(setValue(""), "set empty");
    take("empty", {string()});
    take("missing, after empty", {nullopt});
#endif
#ifndef _WIN32
    check(setValue(dummy.c_str()), "set variable to overwrite");
    const char* stored = getenv(kName);
    const string before = stored ? stored : "";
    takeEnvironment(kName);
    // The storage of a removed variable stays: nothing frees it.
    check(before == dummy && stored && !*stored, "removed value is overwritten");
    {
        // A program can be started with the same name twice.
        string first = string(kName) + "=dummy-first", second = string(kName) + "=dummy-second",
               other = string(kName) + "_OTHER=kept";
        char* twice[] = {first.data(), other.data(), second.data(), nullptr};
        char** real = environ;
        environ = twice;
        optional<string> value;
        bool threw = false;
        try { value = takeEnvironment(kName); } catch (const exception&) { threw = true; }
        string left = leftover();
        const char* kept = getenv((string(kName) + "_OTHER").c_str());
        bool otherKept = kept && string(kept) == "kept";
        environ = real;
        check(!threw && value == optional<string>("dummy-first") && left.empty() && otherKept,
              "take, the name twice: " + left);
        check(first.find("dummy") == string::npos && second.find("dummy") == string::npos,
              "both values of a name given twice are overwritten");
    }
    bool refused = false;
    try { takeEnvironment("NOT=A_NAME"); } catch (const exception&) { refused = true; }
    check(refused, "a variable that cannot be removed is an error");
#endif
    if (original) check(setValue(original->c_str()), "restore original selftest variable");

    auto unpack = [](const vector<wchar_t>& block) {
        vector<wstring> entries;
        for (size_t i = 0; i < block.size() && block[i];) {
            wstring entry(block.data() + i);
            i += entry.size() + 1;
            entries.push_back(std::move(entry));
        }
        return entries;
    };
    const vector<wstring> inherited = {
        L"z=last", L"Path=old", L"PATH=duplicate", L"=C:=C:\\work",
        L"TrussC_Log_File=old.log", L"trussc_mcp_token=old", L"Empty=",
        L"=D:=D:\\other", L"a=first", L"Unchanged=value=with=equals"
    };
    auto block = windowsEnvironmentBlock(inherited, {
        {L"path", L"new"}, {L"TRUSSC_LOG_FILE", nullopt},
        {L"TRUSSC_MCP_TOKEN", nullopt}, {L"Missing", nullopt},
        {L"Added", L""}, {L"PATH", L"final"}
    });
    check(unpack(block) == vector<wstring>({
        L"=C:=C:\\work", L"=D:=D:\\other", L"a=first", L"Added=", L"Empty=",
        L"PATH=final", L"Unchanged=value=with=equals", L"z=last"
    }), "replace/remove case-insensitively, order names, preserve drive entries and empty values");
    check(block.size() >= 2 && block.back() == 0 && block[block.size() - 2] == 0,
          "block ends with two NULs");
    auto entries = unpack(block);
    set<wstring> names;
    for (const auto& entry : entries) {
        auto nameEnd = entry.find(L'=', entry.front() == L'=' ? 1 : 0);
        wstring key = entry.substr(0, nameEnd);
        for (auto& c : key) if (c >= L'a' && c <= L'z') c -= L'a' - L'A';
        check(names.insert(key).second, "no duplicate names");
    }
    check(unpack(windowsEnvironmentBlock({L"Foo=one", L"fOO=two"}, {})) ==
          vector<wstring>({L"fOO=two"}), "deduplicate inherited entries without replacements");
    check(unpack(windowsEnvironmentBlock({L"=C:=old", L"=D:=keep"}, {
        {L"=c:", L"new"}, {L"=d:", nullopt}
    })) == vector<wstring>({L"=c:=new"}), "replace and remove hidden drive names");
    check(windowsEnvironmentBlock({}, {}) == vector<wchar_t>({0, 0}), "empty block");
    check(windowsEnvironmentBlock({L"A=x"}, {{L"a", nullopt}}) ==
          vector<wchar_t>({0, 0}), "remove last entry");
    check(inherited[1] == L"Path=old", "input environment unchanged");

    cout << "environment-selftest: " << checks << " checks, " << failed << " failed\n";
    return failed ? 1 : 0;
}

} // namespace startimpl
