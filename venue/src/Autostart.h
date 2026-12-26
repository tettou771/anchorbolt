#pragma once

#include <filesystem>
#include <iosfwd>
#include <string>
#include <vector>

// `anchorbolt autostart on|off|status [-p <dir>]` — start `anchorbolt start`
// for an app when the user logs in to the desktop. Linux only for now (a
// systemd user unit, or an XDG autostart entry where systemd is not
// available); elsewhere the command says so and exits 1.
int cmdAutostart(const std::vector<std::string>& args);

// True where `autostart on` can register something.
bool autostartSupported();

// True when an autostart entry exists for the app at `appPath` (as given to
// -p; empty = current directory).
bool autostartRegistered(const std::string& appPath);

struct AutostartEntry {
    std::string app;
    std::filesystem::path workDir;
    std::filesystem::path file;
    std::string changed;
    std::filesystem::path program;
};
std::vector<AutostartEntry> autostartEntries();
std::string autostartProgramChange(const AutostartEntry& entry);

// The app paths (as given to `autostart on -p`) of every autostart entry
// anchorbolt has written for this user. Empty where autostart is unsupported.
std::vector<std::string> autostartApps();

// Print what `autostart on -p <appPath>` would write (file, command line,
// working directory) without writing it. False (with the reason on stderr)
// when nothing can be registered for that app.
bool autostartPreview(const std::string& appPath);

// What `autostart on -p <appPath>` does. showPlan prints the block that
// autostartPreview prints first. Returns 0 on success.
int autostartOn(const std::string& appPath, bool showPlan = true);

// Print every autostart entry anchorbolt has written (for `anchorbolt where`).
void autostartListForWhere(std::ostream& out);

AutostartEntry readAutostartEntry(const std::filesystem::path& file, bool unit);
std::string autostartContent(const std::filesystem::path& app, const std::filesystem::path& program, bool unit);
