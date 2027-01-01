// =============================================================================
// anchorbolt — TrussC installation ops tool, venue side
//   start: supervisor (spawn app, watchdog, thumbnails, notifications)
//   deploy / setup-autostart / kiosk / where: set a venue machine up
// The fleet server is the other binary, anchorbolt-server (server/src/main.cpp).
// Uses TrussC as a library (no window).
// =============================================================================

#include "ConfigKeys.h"
#include "LogFolder.h"
#include "OlderFolders.h"
#include <TrussC.h>
#include "RemoteRefusal.h"
#include "Start.h"
#include "AppIdentity.h"
#include "StartEnvironment.h"
#include "Deploy.h"
#include "Autostart.h"
#include "Kiosk.h"
#include "CpuUsage.h"
#include "RemoteDesktopParse.h"
#include "SendMessage.h"
#include "OversizeImages.h"
#include "AppReply.h"
#include "common/Cli.h"
#include "common/Proto.h"
#include "common/OsRandom.h"
#include "common/JsonSafe.h"
#include "common/E2E.h"

#include <algorithm>
#include <iostream>
#include <string>
#include <vector>

using namespace std;

// Short help by default; the full reference is behind --help --verbose so the
// everyday flags aren't buried under watchdog/thumbnail/notify/update tuning.
static void printHelp(bool verbose) {
    // Venue-machine commands, shared by both help levels.
    const string kiosk = kKioskCommand;
    const string machine =
        "  anchorbolt deploy <repo-url> [dir]       clone + build an app on this machine\n"
        "  anchorbolt setup-autostart [status] [-p <dir>]\n"
        "                                           start the app's supervisor at desktop login\n"
        "  anchorbolt " + kiosk + " [status|undo]" + string(kiosk.size() < 15 ? 16 - kiosk.size() : 1, ' ') +
        "set Ubuntu up for exhibition use (no popups,\n"
        "                                           no blanking/lock/suspend); undo restores\n"
        "  anchorbolt where                         list what anchorbolt keeps on this machine\n"
        "  anchorbolt send-message [--alert] <text>  record a note (or alert) for this app's start\n";
    if (!verbose) {
        cout <<
            "AnchorBolt - TrussC installation ops tool, venue side (command: anchorbolt)\n"
            "\n"
            "USAGE\n"
            "  anchorbolt start [-p <path>] [options]   supervise an app on this machine\n"
            << machine <<
            "\n"
            "COMMON START OPTIONS\n"
            "  -p <path>          app to supervise: project dir, .app bundle, or binary (default: cwd)\n"
            "  --server <url>     fleet server to join. Needs a token: the first run prompts for a\n"
            "                     6-digit pairing code (or pass --pair <code> / --token <tc-...>).\n"
            "                     URL persists per-install, so later runs need neither --server\n"
            "                     nor --pair. Pass --no-server to force local-only.\n"
            "                     The id is server-assigned - there is no --id.\n"
            "  --config <file>    JSON config, comments allowed (default: anchorbolt.json in the\n"
            "                     -p folder; without -p, in the current directory)\n"
            "  --generate-config  print a commented config template to stdout and exit\n"
            "\n"
            "The fleet server (serve, token, approvals) is the separate binary anchorbolt-server.\n"
            "\n"
            "Run 'anchorbolt --help --verbose' for every option (watchdog, thumbnails,\n"
            "remote update, webhook notifications, ...).\n";
        return;
    }
    cout <<
        "AnchorBolt - TrussC installation ops tool, venue side (command: anchorbolt)\n"
        "\n"
        "USAGE\n"
        "  anchorbolt start [-p <path>] [options] [-- app-args...]\n"
        "                                            supervisor for an app on this machine\n"
        << machine <<
        "  Each of deploy / setup-autostart / " << kiosk << " has its own --help.\n"
        "  The fleet server (serve, token, approvals) is the separate binary\n"
        "  anchorbolt-server; see 'anchorbolt-server --help'.\n"
        "\n"
        "START OPTIONS  (flags > ANCHORBOLT_TOKEN env > config file > defaults)\n"
        "  -p <path>          app to supervise: project dir, .app bundle, or binary (default: cwd)\n"
        "  --generate-config  print a commented config template to stdout and exit\n"
        "  --config <file>    JSON config, comments allowed. Without it: anchorbolt.json in the\n"
        "                     -p folder (for a binary: the folder it is in, or the one above\n"
        "                     a bin folder); without -p, in the current directory.\n"
        "                     Relative paths in the file count from its folder.\n"
        "                     Keys: app, args, cwd, port, denyUpdate, denyReboot,\n"
        "                     denyCall, denyRestart, monitorOnly,\n"
        "                     noScreenshots, noDisk, mcpToken, update, grace, watchdogTimeout, updateTimeout,\n"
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
        "  --update-timeout <sec>  end a remote update that takes longer and put the previous\n"
        "                     binary back (default 0 = no limit; a remote restart ends one, too)\n"
        "  --grace <sec>      boot grace for endpoint notice and update audition (default 120;\n"
        "                     hang watchdog arms on first health reply; exits restart now)\n"
        "  --log-dir <dir>    logs in <dir>/<binary>-<hash>/logs/; several apps can share <dir>\n"
        "                     logs-local/ without a fleet server; another token or server\n"
        "                     gets logs-2/.\n"
        "                     default: <state dir>/<binary>-<hash>/logs/; state dir is\n"
        "                     ~/Library/Logs/anchorbolt on macOS,\n"
        "                     $XDG_STATE_HOME/anchorbolt on Linux (or ~/.local/state/anchorbolt)\n"
        "  --log-keep <days>  delete our log files older than this (default 30; 0 = keep all)\n"
        "  --spool-keep <days>  record spool cap: heartbeats, events and images wait\n"
        "                     here while the fleet server is unreachable; unsent ones\n"
        "                     older than this are dropped, oldest first (default 3)\n"
        "  --spool-max-mb <MB>  spool size cap (default 500; 0 = no limit for either).\n"
        "                     Over it, records taken from older folders are dropped\n"
        "                     before records made in this folder.\n"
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
        "                     trusscli update, trusscli build --release --yes - run in the project dir;\n"
        "                     the app is stopped for the build and started again; auto-rollback to\n"
        "                     <binary>.prev if the build or the new binary's first run fails; if the\n"
        "                     pull brings nothing new the rest is skipped. Override the pipeline\n"
        "                     via the config 'update' array - e.g. prepend \"trusscli upgrade\"\n"
        "                     to update TrussC itself; custom pipelines always run fully.)\n"
        "  --deny-reboot      refuse the remote machine reboot for this app (config\n"
        "                     'denyReboot'). Without it an operator can reboot the machine.\n"
        "                     Whether the app runs again afterwards depends on how the machine\n"
        "                     starts it (see 'anchorbolt setup-autostart').\n"
        "                     Linux: systemctl reboot; Windows: shutdown /r /f /t 0; macOS: not supported.\n"
        "                     The system must allow this user to reboot.\n"
        "                     Remote restarts are taken at most once per 60 s.\n"
        "  --deny-call        refuse every app tool call from the fleet server: the dashboard\n"
        "                     tool console and Screenshot button, live-view mouse and keys,\n"
        "                     and the fleet MCP's app_call. The app's tool list, health, logs,\n"
        "                     thumbnails and live view keep working (images: --no-screenshots).\n"
        "  --deny-restart     refuse remote restart; supervisor restarts after exit or hang\n"
        "                     are not affected. Update, rollback and reboot also restart the\n"
        "                     app and have their own options.\n"
        "  --monitor-only     --deny-call --deny-restart --deny-update --deny-reboot in one;\n"
        "                     the venue still sends health, logs and images.\n"
        "                     An autostart entry carries only the settings of anchorbolt.json\n"
        "                     in the folder given to -p (for a binary: the folder it is in, or\n"
        "                     the one above a bin folder), whatever --config this start used.\n"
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
        "                     random one (with or without this flag).\n";
}

