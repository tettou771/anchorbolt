#pragma once

#include <filesystem>
#include <iosfwd>
#include <string>
#include <vector>

// `anchorbolt setup-autostart [status] [-p <dir>]` — start `anchorbolt start`
// for an app when the user logs in to the desktop: shows what is registered,
// then asks (`status`: only shows). Linux: a desktop entry starts a systemd
// user unit; without systemd, a direct entry with no restart after an error.
// Elsewhere the command says so and exits 1.
int cmdSetupAutostart(const std::vector<std::string>& args);

// `anchorbolt autostart ...`, the earlier name: names the new one, exits 1.
int cmdAutostartRenamed();

// True where an autostart entry can be registered.
bool autostartSupported();

// One registration, including incomplete and older registrations. A file of
// someone else's at a name this OS needs blocks deploy. explain prints the next step.
enum class AutostartState { none, registered, half, old, blocked };
AutostartState autostartRegistration(const std::string& appPath, bool explain = false);

struct AutostartEntry {
    std::string app;
    std::filesystem::path file;
    std::string changed;
    bool trigger = false;
};
// A trigger is not a start command; a pair contributes only its unit.
std::vector<AutostartEntry> autostartEntries();

// The app paths (as given to -p) of every autostart entry
// anchorbolt has written for this user. Empty where autostart is unsupported.
std::vector<std::string> autostartApps();

// Print what autostartRegister would write for `appPath` (files, command lines,
// working directory) without writing it. False (with the reason on stderr)
// when nothing can be registered for that app.
bool autostartPreview(const std::string& appPath);

// Register `start -p <appPath>` without asking (deploy). showPlan prints the
// block that autostartPreview prints first. Returns 0 on success.
int autostartRegister(const std::string& appPath, bool showPlan = true);

// Print every autostart entry anchorbolt has written (for `anchorbolt where`).
void autostartListForWhere(std::ostream& out);

// A value of an entry as the screen shows it: what follows --token and --pair and, in
// a unit, every Environment= value but PATH is ***. `key` is the name before the '='.
std::string autostartShown(const std::string& key, const std::string& value, bool unit);

AutostartEntry readAutostartEntry(const std::filesystem::path& file, bool unit);
std::string autostartContent(const std::filesystem::path& app, const std::filesystem::path& program, bool unit);

std::string autostartTriggerContent(const std::filesystem::path& app);
