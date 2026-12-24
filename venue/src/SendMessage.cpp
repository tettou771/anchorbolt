#include "SendMessage.h"
#include "MessageText.h"
#include "Start.h"
#include "common/FileUtil.h"
#include "common/JsonSafe.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <random>
#include <regex>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <fcntl.h>
#include <io.h>
#pragma comment(lib, "shell32.lib")
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace std;
using tc::Json;
namespace fs = filesystem;

namespace msginbox {

bool create(const fs::path& dir, error_code& ec) {
    ec.clear();
#ifdef _WIN32
    fs::create_directory(dir, ec);
#else
    if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST)
        ec = error_code(errno, generic_category());
#endif
    if (ec) return false;
    if (fs::is_directory(dir, ec)) return true;
    if (!ec) ec = make_error_code(errc::not_a_directory);
    return false;
}

bool isMessageFile(const string& name) {
    return name.size() >= 9 && name.rfind("msg-", 0) == 0 &&
           name.compare(name.size() - 5, 5, ".json") == 0;
}

} // namespace msginbox

namespace {

constexpr size_t kStdinBytes = 64 * 1024;

int64_t unixMs() {
    return chrono::duration_cast<chrono::milliseconds>(
        chrono::system_clock::now().time_since_epoch()).count();
}

string pathText(const fs::path& path) {
    auto utf8 = path.u8string();
    return string(utf8.begin(), utf8.end());
}

unsigned long processId() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return (unsigned long)getpid();
#endif
}

bool supervisorFresh(double at, int64_t now) {
    return isfinite(at) && at > 0 && at >= now - 15000.0 && at <= now + 15000.0;
}

string messageName(int64_t at) {
    static thread_local mt19937 rng{random_device{}()};
    char name[80];
    snprintf(name, sizeof(name), "msg-%013lld-%lu-%04x.json",
             (long long)at, processId(), (unsigned)(rng() & 0xffff));
    return name;
}

Json message(int64_t at, const string& level, const string& text) {
    return Json{{"v", 1}, {"at", at}, {"level", level}, {"text", text}};
}

void printMessageHelp() {
    cout <<
        "USAGE\n"
        "  anchorbolt send-message [-p <path>] [--alert] [--] <text>...\n"
        "  anchorbolt send-message [-p <path>] [--alert] -\n"
        "\n"
        "Hands a message to this machine's 'anchorbolt start' for the app at <path>\n"
        "(project dir, .app bundle or binary, as for 'start -p'; default: the current\n"
        "directory). start records it as an event on the fleet server; an alert also\n"
        "goes to its notification destinations. Without a running start it waits and\n"
        "is sent, with its original time, when start runs.\n"
        "\n"
        "  --alert   an alert (counts on the dashboard's warning badge and is sent to\n"
        "            the notification destinations); default: a note (recorded and\n"
        "            shown, never sent to notification destinations)\n"
        "  --        everything after is the text (for text starting with '-')\n"
        "  -         read the text from stdin\n"
        "Text: one line, at most 1000 bytes of UTF-8. Line breaks and tabs become\n"
        "spaces; control characters are removed.\n"
        "\n"
        "Exit codes: 0 handed over (or queued, see stderr), 1 usage error,\n"
        "2 no paired app at <path>, 3 inbox full (too many unsent messages),\n"
        "4 text empty or too long after cleaning.\n";
}

#ifdef _WIN32
bool toUtf8(const wstring& in, string& out) {
    out.clear();
    if (in.empty()) return true;
    int n = WideCharToMultiByte(CP_UTF8, 0, in.data(), (int)in.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return false;
    out.resize(n);
    return WideCharToMultiByte(CP_UTF8, 0, in.data(), (int)in.size(), out.data(), n, nullptr, nullptr) == n;
}

bool wideArguments(vector<string>& args, vector<wstring>& wide) {
    int count = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!argv) return false;
    int start = 1;
    while (start < count && wstring(argv[start]) != L"send-message") ++start;
    bool ok = start < count;
    vector<string> converted;
    vector<wstring> original;
    for (int i = start + 1; ok && i < count; ++i) {
        string s;
        ok = toUtf8(argv[i], s);
        converted.push_back(s);
        original.push_back(argv[i]);
    }
    LocalFree(argv);
    if (ok) { args = move(converted); wide = move(original); }
    return ok;
}
#endif

