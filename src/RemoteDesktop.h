#pragma once

// Remote desktop tools on the venue machine: what is installed and the ID an
// operator connects to. `start` detects them (read-only: a few fixed
// arguments, one settings file key pair, a registry or plist value) and
// sends the result with its heartbeat; serve checks it again and the
// dashboard shows the IDs with copy buttons and launch links.
//
// Rules this code keeps (see docs/ARCHITECTURE.md, "Remote desktop links"):
//   - no credentials: nothing here reads, sends or stores a password, key or
//     token of these tools, and RustDesk.toml (password, key pair) is never
//     opened;
//   - nothing is written: no tool setting is changed, and a tool is run only
//     with --get-id, --get-alias, --version or info;
//   - a link carries an ID that passed the strict pattern for its tool, and
//     nothing else (no host, key or password).

#include <atomic>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include <TrussC.h>  // tc::Json

namespace rdesk {

// Tool names as they travel in the report ("tool" field).
constexpr const char* kRustDesk   = "rustdesk";
constexpr const char* kAnyDesk    = "anydesk";
constexpr const char* kTeamViewer = "teamviewer";
constexpr const char* kChromeRd   = "chrome-remote-desktop";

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

// --- start side ---

// What the scan needs from the environment, copied on the main thread before
// the scanner thread starts: that thread never reads environ / getenv (the
// main thread may setenv meanwhile).
struct Env {
    std::string testRoot;   // ANCHORBOLT_TEST_RD_ROOT (test hook), "" = none
    std::string path;       // PATH
    std::map<std::string, std::filesystem::path> dirs;  // HOME, XDG_CONFIG_HOME, APPDATA, Program Files
#ifdef _WIN32
    std::wstring block;     // environment block for the tools, secrets removed
#else
    std::vector<std::string> vars;  // "NAME=value" for the tools, secrets removed
#endif
    // Set to end a scan early: a running tool is killed at once.
    const std::atomic<bool>* stop = nullptr;
    // The tools' working directory: a private temp dir that scan() creates
    // and removes again, never start's own cwd (RustDesk's --get-id writes
    // get-id\rustdesk_r*.log into its cwd on Windows when it finds no
    // config dir). Set by the caller; when it is empty or cannot be created,
    // no tool is run.
    std::filesystem::path workDir;
};

// Take the snapshot (call on the main thread).
Env snapshotEnv();

// Look for the tools and read their IDs. Blocks for at most a few seconds
// per tool (each command has a short timeout and an output cap); run it off
// the supervision loop. Each tool runs in env.workDir, which is created for
// the scan and removed with whatever the tools left in it. Returns the
// report (already sanitized).
tc::Json scan(const Env& env);

} // namespace rdesk
