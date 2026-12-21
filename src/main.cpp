// =============================================================================
// anchorbolt — TrussC installation ops tool
//   start: venue-side supervisor (spawn app, watchdog, thumbnails, notifications)
//   serve: fleet server (dashboard, storage, command channel)
// One binary, both ends of the protocol. Uses TrussC as a library (no window).
// =============================================================================

#include <TrussC.h>
#include "Start.h"
#include "Serve.h"
#include "Token.h"
#include "Deploy.h"
#include "Autostart.h"
#include "Kiosk.h"
#include "Version.h"
#include "E2E.h"

#include <algorithm>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace std;

#ifdef _WIN32
// Our output is UTF-8 (paths, app names, the app's own log lines). A console
// on a legacy code page (932 on Japanese Windows) would show it garbled, so
// while anchorbolt runs in a console its output code page is UTF-8; the
// previous one comes back at exit (a normal return or exit(), not a kill).
// Pipes and files are untouched: CLI text itself is kept ASCII for them.
namespace {
struct ConsoleUtf8 {
    UINT prev = 0;   // 0 = nothing to restore
    ConsoleUtf8() {
        auto isConsole = [](DWORD which) {
            HANDLE h = GetStdHandle(which);
            DWORD mode = 0;
            return h && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode);
        };
        if (!isConsole(STD_OUTPUT_HANDLE) && !isConsole(STD_ERROR_HANDLE)) return;
        UINT cp = GetConsoleOutputCP();
        if (cp != 0 && cp != CP_UTF8 && SetConsoleOutputCP(CP_UTF8)) prev = cp;
    }
    ~ConsoleUtf8() {
        if (prev) SetConsoleOutputCP(prev);
    }
};
}  // namespace
#endif

