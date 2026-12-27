// anchorbolt start: options, config file, saved identity and pairing.
#include "common/JsonSafe.h"
#include "StartInternal.h"

using namespace std;
using namespace tc;

namespace startimpl {

bool parseArgs(const vector<string>& args, StartOptions& opt) {
    for (size_t i = 0; i < args.size(); ++i) {
        const string& a = args[i];
        auto next = [&](const char* flag) -> optional<string> {
            if (i + 1 >= args.size()) {
                cerr << "anchorbolt agent: " << flag << " needs a value" << endl;
                return nullopt;
            }
            return args[++i];
        };
        if      (a == "--cwd")      { auto v = next("--cwd");      if (!v) return false; opt.cwd = *v; }
        else if (a == "--log-dir")  { auto v = next("--log-dir");  if (!v) return false; opt.logDir = *v; }
        else if (a == "--port")     { auto v = next("--port");     if (!v) return false; opt.port = stoi(*v); opt.portExplicit = true; }
        else if (a == "--grace")    { auto v = next("--grace");    if (!v) return false; opt.graceSec = stoi(*v); }
        else if (a == "--watchdog-timeout") { auto v = next("--watchdog-timeout"); if (!v) return false; opt.watchdogTimeoutSec = stoi(*v); }
        else if (a == "--log-keep") { auto v = next("--log-keep"); if (!v) return false; opt.logKeepDays = stoi(*v); opt.logKeepSet = true; }
        else if (a == "--spool-keep") { auto v = next("--spool-keep"); if (!v) return false; opt.spoolKeepDays = stoi(*v); }
        else if (a == "--spool-max-mb") { auto v = next("--spool-max-mb"); if (!v) return false; opt.spoolMaxMB = stoi(*v); opt.spoolMaxSet = true; }
        else if (a == "--no-disk") { opt.noDisk = true; }
        else if (a == "--server")   { auto v = next("--server");   if (!v) return false; opt.serverUrl = *v; }
        else if (a == "--no-server") { opt.noServer = true; }
        else if (a == "--token")    { auto v = next("--token");    if (!v) return false; opt.token = *v; }
        else if (a == "--token-file") {
            auto v = next("--token-file");
            if (!v) return false;
            ifstream tin(*v);
            string tok;
            if (!tin || !getline(tin, tok)) {
                cerr << "anchorbolt start: cannot read token file " << *v << endl;
                return false;
            }
            while (!tok.empty() && (tok.back() == '\r' || tok.back() == ' ')) tok.pop_back();
            opt.token = tok;
        }
        else if (a == "--pair")     { auto v = next("--pair");     if (!v) return false; opt.pairCode = *v; opt.pairCodeSet = true; }
        else if (a == "--ws-port" || a == "--ws-url") {
            // 0.9.x: the WebSocket command channel. Gone in 0.10.0 (commands
            // ride HTTP to --server); accepted and ignored so an autostart
            // entry that still passes it keeps supervising.
            auto v = next(a.c_str()); if (!v) return false;
            cerr << "anchorbolt start: " << a << " is ignored (0.10.0 has no WebSocket;"
                    " commands go over HTTP to the --server URL)" << endl;
        }
        else if (a == "--deny-update")   { opt.denyUpdate = true; opt.refusalSources["denyUpdate"].commandLine = true; }
        else if (a == "--deny-reboot")   { opt.denyReboot = true; opt.refusalSources["denyReboot"].commandLine = true; }
        else if (a == "--deny-call")     { opt.denyCall = true; opt.refusalSources["denyCall"].commandLine = true; }
        else if (a == "--deny-restart")  { opt.denyRestart = true; opt.refusalSources["denyRestart"].commandLine = true; }
        else if (a == "--monitor-only")  { opt.monitorOnly = true; opt.refusalSources["monitorOnly"].commandLine = true; }
        else if (a == "--no-screenshots") { opt.noScreenshots = true; opt.refusalSources["noScreenshots"].commandLine = true; }
        else if (a == "--mcp-token")     { opt.mcpToken = true; }
        else if (a == "--thumb-interval") { auto v = next("--thumb-interval"); if (!v) return false; opt.thumbIntervalSec = stoi(*v); }
        else if (a == "--thumb-width")    { auto v = next("--thumb-width");    if (!v) return false; opt.thumbWidth = stoi(*v); }
        else if (a == "--thumb-quality")  { auto v = next("--thumb-quality");  if (!v) return false; opt.thumbQuality = stoi(*v); }
        else if (a == "--config") { ++i; /* consumed in the pre-pass */ }
        else if (a == "-p" || a == "--path") { auto v = next("-p"); if (!v) return false; opt.runPath = *v; }
        else if (a == "--") {
            // Everything after -- goes to the app verbatim.
            opt.appArgs.assign(args.begin() + i + 1, args.end());
            break;
        }
        else {
            cerr << "anchorbolt start: unexpected argument '" << a
                 << "' (use -p <path> for the app, app arguments go after --)" << endl;
            return false;
        }
    }
    if (opt.monitorOnly)
        opt.denyCall = opt.denyRestart = opt.denyUpdate = opt.denyReboot = true;
    return true;
}

// Resolve what the user pointed at — a binary, a .app bundle, or a TrussC
// project directory (mirrors trusscli's layout: bin/<name>.app on macOS,
// bin/<name> elsewhere). Empty input means the current directory, so a bare
// `anchorbolt start` inside a project just works. `tried` collects the
// locations probed, for the error message.
fs::path resolveApp(fs::path input, vector<string>& tried) {
    error_code ec;
    if (input.empty()) input = fs::current_path(ec);
    input = fs::absolute(input, ec);

    if (fs::is_regular_file(input, ec)) return input;

    auto bundleBinary = [&](const fs::path& app) -> fs::path {
        fs::path inner = app / "Contents" / "MacOS" / app.stem();
        tried.push_back(inner.string());
        error_code e2;
        return fs::is_regular_file(inner, e2) ? inner : fs::path{};
    };

    if (input.extension() == ".app" && fs::is_directory(input, ec)) {
        return bundleBinary(input);
    }
    if (fs::is_directory(input, ec)) {
        // Candidate file names: the name trussc_app() recorded in the build
        // cache (local.cmake's TC_OUTPUT_NAME renames the executable), then
        // the folder name for projects that never recorded one.
        vector<string> names;
        for (const char* bd : {"build-linux", "build-windows", "build-macos"}) {
            ifstream cache(input / bd / "CMakeCache.txt");
            string line;
            while (getline(cache, line)) {
                if (line.rfind("TC_APP_OUTPUT_NAME:", 0) != 0) continue;
                size_t eq = line.find('=');
                if (eq != string::npos && eq + 1 < line.size()) {
                    string n = line.substr(eq + 1);
                    while (!n.empty() && isspace((unsigned char)n.back())) n.pop_back();
                    if (!n.empty() && find(names.begin(), names.end(), n) == names.end())
                        names.push_back(n);
                }
                break;
            }
        }
        string folder = input.filename().string();
        if (find(names.begin(), names.end(), folder) == names.end()) names.push_back(folder);

        for (const string& name : names) {
            if (fs::path p = bundleBinary(input / "bin" / (name + ".app")); !p.empty()) return p;
#ifdef _WIN32
            fs::path exe = input / "bin" / (name + ".exe");
            tried.push_back(exe.string());
            if (fs::is_regular_file(exe, ec)) return exe;
#endif
            fs::path flat = input / "bin" / name;
            tried.push_back(flat.string());
            if (fs::is_regular_file(flat, ec)) return flat;
        }
        // Last resort: exactly one .app in bin/ (project dir renamed etc.)
        fs::path onlyApp;
        for (auto& e : fs::directory_iterator(input / "bin", ec)) {
            if (e.path().extension() == ".app" && fs::is_directory(e.path(), ec)) {
                if (!onlyApp.empty()) { onlyApp.clear(); break; }  // ambiguous
                onlyApp = e.path();
            }
        }
        if (!onlyApp.empty()) {
            if (fs::path p = bundleBinary(onlyApp); !p.empty()) return p;
        }
    } else {
        tried.push_back(input.string());
    }
    return {};
}

// Config file: JSON with comments allowed. Loaded BEFORE flags, so flags win.
// The token itself is deliberately NOT a config key — configs get committed
// to git; secrets live in `tokenFile` (a path) or the ANCHORBOLT_TOKEN env.
bool loadConfig(const fs::path& path, StartOptions& opt) {
    ifstream in(path);
    if (!in) {
        cerr << "anchorbolt start: cannot read config " << path.string() << endl;
        return false;
    }
    Json c;
    try {
        c = jsafe::parseOrThrow(in, jsafe::kMaxNesting, true);
    } catch (const std::exception& e) {
        cerr << "anchorbolt start: config parse error in " << path.string()
             << ": " << e.what() << endl;
        return false;
    }
    const string configName = fs::absolute(path).string();
    if (!c.is_object()) {
        cerr << "anchorbolt start: " << configName << ": config must be an object (got "
             << c.type_name() << ")" << endl;
        return false;
    }
    for (const char* key : {"denyCall", "denyRestart", "denyUpdate", "denyReboot", "monitorOnly", "noScreenshots"}) {
        if (!c.contains(key)) continue;
        if (!c[key].is_boolean()) {
            cerr << "anchorbolt start: " << configName << ": \"" << key
                 << "\" must be true or false (got a " << c[key].type_name() << ")" << endl;
            return false;
        }
        opt.refusalSources[key].config = c[key].get<bool>();
    }
    if (c.contains("token")) {
        cerr << "anchorbolt start: config contains a 'token' key - refusing to read it.\n"
             << "Configs end up in git; put the token in a separate file and point\n"
             << "'tokenFile' at it (or use the ANCHORBOLT_TOKEN env var)." << endl;
    }
    if (c.contains("app")) {
        // Relative app paths resolve next to the config file, not our cwd.
        fs::path a = c["app"].get<string>();
        opt.runPath = (a.is_absolute() ? a : path.parent_path() / a).string();
    }
    if (c.contains("args") && c["args"].is_array()) {
        opt.appArgs.clear();
        for (auto& a : c["args"]) opt.appArgs.push_back(a.get<string>());
    }
    opt.cwd       = c.value("cwd", opt.cwd);
    // No "id" or "server" key: id is server-assigned (from the token); the
    // fleet URL is persisted in the private token file so it belongs to the
    // installation, not the repo — like a git remote, not part of the commit.
    // Use --server (once) or --no-server to opt out of joining a fleet.
    if (c.contains("server")) {
        cerr << "anchorbolt start: config's 'server' key is no longer read.\n"
             << "The fleet URL is remembered per-install in the token file;\n"
             << "pass --server <url> once (or --no-server) instead." << endl;
    }
    if (c.contains("port")) { opt.port = c["port"].get<int>(); opt.portExplicit = true; }
    for (const char* k : {"wsPort", "wsUrl"}) {
        if (c.contains(k))
            cerr << "anchorbolt start: config key '" << k << "' is ignored (0.10.0 has no"
                    " WebSocket; commands go over HTTP to the fleet server URL)" << endl;
    }
    opt.denyUpdate   = c.value("denyUpdate", opt.denyUpdate);
    opt.denyReboot   = c.value("denyReboot", opt.denyReboot);
    opt.denyCall     = c.value("denyCall", opt.denyCall);
    opt.denyRestart  = c.value("denyRestart", opt.denyRestart);
    opt.monitorOnly  = c.value("monitorOnly", opt.monitorOnly);
    opt.noScreenshots = c.value("noScreenshots", opt.noScreenshots);
    opt.noDisk    = c.value("noDisk", opt.noDisk);
    opt.mcpToken  = c.value("mcpToken", opt.mcpToken);
    if (c.contains("update") && c["update"].is_array()) {
        opt.updateCmds.clear();
        for (auto& u : c["update"]) opt.updateCmds.push_back(u.get<string>());
        opt.updateCustom = true;
    }
    opt.graceSec  = c.value("grace", opt.graceSec);
    opt.watchdogTimeoutSec = c.value("watchdogTimeout", opt.watchdogTimeoutSec);
    if (c.contains("log") && c["log"].is_object()) {
        auto& l = c["log"];
        opt.logDir      = l.value("dir", opt.logDir);
        opt.logKeepDays = l.value("keepDays", opt.logKeepDays);
        if (l.contains("keepDays")) opt.logKeepSet = true;
    }
    if (c.contains("spool") && c["spool"].is_object()) {
        auto& sp = c["spool"];
        opt.spoolKeepDays = sp.value("keepDays", opt.spoolKeepDays);
        opt.spoolMaxMB    = sp.value("maxMB", opt.spoolMaxMB);
        if (sp.contains("maxMB")) opt.spoolMaxSet = true;
    }
    if (c.contains("thumb") && c["thumb"].is_object()) {
        auto& t = c["thumb"];
        opt.thumbIntervalSec = t.value("interval", opt.thumbIntervalSec);
        opt.thumbWidth       = t.value("width", opt.thumbWidth);
        opt.thumbQuality     = t.value("quality", opt.thumbQuality);
    }
    // "notify" is the user-facing key (matches the dashboard's Notify tab and
    // the server's notify.json); "sinks" — the engine's internal name — keeps
    // working so existing configs don't break.
    if (c.contains("notify")) {
        opt.sinks = parseSinks(c["notify"], path.parent_path());
    } else if (c.contains("sinks")) {
        opt.sinks = parseSinks(c["sinks"], path.parent_path());
    }
    if (c.contains("tokenFile")) {
        // Relative paths resolve next to the config file, not our cwd.
        fs::path tf = path.parent_path() / fs::path(c["tokenFile"].get<string>());
        ifstream tin(tf);
        string tok;
        if (tin && getline(tin, tok)) {
            while (!tok.empty() && (tok.back() == '\r' || tok.back() == ' ')) tok.pop_back();
            opt.token = tok;
        } else {
            cerr << "anchorbolt start: cannot read tokenFile " << tf.string() << endl;
            return false;
        }
    }
    opt.configPath = fs::absolute(path).string();
    logNotice("anchorbolt") << "config loaded: " << path.string();
    return true;
}

// Where the paired identity persists: ALWAYS the platform-private state dir
// (~/Library/Logs/anchorbolt/<key>, %LOCALAPPDATA%\anchorbolt\<key>, etc.),
// never next to the config or the --log-dir — those can live inside a git
// repo, and this file holds a token (the exact leak the config 'token' ban
// guards against). The location is keyed by the BINARY NAME (stable across
// the pairing run and later restarts); the server-assigned id lives INSIDE
// the file. Read back on later (non-pair) runs as the lowest-priority token
// source, so an app keeps its token across restarts.
fs::path platformLogDir(const string& appId);  // defined below

fs::path pairTokenFile(const fs::path& runPath) {
    // Key by binary name + a hash of the absolute path, so two same-named apps
    // installed at different paths get distinct token files (no cross-adoption
    // of one app's id/token by another). The name stays in the dir for
    // readability; the full path is also written into the JSON so a human can
    // tell which install a file belongs to. FNV-1a (not std::hash) so the key
    // is stable across builds and platforms — a moved install re-pairs, which
    // is the intended behavior.
    string key = runPath.stem().string();
    for (char& c : key)
        if (!isalnum((unsigned char)c) && c != '-' && c != '_' && c != '.') c = '-';
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : runPath.string()) { h ^= c; h *= 1099511628211ull; }
    char hex[17];
    snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)h);
    return platformLogDir(key + "-" + hex) / "anchorbolt.token.json";
}

