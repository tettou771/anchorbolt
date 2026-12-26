#pragma once

#include <TrussC.h>
#include <string>
#include <vector>

namespace startimpl {

struct StartOptions;

std::string commandRefusal(const StartOptions& opt, const std::string& action);
tc::Json refusedGroups(const StartOptions& opt);
tc::Json commandCaps(const StartOptions& opt, bool hasControlTools, bool canReboot,
                     const std::string& mcpState);
std::string refusalNote(const StartOptions& opt);
int cmdDenySelftest(const std::vector<std::string>& args);

} // namespace startimpl
