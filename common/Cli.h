#pragma once

// What both command-line front ends share: anchorbolt (venue side,
// venue/src/main.cpp) and anchorbolt-server (fleet server, server/src/main.cpp).

#include <string>
#include <vector>

// The two binary names, for help texts and the "wrong binary" hint.
inline constexpr const char* kVenueBinary = "anchorbolt";
inline constexpr const char* kServerBinary = "anchorbolt-server";

// The exhibition setup command's name in one place (help texts and hints are
// built from it; the server binary names it in its "wrong binary" hint).
inline constexpr const char* kKioskCommand = "kiosk";

namespace cli {

// Windows: while the process runs in a console, its output code page is
// UTF-8; the previous one comes back at exit. No-op elsewhere.
void useUtf8Console();

// Sorted names of the test switches in the environment (ANCHORBOLT_TEST_* and
// ANCHORBOLT_REBOOT_CMD), including empty values. Names
// are limited to 64 ASCII letters, digits or underscores; others become '?'.
std::vector<std::string> testSwitches();
std::string testSwitchWarning(const std::vector<std::string>& names);

// True when a subcommand's own args ask for help. Stops at "--": what follows
// belongs to the supervised app (start).
bool wantsHelp(const std::vector<std::string>& args);

// True for -h / --help / help / --help-all, and sets *verbose when the full
// reference is asked for (--help-all, or --verbose / -v anywhere).
bool isHelpRequest(const std::vector<std::string>& args, bool* verbose);

// True for -v / --version / version.
bool isVersionRequest(const std::string& cmd);

// "AnchorBolt <version> (TrussC <version>)" on stdout.
void printVersion();

// When `cmd` is a command of the other binary, prints one line naming it on
// stderr and returns 2; otherwise returns -1. `server` = the caller is
// anchorbolt-server.
int rejectOtherBinary(bool server, const std::string& cmd);

} // namespace cli
