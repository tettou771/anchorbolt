#pragma once

#include <TrussC.h>  // tc::Json

#include <cmath>
#include <cstdint>
#include <string>

// Type-safe field readers for JSON that comes from the network or from files
// a person may have edited. nlohmann's value() throws when the key holds a
// different type (or the document is not an object); these return the default
// instead, so a malformed message is ignored rather than taking the process
// down.
namespace jsafe {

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
