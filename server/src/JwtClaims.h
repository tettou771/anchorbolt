#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <TrussC.h>

namespace jwtclaims {

std::optional<std::vector<uint8_t>> decode(std::string_view text, size_t cap);
enum class ObjectResult { Ok, BadObject, Duplicate };
// Assertion historically checks root claims only; OIDC checks every object.
ObjectResult parseObject(std::string_view text, size_t cap, tc::Json& out,
                         bool allObjects = true);
bool idCharacter(char ch);
bool identifier(std::string_view value, size_t minLength, size_t maxLength);
bool printableAscii(std::string_view value, size_t minLength, size_t maxLength,
                    bool allowSpace = false);
bool stringClaim(const tc::Json& j, const char* key);
bool stringClaim(const tc::Json& j, const char* key, size_t minLength, size_t cap,
                 std::string& out);
bool integerClaim(const tc::Json& j, const char* key, int64_t& out);
// Non-identifier strings preserve Assertion's UTF-8 and space allowance.
bool optionalString(const tc::Json& j, const char* key, size_t cap, bool identifier,
                    std::optional<std::string>& out);

} // namespace jwtclaims
