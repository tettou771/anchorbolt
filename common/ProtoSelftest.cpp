#include "common/Proto.h"

#include <iostream>

using namespace std;
using namespace tc;

namespace proto {

int cmdSelftest(const vector<string>&) {
    int checks = 0, fails = 0;
    auto expect = [&](const string& what, bool ok) {
        ++checks;
        if (!ok) { ++fails; cerr << "FAIL " << what << endl; }
    };
    for (const string s : {"0.0", "0.9", "0.10", "0.15", "1.0", "12345.99999", "99999.0"}) {
        auto n = parse(s);
        expect("parse " + s, n && to_string(*n) == s);
    }
    expect("numeric minor ordering", *parse("0.9") < *parse("0.10"));
    expect("numeric major ordering", *parse("9.99999") < *parse("10.0"));
    for (const string s : {"", "0", "0.", ".15", "0.15.1", "00.15", "0.015", "+0.15",
                           " 0.15", "0.15 ", "0x1", "100000.15", "0.100000", "-0.15",
                           "0.-15", "0.+15", "0.1e2", "0.15\n", "a.15", "0.a"})
        expect("reject number '" + s + "'", !parse(s));
    expect("reject embedded NUL", !parse(string("0.15\0", 5)));
    const vector<Json> nonStrings = {0, 15, -1, 0.15, nullptr, true, false, Json::array(),
                                      Json::array({"0.15"}), Json::object()};
    for (const auto& value : nonStrings)
        expect("reject JSON number " + value.dump(), !readNumber(Json{{"proto", value}}, "proto"));
    expect("missing number", !readNumber(Json::object(), "proto"));
    expect("non-object number", !readNumber(Json::array(), "proto"));

    auto range = [](const char* text) { return *parseRange(text); };
    Range own = range("0.14-0.16"), build = own;
    expect("single range text", to_string(range("0.15-0.15")) == "0.15");
    expect("wide range text", to_string(own) == "0.14 to 0.16");
    expect("reversed range invalid", !Range{*parse("0.16"), *parse("0.14")}.valid());
    expect("contains both ends", own.contains(own.min) && own.contains(own.max));
    expect("reject outside range", !own.contains(*parse("0.13")) && !own.contains(*parse("0.17")));

    struct OverlapCase { const char* a; const char* b; const char* common; };
    for (auto c : vector<OverlapCase>{
             {"0.15-0.15", "0.15-0.15", "0.15-0.15"},
             {"0.13-0.15", "0.14-0.16", "0.14-0.15"},
             {"0.14-0.16", "0.13-0.15", "0.14-0.15"},
             {"0.13-0.15", "0.15-0.17", "0.15-0.15"},
             {"0.15-0.17", "0.13-0.15", "0.15-0.15"},
             {"0.13-0.17", "0.14-0.16", "0.14-0.16"},
             {"0.14-0.16", "0.13-0.17", "0.14-0.16"},
             {"0.13-0.14", "0.15-0.16", nullptr},
             {"0.15-0.16", "0.13-0.14", nullptr},
             {"0.8-0.10", "0.9-0.11", "0.9-0.10"},
             {"0.9-0.9", "0.10-0.10", nullptr}}) {
        Range a = range(c.a), b = range(c.b);
        auto common = overlap(a, b);
        auto decision = checkRequest(fields(a, a.min), b, b);
        string label = string(c.a) + " / " + c.b;
        expect("overlap " + label, c.common ? common && to_string(*common) == to_string(range(c.common))
                                             : !common);
        expect("choose upper end " + label, c.common ? decision.number == optional<Number>(range(c.common).max)
                                                      : !decision.number);
        expect("reply number " + label, decision.replyProto == (c.common ? range(c.common).max : b.max));
    }
    expect("invalid overlap", !overlap(Range{own.max, own.min}, own));
    expect("invalid overlap other side", !overlap(own, Range{own.max, own.min}));

    for (const string s : {"0.15-0.15", "0.14-0.16", "0.9-0.10", "1.0-2.0"})
        expect("test hook " + s, parseRange(s).has_value());
    for (const string s : {"", "0.15", "-", "0.15-", "-0.15", "0.16-0.14", "0.15-0.16-0.17",
                           "0.015-0.16", "0.14-00.16", " 0.14-0.16", "0.14-0.16 ", "0.14 -0.16",
                           "0.14-0.100000"})
        expect("reject test hook '" + s + "'", !parseRange(s));
    for (const string s : {"0.14", "0.15", "0.16"}) {
        auto raised = withMin(own, s);
        expect("--proto-min " + s, raised && raised->min == *parse(s) && raised->max == own.max);
    }
    for (const string s : {"", "0.13", "0.17", "0.015", "0.15-0.16", " 0.15", "100000.0"})
        expect("reject --proto-min '" + s + "'", !withMin(own, s));
    expect("--proto-min numeric order", withMin(range("0.9-0.11"), "0.10").has_value());
    expect("--proto-min invalid range", !withMin(Range{own.max, own.min}, "0.15"));

    Json request = fields(own, own.min);
    request["version"] = kAnchorboltVersion;
    auto accepted = [&](const Json& j) { return checkRequest(j, own, build).number == optional<Number>(own.max); };
    expect("request accepted", accepted(request));
    expect("three string fields", request["proto"].is_string() && request["protoMin"].is_string() &&
                                  request["protoMax"].is_string());
    for (const char* key : {"proto", "protoMin", "protoMax"}) {
        Json j = request;
        j.erase(key);
        auto missing = checkRequest(j, own, build);
        expect(string("missing ") + key, !missing.number && missing.reason == Refusal::Invalid &&
               missing.message.find("sent no valid protocol range") != string::npos);
        for (const auto& value : nonStrings) {
            j = request;
            j[key] = value;
            expect(string("non-string ") + key + " " + value.dump(), !checkRequest(j, own, build).number);
        }
        j = request;
        j[key] = "0.015";
        auto malformed = checkRequest(j, own, build);
        expect(string("malformed ") + key, !malformed.number && malformed.reason == Refusal::Invalid &&
               malformed.message.find("sent no valid protocol range") != string::npos);
    }
    Json j = request;
    j["protoMin"] = "0.17";
    expect("reversed request range", !checkRequest(j, own, build).number);
    for (const char* outside : {"0.13", "0.17"}) {
        j = request;
        j["proto"] = outside;
        expect(string("request number outside range ") + outside, !checkRequest(j, own, build).number);
    }
    j = request;
    j.erase("version");
    expect("no version accepted", accepted(j));
    for (const auto& version : vector<Json>{"0.1.0", "9.0.0", 0, nullptr, false, Json::array(), Json::object()}) {
        j["version"] = version;
        expect("any version accepted " + version.dump(), accepted(j));
    }
    j["unknown"] = Json::array({1, "extra"});
    expect("unknown fields ignored", accepted(j));
    expect("non-object request", !checkRequest(Json::array(), own, build).number);
    j = fields(range("0.14-0.15"), *parse("0.14"));
    j["proto"] = "bad";
    auto invalidNumber = checkRequest(j, own, build);
    expect("error uses overlap when range was read", !invalidNumber.number && invalidNumber.replyProto == *parse("0.15"));
    j.erase("protoMin");
    expect("unread range uses server max", checkRequest(j, own, build).replyProto == own.max);

    const auto wider = range("0.13-0.17");
    for (const char* n : {"0.14", "0.15", "0.16"})
        expect(string("reply accepted ") + n, replyNumber(fields(wider, *parse(n)), own) == parse(n));
    for (const char* n : {"0.13", "0.17"})
        expect(string("reply outside venue range ") + n, !replyNumber(fields(wider, *parse(n)), own));
    for (const char* key : {"proto", "protoMin", "protoMax"}) {
        j = fields(own, own.min);
        j.erase(key);
        expect(string("missing reply ") + key, !replyNumber(j, own));
        for (const auto& value : nonStrings) {
            j = fields(own, own.min);
            j[key] = value;
            expect(string("non-string reply ") + key + " " + value.dump(), !replyNumber(j, own));
        }
        for (const char* malformed : {"0.015", "0", "bad"}) {
            j = fields(own, own.min);
            j[key] = malformed;
            expect(string("malformed reply ") + key + " " + malformed, !replyNumber(j, own));
        }
    }
    for (const char* n : {"0.14", "0.16"})
        expect(string("reply outside own bounds ") + n,
               !replyNumber(fields(range("0.15-0.15"), *parse(n)), own));
    expect("reversed reply bounds", !replyNumber(fields(Range{own.max, own.min}, own.min), own));
    expect("non-object reply", !replyNumber(nullptr, own));
    expect("reply needs bounds too", !replyNumber(Json{{"proto", "0.15"}, {"unknown", false}}, own));
    j = fields(own, own.min);
    j["unknown"] = false;
    expect("reply ignores unknown fields", replyNumber(j, own) == optional<Number>(own.min));

    const string prefix = "AnchorBolt version mismatch: this venue (`anchorbolt start`, ";
    const string serverText = string(", this fleet server (`anchorbolt-server serve`, AnchorBolt ") + kAnchorboltVersion +
                              ") speaks protocol ";
    const string upgradeVenue = "Upgrade AnchorBolt on the venue.";
    const string upgradeServer = "Upgrade AnchorBolt on the fleet server.";
    auto message = [&](Json req, Range server, Range original, Refusal reason,
                       const string& venueText, const string& advice, const string& version = "AnchorBolt 0.1.0") {
        req["version"] = "0.1.0";
        if (version == "an unknown AnchorBolt version") req.erase("version");
        auto d = checkRequest(req, server, original);
        expect("message: " + venueText + " / " + advice, !d.number && d.reason == reason &&
               d.message == prefix + version + ") " + venueText + serverText + to_string(server) + ". " + advice);
    };
    auto old = range("0.12-0.13"), newer = range("0.17-0.18");
    message(fields(old, old.min), own, build, Refusal::TooOld, "speaks protocol 0.12 to 0.13", upgradeVenue);
    message(fields(newer, newer.min), own, build, Refusal::TooNew, "speaks protocol 0.17 to 0.18", upgradeServer);
    auto single = range("0.14-0.14"), raised = *withMin(own, "0.15");
    message(fields(single, single.min), raised, build, Refusal::TooOld, "speaks protocol 0.14",
            "This server refuses protocols older than 0.15 (--proto-min): upgrade AnchorBolt on the venue, or lower --proto-min.");
    message(fields(old, old.min), raised, build, Refusal::TooOld, "speaks protocol 0.12 to 0.13", upgradeVenue);
    for (const auto& value : nonStrings)
        message(Json{{"proto", value}}, own, build, Refusal::Development,
                "speaks the development protocol " + value.dump(), upgradeVenue);
    message(Json::object(), own, build, Refusal::Invalid, "sent no valid protocol range", upgradeVenue);
    j = request;
    j["proto"] = "broken";
    message(j, own, build, Refusal::Invalid, "sent no valid protocol range", upgradeVenue);
    message(fields(old, old.min), own, build, Refusal::TooOld, "speaks protocol 0.12 to 0.13", upgradeVenue,
            "an unknown AnchorBolt version");
    j = {{"proto", string(100, 'p')}, {"version", string(100, 'v')},
         {"protoMin", string(100, 'l')}, {"protoMax", string(100, 'h')}};
    for (const char* key : {"proto", "version", "protoMin", "protoMax"})
        expect(string("cap reported ") + key, fieldText(j, key).size() == 32);
    auto bad = checkRequest(j, own, build);
    expect("cap version in message", bad.message.find(string(32, 'v')) != string::npos &&
                                     bad.message.find(string(33, 'v')) == string::npos);
    j["version"] = "0.1\n0\t";
    bad = checkRequest(j, own, build);
    expect("control characters in message", bad.message.find("AnchorBolt 0.1?0?)") != string::npos);
    j["proto"] = Json::array({string(100, 'p')});
    bad = checkRequest(j, own, build);
    expect("cap development protocol in message", bad.message.find(string(31, 'p')) == string::npos);

    for (const string version : {"0.13.0", ""}) {
        Json reply = {{"proto", 0}, {"error", kErrVersionMismatch}};
        if (!version.empty()) reply["version"] = version;
        string expected = "AnchorBolt version mismatch: this fleet server (`anchorbolt-server serve`, " +
                          (version.empty() ? "an unknown AnchorBolt version" : "AnchorBolt " + version) +
                          ") speaks the development protocol 0, this venue (`anchorbolt start`, AnchorBolt " +
                          kAnchorboltVersion + ") speaks protocol 0.14 to 0.16. " + upgradeServer;
        reply["message"] = "server message";
        expect("integer zero server message " + version, venueMismatch(reply, own) == expected);
        reply.update(fields(own, own.min));
        reply["proto"] = 0;
        expect("integer with valid range server message " + version, venueMismatch(reply, own) == expected);
    }
    j = fields(own, own.max);
    j["message"] = "server message";
    expect("valid range server message", venueMismatch(j, own) == "server message");
    j.erase("proto");
    expect("no proto server message", venueMismatch(j, own) == "server message");
    j["proto"] = to_string(own.max);
    j["protoMin"] = "bad";
    expect("malformed range server message", venueMismatch(j, own) == "server message");
    for (const auto& value : vector<Json>{"0", 0.0, true, nullptr, Json::array(), Json::object()}) {
        j["proto"] = value;
        expect("non-integer server message " + value.dump(), venueMismatch(j, own) == "server message");
    }
    j = fields(own, own.max);
    j["message"] = "";
    expect("empty server message", venueMismatch(j, own) == "AnchorBolt version mismatch");
    j.erase("message");
    expect("missing server message", venueMismatch(j, own) == "AnchorBolt version mismatch");
    j["message"] = string(1001, 'm');
    expect("cap server message", venueMismatch(j, own) == string(1000, 'm'));
    string controls;
    for (char c = 0; c < 0x20; ++c) controls += c;
    controls += char(0x7f);
    j["message"] = "before" + controls + "after";
    expect("sanitize server message", venueMismatch(j, own) == "before" + string(33, '?') + "after");
    expect("malformed server range", !readRange(Json{{"protoMin", "0.15"}, {"protoMax", 0}}));
    expect("reversed server range", !readRange(Json{{"protoMin", "0.16"}, {"protoMax", "0.14"}}));
    expect("valid server range", readRange(fields(own, own.max)).has_value());

    cout << "proto-selftest: " << checks - fails << " passed, " << fails << " failed" << endl;
    return fails ? 1 : 0;
}

} // namespace proto
