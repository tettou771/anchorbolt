#include "StartEnvironment.h"
#include "SysUtil.h"

#include <iostream>
#include <set>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace std;

namespace startimpl {

int cmdEnvironmentSelftest(const vector<string>&) {
    int checks = 0, failed = 0;
    auto check = [&](bool ok, const char* label) {
        ++checks;
        if (!ok) { ++failed; cerr << "FAIL: " << label << '\n'; }
    };
    const char* name = "ANCHORBOLT_ENV_SELFTEST_VALUE";
    auto original = takeEnvironment(name);
    auto setValue = [&](const char* value) {
#ifdef _WIN32
        return _putenv_s(name, value) == 0;
#else
        return setenv(name, value, 1) == 0;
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
        check(sysutil::runCapture(command, out), "child shell succeeds");
        return sysutil::trimWs(out);
    };
    auto gone = [&]() {
        check(getenv(name) == nullptr, "variable removed from CRT environment");
#ifdef _WIN32
        char text[128];
        SetLastError(ERROR_SUCCESS);
        DWORD count = GetEnvironmentVariableA(name, text, sizeof(text));
        check(count == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND,
              "variable removed from Win32 environment, not merely empty");
#endif
        check(childValue() == "[missing]", "child no longer inherits variable");
    };

    check(setValue("dummy-environment-value"), "set dummy variable");
    check(childValue() == "[dummy-environment-value]", "child inherits dummy before consumption");
    check(takeEnvironment(name) == optional<string>("dummy-environment-value"), "take set value");
    gone();

    check(setValue(""), "set empty variable");
#ifdef _WIN32
    // The CRT represents an empty value as missing. Also seed a native empty
    // entry: _putenv_s must remove that from the environment children inherit.
    check(SetEnvironmentVariableA(name, "") != FALSE, "set native empty variable");
    auto empty = takeEnvironment(name);
    check(!empty || empty->empty(), "take empty value (CRT removes empty entries)");
#else
    check(takeEnvironment(name) == optional<string>(""), "empty differs from missing");
#endif
    gone();
    check(!takeEnvironment(name), "take missing variable");
    gone();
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
