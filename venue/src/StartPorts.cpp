// anchorbolt start: MCP port choice and the one-supervisor-per-app lock.
#include "StartInternal.h"

using namespace std;
using namespace tc;

namespace startimpl {

// Can we bind this port right now? Checks BOTH loopback stacks: older TrussC
// apps bound "localhost", which resolves to ::1 on some systems and
// 127.0.0.1 on others — two apps once coexisted on one port by taking one
// stack each, and health polls then reached a random one of them.
// (POSIX: SO_REUSEADDR matches how the app's own HTTP server binds, so
// TIME_WAIT leftovers don't read as "busy". Windows: SO_REUSEADDR would let
// the probe bind OVER a live listener, so it stays off there.)
#ifdef _WIN32

bool portFree(int port) {
    auto probe = [port](int family) -> bool {
        SOCKET s = ::socket(family, SOCK_STREAM, 0);
        if (s == INVALID_SOCKET) return true;  // stack unavailable -> not our problem
        bool ok;
        if (family == AF_INET) {
            sockaddr_in a4{};
            a4.sin_family = AF_INET;
            a4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            a4.sin_port = htons((u_short)port);
            ok = ::bind(s, (sockaddr*)&a4, sizeof(a4)) == 0;
        } else {
            int yes = 1;
            setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&yes, sizeof(yes));
            sockaddr_in6 a6{};
            a6.sin6_family = AF_INET6;
            a6.sin6_addr = in6addr_loopback;
            a6.sin6_port = htons((u_short)port);
            ok = ::bind(s, (sockaddr*)&a6, sizeof(a6)) == 0;
        }
        closesocket(s);
        return ok;
    };
    return probe(AF_INET) && probe(AF_INET6);
}

#else

bool portFree(int port) {
    int yes = 1;

    int s4 = socket(AF_INET, SOCK_STREAM, 0);
    if (s4 >= 0) {
        setsockopt(s4, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        sockaddr_in a4{};
        a4.sin_family = AF_INET;
        a4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a4.sin_port = htons((uint16_t)port);
        bool ok = ::bind(s4, (sockaddr*)&a4, sizeof(a4)) == 0;
        close(s4);
        if (!ok) return false;
    }

    int s6 = socket(AF_INET6, SOCK_STREAM, 0);
    if (s6 >= 0) {
        setsockopt(s6, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        setsockopt(s6, IPPROTO_IPV6, IPV6_V6ONLY, &yes, sizeof(yes));
        sockaddr_in6 a6{};
        a6.sin6_family = AF_INET6;
        a6.sin6_addr = in6addr_loopback;
        a6.sin6_port = htons((uint16_t)port);
        bool ok = ::bind(s6, (sockaddr*)&a6, sizeof(a6)) == 0;
        close(s6);
        if (!ok) return false;
    }
    return true;
}

#endif

bool reservePort(int port) {
    fs::path lf = fs::temp_directory_path() /
                  ("anchorbolt-port-" + std::to_string(port) + ".lock");
#ifdef _WIN32
    HANDLE h = CreateFileA(lf.string().c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE) return true;  // can't lock -> don't block use
    OVERLAPPED ov{};
    if (!LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                    0, 1, 0, &ov)) {
        CloseHandle(h);
        return false;  // another supervisor holds this port
    }
    g_portLocks.push_back({h});
    return true;
#else
    // CLOEXEC: the app must not inherit the lock, or a port would stay
    // reserved after its supervisor is gone. (On Windows the handle is not
    // inheritable: CreateFileA without SECURITY_ATTRIBUTES.)
    int fd = ::open(lf.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return true;  // can't lock -> don't block use
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        return false;  // EWOULDBLOCK: another supervisor holds this port
    }
    g_portLocks.push_back({fd});
    return true;
#endif
}

void releaseLastPortLock() {
    if (g_portLocks.empty()) return;
#ifdef _WIN32
    if (g_portLocks.back().h != INVALID_HANDLE_VALUE) CloseHandle(g_portLocks.back().h);
#else
    if (g_portLocks.back().fd >= 0) ::close(g_portLocks.back().fd);
#endif
    g_portLocks.pop_back();
}

// Default port taken (another anchorbolt on this machine) -> scan upward so
// a second bare `anchorbolt start` just works. An EXPLICIT --port is a
// contract: fail loudly instead of silently moving. reservePort() serializes
// concurrent supervisors; portFree() then rules out a non-anchorbolt process.
int choosePort(const StartOptions& opt) {
    if (opt.portExplicit) {
        if (!reservePort(opt.port)) return -1;      // another supervisor owns it
        if (portFree(opt.port)) return opt.port;
        releaseLastPortLock();                      // a foreign process has it
        return -1;
    }
    for (int p = opt.port; p < opt.port + 100; ++p) {
        if (!reservePort(p)) continue;              // owned by another supervisor
        if (portFree(p)) return p;
        releaseLastPortLock();                      // foreign process; give it back
    }
    return -1;
}

// One supervisor per app install. Two `anchorbolt start` for the same binary
// (one from autostart, one typed by hand) would each launch the app, fight
// over its window and push as the same fleet identity. An OS lock on a file
// next to the identity settles it: the lock goes away with the process, so a
// crashed supervisor never leaves a stale lock behind. Returns false only when
// another live supervisor holds it; any other failure lets start go ahead.
// `holder` gets the pid recorded by the supervisor that holds it (POSIX).
bool lockSupervisor(const fs::path& lockFile, string& holder, bool noDisk) {
    error_code ec;
    fs::create_directories(lockFile.parent_path(), ec);
    if (!noDisk && !ec && !msginbox::create(lockFile.parent_path() / "inbox", ec))
        logWarning("anchorbolt") << "could not create send-message inbox: " << ec.message();
#ifdef _WIN32
    // Not inheritable (no SECURITY_ATTRIBUTES), so the app never holds it.
    HANDLE h = CreateFileW(lockFile.wstring().c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return true;
    OVERLAPPED ov{};
    if (!LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov)) {
        CloseHandle(h);
        return false;
    }
    (void)holder;
    return true;   // handle kept open for the process lifetime
#else
    // CLOEXEC: the app must not inherit the lock, or it would outlive us.
    int fd = ::open(lockFile.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return true;
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        char buf[32] = {};
        ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
        if (n > 0) holder = string(buf, (size_t)n);
        while (!holder.empty() && isspace((unsigned char)holder.back())) holder.pop_back();
        ::close(fd);
        return false;
    }
    string pid = to_string(getpid()) + "\n";
    if (::ftruncate(fd, 0) == 0) (void)!::write(fd, pid.data(), pid.size());
    return true;   // fd kept open for the process lifetime
#endif
}

} // namespace startimpl
