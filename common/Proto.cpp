#include "common/Proto.h"
#include "common/JsonSafe.h"

#include <algorithm>
#include <cstdlib>
#include <tuple>

using namespace std;
using namespace tc;

namespace proto {

bool Number::operator==(const Number& other) const {
    return major == other.major && minor == other.minor;
}
bool Number::operator<(const Number& other) const {
    return tie(major, minor) < tie(other.major, other.minor);
}

optional<Number> parse(string_view text) {
    auto dot = text.find('.');
    if (dot == string_view::npos) return nullopt;
    auto part = [](string_view s) -> optional<int> {
        if (s.empty() || s.size() > 5 || (s.size() > 1 && s[0] == '0')) return nullopt;
        int n = 0;
        for (char c : s) {
            if (c < '0' || c > '9') return nullopt;
            n = n * 10 + c - '0';
        }
        return n;
    };
    auto major = part(text.substr(0, dot)), minor = part(text.substr(dot + 1));
    if (!major || !minor) return nullopt;
    return Number{*major, *minor};
}

string to_string(Number number) {
    return std::to_string(number.major) + "." + std::to_string(number.minor);
}
optional<Number> readNumber(const Json& j, const char* key) {
    if (!j.is_object()) return nullopt;
    auto it = j.find(key);
    if (it == j.end() || !it->is_string()) return nullopt;
    return parse(it->get_ref<const string&>());
}
optional<Range> overlap(Range a, Range b) {
    Range r{max(a.min, b.min), min(a.max, b.max)};
    if (!a.valid() || !b.valid() || !r.valid()) return nullopt;
    return r;
}
string to_string(Range range) {
    return to_string(range.min) + (range.min == range.max ? "" : " to " + to_string(range.max));
}
optional<Range> readRange(const Json& j) {
    auto lo = readNumber(j, "protoMin"), hi = readNumber(j, "protoMax");
    if (!lo || !hi || *hi < *lo) return nullopt;
    return Range{*lo, *hi};
}
optional<Range> parseRange(string_view text) {
    auto dash = text.find('-');
    if (dash == string_view::npos) return nullopt;
    auto lo = parse(text.substr(0, dash)), hi = parse(text.substr(dash + 1));
    if (!lo || !hi || *hi < *lo) return nullopt;
    return Range{*lo, *hi};
}
optional<Range> withMin(Range range, string_view text) {
    auto lo = parse(text);
    if (!range.valid() || !lo || !range.contains(*lo)) return nullopt;
    return Range{*lo, range.max};
}
const Range& processRange() {
    static const Range range = [] {
        if (const char* value = getenv("ANCHORBOLT_TEST_PROTO_RANGE"))
            if (auto r = parseRange(value)) return *r;
        return Range{*parse(kProtoMin), *parse(kProtoMax)};
    }();
    return range;
}

Json fields(Range range, Number number) {
    return {{"proto", to_string(number)}, {"protoMin", to_string(range.min)},
            {"protoMax", to_string(range.max)}};
}
optional<Number> replyNumber(const Json& reply, Range own) {
    auto n = readNumber(reply, "proto");
    auto range = readRange(reply);
    if (!n || !range || !range->contains(*n) || !own.contains(*n)) return nullopt;
    return n;
}

static string asciiText(string_view text) {
    string result(text.substr(0, 32));
    for (char& c : result)
        if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7e) c = '?';
    return result;
}
string testRangeError(string_view text) {
    if (parseRange(text)) return "";
    return "ANCHORBOLT_TEST_PROTO_RANGE must be <min>-<max>, such as 0.15-0.16, got '" +
           asciiText(text) + "'";
}
string testRangeError() {
    const char* value = getenv("ANCHORBOLT_TEST_PROTO_RANGE");
    return value ? testRangeError(value) : "";
}

// Values from the network are bounded before they go into operator messages.
string fieldText(const Json& j, const char* key) {
    if (!j.is_object()) return "";
    auto it = j.find(key);
    if (it == j.end()) return "";
    if (it->is_string())
        return asciiText(jsafe::shown(Json(it->get_ref<const string&>().substr(0, 32))));
    return asciiText(jsafe::shown(*it));
}
string versionField(const Json& j) {
    if (!j.is_object()) return "";
    auto it = j.find("version");
    if (it == j.end() || !it->is_string()) return "";
    return asciiText(it->get_ref<const string&>());
}
static string logText(string text, size_t limit) {
    text.resize(min(text.size(), limit));
    for (char& c : text)   // one log line, whatever the peer sent
        if ((unsigned char)c < 0x20 || c == 0x7f) c = '?';
    return text;
}
static string versionText(const Json& j) {
    string v = versionField(j);
    return v.empty() ? "an unknown AnchorBolt version" : "AnchorBolt " + v;
}

Decision checkRequest(const Json& request, Range server, Range build) {
    auto range = readRange(request);
    auto number = readNumber(request, "proto");
    auto common = range ? overlap(*range, server) : nullopt;
    Number replyProto = common ? common->max : server.max;
    Refusal reason = Refusal::Invalid;
    string speaks = "sent no valid protocol range";
    string advice = "Upgrade AnchorBolt on the venue.";
    if (request.is_object() && request.contains("proto") && !request["proto"].is_string()) {
        reason = Refusal::Development;
        speaks = "speaks the development protocol " + fieldText(request, "proto");
    } else if (range && number && range->contains(*number)) {
        if (common && server.contains(*number)) return {common->max, Refusal::None, "", replyProto};
        speaks = "speaks protocol " + to_string(*range);
        if (common) speaks += " and wrote this request in protocol " + to_string(*number);
        if (*number < server.min) {
            reason = common ? Refusal::Number : Refusal::TooOld;
            if (build.min < server.min && (common ? build.contains(*number) : bool(overlap(*range, build))))
                advice = "This server refuses protocols older than " + to_string(server.min) +
                         " (--proto-min): upgrade AnchorBolt on the venue, or lower --proto-min.";
        } else {
            reason = common ? Refusal::Number : Refusal::TooNew;
            advice = "Upgrade AnchorBolt on the fleet server.";
        }
    }
    if (reason == Refusal::Invalid && request.is_object()) {
        for (const char* key : {"proto", "protoMin", "protoMax"}) {
            auto it = request.find(key);
            if (it != request.end() && (it->is_array() || it->is_object()))
                speaks += " (" + string(key) + ": " + fieldText(request, key) + ")";
        }
    }
    string message = "AnchorBolt version mismatch: this venue (`anchorbolt start`, " + versionText(request) +
                     ") " + speaks + ", this fleet server (`anchorbolt-server serve`, AnchorBolt " +
                     kAnchorboltVersion + ") speaks protocol " + to_string(server) + ". " + advice;
    return {nullopt, reason, std::move(message), replyProto};
}

string venueMismatch(const Json& reply, Range venue) {
    if (!reply.is_object() || !reply.contains("proto") || !reply["proto"].is_number_integer()) {
        string message = logText(jsafe::str(reply, "message"), 1000);
        return message.empty() ? "AnchorBolt version mismatch" : message;
    }
    return "AnchorBolt version mismatch: this fleet server (`anchorbolt-server serve`, " + versionText(reply) +
           ") speaks the development protocol 0, this venue (`anchorbolt start`, AnchorBolt " +
           kAnchorboltVersion + ") speaks protocol " + to_string(venue) +
           ". Upgrade AnchorBolt on the fleet server.";
}

} // namespace proto
