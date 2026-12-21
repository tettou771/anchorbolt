#pragma once

// The one protocol number between `anchorbolt start` (venue) and
// `anchorbolt-server serve`, for every venue -> server request under
// /api/v/: pair, whoami, records, log, control and live. The full wire is in
// docs/PROTOCOL.md.
//
// 0 = development: the wire is not frozen yet, so a venue and a server talk
// only when both run the same AnchorBolt version (Version.h). Every request
// says proto 0 and the venue's version: JSON bodies in "proto" and
// "version", framed bodies (Frames.h) in the first item's header. Every
// reply is JSON and carries "proto". An error is
//   {"ok": false, "error": "<code>", "message": "<text for people>",
//    "proto": 0, "version": "<server version>"}
// and the venue tells a version mismatch only by error == "version_mismatch".
// A numbered, versioned protocol comes later.

#include "common/Version.h"

#include <cstdlib>
#include <string>

namespace proto {

constexpr int kProto = 0;

// Every venue request path starts with this.
inline const char* const kPrefix = "/api/v/";

// Error codes (the "error" field of an error reply).
inline const char* const kErrVersionMismatch = "version_mismatch";
inline const char* const kErrUnauthorized    = "unauthorized";
inline const char* const kErrBadRequest      = "bad_request";
inline const char* const kErrMediaType       = "unsupported_media_type";
inline const char* const kErrTooLarge        = "too_large";
inline const char* const kErrStorageFull     = "storage_full";
inline const char* const kErrUnknownLogSrc   = "unknown_log_source";
inline const char* const kErrRateLimited     = "rate_limited";
inline const char* const kErrServerError     = "server_error";
inline const char* const kErrNotFound        = "not_found";
inline const char* const kErrLogMoved        = "log_moved";

// The version this venue reports. ANCHORBOLT_TEST_VERSION replaces it: a TEST
// HOOK ONLY (the smokes use it to play a venue of another version); ignored
// unless set.
inline std::string venueVersion() {
    const char* v = std::getenv("ANCHORBOLT_TEST_VERSION");
    return v && *v ? std::string(v) : std::string(kAnchorboltVersion);
}

// The "message" of a version_mismatch error. venueProto / venueVer: what the
// request said, "" = nothing.
inline std::string mismatchText(const std::string& venueProto, const std::string& venueVer) {
    return std::string("AnchorBolt version mismatch: this venue (`anchorbolt start`) runs ") +
           (venueVer.empty() ? std::string("an unknown AnchorBolt version") : "AnchorBolt " + venueVer) +
           " (protocol " + (venueProto.empty() ? std::string("not given") : venueProto) +
           "), this fleet server (`anchorbolt-server serve`) runs AnchorBolt " + kAnchorboltVersion +
           " (protocol " + std::to_string(kProto) + "). Run the same AnchorBolt version on both sides.";
}

// An app id (also a status image name and a record kind): it becomes a
// directory name on both sides. [A-Za-z0-9._-]{1,64}, not "." or "..".
inline bool validId(const std::string& id) {
    if (id.empty() || id.size() > 64) return false;
    for (char c : id) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '-' || c == '_' || c == '.';
        if (!ok) return false;
    }
    return id != "." && id != "..";
}

// The venue's word for a 404 on a venue endpoint: the server has no /api/v
// (an older AnchorBolt, or the URL is not a fleet server).
inline const char* const kNoVenueApi =
    "this server has no /api/v venue endpoints: it runs an older AnchorBolt, or --server is not a fleet server";

}  // namespace proto