int main(int argc, char* argv[]) {
    cli::useUtf8Console();
    vector<string> args(argv + 1, argv + argc);

    if (args.empty()) {
        printHelp(false);
        return 1;
    }
    const string& cmd = args[0];
    bool verbose = false;
    if (cli::isHelpRequest(args, &verbose)) {
        printHelp(verbose);
        return 0;
    }
    if (cli::isVersionRequest(cmd)) {
        cli::printVersion();
        return 0;
    }
    // start has no usage text of its own; its options are in the top-level
    // help (--verbose for the full list).
    if (cmd == "start" && cli::wantsHelp(args)) {
        printHelp(any_of(args.begin(), args.end(),
                         [](const string& a) { return a == "--verbose"; }));
        return 0;
    }
    if (cmd.size() < 9 || cmd.compare(cmd.size() - 9, 9, "-selftest") != 0) {
        string why;
        if (!osrandom::selfCheck(why)) {
            cerr << "anchorbolt: cannot read the operating system's random source: " << why << endl;
            return 1;
        }
    }
    try {
        vector<string> rest(args.begin() + 1, args.end());
        if (cmd == "start") return cmdStart(rest);
        if (cmd == "deploy") return cmdDeploy(rest);
        if (cmd == "setup-autostart") return cmdSetupAutostart(rest);
        if (cmd == "autostart") return cmdAutostartRenamed();
        if (cmd == "send-message") return cmdSendMessage(rest);
        if (cmd == kKioskCommand) return cmdKiosk(rest);
        if (cmd == "where") return cmdWhere(rest);
        // Not in the help: protocol ranges and upgrade advice.
        if (cmd == "proto-selftest") return proto::cmdSelftest(rest);
        // Not in the help: OS random source and temp-file collision checks.
        if (cmd == "random-selftest") return osrandom::cmdSelftest(rest);
        // Not in the help: JSON nesting limits.
        if (cmd == "json-selftest") return jsafe::cmdSelftest(rest);
        // Not in the help: the E2E core's known-answer and negative tests
        // (scripts/dev/e2e-smoke.sh).
        if (cmd == "e2e-selftest") return e2e::cmdSelftest(rest);
        // Not in the help: the CPU % arithmetic of the health poll.
        if (cmd == "cpu-selftest") return cpuusage::cmdSelftest(rest);
        // Not in the help: message cleaning and the local inbox format.
        if (cmd == "oversize-selftest") return startimpl::cmdOversizeSelftest(rest);
        if (cmd == "msg-selftest") return cmdMessageSelftest(rest);
        // Not in the help: local refusals of fleet commands.
        if (cmd == "deny-selftest") return startimpl::cmdDenySelftest(rest);
        // Not in the help: remote desktop output parsing and scan summaries.
        if (cmd == "remote-desktop-selftest") return rdesk::cmdSelftest(rest);
        if (cmd == "environment-selftest") return startimpl::cmdEnvironmentSelftest(rest);
        if (cmd == "app-id-selftest") return startimpl::cmdAppIdSelftest(rest);
        if (cmd == "config-selftest") return startimpl::cmdConfigSelftest(rest);
        if (cmd == "log-folder-selftest") return startimpl::cmdLogFolderSelftest(rest);
        if (cmd == "older-folders-selftest") return startimpl::cmdOlderFoldersSelftest(rest);
        // Not in the help: reading odd MCP replies from the app.
        if (cmd == "appreply-selftest") return appreply::cmdSelftest(rest);
        // Not in the help: durable record sequences and restart gaps.
        if (cmd == "spool-selftest") return cmdSpoolSelftest(rest);
        int rc = cli::rejectOtherBinary(false, cmd);
        if (rc >= 0) return rc;

        cerr << "anchorbolt: unknown command '" << cmd << "'\n" << endl;
        printHelp(false);
        return 1;
    } catch (const osrandom::Unavailable& e) {
        cerr << "anchorbolt: cannot read the operating system's random source: " << e.what() << endl;
        return 1;
    }
}
