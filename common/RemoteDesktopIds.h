#pragma once

// Remote desktop reports, the part both sides share: the tool names, the
// strict ID patterns and the check serve runs on a venue's report. The
// detection itself (start side) is in venue/src/RemoteDesktop.h; the rules both keep
// are listed there.

#include <string>

#include <TrussC.h>  // tc::Json

namespace rdesk {

// Tool names as they travel in the report ("tool" field).
constexpr const char* kRustDesk   = "rustdesk";
constexpr const char* kAnyDesk    = "anydesk";
constexpr const char* kTeamViewer = "teamviewer";
constexpr const char* kChromeRd   = "chrome-remote-desktop";

// Tool name as people know it.
std::string toolName(const std::string& tool);

// Strict ID patterns. Anything else is "installed, ID unknown" (no link).
//   numeric ID (RustDesk, AnyDesk, TeamViewer): ^[0-9]{6,12}$
//   RustDesk custom ID:                         ^[A-Za-z][A-Za-z0-9_-]{5,15}$
//   AnyDesk alias:  ^[A-Za-z0-9][A-Za-z0-9._-]{0,47}@[A-Za-z0-9][A-Za-z0-9-]{0,31}$
bool validNumericId(const std::string& s);
bool validRustDeskId(const std::string& s);
bool validAnyDeskAlias(const std::string& s);

// Check a report (from a venue) and keep only what the dashboard may show:
// known tools, at most one entry each; an ID or alias only when it matches
// its pattern; short printable text for version / server fields. Anything
// that is not an array gives an empty array.
tc::Json sanitize(const tc::Json& report);

} // namespace rdesk
