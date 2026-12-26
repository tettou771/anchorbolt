#pragma once

#include <TrussC.h>

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace appreply {

// Deeper than real replies: two levels per TrussC node fit 256 nested nodes.
// At -O2 recursive Json copies, dumps and walks use about 160 bytes per level
// (about 85 KB at 512), within our smallest secondary-thread stack (512 KB on macOS).
constexpr int kMaxDepth = 512;
using Problems = std::vector<std::string>;

// Invalid text returns discarded. Over-deep fields are absent; no deep tree
// is built, including for a root array. Shallow replies are unchanged.
tc::Json parse(const std::string& text) noexcept;
uint64_t depthDrops() noexcept;

struct Health {
    int64_t pid = 0;
    std::string toolLevel;
    std::string version;
};
Health readHealth(const tc::Json& h, Problems& problems);
bool keepsCaptureConnections(const std::string& version) noexcept;

struct ToolSet {
    bool status = false, alerts = false, control = false, listWindows = false;
    std::set<std::string> windowTools;
};
std::optional<ToolSet> readToolsList(const tc::Json& result, Problems& problems);
std::vector<std::string> readAlerts(const tc::Json& reply, Problems& problems);

struct Status {
    std::vector<std::string> images;
    bool hasContent = false;
};
Status readStatus(const tc::Json& reply, Problems& problems);
std::vector<int64_t> readWindowList(const tc::Json& reply);
int toolsListRetrySec(int failures);

// Not in the help: app reply parsing without an app or network connection.
int cmdSelftest(const std::vector<std::string>& args);

}  // namespace appreply