// Short help by default; the full reference is behind --help --verbose so the
// everyday flags aren't buried under watchdog/thumbnail/notify/update tuning.
static void printHelp(bool verbose) {
    // Venue-machine commands, shared by both help levels.
    const string kiosk = kKioskCommand;
    const string machine =
        "  anchorbolt deploy <repo-url> [dir]       clone + build an app on this machine (venue)\n"
        "  anchorbolt autostart on|off|status [-p <dir>]\n"
        "                                           start the app's supervisor at desktop login\n"
        "  anchorbolt " + kiosk + " [status|undo]" + string(kiosk.size() < 15 ? 16 - kiosk.size() : 1, ' ') +
        "set Ubuntu up for exhibition use (no popups,\n"
        "                                           no blanking/lock/suspend); undo restores\n"
        "  anchorbolt where                         list what anchorbolt keeps on this machine\n";
    if (!verbose) {
        cout <<
            "AnchorBolt - TrussC installation ops tool (command: anchorbolt)\n"
            "\n"
            "USAGE\n"
            "  anchorbolt start [-p <path>] [options]   supervise an app on this machine (venue)\n"
            "  anchorbolt serve [options]               fleet server: dashboard + ingest + control\n"
            "  anchorbolt token agent|operator ...      mint/revoke tokens (server side)\n"
            << machine <<
            "\n"
            "COMMON START OPTIONS\n"
            "  -p <path>          app to supervise: project dir, .app bundle, or binary (default: cwd)\n"
            "  --server <url>     fleet server to join. Needs a token: the first run prompts for a\n"
            "                     6-digit pairing code (or pass --pair <code> / --token <tc-...>).\n"
            "                     URL persists per-install, so later runs need neither --server\n"
            "                     nor --pair. Pass --no-server to force local-only.\n"
            "                     The id is server-assigned - there is no --id.\n"
            "  --config <file>    JSON config, comments allowed (auto-loads ./anchorbolt.json)\n"
            "  --generate-config  print a commented config template to stdout and exit\n"
            "\n"
            "COMMON SERVE OPTIONS\n"
            "  --data <dir>       storage directory (default ./anchorbolt-data)\n"
            "  --port <n>         HTTP port (default 54722)\n"
            "\n"
            "  anchorbolt approvals [list|approve [id]|deny [id]]   decide queued AI calls\n"
            "\n"
            "Run 'anchorbolt --help --verbose' for every option (watchdog, thumbnails,\n"
            "remote update, command-channel routing over a tunnel, webhook notifications, ...).\n";
        return;
    }
    cout <<
        "AnchorBolt - TrussC installation ops tool (command: anchorbolt)\n"
        "\n"
        "USAGE\n"
        "  anchorbolt start [-p <path>] [options] [-- app-args...]\n"
        "                                            venue-side supervisor for an app on this machine\n"
        "  anchorbolt serve [options]                fleet server: dashboard + ingest + command channel\n"
        "  anchorbolt token agent new|revoke <app-id>      [--data <dir>]\n"
        "  anchorbolt token operator new <name> --role viewer|operator|admin [--scope a,app:b]\n"
        "  anchorbolt token operator revoke <name>\n"
        "  anchorbolt token renew <name>             re-mint an operator's token, keeping its\n"
        "                                            role + scope (recovery / rotation)\n"
        "  anchorbolt token list                     mint/revoke tokens (server side)\n"
        << machine <<
        "  Each of deploy / autostart / " << kiosk << " has its own --help.\n"
        "\n"
        "START OPTIONS  (flags > ANCHORBOLT_TOKEN env > config file > defaults)\n"
        "  -p <path>          app to supervise: project dir, .app bundle, or binary (default: cwd)\n"
        "  --generate-config  print a commented config template to stdout and exit\n"
        "  --config <file>    JSON config, comments allowed (auto-loads ./anchorbolt.json).\n"
        "                     Keys: app, args, cwd, port, denyUpdate, denyReboot,\n"
        "                     noScreenshots, noDisk, update, grace, watchdogTimeout,\n"
        "                     log{dir,keepDays}, spool{keepDays,maxMB},\n"
        "                     thumb{interval,width,quality}, tokenFile,\n"
        "                     notify (webhook notifications, see below; legacy key\n"
        "                     'sinks' still accepted). No 'server'/'token'/'id' keys -\n"
        "                     the fleet URL is per-install (--server once) and the token\n"
        "                     is a secret (tokenFile or the env), so neither belongs in a\n"
        "                     config that lands in git.\n"
        "                     notify: [{preset: slack|discord|ntfy|uptime-kuma, url|urlEnv|\n"
        "                     urlFile, events?: [restart,up,down,update,stop,alert], body?,\n"
        "                     method?, contentType?, interval?}] - ONE templated HTTP\n"
        "                     engine ({{app}} {{event}} {{msg}} {{time}}); presets prefill\n"
        "                     it. uptime-kuma = heartbeat mode (pings while healthy).\n"
        "  --cwd <dir>        working directory for the app (default: the binary's directory)\n"
        "  --port <n>         MCP port injected as TRUSSC_MCP_PORT (default 47777)\n"
        "  --watchdog-timeout <sec>  unresponsive this long -> restart (default 10;\n"
        "                     0 = supervise process exit only, for apps without MCP)\n"
        "  --grace <sec>      boot grace for endpoint notice and update audition (default 120;\n"
        "                     hang watchdog arms on first health reply; exits restart now)\n"
        "  --log-dir <dir>    log destination (default: ~/Library/Logs/anchorbolt/<id> on\n"
        "                     macOS, $XDG_STATE_HOME/anchorbolt/<id> on Linux)\n"
        "  --log-keep <days>  delete our log files older than this (default 30; 0 = keep all)\n"
        "  --spool-keep <days>  record spool cap: heartbeats, events and images wait\n"
        "                     here while the fleet server is unreachable; unsent ones\n"
        "                     older than this are dropped, oldest first (default 3)\n"
        "  --spool-max-mb <MB>  ...and the spool never grows past this (default 500;\n"
        "                     0 = no limit for either)\n"
        "  --no-disk          write nothing to disk, for read-only system images whose\n"
        "                     writes go to RAM (config 'noDisk'). No log files, no push\n"
        "                     cursor, no spool: the app's output (captured from its\n"
        "                     stdout/stderr), the supervisor log and the records are\n"
        "                     kept in memory, oldest dropped first past --spool-max-mb\n"
        "                     (default 32 in this mode; --spool-keep still applies),\n"
        "                     and sent to the fleet server. What it has not received is\n"
        "                     lost on power-off. Without a server, logs go to stdout\n"
        "                     only. --log-dir / --log-keep are refused with it.\n"
        "  --server <url>     fleet server to push to (e.g. http://192.168.1.10:54722).\n"
        "                     Joining a fleet needs a token (--pair or --token); the id is\n"
        "                     assigned by the server, not set here. The URL is remembered\n"
        "                     alongside the token, so later runs need neither --server nor\n"
        "                     --pair. A --server that disagrees with the saved one prompts\n"
        "                     for a re-pair (empty input keeps the old identity intact).\n"
        "                     Commands (Restart/Update buttons, live view, remote control)\n"
        "                     come back over the same URL, through any https_proxy; no\n"
        "                     second port. Remote control (input injection) needs no flag:\n"
        "                     it works only if the app registered control tools. Restart\n"
        "                     and update are operator-gated on the server.\n"
        "  --no-server        force local-only supervision; ignore any saved fleet URL and\n"
        "                     do not push heartbeats/logs/thumbnails. Keeps the token file\n"
        "                     intact so the next plain run reconnects to the saved fleet.\n"
        "  --token <tok>      agent token minted by the server\n"
        "  --token-file <path>  read the token from a file (keeps it out of ps/plists)\n"
        "  --pair <code>      redeem a 6-digit pairing code at --server for this app's\n"
        "                     id + token, then persist them (0600) to anchorbolt.token.json\n"
        "                     in the platform state dir - keyed by binary name, never in a\n"
        "                     repo - so later plain runs reuse them\n"
        "  --deny-update      refuse remote update/rollback for this app. Update is allowed\n"
        "                     by default (operators trigger the pipeline: git pull --ff-only,\n"
        "                     trusscli update, trusscli build --release --yes - run in the project dir while\n"
        "                     the old app keeps running; restart only on success, auto-rollback\n"
        "                     to <binary>.prev if the new binary fails its first run; if the\n"
        "                     pull brings nothing new the rest is skipped. Override the pipeline\n"
        "                     via the config 'update' array - e.g. prepend \"trusscli upgrade\"\n"
        "                     to update TrussC itself; custom pipelines always run fully.)\n"
        "  --deny-reboot      refuse the remote machine reboot for this app (config\n"
        "                     'denyReboot'). Without it an operator can reboot the\n"
        "                     machine, but only when autostart is set up for the app\n"
        "                     ('anchorbolt autostart on'), so it comes back; otherwise\n"
        "                     the reboot is refused. Linux: systemctl reboot; Windows:\n"
        "                     shutdown /r /t 0 (refused until autostart exists there);\n"
        "                     macOS: not supported. Remote restarts are taken at most\n"
        "                     once per 60 s.\n"
        "  --thumb-interval <sec>  automatic screenshot push interval (default 30;\n"
        "                     0 = never push on a timer). The dashboard can still ask\n"
        "                     for a look (live view, Screenshot). Reading the screen can\n"
        "                     cost the app a frame; for hitch-sensitive installations use\n"
        "                     a slow interval such as 3600, or 0.\n"
        "  --thumb-width <px>      screenshot width (default 512)\n"
        "  --thumb-quality <1-100> JPEG quality (default 75)\n"
        "  --no-screenshots   this machine sends no images at all: no thumbnails, no\n"
        "                     status images, and live view / screenshot tool calls from\n"
        "                     the server are refused here. Health, logs, graphs,\n"
        "                     notifications, restart and update keep working. For\n"
        "                     installations that must not send images; to only stop\n"
        "                     the automatic push, use --thumb-interval instead.\n"
        "  --mcp-token        give the app a random TRUSSC_MCP_TOKEN on each launch\n"
        "                     (config 'mcpToken'); start sends it as a Bearer token on\n"
        "                     every request to the app's MCP server. Off by default.\n"
        "                     The MCP server listens on 127.0.0.1 either way; the token\n"
        "                     keeps out processes of OTHER OS users on this machine\n"
        "                     (processes of the same user can read it anyway). Worth\n"
        "                     it on a PC shared by several OS users. Apps built with\n"
        "                     TrussC before TRUSSC_MCP_TOKEN support ignore it. To\n"
        "                     connect by hand, read the token from the owner-only file\n"
        "                     'mcp-token' next to anchorbolt.token.json (removed on\n"
        "                     exit; not written with --no-disk). A TRUSSC_MCP_TOKEN\n"
        "                     already set in start's environment is used instead of a\n"
        "                     random one (with or without this flag).\n"
        "\n"
        "SERVE OPTIONS\n"
        "  --port <n>         HTTP port (default 54722 - 'truss' on the number row)\n"
        "  --data <dir>       storage directory for heartbeats/thumbnails\n"
        "                     (default ./anchorbolt-data)\n"
        "  --keep-days <n>    delete stored logs/heartbeats/images older than this\n"
        "                     (default 90; 0 = keep forever). Independent of the\n"
        "                     app-side --log-keep. Thumbnails older than 24h are\n"
        "                     additionally thinned to one per hour; daily JSONL\n"
        "                     older than 24h is stored as .jsonl.lz4 (lz4cat).\n"
        "  --auto-approve     execute mutating /mcp calls (restart_app, reboot_machine,\n"
        "                     mutating app_call) immediately. Default: they queue for human\n"
        "                     approval - dashboard Approvals badge, or on this machine\n"
        "                     'anchorbolt approvals list|approve [id]|deny [id]'\n"
        "                     (unique id prefixes ok; id optional when one pending).\n"
        "  --approval-ttl <sec>  pending approvals expire after this (default 900)\n"
        "  --offline-after <sec> silence from the venue before an app counts as\n"
        "                     offline - fires the offline notification AND turns the\n"
        "                     wall dot red, one threshold (default 60)\n"
        "  --notify-within <sec>  notify an event only if it happened at most this long\n"
        "                     ago; older ones (resent after a gap) are stored, and one\n"
        "                     summary per resend burst is sent instead (default 600)\n"
        "  --bind <addr>      IPv4 address to listen on, for both the HTTP port and the\n"
        "                     command channel (default: all interfaces). E.g. 127.0.0.1\n"
        "                     behind a reverse proxy on the same machine.\n"
        "  --require-auth     never run with an open dashboard: with no operators\n"
        "                     registered every call that needs a role is refused until\n"
        "                     one is created ('anchorbolt token operator new <name>\n"
        "                     --role admin'). Without this flag a data dir that has no\n"
        "                     operators.json is open (the bootstrap state). An\n"
        "                     operators.json that exists but cannot be read always\n"
        "                     denies access.\n"
        "  --threads <n>      HTTP worker threads kept running (default 8, any machine).\n"
        "                     Under load the pool grows to 4x this; the extra threads\n"
        "                     exit when idle. Raise it for a server with many open\n"
        "                     dashboards or many venues per box.\n"
        "  --live-max-width <px>  widest live view frame, 320-3840 (default 1920).\n"
        "                     Below it each venue steps width and JPEG quality down\n"
        "                     and up by its upload speed, and each browser by its\n"
        "                     download speed and the size it shows the frame at.\n"
        "                     The live modes cap it further: Speed at 1280, Balanced\n"
        "                     (the default) at 1920; Detail keeps only a width given\n"
        "                     here, else sends the app's window at its own size.\n"
        "  --live-idle-minutes <n>  a dashboard with no input (mouse, key, scroll,\n"
        "                     touch) for this long stops its live view and shows\n"
        "                     'Paused'; a click resumes it. 1-60 (default 5).\n"
        "  --allow-commands <groups>  the commands this server sends to venues,\n"
        "                     comma-separated: restart, live (live view), update\n"
        "                     (update + roll back), call (the app's own MCP tools),\n"
        "                     reboot (the venue machine); 'none' for no commands.\n"
        "                     Default: all. Others are refused here with a message and\n"
        "                     the dashboard hides them. E.g. a shared hosting box:\n"
        "                     --allow-commands restart (no live)\n"
        "\n"
        "  Fleet-wide notifications: <data>/sinks.json (edited on the dashboard's\n"
        "  Notify tab; same engine + presets as the venue-side 'sinks' config, plus\n"
        "  per-sink 'scope' [groups / app:<id>] and serve-only events approval /\n"
        "  offline / online).\n";
}

