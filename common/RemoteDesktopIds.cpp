// =============================================================================
// Remote desktop report check (both sides): the strict ID patterns and the
// sanitizer serve runs on what a venue reports. See RemoteDesktopIds.h.
// =============================================================================

#include "RemoteDesktopIds.h"

#include <algorithm>
#include <set>
#include <string>

using namespace std;
using namespace tc;

namespace rdesk {

// Tool name as people know it.
string toolName(const string& tool) {
    if (tool == kRustDesk) return "RustDesk";
    if (tool == kAnyDesk) return "AnyDesk";
    if (tool == kTeamViewer) return "TeamViewer";
    if (tool == kChromeRd) return "Chrome Remote Desktop";
    return tool;
}

// --- patterns -----------------------------------------------------------------

namespace {

bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isAlpha(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
bool isAlnum(char c) { return isDigit(c) || isAlpha(c); }

// Printable ASCII only (no controls, no DEL), at most `maxLen` bytes. The
// dashboard shows these as text; the check keeps odd bytes out of the store.
bool printable(const string& s, size_t maxLen) {
    if (s.size() > maxLen) return false;
    for (unsigned char c : s)
        if (c < 0x20 || c > 0x7e) return false;
    return true;
}

} // namespace

bool validNumericId(const string& s) {
    if (s.size() < 6 || s.size() > 12) return false;
    return all_of(s.begin(), s.end(), isDigit);
}

bool validRustDeskId(const string& s) {
    if (validNumericId(s)) return true;
    // RustDesk's custom IDs: 6-16 characters, a letter first.
    if (s.size() < 6 || s.size() > 16 || !isAlpha(s[0])) return false;
    return all_of(s.begin(), s.end(), [](char c) { return isAlnum(c) || c == '_' || c == '-'; });
}

bool validAnyDeskAlias(const string& s) {
    size_t at = s.find('@');
    if (at == string::npos || at == 0 || at > 48) return false;
    string name = s.substr(0, at), ns = s.substr(at + 1);
    if (ns.empty() || ns.size() > 32) return false;
    if (!isAlnum(name[0]) || !isAlnum(ns[0])) return false;
    for (char c : name)
        if (!(isAlnum(c) || c == '.' || c == '_' || c == '-')) return false;
    for (char c : ns)
        if (!(isAlnum(c) || c == '-')) return false;
    return true;
}

Json sanitize(const Json& report) {
    Json out = Json::array();
    if (!report.is_array()) return out;
    set<string> seen;
    for (auto& e : report) {
        if (!e.is_object() || !e.contains("tool") || !e["tool"].is_string()) continue;
        string tool = e["tool"].get<string>();
        if (tool != kRustDesk && tool != kAnyDesk && tool != kTeamViewer && tool != kChromeRd)
            continue;
        if (!seen.insert(tool).second) continue;
        auto str = [&](const char* k) -> string {
            return e.contains(k) && e[k].is_string() ? e[k].get<string>() : string();
        };
        Json o = {{"tool", tool}};
        string id = str("id");
        bool idOk = tool == kRustDesk ? validRustDeskId(id)
                  : tool == kChromeRd ? false
                  : validNumericId(id);
        if (idOk) o["id"] = id;
        if (tool == kAnyDesk) {
            string alias = str("alias");
            if (validAnyDeskAlias(alias)) o["alias"] = alias;
        }
        string ver = str("version");
        if (!ver.empty() && printable(ver, 64)) o["version"] = ver;
        if (tool == kRustDesk && e.contains("config") && e["config"].is_boolean() &&
            e["config"].get<bool>()) {
            // What the venue's RustDesk connects through. Shown as text only,
            // never put in a link.
            string server = str("server"), api = str("apiServer");
            if (printable(server, 255) && printable(api, 255)) {
                o["config"] = true;
                o["server"] = server;
                o["apiServer"] = api;
            }
        }
        out.push_back(o);
        if (out.size() >= 8) break;
    }
    return out;
}

} // namespace rdesk
