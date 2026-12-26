#include "JsonSafe.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>

#if defined(__linux__) || defined(__APPLE__)
#include <pthread.h>
#endif

using namespace std;
using tc::Json;

namespace jsafe {
namespace {
string nested(int depth, int shape, bool closed = true) {
    string text, tail;
    for (int i = 0; i < depth; ++i) {
        bool object = shape == 1 || (shape == 2 && i % 2);
        text += object ? "{\"x\":" : "[";
        tail += object ? '}' : ']';
    }
    text += '0';
    if (closed) text.append(tail.rbegin(), tail.rend());
    return text;
}

int domDepth(const Json& value) {
    if (!value.is_structured()) return 0;
    int depth = 0;
    for (const auto& child : value) depth = max(depth, domDepth(child));
    return depth + 1;
}

Json generated(unsigned& state, int remaining) {
    state = state * 1664525u + 1013904223u;
    unsigned choice = state >> 24;
    if (!remaining || choice % 5 == 0) return choice % 2 ? Json("[\\\"{}]") : Json(choice);
    Json value = choice % 2 ? Json::array() : Json::object();
    for (unsigned i = 0; i < choice % 4; ++i) {
        Json child = generated(state, remaining - 1);
        if (value.is_array()) value.push_back(std::move(child));
        else value[to_string(i)] = std::move(child);
    }
    return value;
}

#if defined(__linux__) || defined(__APPLE__)
template<class F>
bool onSmallStack(F& run) {
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return false;
    int error = pthread_attr_setstacksize(&attr, 512 * 1024);
    pthread_t worker;
    if (!error) error = pthread_create(&worker, &attr, [](void* arg) -> void* {
        (*static_cast<F*>(arg))();
        return nullptr;
    }, &run);
    pthread_attr_destroy(&attr);
    if (error) return false;
    if (pthread_join(worker, nullptr) != 0) terminate();
    return true;
}
#endif
} // namespace

int cmdSelftest(const vector<string>& args) {
    if (!args.empty()) { cerr << "usage: json-selftest" << endl; return 1; }
    int checks = 0, fails = 0, skips = 0;
    auto expect = [&](const string& name, bool ok) {
        ++checks;
        if (!ok) ++fails;
        cout << (ok ? "ok " : "FAIL ") << name << endl;
    };
    for (int limit : {kMaxNesting, kMaxAppNesting, kMaxStoredNesting}) {
        for (int shape = 0; shape < 3; ++shape) {
            string label = to_string(limit) + "/" + to_string(shape);
            string text = nested(limit, shape), over = nested(limit + 1, shape);
            expect("at limit " + label, withinNesting(text, limit) && parse(text, limit) == Json::parse(text));
            expect("deeper input is malformed " + label, !withinNesting(over, limit) && parse(over, limit).is_discarded());
            bool threw = false;
            try { parseOrThrow(over, limit); }
            catch (const runtime_error& e) { threw = e.what() == "JSON nested deeper than " + to_string(limit) + " levels"; }
            expect("exception text " + label, threw);
        }
    }
    string siblings = "[[]";
    for (int i = 0; i < 10000; ++i) siblings += ",[]";
    siblings += ']';
    expect("siblings", withinNesting(siblings, 2) && parse(siblings, 2) == Json::parse(siblings));
    for (const string text : {"", "[", "{", "[0", "{\"x\":0", "[}", "][[0]]", "0 1", "\"unterminated", "1e9999", "\xff"}) {
        expect("malformed text", parse(text).is_discarded());
        string original, bounded;
        try { auto value = Json::parse(text); (void)value; } catch (const Json::exception& e) { original = e.what(); }
        try { parseOrThrow(text); } catch (const Json::exception& e) { bounded = e.what(); }
        expect("parser exception unchanged", !original.empty() && original == bounded);
    }
    for (const string text : {"null", "true", "false", "-12", "3.25", "\"a\"", "{}", "[]",
                             "{\"a\":1,\"a\":2}", R"(["[{}]", "\\\"[[[", "/*"])", "\xEF\xBB\xBF{}"}) {
        expect("accepted result unchanged", parse(text) == Json::parse(text) && parseOrThrow(text) == Json::parse(text));
    }
    expect("string brackets and escaped quotes", withinNesting(R"(["[{}]", "\\\"[[[", "/*"])", 1));
    expect("closing brackets do not lower depth below zero", !withinNesting("]][[0]]", 1));
    unsigned state = 42;
    bool agree = true;
    for (int i = 0; i < 300; ++i) {
        Json value = generated(state, 12);
        string text = value.dump();
        int depth = domDepth(value);
        for (int limit = 0; limit <= depth + 1; ++limit)
            agree = agree && withinNesting(text, limit) == (depth <= limit);
        agree = agree && parse(text) == value;
    }
    expect("generated document depths", agree);
    constexpr char alphabet[] = "[]{}\"\\/*,:0x \n\r\0";
    agree = true;
    int accepted[2] = {};
    for (int i = 0; i < 300000; ++i) {
        state = state * 1664525u + 1013904223u;
        string text((state >> 24) % 32, ' ');
        for (char& c : text) {
            state = state * 1664525u + 1013904223u;
            c = alphabet[(state >> 24) % (sizeof(alphabet) - 1)];
        }
        for (bool comments : {false, true}) {
            int depth = 0;
            auto callback = [&](int d, Json::parse_event_t event, Json&) {
                if (event == Json::parse_event_t::array_start || event == Json::parse_event_t::object_start)
                    depth = max(depth, d + 1);
                return true;
            };
            if (Json::parse(text, callback, false, comments).is_discarded()) continue;
            ++accepted[comments];
            for (int limit = 0; limit <= 4; ++limit)
                if (withinNesting(text, limit, comments) != (depth <= limit)) agree = false;
        }
    }
    expect("random text depths", agree && accepted[0] > 1000 && accepted[1] > 1000);
    for (int shape = 0; shape < 4; ++shape) {
        string text = nested(1000000, shape % 3, shape != 3);
        auto start = chrono::steady_clock::now();
        bool ok = !withinNesting(text, kMaxStoredNesting) && parse(text, kMaxStoredNesting).is_discarded();
        double seconds = chrono::duration<double>(chrono::steady_clock::now() - start).count();
        expect("million levels " + to_string(shape), ok && seconds < 2);
    }
    string comments = "/* [ { \" */ [ // ] } \"\n\"/*\", /* [[[ */ 0] // [";
    expect("comments", withinNesting(comments, 1, true) &&
           parseOrThrow(comments, 1, true) == Json::parse(comments, nullptr, true, true));
    expect("comments disabled", parse(comments).is_discarded());
    expect("line comment CR", parseOrThrow("// [\r[]", 1, true) == Json::array());
    string nulLine = string("//\0", 3) + nested(65, 0);
    bool refused = false;
    try { parseOrThrow(nulLine, 64, true); } catch (const runtime_error&) { refused = true; }
    expect("line comment NUL depth", !withinNesting(nulLine, 64, true) && refused &&
           domDepth(Json::parse(nulLine, nullptr, true, true)) == 65);
    string nulEnd = string("{}\0", 3) + nested(65, 0);
    for (bool comments : {false, true}) {
        expect("NUL ends input", withinNesting(nulEnd, 1, comments) &&
               !withinNesting(nulEnd, 0, comments) &&
               parseOrThrow(nulEnd, 1, comments) == Json::parse(nulEnd, nullptr, true, comments));
        for (const string text : {string("/*\0*/{}", 7), string("\"\0\"", 3)}) {
            bool invalid = false;
            try { parseOrThrow(text, 64, comments); } catch (const Json::parse_error&) { invalid = true; }
            expect("NUL in block comment or string", invalid && Json::parse(text, nullptr, false, comments).is_discarded());
        }
        string escaped = R"(["\u0000"])";
        expect("escaped NUL", withinNesting(escaped, 1, comments) &&
               parseOrThrow(escaped, 1, comments) == Json::array({string(1, '\0')}));
    }
    bool badComment = false;
    try { parseOrThrow("/* [", 1, true); } catch (const Json::parse_error&) { badComment = true; }
    expect("unterminated comment", badComment);
    int keys = 0;
    auto callback = [&](int, Json::parse_event_t event, Json&) {
        if (event == Json::parse_event_t::key) ++keys;
        return true;
    };
    string duplicate = R"({"x":1,"x":2})";
    expect("callback", parse(duplicate, kMaxNesting, callback) == Json::parse(duplicate) && keys == 2);
    keys = 0;
    expect("throwing callback", parseOrThrow(duplicate, kMaxNesting, false, callback) == Json::parse(duplicate) && keys == 2);
    istringstream input("skip [1,2]");
    string skip;
    input >> skip;
    expect("remaining stream", parse(input) == Json::array({1, 2}) && input.peek() == char_traits<char>::eof());
    istringstream withComments(comments);
    expect("throwing stream", parseOrThrow(withComments, 1, true) == Json::array({"/*", 0}));
    istringstream deep(nested(kMaxNesting + 1, 0));
    expect("deep stream", parse(deep).is_discarded());
    istringstream throwingDeep(nested(kMaxNesting + 1, 1));
    bool deepStream = false;
    try { parseOrThrow(throwingDeep); }
    catch (const runtime_error& e) { deepStream = string(e.what()) == "JSON nested deeper than 64 levels"; }
    expect("deep throwing stream", deepStream);
    istringstream empty;
    ifstream unopened;
    expect("empty and unopened streams", parse(empty).is_discarded() && parse(unopened).is_discarded());
    for (istream* stream : {static_cast<istream*>(&empty), static_cast<istream*>(&unopened)}) {
        bool threw = false;
        try { parseOrThrow(*stream); } catch (const Json::parse_error&) { threw = true; }
        expect("empty throwing stream", threw);
    }
    istringstream cbStream(duplicate), cbThrowStream(duplicate);
    keys = 0;
    expect("stream callbacks", parse(cbStream, kMaxNesting, callback) == Json::parse(duplicate) &&
           parseOrThrow(cbThrowStream, kMaxNesting, false, callback) == Json::parse(duplicate) && keys == 4);
    expect("shown containers", shown(Json::array()) == "(array)" && shown(Json::object()) == "(object)");
    for (const Json value : {Json(), Json(true), Json(42), Json(1.25), Json("a\"b")})
        expect("shown scalar", shown(value) == value.dump());
    expect("shown UTF-8", shown(Json(string(1, char(0xff)))) == "\"\xef\xbf\xbd\"");
    for (int depth : {kMaxStoredNesting, 2 * kMaxStoredNesting}) {
        for (int shape = 0; shape < 3; ++shape) {
#if !defined(__OPTIMIZE__) && !(defined(_MSC_VER) && !defined(_DEBUG))
            if (depth > kMaxStoredNesting) { ++skips; continue; }
#endif
            bool ok = false;
            auto run = [&] {
                try {
                    string text = nested(depth, shape);
                    Json value = parse(text, depth);
                    string compact = value.dump(), pretty = value.dump(2);
                    Json copy = value;
                    ok = compact == text && !pretty.empty() && copy == value &&
                         parseOrThrow(pretty, depth) == value;
                } catch (...) { ok = false; }
            };
            string label = to_string(depth) + "/" + to_string(shape);
#if defined(__linux__) || defined(__APPLE__)
            bool ran = onSmallStack(run);
            expect("512 KiB stack " + label, ran && ok);
#else
            thread worker(run);
            worker.join();
            expect("thread " + label, ok);
#endif
        }
    }
    if (skips) cout << "json-selftest: " << skips << " checks skipped" << endl;
    if (fails) {
        cerr << "json-selftest: " << fails << " of " << checks << " checks failed" << endl;
        return 1;
    }
    cout << "json-selftest: all " << checks << " checks passed" << endl;
    return 0;
}
} // namespace jsafe
