#pragma once

// Remote desktop detection, the part without OS calls: from a tool's output or
// a registry value to an ID (sanitize() then checks its pattern), and the line
// start logs about a scan. Checked by `anchorbolt remote-desktop-selftest`.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace rdesk {

std::string trim(std::string s);
std::string firstLine(const std::string& out);
std::string stripAnsi(const std::string& s);

constexpr std::size_t kRunOutputCap = 16 * 1024;   // bytes kept from a command's stdout

// How one command of a tool ended.
struct RunResult {
    enum Kind { Exited, Signaled, TimedOut, NotExecutable, NotStarted, NoWorkDir } kind = NotStarted;
    long code = 0;   // exit status, signal number or the OS's error number
    bool ok() const;
};

// The first non-empty line of a run that ended well, else "".
std::string answerLine(const RunResult& result, const std::string& out);
// `teamviewer info` (Linux): "" for what it does not say.
struct TeamViewerInfo { std::string id, version; };
TeamViewerInfo parseTeamViewerInfo(const std::string& out);
// ClientID as the Windows registry holds it: a REG_DWORD other than 0, else "".
std::string teamViewerRegistryId(unsigned long type, std::uint32_t value);
// Why a command gave no ID. Never carries any of its output.
std::string noIdReason(const RunResult& result, const std::string& out);

// What the scan found out about one tool, without the ID.
struct Finding {
    std::string tool;
    bool found = false;
    bool hasId = false;
    std::string reason;   // why there is no ID ("" when there is one, or none to read)
};
std::string scanSummary(const std::vector<Finding>& findings);
int cmdSelftest(const std::vector<std::string>& args);

} // namespace rdesk
