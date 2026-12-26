#pragma once

#include <string>
#include <utility>
#include <vector>

// `anchorbolt-server serve` entry point — fleet server. Receives heartbeats and
// thumbnails pushed by `anchorbolt start --server`, stores them under a data
// directory, and serves a live thumbnail-wall dashboard over HTTP.
int cmdServe(const std::vector<std::string>& args);

// `anchorbolt-server approvals` — list / approve / deny queued mutating calls on the
// server machine (same --data directory as the running serve).
int cmdApprovals(const std::vector<std::string>& args);

// `anchorbolt-server relay-selftest` — tolerant command result readers.
int cmdRelaySelftest(const std::vector<std::string>& args);
// `anchorbolt-server control-selftest` — held control polls and command delivery.
int cmdControlSelftest(const std::vector<std::string>& args);
// Register every HTTP route without listening, writing files or starting threads.
std::vector<std::pair<std::string, std::string>> serveRoutesForSelftest();