SavedIdentity loadPairTokenFile(const fs::path& file) {
    SavedIdentity s;
    ifstream in(file);
    if (!in) return s;
    Json j;
    try { j = jsafe::parseOrThrow(in); } catch (...) { return s; }
    s.loaded = true;
    if (j.contains("id")     && j["id"].is_string())     s.appId     = j["id"].get<string>();
    if (j.contains("token")  && j["token"].is_string())  s.token     = j["token"].get<string>();
    if (j.contains("server") && j["server"].is_string()) s.serverUrl = j["server"].get<string>();
    return s;
}

// Write {id, token, server, path} atomically (0600). Server is stored so a
// plain `anchorbolt start` can reconnect to the same fleet on its own, and
// so a later --server that disagrees can prompt for a re-pair.
bool savePairTokenFile(const fs::path& file, const string& appId,
                       const string& token, const string& serverUrl,
                       const fs::path& runPath) {
    error_code ec;
    fs::create_directories(file.parent_path(), ec);
    Json j = {{"id", appId}, {"token", token}, {"path", runPath.string()}};
    if (!serverUrl.empty()) j["server"] = serverUrl;
    // Created owner-only from the start (no window where it is world-readable).
    if (!fileutil::writeAtomic(file, j.dump(2) + "\n")) return false;
    return fs::exists(file, ec);
}

