// anchorbolt start: small helpers (encoding, time, memory, server replies).
#include "StartInternal.h"

using namespace std;
using namespace tc;

namespace startimpl {

string urlForDisplay(const string& url) {
    string prefix = url.substr(0, 8);
    for (char& c : prefix) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    size_t authority = url.rfind("//", 0) == 0 ? 2 : prefix.rfind("https://", 0) == 0 ? 8 :
                       prefix.rfind("http://", 0) == 0 ? 7 : 0;
    size_t end = url.find_first_of("/?#", authority);
    size_t at = url.rfind('@');
    // An @ beyond the apparent authority can belong to an unescaped password.
    if (at != string::npos && end != string::npos && at > end) return url.substr(0, authority) + "...";
    string shown = url.substr(0, url.find_first_of("?#"));
    if (at != string::npos && at >= authority) shown.erase(authority, at - authority + 1);
    return shown;
}

// Standard base64 alphabet: value 0-63, -1 for anything else.
const array<signed char, 256>& b64Table() {
    static const array<signed char, 256> t = [] {
        array<signed char, 256> v{};
        v.fill(-1);
        const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; ++i) v[(unsigned char)a[i]] = (signed char)i;
        return v;
    }();
    return t;
}
vector<unsigned char> b64decode(const string& s) { return b64decodeAs<vector<unsigned char>>(s); }

// nlohmann::json::dump() THROWS on invalid UTF-8 (type_error.316), and log
// lines are not under our control: a localized MSVC streams CP932 build
// output into the supervisor log during a remote update, which crashed the
// whole supervisor (uncaught -> std::terminate, 0xC0000409) when LogShipper
// shipped those lines — and kept crashing on every rerun until the
// "poisoned" file aged out. Every OUTBOUND dump goes through this: invalid
// sequences become U+FFFD instead of a crash. (Found on a JP-locale Windows
// box; clang emits UTF-8 so mac/linux never hit it.)
string dumpSafe(const Json& j) {
    return j.dump(-1, ' ', false, Json::error_handler_t::replace);
}

MachineMem machineMem() {
    MachineMem m;
#if defined(_WIN32)
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        m.totalBytes = (int64_t)ms.ullTotalPhys;
        m.availBytes = (int64_t)ms.ullAvailPhys;
    }
#elif defined(__APPLE__)
    int64_t total = 0;
    size_t len = sizeof(total);
    if (sysctlbyname("hw.memsize", &total, &len, nullptr, 0) == 0) m.totalBytes = total;
    vm_size_t pageSize = 0;
    host_page_size(mach_host_self(), &pageSize);
    vm_statistics64_data_t vm{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64,
                          (host_info64_t)&vm, &count) == KERN_SUCCESS) {
        m.availBytes = (int64_t)(vm.free_count + vm.inactive_count) * (int64_t)pageSize;
    }
#elif !defined(_WIN32)
    ifstream in("/proc/meminfo");
    string line;
    while (getline(in, line)) {
        long kb = 0;
        if (sscanf(line.c_str(), "MemTotal: %ld", &kb) == 1) m.totalBytes = (int64_t)kb * 1024;
        else if (sscanf(line.c_str(), "MemAvailable: %ld", &kb) == 1) m.availBytes = (int64_t)kb * 1024;
    }
#endif
    return m;
}

string fmtMB(int64_t bytes) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%.0fMB", bytes / 1048576.0);
    return buf;
}

// Local time formatted with strftime. Used instead of getTimestampString,
// which goes through std::localtime (one static buffer shared by every
// thread) on POSIX: the loop, sender, command channel and update threads all
// stamp log lines and pick daily file names.
string localStamp(const char* fmt) {
    time_t t = time(nullptr);
    tm lt{};
#ifdef _WIN32
    localtime_s(&lt, &t);
#else
    localtime_r(&t, &lt);
#endif
    char buf[64];
    size_t n = strftime(buf, sizeof(buf), fmt, &lt);
    return string(buf, n);
}
void eventLog(const string& msg, bool echo) { storeEventLine(msg, echo); }

// Shared by bootstrap, records/log, control and live threads.
static mutex protocolMutex;
static optional<proto::Number> negotiatedProtocol;

Json venueRequest(Json body) {
    lock_guard<mutex> lock(protocolMutex);
    const auto& range = proto::processRange();
    body.update(proto::fields(range, negotiatedProtocol.value_or(range.min)));
    body["version"] = kAnchorboltVersion;
    return body;
}

