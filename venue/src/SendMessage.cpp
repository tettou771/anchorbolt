#include "SendMessage.h"
#include "common/MessageText.h"
#include "Start.h"
#include "common/FileUtil.h"
#include "common/JsonSafe.h"
#include "common/OsRandom.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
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
#include <fcntl.h>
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

string pathText(const fs::path& path) {
    auto utf8 = path.u8string();
    return string(utf8.begin(), utf8.end());
}

vector<fs::path> take(const fs::path& inbox, int64_t nowMs,
                      const function<void(const string&)>& log) {
    vector<fs::path> files;
    size_t bad = 0;
    error_code ec;
    fs::directory_iterator it(inbox, ec), end;
    if (ec) return files;
    while (it != end) {
        try {
            const auto& file = it->path();
            const string name = pathText(file.filename());
            auto status = it->symlink_status(ec);
            if (!ec) {
                if (isMessageFile(name)) {
                    if (fs::is_regular_file(status)) files.push_back(file);
                    else {
                        bool removed = fs::remove(file, ec);
                        if (++bad <= 5)
                            log("[send-message] " + string(removed ? "removed" : "cannot remove") +
                                " non-regular inbox entry " + name + (ec ? ": " + ec.message() : ""));
                    }
                } else if (name != ".supervisor" && fs::is_regular_file(status)) {
                    auto written = fs::last_write_time(file, ec);
                    if (!ec) {
                        auto at = chrono::time_point_cast<chrono::milliseconds>(
                            written - fs::file_time_type::clock::now() + chrono::system_clock::now());
                        if (at.time_since_epoch().count() < nowMs - 5 * 60 * 1000)
                            fs::remove(file, ec);
                    }
                }
            }
        } catch (const exception&) {
            // A name that cannot be converted must not hide later messages.
        }
        ec.clear();
        it.increment(ec);
        if (ec) break;
    }
    if (bad > 5) log("[send-message] and " + to_string(bad - 5) + " more non-regular inbox entries");
    sort(files.begin(), files.end());
    if (files.size() > 200) files.resize(200);
    return files;
}