// Why a bootstrap request (pair, whoami) failed, for the person at the
// terminal: the server's message, or what a 404 or no answer means.
string bootstrapError(const string& what, const string& serverUrl, const tcx::curl::HttpResponse& res) {
    if (res.statusCode == 0) return "server " + serverUrl + " unreachable";
    Json j = jsafe::parse(res.body);
    string why = venueRefusal(res.statusCode, j);
    if (why.empty()) why = replyError(j, res.body);
    return what + " failed (HTTP " + to_string(res.statusCode) + "): " + why;
}

// Ask the fleet server which id this agent token authenticates (POST
// /api/v/whoami). Lets an app run with just its token and no client-side id.
// On failure, err says why (a bad token, incompatible protocols, no /api/v).
optional<string> resolveIdFromServer(const string& serverUrl, const string& token, string& err) {
    tcx::curl::HttpClient cli;
    cli.setBaseUrl(serverUrl);
    cli.setTimeout(5);
    cli.setBearerToken(token);
    auto res = cli.request("POST", string(proto::kPrefix) + "whoami",
                           dumpSafe(venueRequest()),
                           "application/json");
    if (res.statusCode != 200) {
        err = bootstrapError("whoami", serverUrl, res);
        if (res.statusCode == 401) err += " (the token is revoked, or --server is another fleet server)";
        return nullopt;
    }
    Json j = jsafe::parse(res.body);
    string id = jsafe::str(j, "app");
    if (id.empty()) { err = "whoami reply without an app id"; return nullopt; }
    // The id names this venue's state dir: only what serve itself accepts.
    if (!proto::validId(id)) {
        err = "whoami reply has an invalid app id ([A-Za-z0-9._-]{1,64} expected): is --server a fleet server?";
        return nullopt;
    }
    // Taken whatever the reply's protocol fields say: the token resolved an id.
    noteProtocol(j);
    return id;
}

