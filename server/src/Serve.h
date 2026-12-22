#pragma once

#include <string>
#include <vector>

// `anchorbolt-server serve` entry point — fleet server. Receives heartbeats and
// thumbnails pushed by `anchorbolt start --server`, stores them under a data
// directory, and serves a live thumbnail-wall dashboard over HTTP.
int cmdServe(const std::vector<std::string>& args);

// `serve --e2e-preview`: the dashboard also starts the E2E Worker and runs
// the E2E core's known-answer test in it (docs/ARCHITECTURE.md "E2E
// preview: the Worker"). A preview: the name is not final and nothing about
// it is promised to stay. Named here only; the help and serve use this.
constexpr const char* kE2ePreviewFlag = "--e2e-preview";

// `anchorbolt-server approvals` — list / approve / deny queued mutating calls on the
// server machine (same --data directory as the running serve).
int cmdApprovals(const std::vector<std::string>& args);
