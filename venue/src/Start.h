#pragma once

#include <string>
#include <vector>

// `anchorbolt start` entry point — the venue-side supervisor. The app is
// given with -p (default: the current directory); the rest are options.
// Supervises the app until SIGINT/SIGTERM: spawn -> poll get_health over
// local MCP -> restart on exit or hang.
int cmdStart(const std::vector<std::string>& args);
int cmdSpoolSelftest(const std::vector<std::string>& args);

#include <filesystem>

// Resolve what `start -p` points at (a binary, a .app bundle or a TrussC
// project directory) the way `start` does; for a folder without an app of its
// own name, the "app" of the anchorbolt.json in it. Empty input or "." = the
// current directory, where the config's "app" comes first. Returns "" when
// nothing is found; `tried` lists what was probed.
std::filesystem::path startResolveApp(const std::filesystem::path& input,
                                      std::vector<std::string>& tried);

// The path without the separators at its end ("/" stays). Only for a path that leads to no
// app as spelled: the spelling names the state folder.
std::filesystem::path withoutTrailingSeparator(std::filesystem::path path);

// Where `start` keeps the paired identity ({id, token, server, path}) of the
// app binary `runPath` (as returned by startResolveApp).
std::filesystem::path startIdentityFile(const std::filesystem::path& runPath);

// Exit status of `start` when another `anchorbolt start` already supervises
// the same app. Autostart entries tell their service manager not to retry it.
constexpr int kStartExitAlreadyRunning = 3;