// Redeem a 6-digit pairing code at the fleet server for this app's
// server-assigned id + agent token. Fills opt on success; sets err otherwise.
bool redeemPairCode(const string& serverUrl, const string& code,
                    StartOptions& opt, string& err) {
    tcx::curl::HttpClient cli;
    cli.setBaseUrl(serverUrl);
    cli.setTimeout(5);
    auto res = cli.request("POST", string(proto::kPrefix) + "pair",
                           dumpSafe(venueRequest({{"code", code}})),
                           "application/json");
    if (res.statusCode != 200) {
        err = bootstrapError("pairing", serverUrl, res);
        return false;
    }
    Json pr = jsafe::parse(res.body);
    if (!pr.is_object()) { err = "pairing response was not JSON"; return false; }
    opt.appId = jsafe::str(pr, "app");
    opt.token = jsafe::str(pr, "token");
    if (opt.appId.empty() || opt.token.empty()) {
        err = "pairing response missing app/token";
        return false;
    }
    // The id names this venue's state dir: only what serve itself accepts.
    if (!proto::validId(opt.appId)) {
        err = "pairing reply has an invalid app id (" + to_string(opt.appId.size()) +
              " chars; [A-Za-z0-9._-]{1,64} expected): is --server a fleet server?";
        opt.appId.clear();
        opt.token.clear();
        return false;
    }
    // Taken whatever the reply's protocol fields say: the code is used up.
    noteProtocol(pr);
    return true;
}

} // namespace startimpl