bool noteProtocol(const Json& reply) {
    auto number = proto::replyNumber(reply, proto::processRange());
    if (!number) return false;
    lock_guard<mutex> lock(protocolMutex);
    if (negotiatedProtocol != number) {
        negotiatedProtocol = number;
        auto server = proto::readRange(reply);
        logNotice("anchorbolt") << "fleet server protocol: " << proto::to_string(*number)
                               << " (this venue " << proto::to_string(proto::processRange())
                               << ", server " << proto::to_string(*server) << ")";
    }
    return true;
}

// Why the fleet server does not take this venue at all, from a reply on a
// venue endpoint (Proto.h): a version mismatch (only by its error code), or
// a 404, which means the server has no /api/v (an older AnchorBolt, or not a
// fleet server). "" = neither. A mismatch resets the number to protoMin;
// every other valid reply chooses the number, regardless of its status.
string venueRefusal(int status, const Json& reply) {
    if (jsafe::str(reply, "error") == proto::kErrVersionMismatch) {
        {
            lock_guard<mutex> lock(protocolMutex);
            negotiatedProtocol.reset();
        }
        return proto::venueMismatch(reply, proto::processRange());
    }
    noteProtocol(reply);
    if (status == 404) return proto::kNoVenueApi;
    return "";
}

// A reply's error code and message for the log ("" when it has none).
string replyError(const Json& reply, const string& body) {
    string code = jsafe::str(reply, "error"), msg = jsafe::str(reply, "message");
    if (code.empty() && msg.empty()) {
        string t = body.substr(0, min<size_t>(body.size(), 200));
        while (!t.empty() && isspace((unsigned char)t.back())) t.pop_back();
        return t;
    }
    return code + (msg.empty() ? "" : ": " + msg);
}

void noteVersionMismatch(const string& channel, int status, const string& why) {
    if (g_mismatchSaid.exchange(true)) return;
    // A version_mismatch message names both versions already.
    string own = why == proto::kNoVenueApi
                     ? string(" (this venue runs AnchorBolt ") + kAnchorboltVersion + ", protocol " +
                           proto::to_string(proto::processRange()) + ")."
                     : (!why.empty() && why.back() == '.' ? "" : ".");
    string msg = "[server] the fleet server does not take this venue (" + channel + ", HTTP " +
                 to_string(status) + "): " + why + own + " Records and logs stay queued here and are "
                 "retried every 60 s; the app is supervised as usual";
    logError("anchorbolt") << msg;
    eventLog(msg);
}

void noteServerTakesUs() {
    if (!g_mismatchSaid.exchange(false)) return;
    string msg = "[server] the fleet server takes this venue's protocol now";
    logNotice("anchorbolt") << msg;
    eventLog(msg);
}

string machineMemNote() {
    MachineMem m = machineMem();
    return "machine mem avail " + fmtMB(m.availBytes) + " / " + fmtMB(m.totalBytes);
}

// Venue wall clock in unix milliseconds (record times, send times).
int64_t unixMs() {
    return chrono::duration_cast<chrono::milliseconds>(
        chrono::system_clock::now().time_since_epoch()).count();
}

// A random spool identity (16 hex digits).
string randomId() {
    return osrandom::hex(8);
}

// Venue unix ms as local "YYYY-MM-DD HH:MM", for log lines.
string stampMs(int64_t ms) {
    time_t t = (time_t)(ms / 1000);
    tm lt{};
#ifdef _WIN32
    localtime_s(&lt, &t);
#else
    localtime_r(&t, &lt);
#endif
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &lt);
    return buf;
}

// Seconds since this machine booted (-1 = unknown), from a clock that a
// wall-clock step (NTP on a board without an RTC) does not move. Every control
// request carries it, so serve can tell a reboot from a restart of `start`
// alone by comparing it with its own time since the hand-over.
int64_t machineUptimeSec() {
    // ANCHORBOLT_UPTIME_SEC: a TEST HOOK ONLY, the uptime when this process
    // started, so the smoke test can simulate a reboot.
    static const auto t0 = chrono::steady_clock::now();
    if (const char* u = getenv("ANCHORBOLT_UPTIME_SEC"); u && *u)
        return atoll(u) + chrono::duration_cast<chrono::seconds>(chrono::steady_clock::now() - t0).count();
#if defined(_WIN32)
    return (int64_t)(GetTickCount64() / 1000);   // includes sleep
#elif defined(__APPLE__)
    static mach_timebase_info_data_t tb = [] {
        mach_timebase_info_data_t t{};
        mach_timebase_info(&t);
        return t;
    }();
    if (tb.denom == 0) return -1;
    return (int64_t)(mach_continuous_time() * tb.numer / tb.denom / 1000000000ULL);   // includes sleep
#else
    timespec ts{};
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) return -1;
    return (int64_t)ts.tv_sec;
#endif
}

} // namespace startimpl
