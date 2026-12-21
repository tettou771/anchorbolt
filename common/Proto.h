#pragma once

// The one protocol number between `anchorbolt start` (venue) and
// `anchorbolt-server serve`, for every venue -> server request: records,
// image records, logs, control polls and live frames.
//
// 0 = development: the wire is not frozen yet, so a venue and a server talk
// only when both run the same AnchorBolt version (Version.h). Every request
// says proto 0 and the venue's version (JSON bodies: "proto" and "version";
// raw image / frame bodies: the headers below). The server answers anything
// else with HTTP 400 and mismatchText(). A numbered, versioned protocol comes
// later.

#include "common/Version.h"

#include <cstdlib>
#include <string>

namespace proto {

constexpr int kProto = 0;

// For the endpoints whose body is a raw JPEG.
inline const char* const kHdrProto   = "X-Anchorbolt-Proto";
inline const char* const kHdrVersion = "X-Anchorbolt-Version";

// The version this venue reports. ANCHORBOLT_TEST_VERSION replaces it: a TEST
// HOOK ONLY (the smokes use it to play a venue of another version); ignored
// unless set.
inline std::string venueVersion() {
    const char* v = std::getenv("ANCHORBOLT_TEST_VERSION");
    return v && *v ? std::string(v) : std::string(kAnchorboltVersion);
}

// The server's 400 body on a mismatch. venueProto / venueVer: what the
// request said, "" = nothing. The venue tells a mismatch from other 400s by
// isMismatch().
inline const char* const kMismatchMark = "AnchorBolt version mismatch";

inline std::string mismatchText(const std::string& venueProto, const std::string& venueVer) {
    return std::string(kMismatchMark) + ": this venue (`anchorbolt start`) runs " +
           (venueVer.empty() ? std::string("an unknown AnchorBolt version") : "AnchorBolt " + venueVer) +
           " (protocol " + (venueProto.empty() ? std::string("not given") : venueProto) +
           "), this fleet server (`anchorbolt-server serve`) runs AnchorBolt " + kAnchorboltVersion +
           " (protocol " + std::to_string(kProto) + "). Run the same AnchorBolt version on both sides.\n";
}

// Venue side: the server refuses our protocol or version. A 404 is a server
// without the endpoint; a 400 that names AnchorBolt is a mismatch answer
// (ours above, or a server of another version saying the same in its words).
inline bool isMismatch(int status, const std::string& body) {
    return status == 404 || (status == 400 && body.find("AnchorBolt") != std::string::npos);
}

}  // namespace proto