// True when a subcommand's own args ask for help. Stops at "--": what follows
// belongs to the supervised app (start).
static bool wantsHelp(const vector<string>& args) {
    for (size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--") break;
        if (args[i] == "-h" || args[i] == "--help") return true;
    }
    return false;
}

int main(int argc, char* argv[]) {
#ifdef _WIN32
    // Static: its destructor also runs on exit() from deeper in a command.
    static ConsoleUtf8 consoleUtf8;
#endif
    vector<string> args(argv + 1, argv + argc);

    if (args.empty()) {
        printHelp(false);
        return 1;
    }
    const string& cmd = args[0];
    if (cmd == "-h" || cmd == "--help" || cmd == "help" || cmd == "--help-all") {
        bool verbose = cmd == "--help-all" ||
                       any_of(args.begin(), args.end(),
                              [](const string& a) { return a == "--verbose" || a == "-v"; });
        printHelp(verbose);
        return 0;
    }
    if (cmd == "-v" || cmd == "--version" || cmd == "version") {
        cout << "AnchorBolt " << kAnchorboltVersion
             << " (TrussC " << tc::getVersion() << ")" << endl;
        return 0;
    }
    // start and serve have no usage text of their own; their options are in
    // the top-level help (--verbose for the full list).
    if ((cmd == "start" || cmd == "serve") && wantsHelp(args)) {
        printHelp(any_of(args.begin(), args.end(),
                         [](const string& a) { return a == "--verbose"; }));
        return 0;
    }
    if (cmd == "start") {
        return cmdStart(vector<string>(args.begin() + 1, args.end()));
    }
    if (cmd == "serve") {
        return cmdServe(vector<string>(args.begin() + 1, args.end()));
    }
    if (cmd == "token") {
        return cmdToken(vector<string>(args.begin() + 1, args.end()));
    }
    if (cmd == "approvals") {
        return cmdApprovals(vector<string>(args.begin() + 1, args.end()));
    }
    if (cmd == "deploy") {
        return cmdDeploy(vector<string>(args.begin() + 1, args.end()));
    }
    if (cmd == "autostart") {
        return cmdAutostart(vector<string>(args.begin() + 1, args.end()));
    }
    if (cmd == kKioskCommand) {
        return cmdKiosk(vector<string>(args.begin() + 1, args.end()));
    }
    if (cmd == "where") {
        return cmdWhere(vector<string>(args.begin() + 1, args.end()));
    }
    // Not in the help: the E2E core's known-answer and negative tests
    // (scripts/dev/e2e-smoke.sh).
    if (cmd == "e2e-selftest") {
        return e2e::cmdSelftest(vector<string>(args.begin() + 1, args.end()));
    }

    cerr << "anchorbolt: unknown command '" << cmd << "'\n" << endl;
    printHelp(false);
    return 1;
}