// 0 = read, 1 = read/conversion failure, 4 = raw input too long.
int readText(string& text) {
#ifdef _WIN32
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    if (GetFileType(input) == FILE_TYPE_CHAR) {
        wstring wide;
        for (;;) {
            wchar_t buf[2048];
            DWORD n = 0;
            if (!ReadConsoleW(input, buf, 2048, &n, nullptr)) return 1;
            if (n == 0) break;
            size_t end = 0;
            while (end < n && buf[end] != L'\x1a') ++end;
            wide.append(buf, end);
            if (wide.size() > kStdinBytes) return 4;
            if (end < n) break;
        }
        if (!toUtf8(wide, text)) return 1;
        return text.size() > kStdinBytes ? 4 : 0;
    }
    if (_setmode(_fileno(stdin), _O_BINARY) == -1) return 1;
#endif
    text.resize(kStdinBytes);
    cin.read(text.data(), (streamsize)text.size());
    text.resize((size_t)cin.gcount());
    if (cin.bad()) return 1;
    if (text.size() == kStdinBytes && cin.peek() != char_traits<char>::eof()) return 4;
#ifdef _WIN32
    if (text.compare(0, 3, "\xef\xbb\xbf") == 0) text.erase(0, 3);
    if (!msgtext::validUtf8(text)) {
        UINT cp = GetConsoleCP();
        if (cp == 0) cp = CP_ACP;
        int n = MultiByteToWideChar(cp, 0, text.data(), (int)text.size(), nullptr, 0);
        if (n <= 0) return 1;
        wstring wide(n, L'\0');
        if (MultiByteToWideChar(cp, 0, text.data(), (int)text.size(), wide.data(), n) != n ||
            !toUtf8(wide, text)) return 1;
    }
#endif
    return 0;
}

int failure(int code, const string& text) {
    cerr << "anchorbolt send-message: " << text << endl;
    return code;
}

} // namespace

int cmdSendMessage(const vector<string>& narrowArgs) {
    const int64_t at = unixMs();
#ifndef _WIN32
    umask(077);
#endif
    vector<string> args = narrowArgs;
#ifdef _WIN32
    vector<wstring> wide;
    bool haveWide = wideArguments(args, wide);
#endif
    fs::path path;
    vector<string> words;
    string level = "note";
    bool literal = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const string& a = args[i];
        if (!literal && (a == "-h" || a == "--help")) { printMessageHelp(); return 0; }
        if (!literal && a == "--") { literal = true; continue; }
        if (!literal && a == "--alert") { level = "alert"; continue; }
        if (!literal && a == "-p") {
            if (++i == args.size()) return failure(1, "-p needs a path");
#ifdef _WIN32
            path = haveWide ? fs::path(wide[i]) : fs::path(args[i]);
#else
            path = fs::path(args[i]);
#endif
            continue;
        }
        if (!literal && a.size() > 1 && a[0] == '-')
            return failure(1, "unknown option '" + a + "' (use -- before text starting with '-')");
        words.push_back(a);
    }
    if (words.empty()) return failure(1, "no text; see 'anchorbolt send-message --help'");
    string text;
    if (words.size() == 1 && words[0] == "-") {
        int rc = readText(text);
        if (rc == 4) return failure(4, "stdin text is too long (limit: 65536 bytes)");
        if (rc) return failure(1, "could not read text from stdin");
    } else {
        for (size_t i = 0; i < words.size(); ++i) {
            if (i) text += ' ';
            text += words[i];
        }
    }
    text = msgtext::clean(text);
    if (text.empty()) return failure(4, "text is empty after cleaning");
    if (!msgtext::withinLimit(text))
        return failure(4, "text is " + to_string(text.size()) + " bytes after cleaning (limit: " +
                       to_string(msgtext::kMaxBytes) + " bytes)");

    vector<string> tried;
    fs::path runPath = startResolveApp(path, tried);
    if (runPath.empty()) {
        cerr << "anchorbolt send-message: no app found. Looked for:" << endl;
        for (const auto& t : tried) cerr << "  " << t << endl;
        return 2;
    }
    const fs::path identity = startIdentityFile(runPath);
    error_code ec;
    if (!fs::is_directory(identity.parent_path(), ec))
        return failure(2, "no anchorbolt identity for " + pathText(runPath) +
                       "; run 'anchorbolt start' there first ('anchorbolt where' lists them)");
    const fs::path inbox = identity.parent_path() / "inbox";
    if (!msginbox::create(inbox, ec))
        return failure(1, "cannot create inbox " + pathText(inbox) + ": " + ec.message());
    size_t count = 0;
    uintmax_t bytes = 0;
    fs::directory_iterator it(inbox, ec), end;
    while (!ec && it != end) {
        if (msginbox::isMessageFile(pathText(it->path().filename())) && it->is_regular_file(ec)) {
            auto size = it->file_size(ec);
            if (!ec) { ++count; bytes += size; }
            else if (ec == errc::no_such_file_or_directory) ec.clear(); // drained meanwhile
        }
        if (ec == errc::no_such_file_or_directory) ec.clear();
        if (!ec) it.increment(ec);
    }
    if (ec) return failure(1, "cannot inspect inbox: " + ec.message());
    if (count >= 200 || bytes >= 1048576)
        return failure(3, "inbox full: " + to_string(count) + " unsent messages (" +
                       to_string(bytes) + " bytes); wait for 'anchorbolt start' to drain it");
    fs::path target;
    do { target = inbox / messageName(at); } while (fs::exists(target, ec) && !ec);
    if (ec || !fileutil::writeAtomic(target, message(at, level, text).dump() + "\n"))
        return failure(1, "cannot write inbox message " + pathText(target));

    Json marker;
    if (ifstream in(inbox / ".supervisor"); in) marker = Json::parse(in, nullptr, false);
    if (supervisorFresh(jsafe::num(marker, "at"), unixMs())) {
        Json id;
        if (ifstream in(identity); in) id = Json::parse(in, nullptr, false);
        string app = jsafe::str(id, "id");
        if (app.empty()) app = pathText(runPath.filename());
        cout << "sent to anchorbolt start for " << app << " (" << level << ")" << endl;
    } else {
        cerr << "queued: no anchorbolt start is running for " << pathText(runPath)
             << "; it is sent when one starts" << endl;
    }
    return 0;
}

