#include "StartEnvironment.h"

#include <algorithm>
#include <cstdlib>
#include <cwctype>
#include <map>
#include <stdexcept>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace std;

namespace startimpl {

optional<string> takeEnvironment(const char* name) {
    optional<string> value;
    if (const char* text = getenv(name)) value = text;
#ifdef _WIN32
    // Updates both the CRT and Win32 environments, including on removal.
    int error = _putenv_s(name, "");
#else
    int error = unsetenv(name);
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
