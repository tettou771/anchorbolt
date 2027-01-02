// anchorbolt start: options, config file, saved identity and pairing.
#include "common/JsonSafe.h"
#include "StartInternal.h"
#include "ConfigKeys.h"

using namespace std;
using namespace tc;

namespace startimpl {

// Every option of start and whether a value follows. parseArgs knows no other, and the
// options read before it find their way with the same list.
const map<string, bool>& startFlags() {
    static const map<string, bool> flags = {
        {"-p", true}, {"--path", true}, {"--config", true}, {"--cwd", true}, {"--log-dir", true},
        {"--port", true}, {"--grace", true}, {"--watchdog-timeout", true}, {"--update-timeout", true},
        {"--log-keep", true}, {"--spool-keep", true}, {"--spool-max-mb", true}, {"--no-disk", false},
        {"--server", true}, {"--no-server", false}, {"--token", true}, {"--token-file", true},
        {"--pair", true}, {"--ws-port", true}, {"--ws-url", true}, {"--deny-update", false},
        {"--deny-reboot", false}, {"--deny-call", false}, {"--deny-restart", false},
        {"--monitor-only", false}, {"--no-screenshots", false}, {"--mcp-token", false},
        {"--thumb-interval", true}, {"--thumb-width", true}, {"--thumb-quality", true}};
    return flags;
}

// The last value of an option needed before parseArgs (empty --config = not given).
static bool earlyArgument(const vector<string>& args, const vector<string>& names, fs::path& path) {
    path.clear();
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--") break;
        auto flag = startFlags().find(args[i]);
        if (flag == startFlags().end() || !flag->second) continue;
        bool wanted = find(names.begin(), names.end(), args[i]) != names.end();
        if (i + 1 == args.size() || (wanted && args[i] != "--config" && args[i + 1].empty())) {
            if (!wanted) break;
            cerr << "anchorbolt start: " << args[i] << " needs a value" << endl;
            return false;
        }
        ++i;
        if (wanted) path = args[i];
    }
    return true;
}

bool configArgument(const vector<string>& args, fs::path& path) { return earlyArgument(args, {"--config"}, path); }
// "-p ." is the same as no -p.
bool pathArgument(const vector<string>& args, fs::path& path) {
    if (!earlyArgument(args, {"-p", "--path"}, path)) return false;
    if (isCurrentFolder(path)) path.clear();
    return true;
}

