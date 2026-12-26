#pragma once

#include <TrussC.h>  // tc::Json

#include <cmath>
#include <cstdint>
#include <istream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// Type-safe field readers for JSON that comes from the network or from files
// a person may have edited. nlohmann's value() throws when the key holds a
// different type (or the document is not an object); these return the default
// instead, so a malformed message is ignored rather than taking the process
// down.
namespace jsafe {

// JSON from outside is limited in nesting depth; deeper input is treated as
// malformed. All parsing goes through parse() / parseOrThrow() below
// (scripts/dev/check-json-parse.sh). Each limit leaves room for the envelope
// around what the one before it accepts, so a message that was taken can
// always be passed on, stored and read back.
// Sized for optimised builds on a 512 KiB stack; an unoptimised build may not reach kMaxStoredNesting there.
constexpr int kMaxNesting = 64;          // requests, replies and files with fields of our own
constexpr int kMaxAppNesting = 528;      // between venue and server: an app's reply, a command's arguments
constexpr int kMaxStoredNesting = 544;   // our own files that hold one of those
static_assert(kMaxStoredNesting >= kMaxAppNesting + 16);

// False when text opens more than limit arrays / objects at once ([[0]] is 2).
// One scan, no allocation, following the parser: a NUL ends the input or a
// line comment. comments: skip // and /* */.
inline bool withinNesting(std::string_view text, int limit, bool comments = false) {
    int depth = 0;
    bool quoted = false;
    for (size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (quoted) {
            if (c == '\\' && i + 1 < text.size()) ++i;
            else if (c == '"') quoted = false;
        } else if (c == '\0') break;
        else if (c == '"') quoted = true;
        else if (comments && c == '/' && i + 1 < text.size()) {
            if (text[i + 1] == '/') {
                i += 2;
                while (i < text.size() && text[i] != '\n' && text[i] != '\r' && text[i] != '\0') ++i;
            } else if (text[i + 1] == '*') {
                i += 2;
                while (i + 1 < text.size() && text[i] != '\0' && !(text[i] == '*' && text[i + 1] == '/')) ++i;
                if (i + 1 >= text.size() || text[i] == '\0') break;
                ++i;
            }
        } else if (c == '[' || c == '{') {
            if (depth >= limit) return false;
            ++depth;
        } else if ((c == ']' || c == '}') && depth > 0) --depth;
    }
    return true;
}

// Json::parse with a nesting limit. parse() returns a discarded value for
// invalid or deeper text; parseOrThrow() throws. The stream forms read the rest.
inline tc::Json parse(std::string_view text, int limit = kMaxNesting,
                      tc::Json::parser_callback_t callback = nullptr) {
    if (!withinNesting(text, limit)) return tc::Json(tc::Json::value_t::discarded);
    return tc::Json::parse(text.begin(), text.end(), callback, false);
}

inline tc::Json parseOrThrow(std::string_view text, int limit = kMaxNesting,
                             bool comments = false, tc::Json::parser_callback_t callback = nullptr) {
    if (!withinNesting(text, limit, comments))
        throw std::runtime_error("JSON nested deeper than " + std::to_string(limit) + " levels");
    return tc::Json::parse(text.begin(), text.end(), callback, true, comments);
}

inline tc::Json parse(std::istream& in, int limit = kMaxNesting,
                      tc::Json::parser_callback_t callback = nullptr) {
    std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    return parse(text, limit, callback);
}

inline tc::Json parseOrThrow(std::istream& in, int limit = kMaxNesting,
                             bool comments = false, tc::Json::parser_callback_t callback = nullptr) {
    std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    return parseOrThrow(text, limit, comments, callback);
}

// A value from outside as text for a message; containers only by their kind.
inline std::string shown(const tc::Json& v) {
    if (v.is_array()) return "(array)";
    if (v.is_object()) return "(object)";
    return v.dump(-1, ' ', false, tc::Json::error_handler_t::replace);
}

int cmdSelftest(const std::vector<std::string>& args);

inline std::string str(const tc::Json& j, const char* key, const std::string& def = "") {
    if (!j.is_object()) return def;
    auto it = j.find(key);
    return (it != j.end() && it->is_string()) ? it->get<std::string>() : def;
}

inline int64_t i64(const tc::Json& j, const char* key, int64_t def = 0) {
    if (!j.is_object()) return def;
    auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) return def;
    return it->get<int64_t>();
}

inline uint64_t u64(const tc::Json& j, const char* key, uint64_t def = 0) {
    if (!j.is_object()) return def;
    auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) return def;
    if (it->is_number_unsigned()) return it->get<uint64_t>();
    int64_t v = it->get<int64_t>();
    return v < 0 ? def : (uint64_t)v;
}

// Any JSON number (integer or not) as a double; NaN/inf never come out.
inline double num(const tc::Json& j, const char* key, double def = 0) {
    if (!j.is_object()) return def;
    auto it = j.find(key);
    if (it == j.end() || !it->is_number()) return def;
    double v = it->get<double>();
    return std::isfinite(v) ? v : def;
}

inline bool boolean(const tc::Json& j, const char* key, bool def = false) {
    if (!j.is_object()) return def;
    auto it = j.find(key);
    return (it != j.end() && it->is_boolean()) ? it->get<bool>() : def;
}

// The value at key when it is an object, else an empty object (no copy).
inline const tc::Json& object(const tc::Json& j, const char* key) {
    static const tc::Json empty = tc::Json::object();
    if (!j.is_object()) return empty;
    auto it = j.find(key);
    return (it != j.end() && it->is_object()) ? *it : empty;
}

// The value at key when it is an array, else an empty array (no copy).
inline const tc::Json& array(const tc::Json& j, const char* key) {
    static const tc::Json empty = tc::Json::array();
    if (!j.is_object()) return empty;
    auto it = j.find(key);
    return (it != j.end() && it->is_array()) ? *it : empty;
}

} // namespace jsafe
