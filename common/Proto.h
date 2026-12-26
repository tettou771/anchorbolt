#pragma once

// Protocol ranges between `anchorbolt start` (venue) and
// `anchorbolt-server serve`, on every /api/v/ request: pair, whoami,
// records, log, control and live. Requests need three valid numbers with
// protoMin <= proto <= protoMax, overlapping ranges, and proto inside the
// server's range. Accepted replies choose the overlap's upper end; otherwise
// the server returns version_mismatch.
// The number is the 0.<minor> of the AnchorBolt version that first speaks
// that wire. A version that does not change the wire keeps the number.
// Today every wire change raises both kProtoMin and kProtoMax.
//
// Requests carry string fields proto, protoMin, protoMax and version in
// JSON bodies, or the first item's header of framed bodies (Frames.h).
// Until a reply chooses a number, the venue writes requests in protoMin.
// Valid replies choose the number regardless of status, except that
// version_mismatch resets the venue to protoMin.
// Every reply is JSON with proto, protoMin and protoMax; proto is the upper
// overlap when the request's range overlaps, else the server's protoMax. Errors also carry
// ok:false, error, message and version. Only error == "version_mismatch"
// identifies a mismatch; AnchorBolt versions do not decide compatibility.

#include "common/Version.h"

#include <TrussC.h>  // tc::Json
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace proto {

inline constexpr const char* kProtoMin = "0.16";
inline constexpr const char* kProtoMax = "0.16";

struct Number {
    int major = 0, minor = 0;
    bool operator==(const Number& other) const;
    bool operator!=(const Number& other) const { return !(*this == other); }
    bool operator<(const Number& other) const;
    bool operator<=(const Number& other) const { return !(other < *this); }
};
std::optional<Number> parse(std::string_view text);
std::string to_string(Number number);
std::optional<Number> readNumber(const tc::Json& j, const char* key);

struct Range {
    Number min, max;
    bool valid() const { return min <= max; }
    bool contains(Number number) const { return min <= number && number <= max; }
};
std::optional<Range> overlap(Range a, Range b);
std::string to_string(Range range);
std::optional<Range> readRange(const tc::Json& j);
std::optional<Range> parseRange(std::string_view text);
std::optional<Range> withMin(Range range, std::string_view text);
// ANCHORBOLT_TEST_PROTO_RANGE is a TEST HOOK ONLY; read once per process.
const Range& processRange();
// Unset is fine; a set test hook must be a valid range, including at startup.
std::string testRangeError(std::string_view text);
std::string testRangeError();

tc::Json fields(Range range, Number number);
std::optional<Number> replyNumber(const tc::Json& reply, Range own);

enum class Refusal { None, Development, Invalid, TooOld, TooNew, Number };
struct Decision {
    std::optional<Number> number;
    Refusal reason = Refusal::None;
    std::string message;
    Number replyProto;  // Overlap upper end, or server max when no range overlaps.
};
// build is the server's range before --proto-min (after the test hook).
Decision checkRequest(const tc::Json& request, Range server, Range build);
// At most 32 printable ASCII bytes; strings are bounded before JSON escaping.
std::string fieldText(const tc::Json& j, const char* key);
// A string version only, at most 32 bytes of printable ASCII.
std::string versionField(const tc::Json& j);
// Text for a version_mismatch reply; at most 1000 printable ASCII bytes of the
// server's message, on a single log line.
std::string venueMismatch(const tc::Json& reply, Range venue);
int cmdSelftest(const std::vector<std::string>& args);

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