bool parseArgs(const vector<string>& args, StartOptions& opt) {
    fs::path config;
    if (!configArgument(args, config)) return false;
    int configs = 0;
    const string configured = opt.runPath;   // the config's "app", which counts without -p
    for (size_t i = 0; i < args.size(); ++i) {
        const string& a = args[i];
        const auto known = startFlags().find(a);
        auto next = [&](const char* flag) -> optional<string> {
            if (!known->second || i + 1 >= args.size()) {
                cerr << "anchorbolt start: " << flag << " needs a value" << endl;
                return nullopt;
            }
            return args[++i];
        };
        if (known == startFlags().end() && a != "--") {
            cerr << "anchorbolt start: unexpected argument '" << a
                 << "' (use -p <path> for the app, app arguments go after --)" << endl;
            return false;
        }
        if      (a == "--cwd")      { auto v = next("--cwd");      if (!v) return false; opt.cwd = *v; }
        else if (a == "--log-dir")  { auto v = next("--log-dir");  if (!v) return false; opt.logDir = *v; }
        else if (a == "--port")     { auto v = next("--port");     if (!v) return false; opt.port = stoi(*v); opt.portExplicit = true; }
        else if (a == "--grace")    { auto v = next("--grace");    if (!v) return false; opt.graceSec = stoi(*v); }
        else if (a == "--watchdog-timeout") { auto v = next("--watchdog-timeout"); if (!v) return false; opt.watchdogTimeoutSec = stoi(*v); }
        else if (a == "--update-timeout") { auto v = next("--update-timeout"); if (!v) return false; opt.updateTimeoutSec = stoi(*v); }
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
        else if (a == "--config") {
            ++i; // Loaded in the pre-pass; report a repeated option only here.
            if (++configs == 2) configWarning(opt, "--config is given twice; the last one counts");
        }
        else if (a == "-p" || a == "--path") {
            auto v = next(a.c_str());
            if (!v) return false;
            opt.runPathSet = !isCurrentFolder(*v);   // "-p ." is the same as no -p
            opt.runPath = opt.runPathSet ? *v : configured;
        }
        else if (a == "--") {
            // Everything after -- goes to the app verbatim.
            opt.appArgs.assign(args.begin() + i + 1, args.end());
            break;
        }
        else {
            cerr << "anchorbolt start: " << a << " is not handled" << endl;   // only in startFlags()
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
        if (!folder.empty() && find(names.begin(), names.end(), folder) == names.end()) names.push_back(folder);
        if (names.empty()) tried.push_back((input / "bin").string());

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
bool loadConfig(const fs::path& given, StartOptions& opt) {
    // Absolute: relative paths in the file count from its folder.
    error_code ec;
    fs::path path = fs::absolute(given, ec);
    if (ec) path = given;
    string text;
    if (string reason = readConfigFile(path, text); !reason.empty()) {
        cerr << "anchorbolt start: cannot read config " << path.string() << ": " << reason << endl;
        return false;
    }
    auto result = parseConfig(text);
    const string configName = path.string();
    if (!result.error.empty()) {
        cerr << "anchorbolt start: " << configName << ": " << result.error << endl;
        return false;
    }
    for (const auto& warning : result.warnings)
        configWarning(opt, "config " + configName + ": " + warning);
    try { applyConfig(result.json, opt, path); }
    catch (const exception& e) {
        cerr << "anchorbolt start: " << configName << ": " << e.what() << endl;
        return false;
    }
    opt.configPath = configName;
    opt.configMistakes = std::move(result.mistakes);
    logNotice("anchorbolt") << "config loaded: " << configName;
    return true;
}

// Exactly one file is read: --config, else with -p the anchorbolt.json of that folder and
// no other, else the one in the current folder.
bool loadStartConfig(const vector<string>& args, StartOptions& opt) {
    fs::path config, app;
    if (!configArgument(args, config) || !pathArgument(args, app)) return false;
    if (!config.empty()) return loadConfig(config, opt);
    auto choice = findConfig(app);
    if (!choice.error.empty()) {
        cerr << "anchorbolt start: " << choice.error << endl;
        return false;
    }
    opt.configExpected = choice.file.string();
    return !choice.found || loadConfig(choice.file, opt);
}

// The "app" of the config in the -p folder, for a folder without an app of its own name.
// Spelled as `cd <folder> && start` spells it: the spelling names the state folder.
fs::path configAppInFolder(const StartOptions& opt) {
    if (!opt.runPathSet || opt.configApp.empty()) return {};
    error_code ec;
    fs::path folder = opt.runPath.empty() ? fs::current_path(ec) : fs::absolute(opt.runPath, ec);
    if (ec || !fs::is_directory(folder, ec)) return {};
    if (!fs::equivalent(folder, fs::path(opt.configPath).parent_path(), ec) || ec) return {};
#ifndef _WIN32
    folder = fs::canonical(folder, ec);   // what getcwd() says there
    if (ec) return {};
#endif
    return folder / opt.configApp;
}

fs::path findApp(const fs::path& given, const StartOptions& opt,
                 const function<fs::path(const fs::path&)>& resolve, bool* fromConfig) {
    fs::path found = resolve(given);
    if (!found.empty()) return found;
    const fs::path trimmed = withoutTrailingSeparator(given);
    if (trimmed.string() != given.string()) found = resolve(trimmed);
    if (!found.empty()) return found;
    const fs::path app = configAppInFolder(opt);
    if (!app.empty()) found = resolve(app);
    if (fromConfig) *fromConfig = !found.empty();
    return found;
}

// "-p ." (also "./"), which counts as no -p: an app found with the "." in its path would get
// a state folder of its own.
bool isCurrentFolder(const fs::path& path) {
    return !path.empty() && all_of(path.begin(), path.end(),
        [](const fs::path& part) { return part.empty() || part == "."; });
}

// Where the paired identity persists: ALWAYS the platform-private state dir
// (~/Library/Logs/anchorbolt/<key>, %LOCALAPPDATA%\anchorbolt\<key>, etc.),
// never next to the config or the --log-dir — those can live inside a git
// repo, and this file holds a token (the exact leak the config 'token' ban
// guards against). The location is keyed by the BINARY NAME (stable across
// the pairing run and later restarts); the server-assigned id lives INSIDE
// the file. Read back on later (non-pair) runs as the lowest-priority token
// source, so an app keeps its token across restarts.
string installFolderName(const fs::path& runPath) {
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
    return key + "-" + hex;
}

fs::path pairTokenFile(const fs::path& runPath) {
    return datadir::stateBase() / installFolderName(runPath) / "anchorbolt.token.json";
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
    if (res.statusCode == 0) return "server " + urlForDisplay(serverUrl) + " unreachable";
    Json j = jsafe::parse(res.body);
    string why = venueRefusal(res.statusCode, j);
    if (why.empty()) why = replyError(j, res.body);
    return what + " failed (HTTP " + to_string(res.statusCode) + "): " + why;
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
    opt.identity->set(opt.appId);
    return true;
}

} // namespace startimpl

// Declared in SysUtil.h; deploy, setup-autostart and kiosk use it too.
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

// A commented anchorbolt.json to start from: write it out, tweak the app path,
// and run. The config parser allows // comments, so this round-trips as-is.
// No "server"/"token"/"id" keys — those are per-install state (like a git
// remote), not project spec: pass --server (once) or --no-server on the CLI.
string configTemplate() {
    return
        "{\n"
        "  // Relative paths in this file count from the folder it is in.\n"
        "  // The app to supervise: a TrussC project dir, a .app bundle, or a binary.\n"
        "  \"app\": \"./bin/myApp.app/Contents/MacOS/myApp\",\n"
        "  // Working directory, app port, update commands and startup grace (seconds).\n"
        "  // \"cwd\": \".\",\n"
        "  // \"port\": 47777,\n"
        "  // \"update\": [\"git pull --ff-only\", \"trusscli update\", \"trusscli build --release --yes\"],\n"
        "  // \"grace\": 120,\n"
        "  // Log directory and retention in days.\n"
        "  // log.dir puts logs in <dir>/<binary>-<hash>/logs/ (logs-local/ without a fleet server).\n"
        "  // By default these folders live below the install state folder.\n"
        "  // \"log\": { \"dir\": \"logs\", \"keepDays\": 30 },\n"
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
        "  // given to -p (for a binary: the folder it is in, or the one above a bin folder),\n"
        "  // whatever --config this start used.\n"
        "  // Remote control works unless denyCall is true, and only if the app\n"
        "  // registered control tools (mcp::setToolLevel(mcp::ToolLevel::Control)). Remote update\n"
        "  // (git pull + rebuild) is allowed by default for operators; set denyUpdate\n"
        "  // true to refuse it for this app.\n"
        "  // \"denyUpdate\": false,\n"
        "  // Without denyReboot an operator can reboot the machine. Whether the app runs again\n"
        "  // afterwards depends on how the machine starts it (see 'anchorbolt setup-autostart').\n"
        "  // Linux: systemctl reboot; Windows: shutdown /r /f /t 0; macOS: not supported.\n"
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
        "  // \"thumb\": { \"interval\": 30, \"width\": 512, \"quality\": 75 },\n"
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
        "  // Webhook notifications. Keep secret URLs in urlFile/urlEnv.\n"
        "  // \"notify\": [{\n"
        "    // \"preset\": \"ntfy\",\n"
        "    // \"url\": \"https://example.invalid/notify\",\n"
        "    // \"urlEnv\": \"ANCHORBOLT_NOTIFY_URL\",\n"
        "    // \"urlFile\": \"notify.url\",\n"
        "    // \"method\": \"POST\",\n"
        "    // \"contentType\": \"text/plain\",\n"
        "    // \"body\": \"[{{app}}] {{event}}: {{msg}}\",\n"
        "    // \"interval\": 60,\n"
        "    // \"events\": [\"down\", \"up\"],\n"
        "    // scope filters apps on the server; venue notifications ignore it.\n"
        "    // \"scope\": []}],\n"
        "\n"
        "  // Restart the app if it stops answering the health check for this long, in\n"
        "  // seconds (0 = only restart when the process actually exits).\n"
        "  \"watchdogTimeout\": 10,\n"
        "\n"
        "  // End a remote update after this many seconds and put the previous binary back.\n"
        "  // 0 = no limit: a step that never ends keeps the app down until someone presses\n"
        "  // Restart on the dashboard, which ends the update.\n"
        "  \"updateTimeout\": 0\n"
        "}\n";
}

void printConfigTemplate() { cout << configTemplate(); }

} // namespace startimpl

using namespace startimpl;

fs::path startResolveApp(const fs::path& input, vector<string>& tried) {
    auto resolve = [&](const fs::path& path) { return resolveApp(path, tried); };
    fs::path given = isCurrentFolder(input) ? fs::path() : input;
    StartOptions opt;
    opt.runPathSet = !given.empty();
    if (opt.runPathSet) {
        opt.runPath = given.string();
        // The config counts only for a folder without an app of its own.
        if (fs::path found = findApp(given, opt, resolve); !found.empty()) return found;
    }
    string text;
    if (const auto choice = findConfig(given); choice.found && readConfigFile(choice.file, text).empty()) {
        const auto config = parseConfig(text);
        if (config.error.empty() && config.json.contains("app") && config.json["app"].is_string()) {
            opt.configPath = choice.file.string();
            opt.configApp = config.json["app"].get<string>();
            if (!opt.runPathSet) given = choice.file.parent_path() / opt.configApp;   // as applyConfig
        }
    }
    if (!opt.runPathSet) return findApp(given, opt, resolve);
    const fs::path app = configAppInFolder(opt);
    return app.empty() ? app : resolve(app);
}

fs::path withoutTrailingSeparator(fs::path path) {
    while (!path.has_filename() && path.has_relative_path()) path = path.parent_path();
    return path;
}

fs::path startIdentityFile(const fs::path& runPath) {
    return pairTokenFile(runPath);
}
