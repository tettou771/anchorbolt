#pragma once

#include <string>
#include <vector>

// `anchorbolt deploy <repo> [dir]` — bring an app onto this machine: clone the
// repository, fetch the TrussC version and addons it pins, and build it. For
// an SSH URL a per-repository deploy key is created on this machine first and
// its public half is printed for the repository's settings.
int cmdDeploy(const std::vector<std::string>& args);

// `anchorbolt where` — list every place anchorbolt has written on this
// machine (identities, logs, deploy keys, the serve pointer).
int cmdWhere(const std::vector<std::string>& args);
