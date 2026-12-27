#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace startimpl {

// Main thread only, before workers start. Missing and present-but-empty differ.
std::optional<std::string> takeEnvironment(const char* name);

// Plain lists in, double-NUL-terminated Windows environment out. A missing
// replacement removes a name; an empty string keeps NAME=. Last value wins.
std::vector<wchar_t> windowsEnvironmentBlock(
    const std::vector<std::wstring>& inherited,
    const std::vector<std::pair<std::wstring, std::optional<std::wstring>>>& replacements);

int cmdEnvironmentSelftest(const std::vector<std::string>& args);

} // namespace startimpl
