#pragma once

#include <cstddef>
#include <string>

namespace msgtext {

constexpr std::size_t kMaxBytes = 1000;

// One line of valid UTF-8, without controls. Never truncates.
std::string clean(const std::string& in);
bool validUtf8(const std::string& in);
inline bool withinLimit(const std::string& text) { return text.size() <= kMaxBytes; }

} // namespace msgtext
