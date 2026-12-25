#include "JwtClaims.h"
#include "common/E2E.h"
#include "common/JsonSafe.h"

#include <algorithm>
#include <map>
#include <set>

using namespace std;
using namespace tc;

namespace jwtclaims {

optional<vector<uint8_t>> decode(string_view text, size_t cap) {
    if (text.size() > cap) return nullopt;
    return e2e::base64urlDecode(string(text));
}

ObjectResult parseObject(string_view text, size_t cap, Json& out, bool allObjects) {
    if (text.size() > cap || text.find('\0') != string_view::npos)
        return ObjectResult::BadObject;
    map<int, set<string>> seen;
    bool duplicate = false;
    auto callback = [&](int depth, Json::parse_event_t event, Json& value) {
        if (event == Json::parse_event_t::object_start) seen[depth + 1].clear();
        if (event == Json::parse_event_t::key && (allObjects || depth == 1)) {
            if (!seen[depth].insert(value.get_ref<const string&>()).second) duplicate = true;
        }
        return true;
    };
    out = Json::parse(text.begin(), text.end(), callback, false);
    if (out.is_discarded() || !out.is_object()) return ObjectResult::BadObject;
    return duplicate ? ObjectResult::Duplicate : ObjectResult::Ok;
}

bool printableAscii(string_view value, size_t minLength, size_t maxLength, bool allowSpace) {
    if (value.size() < minLength || value.size() > maxLength) return false;
    for (unsigned char ch : value)
        if (ch < (allowSpace ? 0x20 : 0x21) || ch > 0x7e) return false;
    return true;
}

bool stringClaim(const Json& j, const char* key, size_t minLength, size_t cap, string& out) {
    if (!stringClaim(j, key)) return false;
    const auto& s = j[key].get_ref<const string&>();
    if (s.size() < minLength || s.size() > cap) return false;
    out = s;
    return true;
}

bool idCharacter(char ch) {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
           (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
}

bool identifier(string_view value, size_t minLength, size_t maxLength) {
    return value.size() >= minLength && value.size() <= maxLength &&
           all_of(value.begin(), value.end(), idCharacter);
}

bool stringClaim(const Json& j, const char* key) {
    auto it = j.find(key);
    return it != j.end() && it->is_string();
}

bool integerClaim(const Json& j, const char* key, int64_t& out) {
    auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) return false;
    // JsonSafe's i64 reader alone would narrow an out-of-range unsigned value.
    if (it->is_number_unsigned() && jsafe::u64(j, key) > uint64_t(INT64_MAX))
        return false;
    out = jsafe::i64(j, key);
    return true;
}

bool optionalString(const Json& j, const char* key, size_t cap, bool identifier, optional<string>& out) {
    if (!j.contains(key)) return true;
    if (!stringClaim(j, key)) return false;
    string s = jsafe::str(j, key);
    // Present but empty does not count as present.
    if (s.empty() || s.size() > cap) return false;
    for (unsigned char ch : s)
        if (identifier ? !idCharacter(ch) : (ch < 0x20 || ch == 0x7f)) return false;
    out = std::move(s);
    return true;
}

} // namespace jwtclaims