int cmdMessageSelftest(const vector<string>&) {
    int checks = 0, fails = 0;
    auto expect = [&](const string& what, bool ok) {
        ++checks;
        if (!ok) { ++fails; cerr << "FAIL " << what << endl; }
    };
    expect("CR/LF/TAB become spaces", msgtext::clean("a\rb\nc\td") == "a b c d");
    string controls;
    for (int c = 0; c < 32; ++c) if (c != 9 && c != 10 && c != 13) controls += (char)c;
    controls += '\x7f';
    for (int c = 0x80; c <= 0x9f; ++c) { controls += '\xc2'; controls += (char)c; }
    expect("controls removed", msgtext::clean("a" + controls + "b") == "ab");
    string bidi;
    for (int c = 0xaa; c <= 0xae; ++c) bidi += string("\xe2\x80") + (char)c;
    for (int c = 0xa6; c <= 0xa9; ++c) bidi += string("\xe2\x81") + (char)c;
    expect("bidi removed", msgtext::clean("a" + bidi + "b") == "ab");
    const string replacement = "\xef\xbf\xbd";
    expect("invalid byte replaced", msgtext::clean("a\xff" "b") == "a" + replacement + "b");
    expect("truncated sequence replaced", msgtext::clean("\xe3\x81") == replacement);
    for (const string& bad : {string("\xc0\xaf"), string("\xe0\x80\xaf"),
                              string("\xed\xa0\x80"), string("\xf4\x90\x80\x80"),
                              string("\xf0\x80\x80\xaf"), string("\xf5\x80\x80\x80")}) {
        string cleaned = msgtext::clean(bad);
        expect("invalid UTF-8 rejected and replaced", !msgtext::validUtf8(bad) &&
               msgtext::validUtf8(cleaned) && cleaned.find(replacement) != string::npos);
    }
    expect("spaces collapsed and trimmed", msgtext::clean("  a  \t b \r\n ") == "a b");
    expect("all controls empty", msgtext::clean(controls + bidi + "\r\n\t").empty());
    const string japanese = "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e";
    expect("Japanese unchanged", msgtext::clean(japanese) == japanese);
    expect("1000 bytes accepted", msgtext::withinLimit(msgtext::clean(string(1000, 'x'))));
    expect("1001 bytes refused", !msgtext::withinLimit(msgtext::clean(string(1001, 'x'))));
    string multibyte;
    for (int i = 0; i < 333; ++i) multibyte += "\xe6\x97\xa5";
    expect("UTF-8 byte limit", msgtext::withinLimit(multibyte + "x") && !msgtext::withinLimit(multibyte + "xx"));
    const int64_t now = 1700000000000;
    expect("fresh marker", supervisorFresh(now, now));
    expect("marker past boundary", supervisorFresh(now - 15000, now) && !supervisorFresh(now - 15001, now));
    expect("marker future boundary", supervisorFresh(now + 15000, now) && !supervisorFresh(now + 15001, now));
    expect("missing marker", !supervisorFresh(0, now));
    expect("malformed marker", !supervisorFresh(jsafe::num(Json{{"at", "bad"}}, "at"), now));
    string name = messageName(now);
    expect("inbox filename", regex_match(name, regex("msg-[0-9]{13}-[0-9]+-[0-9a-f]{4}\\.json")));
    expect("ignore unrelated and temp files", msginbox::isMessageFile(name) &&
           !msginbox::isMessageFile(name + ".tmp123") && !msginbox::isMessageFile(".supervisor"));
    error_code ec;
    fs::path dir = fs::temp_directory_path(ec) / ("anchorbolt-selftest-" + name);
    bool created = !ec && fs::create_directory(dir, ec);
    expect("temporary directory", created && !ec);
    if (created) {
        fs::path inbox = dir / "inbox";
        bool made = msginbox::create(inbox, ec);
        expect("inbox directory", made);
        Json sent = message(now, "alert", japanese + " \"quoted\" \\");
        bool written = made && fileutil::writeAtomic(inbox / name, sent.dump() + "\n");
        expect("atomic inbox write", written);
        Json read;
        if (ifstream in(inbox / name); in) read = Json::parse(in, nullptr, false);
        expect("inbox JSON round trip", written && read == sent);
#ifndef _WIN32
        struct stat st{};
        expect("inbox mode 0700", stat(inbox.c_str(), &st) == 0 && (st.st_mode & 0777) == 0700);
        expect("message mode 0600", stat((inbox / name).c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
#endif
        fs::remove_all(dir, ec);
        expect("temporary files removed", !ec);
    }
    cout << "msg-selftest: " << checks - fails << " passed, " << fails << " failed" << endl;
    return fails ? 1 : 0;
}