bool read(const fs::path& file, string& raw, string& why) {
    raw.clear();
    why.clear();
#ifdef _WIN32
    struct Input {
        HANDLE handle;
        ~Input() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
    } in{CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr)};
    BY_HANDLE_FILE_INFORMATION info{};
    if (in.handle == INVALID_HANDLE_VALUE || GetFileType(in.handle) != FILE_TYPE_DISK ||
        !GetFileInformationByHandle(in.handle, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
        why = "cannot read regular file without following links";
        return false;
    }
#else
    struct Input {
        int fd;
        ~Input() { if (fd >= 0) ::close(fd); }
    } in{::open(file.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
    struct stat st{};
    if (in.fd < 0 || fstat(in.fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        why = "cannot read regular file without following links";
        return false;
    }
#endif
    constexpr size_t limit = 64 * 1024;
    char buf[4096];
    while (raw.size() <= limit) {
        size_t want = min(sizeof(buf), limit + 1 - raw.size());
#ifdef _WIN32
        DWORD n = 0;
        if (!ReadFile(in.handle, buf, (DWORD)want, &n, nullptr)) {
            why = "read failed";
            return false;
        }
#else
        ssize_t n = ::read(in.fd, buf, want);
        if (n < 0) {
            if (errno == EINTR) continue;
            why = "read failed";
            return false;
        }
#endif
        if (n == 0) return true;
        raw.append(buf, (size_t)n);
    }
    why = "file too large";
    return false;
}

} // namespace msginbox

namespace {

constexpr size_t kStdinBytes = 64 * 1024;

int64_t unixMs() {
    return chrono::duration_cast<chrono::milliseconds>(
        chrono::system_clock::now().time_since_epoch()).count();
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

// Throws osrandom::Unavailable when the OS random source cannot be read.
string messageName(int64_t at) {
    char name[80];
    snprintf(name, sizeof(name), "msg-%013lld-%lu-%s.json",
             (long long)at, processId(), osrandom::hex(2).c_str());
    return name;
}

Json message(int64_t at, const string& level, const string& text) {
    return Json{{"v", 1}, {"at", at}, {"level", level}, {"text", text}};
}

// The CLI only uses an inbox created by start; checking must never create it.
int checkInbox(const fs::path& inbox, error_code& ec) {
    const auto status = fs::status(inbox, ec);
    if (status.type() == fs::file_type::not_found) return 6;
    if (ec) return 1;
    if (fs::is_directory(status)) return 0;
    ec = make_error_code(errc::not_a_directory);
    return 1;
}

void printMessageHelp() {
    cout <<
        "USAGE\n"
        "  anchorbolt send-message [-p <path>] [--alert] [--] <text>...\n"
        "  anchorbolt send-message [-p <path>] [--alert] -\n"
        "\n"
        "Hands a message to this machine's 'anchorbolt start' for the app at <path>\n"
        "(project dir, .app bundle or binary, as for 'start -p'; default: the current\n"
        "directory). start records the message in its own log and, when connected\n"
        "to a fleet server, as an event there; an alert also goes to its notification\n"
        "destinations. Without a running start it waits until start runs. Invalid\n"
        "or expired times are replaced; alerts over 600 seconds old do not notify.\n"
        "Not available for an app whose start runs with --no-disk.\n"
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
        "4 text empty or too long after cleaning,\n"
        "5 the running start has no fleet server,\n"
        "6 no inbox (start runs with --no-disk, or has not run yet).\n";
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
        return failure(2, "no anchorbolt identity for " + msginbox::pathText(runPath) +
                       "; run 'anchorbolt start' there first ('anchorbolt where' lists them)");
    const fs::path inbox = identity.parent_path() / "inbox";
    const int inboxStatus = checkInbox(inbox, ec);
    if (inboxStatus == 6)
        return failure(6, "no inbox for " + msginbox::pathText(runPath) +
                       ": its 'anchorbolt start' runs with --no-disk (send-message is not available then), "
                       "or has not run since send-message was added; run 'anchorbolt start' without --no-disk once");
    if (inboxStatus)
        return failure(1, "cannot inspect inbox " + msginbox::pathText(inbox) + ": " + ec.message());
    Json marker;
    if (ifstream in(inbox / ".supervisor"); in) marker = Json::parse(in, nullptr, false);
    bool fresh = supervisorFresh(jsafe::num(marker, "at"), unixMs());
    string app;
    if (fresh) {
        Json id;
        if (ifstream in(identity); in) id = Json::parse(in, nullptr, false);
        app = jsafe::str(id, "id");
        if (app.empty()) app = msginbox::pathText(runPath.filename());
        if (!jsafe::boolean(marker, "server", true))
            return failure(5, "the running 'anchorbolt start' for " + app +
                           " is not connected to a fleet server (local-only); nothing was sent");
    }
    size_t count = 0;
    uintmax_t bytes = 0;
    fs::directory_iterator it(inbox, ec), end;
    while (!ec && it != end) {
        if (msginbox::isMessageFile(msginbox::pathText(it->path().filename())) &&
            fs::is_regular_file(it->symlink_status(ec))) {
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
    try {
        do { target = inbox / messageName(at); } while (fs::exists(target, ec) && !ec);
    } catch (const osrandom::Unavailable& e) {
        return failure(1, string("cannot read the operating system's random source: ") + e.what());
    }
    if (ec || !fileutil::writeAtomic(target, message(at, level, text).dump() + "\n"))
        return failure(1, "cannot write inbox message " + msginbox::pathText(target));

    if (fresh) {
        cout << "sent to anchorbolt start for " << app << " (" << level << ")" << endl;
    } else {
        cerr << "queued; it will be sent when 'anchorbolt start' is running for "
             << msginbox::pathText(runPath) << endl;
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
    for (int c = 0x80; c <= 0x9f; ++c) {
        if (c == 0x85) continue; // NEXT LINE is a separator.
        controls += '\xc2'; controls += (char)c;
    }
    expect("controls removed", msgtext::clean("a" + controls + "b") == "ab");
    for (const auto& cp : vector<pair<string, string>>{
             {"U+0085", "\xc2\x85"}, {"U+2028", "\xe2\x80\xa8"}, {"U+2029", "\xe2\x80\xa9"}}) {
        expect(cp.first + " becomes a space", msgtext::clean("a" + cp.second + "b") == "a b");
        expect(cp.first + " spaces collapse", msgtext::clean(" a " + cp.second + " b ") == "a b");
    }
    for (const auto& cp : vector<pair<string, string>>{
             {"U+007F", "\x7f"}, {"U+061C", "\xd8\x9c"},
             {"U+200E", "\xe2\x80\x8e"}, {"U+200F", "\xe2\x80\x8f"},
             {"U+202A", "\xe2\x80\xaa"}, {"U+202B", "\xe2\x80\xab"}, {"U+202C", "\xe2\x80\xac"},
             {"U+202D", "\xe2\x80\xad"}, {"U+202E", "\xe2\x80\xae"},
             {"U+2066", "\xe2\x81\xa6"}, {"U+2067", "\xe2\x81\xa7"},
             {"U+2068", "\xe2\x81\xa8"}, {"U+2069", "\xe2\x81\xa9"},
             {"U+200B", "\xe2\x80\x8b"}, {"U+FEFF", "\xef\xbb\xbf"}})
        expect(cp.first + " removed", msgtext::clean("a" + cp.second + "b") == "ab");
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
    expect("past spool intake time kept", msgtime::clampStoredAt(now - 1000, now) == now - 1000);
    expect("current spool intake time kept", msgtime::clampStoredAt(now, now) == now);
    expect("future spool intake time clamped", msgtime::clampStoredAt(now + 86400000, now) == now);
    expect("fresh marker", supervisorFresh(now, now));
    expect("marker past boundary", supervisorFresh(now - 15000, now) && !supervisorFresh(now - 15001, now));
    expect("marker future boundary", supervisorFresh(now + 15000, now) && !supervisorFresh(now + 15001, now));
    expect("missing marker", !supervisorFresh(0, now));
    expect("malformed marker", !supervisorFresh(jsafe::num(Json{{"at", "bad"}}, "at"), now));
    expect("older marker permits sending", jsafe::boolean(Json{{"at", now}}, "server", true));
    expect("local-only marker refuses sending", !jsafe::boolean(Json{{"server", false}}, "server", true));
    expect("server marker permits sending", jsafe::boolean(Json{{"server", true}}, "server", true));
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
        expect("CLI refuses missing inbox with exit 6", checkInbox(inbox, ec) == 6);
        expect("CLI missing inbox check writes nothing", !fs::exists(inbox) && fs::is_empty(dir));
        bool made = msginbox::create(inbox, ec);
        expect("inbox directory", made);
        expect("CLI accepts existing inbox", checkInbox(inbox, ec) == 0 && !ec);
        Json sent = message(now, "alert", japanese + " \"quoted\" \\");
        bool written = made && fileutil::writeAtomic(inbox / name, sent.dump() + "\n");
        expect("atomic inbox write", written);
        Json read;
        if (ifstream in(inbox / name); in) read = Json::parse(in, nullptr, false);
        expect("inbox JSON round trip", written && read == sent);
        string raw, why;
        expect("bounded message read", msginbox::read(inbox / name, raw, why) && raw == sent.dump() + "\n");
        expect("UTF-8 path text", msginbox::pathText(fs::path(u8"\u65e5\u672c\u8a9e")) == japanese);
#ifndef _WIN32
        struct stat st{};
        expect("inbox mode 0700", stat(inbox.c_str(), &st) == 0 && (st.st_mode & 0777) == 0700);
        expect("message mode 0600", stat((inbox / name).c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
        fs::path listing = dir / "listing";
        expect("listing inbox directory", msginbox::create(listing, ec));
        fs::path first = listing / "msg-100-first.json", second = listing / "msg-200-second.json";
        expect("two valid messages", fileutil::writeAtomic(second, sent.dump()) &&
                                    fileutil::writeAtomic(first, sent.dump()));
        fs::path dangling = listing / "msg-000-dangling.json";
        fs::path link = listing / "msg-010-link.json", emptyDir = listing / "msg-020-dir.json";
        fs::create_symlink("missing", dangling, ec);
        expect("dangling message symlink created", !ec);
        fs::create_symlink(first.filename(), link, ec);
        expect("message symlink created", !ec);
        expect("message directory created", fs::create_directory(emptyDir, ec) && !ec);
        expect("symlink read refused", !msginbox::read(link, raw, why));
        fs::path stale = listing / "stale.tmp", fresh = listing / "fresh.tmp";
        fs::path marker = listing / ".supervisor";
        expect("temporary files written", fileutil::writeAtomic(stale, "old") &&
               fileutil::writeAtomic(fresh, "new") && fileutil::writeAtomic(marker, "marker"));
        auto oldTime = fs::file_time_type::clock::now() - chrono::minutes(10);
        fs::last_write_time(stale, oldTime, ec);
        expect("temporary file aged", !ec);
        fs::last_write_time(marker, oldTime, ec);
        expect("supervisor marker aged", !ec);
        vector<string> logs;
        auto log = [&](const string& line) { logs.push_back(line); };
        auto files = msginbox::take(listing, unixMs(), log);
        expect("listing skips bad entries and sorts valid messages", files == vector<fs::path>{first, second});
        auto gone = [&](const fs::path& p) {
            return fs::symlink_status(p, ec).type() == fs::file_type::not_found;
        };
        expect("both message symlinks removed", gone(dangling) && gone(link));
        expect("empty message directory removed", gone(emptyDir));
        expect("stale temporary file removed", gone(stale));
        expect("fresh temporary file kept", fs::is_regular_file(fresh, ec));
        expect("supervisor marker kept", fs::is_regular_file(marker, ec));
        expect("invalid entry removals logged", logs.size() == 3 &&
               all_of(logs.begin(), logs.end(), [](const string& line) {
                   return line.find("[send-message] removed non-regular inbox entry msg-") == 0;
               }));
        fs::remove(second, ec);
        fs::create_symlink(first.filename(), second, ec);
        expect("replacement symlink created", !ec);
        expect("symlink substituted after listing refused", !msginbox::read(second, raw, why));
        fs::remove(second, ec);
        for (int i = 0; i < 8; ++i) {
            fs::create_symlink("missing", listing / ("msg-bad-" + to_string(i) + ".json"), ec);
            expect("extra bad entry created", !ec);
        }
        logs.clear();
        files = msginbox::take(listing, unixMs(), log);
        expect("bad entry log limit", logs.size() == 6 &&
               logs.back() == "[send-message] and 3 more non-regular inbox entries");
        expect("valid message survives bad entries", files == vector<fs::path>{first});
        fs::path fifo = listing / "msg-fifo.json";
        expect("FIFO created", mkfifo(fifo.c_str(), 0600) == 0);
        expect("FIFO read refused without blocking", !msginbox::read(fifo, raw, why));
        msginbox::take(listing, unixMs(), log);
        expect("FIFO removed", gone(fifo));
#else
        cout << "msg-selftest: POSIX inbox symlink/mtime checks skipped on Windows" << endl;
#endif
        fs::path large = inbox / "large.tmp";
        expect("read limit fixture", fileutil::writeAtomic(large, string(65536, 'x')));
        expect("read accepts 64 KiB", msginbox::read(large, raw, why) && raw.size() == 65536);
        expect("oversized read fixture", fileutil::writeAtomic(large, string(65537, 'x')));
        expect("read rejects over 64 KiB", !msginbox::read(large, raw, why) && why == "file too large");
        fs::remove_all(dir, ec);
        expect("temporary files removed", !ec);
    }
    cout << "msg-selftest: " << checks - fails << " passed, " << fails << " failed" << endl;
    return fails ? 1 : 0;
}
