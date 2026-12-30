#include "HostCheck.h"
#include "common/Cli.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <iostream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

using namespace std;

namespace hostcheck {

namespace {

string lower(string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

bool validPort(const string& p) {
    if (p.empty() || p.size() > 5) return false;
    for (char c : p) if (!isdigit((unsigned char)c)) return false;
    int n = stoi(p);
    return n > 0 && n <= 65535;
}

// Four dot-separated decimal parts of 0-255. A bare integer or fewer parts
// is not taken as an address.
bool dottedQuad(const string& h) {
    int parts = 0;
    size_t i = 0;
    while (i <= h.size()) {
        size_t end = min(h.find('.', i), h.size());
        size_t len = end - i;
        if (len == 0 || len > 3) return false;
        for (size_t k = i; k < end; ++k) if (!isdigit((unsigned char)h[k])) return false;
        if (stoi(h.substr(i, len)) > 255) return false;
        ++parts;
        i = end + 1;
    }
    return parts == 4;
}

string stripDot(string s) {
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s;
}

}  // namespace

string machineName() {
#ifdef _WIN32
    char buf[256];
    DWORD n = sizeof(buf);
    if (!GetComputerNameExA(ComputerNameDnsHostname, buf, &n)) return "";
    return string(buf, n);
#else
    char buf[256] = {};
    if (gethostname(buf, sizeof(buf) - 1) != 0) return "";
    return buf;
#endif
}

vector<string> ownNames(const string& machine, const string& publicUrl) {
    vector<string> out;
    string m = stripDot(lower(machine));
    const string local = ".local";
    if (!m.empty() && m != "localhost") {
        out.push_back(m);
        if (m.size() > local.size() && m.compare(m.size() - local.size(), local.size(), local) == 0)
            out.push_back(m.substr(0, m.size() - local.size()));
        else
            out.push_back(m + local);
    }
    size_t sep = publicUrl.find("://");
    if (sep != string::npos) {
        string rest = publicUrl.substr(sep + 3);
        // A bracketed IPv6 host is allowed anyway.
        if (!rest.empty() && rest[0] != '[') {
            string h = stripDot(lower(rest.substr(0, rest.find_first_of(":/"))));
            if (!h.empty()) out.push_back(h);
        }
    }
    return out;
}

bool allowed(const string& hostHeader, const vector<string>& names) {
    const string& v = hostHeader;
    if (v.empty()) return false;
    if (v[0] == '[') {
        size_t end = v.find(']');
        if (end == string::npos || end < 3 || end > 46) return false;
        bool colon = false;
        for (size_t i = 1; i < end; ++i) {
            char c = v[i];
            if (c == ':') colon = true;
            else if (!isxdigit((unsigned char)c) && c != '.') return false;
        }
        if (!colon) return false;
        if (end + 1 == v.size()) return true;
        return v[end + 1] == ':' && validPort(v.substr(end + 2));
    }
    size_t colon = v.find(':');
    string host = v.substr(0, colon);
    if (colon != string::npos && !validPort(v.substr(colon + 1))) return false;
    for (char c : host)
        if (!isalnum((unsigned char)c) && c != '-' && c != '.') return false;
    host = stripDot(lower(host));
    if (host.empty()) return false;
    if (dottedQuad(host) || host == "localhost") return true;
    return find(names.begin(), names.end(), host) != names.end();
}

int cmdSelftest(const vector<string>&) {
    int checks = 0, fails = 0;
    auto names = ownNames("Build-Box", "https://Ops.Example.com:8443");
    struct Row { const char* host; bool want; };
    const Row rows[] = {
        {"127.0.0.1", true},
        {"192.168.1.20:8080", true},
        {"[::1]", true},
        {"[fe80::1]:8080", true},
        {"[::ffff:192.168.1.20]:80", true},
        {"localhost", true},
        {"localhost:8080", true},
        {"LocalHost:8080", true},
        {"localhost.", true},
        {"localhost.:8080", true},
        {"build-box", true},
        {"BUILD-BOX:8080", true},
        {"build-box.local", true},
        {"Build-Box.Local.:8080", true},
        {"ops.example.com", true},
        {"ops.example.com:443", true},
        {"other.example", false},
        {"other.example:8080", false},
        {"localhost.example.com", false},
        {"127.0.0.1.example.com", false},
        {"example.com:80@localhost", false},
        {"build-box.example.com", false},
        {"example.com", false},
        {"", false},
        {":8080", false},
        {"local host", false},
        {"localhost,other.example", false},
        {"localhost:", false},
        {"localhost:0", false},
        {"localhost:65536", false},
        {"localhost:80:80", false},
        {"2130706433", false},
        {"127.1", false},
        {"256.0.0.1", false},
        {"1.2.3.4.5", false},
        {"[::1", false},
        {"[]", false},
        {"[localhost]", false},
        {"[::1]x", false},
        {"[::1]:0", false},
        {"[::1]:", false},
        {"127.0.0.1:", false},
        {"localhost..", false},
        {"0.0.0.0", true},
        {"127.0.0.1:080", true},
        {"127.0.0.1:00080", true},
        {"127.0.0.1:000080", false},
    };
    for (const Row& r : rows) {
        ++checks;
        bool got = allowed(r.host, names);
        if (got != r.want) {
            ++fails;
            cerr << "FAIL '" << r.host << "': got " << (got ? "allowed" : "refused")
                 << ", want " << (r.want ? "allowed" : "refused") << endl;
        }
    }
    // A machine name with '_' is not a valid host name: it never matches.
    ++checks;
    if (allowed("my_box", ownNames("My_Box", "")) || allowed("my_box.local:8080", ownNames("My_Box", ""))) {
        ++fails;
        cerr << "FAIL 'my_box' with machine name My_Box: got allowed, want refused" << endl;
    }
    // ownNames(): a name that already ends in .local, no machine name, no
    // public URL, a public URL with an IPv6 host.
    auto expectNames = [&](const string& what, const vector<string>& got, const vector<string>& want) {
        ++checks;
        if (got != want) {
            ++fails;
            cerr << "FAIL ownNames " << what << ":";
            for (const auto& n : got) cerr << " '" << n << "'";
            cerr << endl;
        }
    };
    expectNames("machine and public URL", names, {"build-box", "build-box.local", "ops.example.com"});
    expectNames("name ending in .local", ownNames("Studio-Mac.local.", ""), {"studio-mac.local", "studio-mac"});
    expectNames("no machine name", ownNames("", "http://localhost:8080"), {"localhost"});
    expectNames("IPv6 public URL", ownNames("box", "https://[2001:db8::1]:8443"), {"box", "box.local"});

    {
        struct TestSwitch {
            string name, previous;
            bool hadPrevious;
            explicit TestSwitch(string n) : name(std::move(n)) {
                const char* value = getenv(name.c_str());
                hadPrevious = value != nullptr;
                if (value) previous = value;
            }
            int set(const char* value) {
#ifdef _WIN32
                return _putenv_s(name.c_str(), value ? value : "");
#else
                return value ? setenv(name.c_str(), value, 1) : unsetenv(name.c_str());
#endif
            }
            ~TestSwitch() { set(hadPrevious ? previous.c_str() : nullptr); }
        } var("ANCHORBOLT_TEST_ZZ_SELFTEST");
        auto check = [&](const string& what, bool ok) {
            ++checks;
            if (!ok) { ++fails; cerr << "FAIL " << what << endl; }
        };
        const char* value = "private-selftest-value-never-log";
        check("set test switch", var.set(value) == 0);
        auto switches = cli::testSwitches();
        check("test switch name is listed", find(switches.begin(), switches.end(), var.name) != switches.end());
        check("test switch value is absent", cli::testSwitchWarning(switches).find(value) == string::npos);
        check("test switch names sorted", is_sorted(switches.begin(), switches.end(), [](const string& a, const string& b) {
#ifdef _WIN32
            return lower(a) < lower(b);
#else
            return a < b;
#endif
        }));
#ifndef _WIN32
        check("set empty test switch", var.set("") == 0);
        switches = cli::testSwitches();
        check("empty test switch is listed", find(switches.begin(), switches.end(), var.name) != switches.end());
#endif
        check("unset test switch", var.set(nullptr) == 0);
        switches = cli::testSwitches();
        check("unset test switch is absent", find(switches.begin(), switches.end(), var.name) == switches.end());
        check("no switches has no warning", cli::testSwitchWarning({}).empty());
        check("test switch warning lists names", cli::testSwitchWarning({"A", "B"}) ==
              "test switches are set in the environment (not for normal use): A, B");
        TestSwitch reboot("ANCHORBOLT_REBOOT_CMD"), other("ANCHORBOLT_REBOOT_CMDX");
        check("set reboot command and a longer name", reboot.set(value) == 0 && other.set(value) == 0);
        switches = cli::testSwitches();
        check("reboot command is listed", find(switches.begin(), switches.end(), reboot.name) != switches.end());
        check("longer name is not listed", find(switches.begin(), switches.end(), other.name) == switches.end());
        TestSwitch odd("ANCHORBOLT_TEST_ZZ_SELFTEST-" + string(80, 'X'));
        check("set test switch with long name", odd.set(value) == 0);
        switches = cli::testSwitches();
        string sanitized = ("ANCHORBOLT_TEST_ZZ_SELFTEST?" + string(80, 'X')).substr(0, 64);
        check("test switch name sanitized and bounded", find(switches.begin(), switches.end(), sanitized) != switches.end());
    }

    if (fails) {
        cerr << "host-selftest: " << fails << " of " << checks << " checks failed" << endl;
        return 1;
    }
    cout << "host-selftest: all " << checks << " checks passed" << endl;
    return 0;
}

}  // namespace hostcheck