// Declared in SysUtil.h; deploy, autostart and kiosk use it too.
bool sysutil::stdinIsTty() {
#ifdef _WIN32
    // Only a real Win32 console (cmd.exe / PowerShell) counts as interactive.
    // git-bash/mintty pipes stdin to native programs over an MSYS pty, where a
    // blocking getline can't consume typed lines (the classic "needs winpty"
    // case) — treating it as a TTY only produces a hang, so we deliberately
    // report non-interactive there and the caller prints the --pair hint.
    // _isatty() is not enough: it is true for any character device, NUL
    // included, so `< NUL` would look interactive and then hit EOF.
    // GetConsoleMode succeeds only on a console input handle.
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    return h != nullptr && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode) != 0;
#else
    return isatty(STDIN_FILENO) != 0;
#endif
}

namespace startimpl {

bool isPairCode(const string& code) {
    return code.size() == 6 &&
           all_of(code.begin(), code.end(), [](char c){ return c >= '0' && c <= '9'; });
}

// Interactive onboarding: with a terminal attached, ask for a 6-digit pairing
// code (redeemed immediately) or an agent token (validated later by whoami).
// Fills opt.token (+ opt.appId for the pairing path). Never called without a
// TTY, so systemd/launchd runs stay non-interactive.
//
// `intro` prints once above the prompt (empty = default onboarding message).
// An empty FIRST line is treated as cancel — the caller keeps any existing
// saved identity untouched. Later empty lines just re-prompt.
bool promptOnboard(StartOptions& opt, const string& intro) {
    if (!intro.empty()) cout << intro << flush;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (intro.empty()) {
            cout << "This app has no token yet. Enter a 6-digit pairing code from the\n"
                    "dashboard, or paste an agent token (tc-...): " << flush;
        } else {
            cout << (attempt == 0 ? "Code or token (empty to cancel): "
                                  : "Try again (empty to cancel): ") << flush;
        }
        string line;
        if (!getline(cin, line)) return false;  // EOF / closed stdin
        // Trim surrounding whitespace.
        size_t a = line.find_first_not_of(" \t\r\n");
        size_t b = line.find_last_not_of(" \t\r\n");
        line = (a == string::npos) ? "" : line.substr(a, b - a + 1);
        if (line.empty()) {
            if (attempt == 0) return false;  // cancel: leave any saved identity intact
            continue;
        }

        if (isPairCode(line)) {
            string err;
            if (redeemPairCode(opt.serverUrl, line, opt, err)) {
                logNotice("anchorbolt") << "paired as '" << opt.appId << "'";
                return true;
            }
            cerr << "  " << err << " - try again" << endl;
        } else {
            opt.token = line;   // whoami validates it and resolves the id next
            return true;
        }
    }
    cerr << "anchorbolt start: no valid code or token entered" << endl;
    return false;
}

