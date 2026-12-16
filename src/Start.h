#pragma once

#include <string>
#include <vector>

// `anchorbolt start` entry point — kiosk mode. The first positional argument
// is the app binary; the rest are options. Supervises the app until
// SIGINT/SIGTERM: spawn -> poll get_health over local MCP -> restart on exit
// or hang.
int cmdStart(const std::vector<std::string>& args);

// True only when stdin is an interactive terminal: isatty() on POSIX, a real
// console on Windows (not NUL, a pipe, or an MSYS pty). Prompts check this
// before blocking on getline.
bool stdinIsTty();
