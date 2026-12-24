#include "OsRandom.h"
#include "FileUtil.h"
#include "Secret.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <limits>
#include <set>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#ifdef _MSC_VER
#pragma comment(lib, "bcrypt")
#endif
#elif defined(__linux__)
#if __has_include(<sys/random.h>)
#include <sys/random.h>
#else
#include <sys/syscall.h>
#endif
#include <fcntl.h>
#include <unistd.h>
#elif defined(__APPLE__)
#include <sys/random.h>
#elif defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#include <unistd.h>
#else
#error Unsupported operating system for osrandom
#endif

using namespace std;
namespace fs = std::filesystem;

namespace osrandom {

bool fill(void* buf, size_t n) {
    if (n == 0) return true;
    auto* p = static_cast<unsigned char*>(buf);
    size_t done = 0;
    auto failed = [&] { memset(buf, 0, n); return false; };
#ifdef _WIN32
    while (done < n) {
        ULONG chunk = (ULONG)min(n - done, (size_t)(numeric_limits<ULONG>::max)());
        if (BCryptGenRandom(nullptr, p + done, chunk, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
            return failed();
        done += chunk;
    }
#elif defined(__linux__)
    while (done < n) {
        size_t chunk = min(n - done, (size_t)numeric_limits<ssize_t>::max());
#if __has_include(<sys/random.h>)
        ssize_t got = ::getrandom(p + done, chunk, 0);
#else
        ssize_t got = ::syscall(SYS_getrandom, p + done, chunk, 0);
#endif
        if (got > 0) { done += (size_t)got; continue; }
        if (got < 0 && errno == EINTR) continue;
        if (got < 0 && errno == ENOSYS) break;
        return failed();
    }
    if (done < n) {
        int fd;
        do { fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC); } while (fd < 0 && errno == EINTR);
        if (fd < 0) return failed();
        bool ok = true;
        while (done < n) {
            ssize_t got = ::read(fd, p + done, min(n - done, (size_t)numeric_limits<ssize_t>::max()));
            if (got > 0) { done += (size_t)got; continue; }
            if (got < 0 && errno == EINTR) continue;
            ok = false;
            break;
        }
        if (::close(fd) != 0) ok = false;
        if (!ok) return failed();
    }
#else
    while (done < n) {
        size_t chunk = min(n - done, (size_t)256);
        if (::getentropy(p + done, chunk) != 0) {
            if (errno == EINTR) continue;
            return failed();
        }
        done += chunk;
    }
#endif
    return true;
}

void fillOrThrow(void* buf, size_t n) {
    if (!fill(buf, n)) throw Unavailable("OS random read failed");
}

bool uniform(uint32_t bound, uint32_t& out) {
    out = 0;
    if (bound == 0) return false;
    // Discard the short remainder of the 2^32 possible draws.
    uint32_t threshold = (uint32_t)(-bound) % bound;
    uint32_t value;
    do {
        if (!fill(&value, sizeof(value))) return false;
    } while (value < threshold);
    out = value % bound;
    return true;
}

uint32_t uniform(uint32_t bound) {
    uint32_t out;
    if (!uniform(bound, out)) throw Unavailable(bound ? "OS random read failed" : "zero random bound");
    return out;
}

string hex(size_t nBytes) {
    if (nBytes > string().max_size() / 2) throw length_error("random hex too large");
    vector<unsigned char> bytes(nBytes);
    fillOrThrow(bytes.data(), bytes.size());
    static const char* digits = "0123456789abcdef";
    string out(nBytes * 2, '0');
    for (size_t i = 0; i < nBytes; ++i) {
        out[2 * i] = digits[bytes[i] >> 4];
        out[2 * i + 1] = digits[bytes[i] & 15];
    }
    return out;
}

bool selfCheck(string& why) {
    why.clear();
    array<unsigned char, 32> a{}, b{};
    if (!fill(a.data(), a.size()) || !fill(b.data(), b.size())) {
        why = "OS random read failed";
        return false;
    }
    auto zero = [](const auto& bytes) {
        return all_of(bytes.begin(), bytes.end(), [](unsigned char c) { return c == 0; });
    };
    if (zero(a) || zero(b)) why = "OS random source returned all zero bytes";
    else if (a == b) why = "OS random source returned identical draws";
    return why.empty();
}

int cmdSelftest(const vector<string>& args) {
    if (!args.empty()) { cerr << "usage: random-selftest" << endl; return 1; }
    int checks = 0, fails = 0;
    auto expect = [&](bool ok, const string& what) {
        ++checks;
        if (!ok) ++fails;
        (ok ? cout : cerr) << (ok ? "ok: " : "FAIL: ") << what << endl;
    };
    try {
        expect(fill(nullptr, 0), "zero-length fill");
        for (size_t n : {1, 31, 32, 257, 1000, 70000}) {
            vector<unsigned char> bytes(n + 2, 0);
            bytes.front() = bytes.back() = 0xa5;
            bool ok = fill(bytes.data() + 1, n);
            expect(ok && bytes.front() == 0xa5 && bytes.back() == 0xa5 &&
                   (n < 32 || any_of(bytes.begin() + 1, bytes.end() - 1,
                                     [](unsigned char c) { return c != 0; })),
                   "fill " + to_string(n) + " bytes");
        }
        string why;
        bool healthy = selfCheck(why);
        expect(healthy, "OS source self-check" + (why.empty() ? "" : ": " + why));
        set<string> seen;
        bool format = true, unique = true, runs = true;
        size_t zeroWords = 0;
        for (int i = 0; i < 10000; ++i) {
            string tok = secret::mint();
            format = format && tok.size() == 64 &&
                     tok.find_first_not_of("0123456789abcdef") == string::npos;
            unique = seen.insert(tok).second && unique;
            for (size_t j = 0; j + 16 <= tok.size(); j += 16)
                if (tok.compare(j, 16, string(16, '0')) == 0) runs = false;
            for (size_t j = 0; j + 8 <= tok.size(); j += 8)
                if (tok.compare(j, 8, string(8, '0')) == 0) ++zeroWords;
        }
        expect(format, "10000 secrets: 64 lowercase hex digits");
        expect(unique, "10000 secrets: no duplicates");
        expect(runs, "secrets: no aligned all-zero 8-byte run");
        expect(zeroWords <= 10, "secrets: at most 10 aligned all-zero 4-byte words");
        array<int, 10> buckets{};
        for (int i = 0; i < 100000; ++i) ++buckets[uniform(1000000) / 100000];
        double chi = 0;
        for (int count : buckets) chi += (count - 10000.0) * (count - 10000.0) / 10000.0;
        expect(chi < 60, "uniform(1000000): chi-square < 60 (" + to_string(chi) + ")");
        bool one = true;
        for (int i = 0; i < 1000; ++i) one = (uniform(1) == 0) && one;
        expect(one, "uniform(1) is zero");
        array<int, 3> thirds{};
        for (int i = 0; i < 30000; ++i) ++thirds[uniform(3)];
        expect(all_of(thirds.begin(), thirds.end(), [](int n) { return n >= 9000 && n <= 11000; }),
               "uniform(3): each count in 9000..11000");

        struct Scratch {
            fs::path dir;
            ~Scratch() {
                fileutil::detail::tempNameForTest = {};
                error_code ec;
                if (!dir.empty()) fs::remove_all(dir, ec);
            }
        } scratch;
        for (int i = 0; i < 16 && scratch.dir.empty(); ++i) {
            fs::path dir = fs::temp_directory_path() / ("anchorbolt-random-selftest-" + hex(8));
            if (fs::create_directory(dir)) scratch.dir = dir;
        }
        if (scratch.dir.empty()) throw runtime_error("cannot create selftest directory");
        auto read = [](const fs::path& p) {
            ifstream in(p, ios::binary);
            return string(istreambuf_iterator<char>(in), istreambuf_iterator<char>());
        };
        for (bool dirOwner : {false, true}) {
            fs::path target = scratch.dir / (dirOwner ? "owner" : "plain"), tmp;
            fs::path collision = target.string() + ".tmp42", chosen = target.string() + ".tmp7";
            { ofstream out(collision, ios::binary); out << "untouched"; }
            int draws = 0;
            fileutil::detail::tempNameForTest = [&] { return ++draws <= 2 ? 42u : 7u; };
            bool ok = fileutil::writeTemp(target, "test data", true, tmp, dirOwner);
            fileutil::detail::tempNameForTest = {};
            expect(ok && draws == 3 && tmp == chosen && read(chosen) == "test data" &&
                   read(collision) == "untouched", "temp collision retry" + string(dirOwner ? " (dir owner)" : ""));
            fs::remove(chosen);
            draws = 0;
            fileutil::detail::tempNameForTest = [&] { ++draws; return 42u; };
            ok = fileutil::writeTemp(target, "test data", true, tmp, dirOwner);
            fileutil::detail::tempNameForTest = {};
            size_t files = 0;
            for (const auto& e : fs::directory_iterator(scratch.dir)) { (void)e; ++files; }
            expect(!ok && draws == 16 && files == 1 && read(collision) == "untouched",
                   "temp collision limit" + string(dirOwner ? " (dir owner)" : ""));
            fs::remove(collision);
        }
    } catch (const exception& e) {
        expect(false, string("unexpected exception: ") + e.what());
    }
    if (fails) {
        cerr << "random-selftest: " << fails << " of " << checks << " checks failed" << endl;
        return 1;
    }
    cout << "random-selftest: all " << checks << " checks passed" << endl;
    return 0;
}

} // namespace osrandom
