#include "StartEnvironment.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <map>
#include <stdexcept>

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

optional<string> takeEnvironment(const char* name) {
    optional<string> value;
    if (const char* text = getenv(name)) value = text;
#ifdef _WIN32
    // Two copies: the C runtime's table (getenv) and the process environment
    // (Win32), which is the one child processes get. _putenv_s removes from
    // both, but does nothing at all when its own table does not have the name,
    // so the process environment is cleaned directly, too. Either call can
    // report a failure when there was nothing to remove: look afterwards.
    _putenv_s(name, "");
    SetEnvironmentVariableA(name, nullptr);
    char text[2];
    SetLastError(ERROR_SUCCESS);
    // An empty value also reads as length 0; only the error tells it from none.
    bool error = GetEnvironmentVariableA(name, text, sizeof(text)) != 0 ||
                 GetLastError() != ERROR_ENVVAR_NOT_FOUND || getenv(name);
#else
    // unsetenv only drops the pointers. These are the bytes the system shows as
    // the environment this process was started with (/proc/<pid>/environ), where
    // a name can also be there twice. The entries must be the writable ones of
    // the initial environment, not a literal given to putenv.
    const size_t length = strlen(name);
    for (char** entry = environ; entry && *entry; ++entry)
        if (strncmp(*entry, name, length) == 0 && (*entry)[length] == '=')
            for (volatile char* c = *entry + length + 1; *c; ++c) *c = 0;
    bool error = unsetenv(name) != 0 || getenv(name);
#endif
    if (error) throw runtime_error(string("cannot remove environment variable: ") + name);
    return value;
}

namespace {
struct EnvironmentNameLess {
    bool operator()(const wstring& a, const wstring& b) const {
#ifdef _WIN32
        // Windows requires case-insensitive ordinal Unicode order, not locale order.
        return CompareStringOrdinal(a.c_str(), (int)a.size(), b.c_str(), (int)b.size(),
                                    TRUE) == CSTR_LESS_THAN;
#else
        // The same list/block machinery is exercised on POSIX with ASCII names.
        return lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(),
            [](wchar_t x, wchar_t y) { return towupper(x) < towupper(y); });
#endif
    }
};
}

vector<wchar_t> windowsEnvironmentBlock(
    const vector<wstring>& inherited,
    const vector<pair<wstring, optional<wstring>>>& replacements) {
    map<wstring, wstring, EnvironmentNameLess> entries;
    for (const auto& entry : inherited) {
        if (entry.empty()) continue;
        // Hidden drive working directories have names such as "=C:".
        auto split = entry.find(L'=', entry.front() == L'=' ? 1 : 0);
        if (split != wstring::npos) entries[entry.substr(0, split)] = entry;
    }
    for (const auto& [name, value] : replacements) {
        if (value) entries[name] = name + L"=" + *value;
        else entries.erase(name);
    }
    vector<wchar_t> block;
    for (const auto& [name, entry] : entries) {
        block.insert(block.end(), entry.begin(), entry.end());
        block.push_back(L'\0');
    }
    if (block.empty()) block.push_back(L'\0');
    block.push_back(L'\0');
    return block;
}

} // namespace startimpl