// Platform-conventional log home (CWD-relative defaults break under
// launchd/systemd, whose cwd is /). --log-dir / config log.dir override.
fs::path platformLogDir(const string& appId) {
    return datadir::stateBase() / appId;   // one platform-dir definition (DataDir.h)
}

// A commented anchorbolt.json to start from: write it out, tweak the app path,
// and run. The config parser allows // comments, so this round-trips as-is.
// No "server"/"token"/"id" keys — those are per-install state (like a git
// remote), not project spec: pass --server (once) or --no-server on the CLI.
void printConfigTemplate() {
    cout <<
        "{\n"
        "  // The app to supervise: a TrussC project dir, a .app bundle, or a binary.\n"
        "  \"app\": \"./bin/myApp.app/Contents/MacOS/myApp\",\n"
        "  // Extra arguments handed to the app on launch.\n"
        "  \"args\": [\"--fullscreen\"],\n"
        "\n"
        "  // --- fleet ---\n"
        "  // The fleet URL and agent token are NOT stored here (URL is per-install,\n"
        "  // like a git remote; token is a secret). Pair the machine once with\n"
        "  //   anchorbolt start --server https://ops.example.com --pair <6-digit-code>\n"
        "  // and later `anchorbolt start` alone reuses both (id/token/server persist\n"
        "  // privately, 0600, outside the repo). Add --no-server to force local-only.\n"
        "  // Or point at a gitignored file that holds a pre-minted token:\n"
        "  // \"tokenFile\": \"anchorbolt.token\",\n"
        "\n"
        "  // An autostart entry carries only the settings of anchorbolt.json in the folder\n"
        "  // given to -p (for a binary: the folder it is in), whatever --config this start used.\n"
        "  // Remote control works unless denyCall is true, and only if the app\n"
        "  // registered control tools (mcp::setToolLevel(mcp::ToolLevel::Control)). Remote update\n"
        "  // (git pull + rebuild) is allowed by default for operators; set denyUpdate\n"
        "  // true to refuse it for this app.\n"
        "  // \"denyUpdate\": false,\n"
        "  // Without denyReboot an operator can reboot the machine. Whether the app runs again\n"
        "  // afterwards depends on how the machine starts it (see 'anchorbolt autostart').\n"
        "  // Linux: systemctl reboot; Windows: shutdown /r /t 0; macOS: not supported.\n"
        "  // The system must allow this user to reboot. Set denyReboot true to refuse it.\n"
        "  // \"denyReboot\": false,\n"
        "  // Refuse every fleet app tool call: console, Screenshot, live mouse/keys and\n"
        "  // MCP app_call. Tool listing, health, logs, thumbnails and live view still work.\n"
        "  // Images are controlled separately by noScreenshots.\n"
        "  // \"denyCall\": false,\n"
        "  // Refuse remote restart only; exit/hang restarts still work. Update, rollback\n"
        "  // and reboot also restart the app and have their own options.\n"
        "  // \"denyRestart\": false,\n"
        "  // All four deny options in one; health, logs and images are still sent.\n"
        "  // \"monitorOnly\": false,\n"
        "\n"
        "  // Screen images. thumb.interval is the automatic push (seconds; 0 = never,\n"
        "  // but the dashboard can still ask for a look). Reading the screen can cost\n"
        "  // the app a frame, so hitch-sensitive installations can use e.g. 3600.\n"
        "  // noScreenshots true = this machine sends no images at all: no thumbnails,\n"
        "  // no status images, live view and screenshot tool calls refused.\n"
        "  // \"thumb\": { \"interval\": 30 },\n"
        "  // \"noScreenshots\": false,\n"
        "\n"
        "  // While the fleet server is unreachable, heartbeats, events and images wait\n"
        "  // in a spool and are sent later: at most keepDays old and maxMB in total.\n"
        "  // \"spool\": { \"keepDays\": 3, \"maxMB\": 500 },\n"
        "\n"
        "  // noDisk true = write nothing to disk (read-only system images whose writes\n"
        "  // go to RAM): logs and records are kept in memory only, at most spool.maxMB\n"
        "  // (default 32 in this mode), and are lost on power-off; only what reached\n"
        "  // the fleet server is kept. log.dir / log.keepDays are refused with it.\n"
        "  // \"noDisk\": false,\n"
        "\n"
        "  // mcpToken true = a random TRUSSC_MCP_TOKEN for each app launch; start sends\n"
        "  // it on every request to the app's MCP server. It keeps out processes of\n"
        "  // OTHER OS users on this machine (worth it on a PC shared by several users);\n"
        "  // processes of the same user can read it anyway. Needs TrussC with\n"
        "  // TRUSSC_MCP_TOKEN support; older apps ignore it. For connecting by hand the\n"
        "  // token is in the owner-only file mcp-token next to the supervisor lock.\n"
        "  // \"mcpToken\": false,\n"
        "\n"
        "  // Restart the app if it stops answering the health check for this long, in\n"
        "  // seconds (0 = only restart when the process actually exits).\n"
        "  \"watchdogTimeout\": 10,\n"
        "\n"
        "  // Webhook notifications. Keep secret URLs in urlFile/urlEnv, never inline.\n"
        "  \"notify\": [\n"
        "    // { \"preset\": \"slack\", \"urlFile\": \"slack.url\" },\n"
        "    // { \"preset\": \"ntfy\",  \"url\": \"https://ntfy.sh/my-app-alerts\" }\n"
        "  ]\n"
        "}\n";
}

} // namespace startimpl

using namespace startimpl;

fs::path startResolveApp(const fs::path& input, vector<string>& tried) {
    return resolveApp(input, tried);
}

fs::path startIdentityFile(const fs::path& runPath) {
    return pairTokenFile(runPath);
}
