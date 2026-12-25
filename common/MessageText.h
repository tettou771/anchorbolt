#pragma once

#include <cstddef>
#include <string>

namespace msgtext {

constexpr std::size_t kMaxBytes = 1000;

// Replace malformed encoding with U+FFFD, preserving all other text (including
// controls). Never throw; allocation failure returns an empty string.
std::string utf16ToUtf8Lenient(const std::u16string& in) noexcept;
std::string utf8Lenient(const std::string& in) noexcept;

// One line of valid UTF-8, without controls. Never truncates.
std::string clean(const std::string& in);
bool validUtf8(const std::string& in);
inline bool withinLimit(const std::string& text) { return text.size() <= kMaxBytes; }

} // namespace msgtext
