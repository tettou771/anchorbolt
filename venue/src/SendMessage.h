#pragma once

#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

int cmdSendMessage(const std::vector<std::string>& args);
int cmdMessageSelftest(const std::vector<std::string>& args);

namespace msginbox {

// Shared with start: owner-only directory and completed message names.
bool create(const std::filesystem::path& dir, std::error_code& ec);
bool isMessageFile(const std::string& name);

} // namespace msginbox
