// =============================================================================
// anchorbolt-server — TrussC installation ops tool, fleet server side
//   serve: dashboard, storage, command channel
//   token / approvals: the server machine's CLI over the same data directory
// The venue side is the other binary, anchorbolt (venue/src/main.cpp).
// Uses TrussC as a library (no window).
// =============================================================================

#include <TrussC.h>
#include "Assertion.h"
#include "HostCheck.h"
#include "HttpAuth.h"
#include "HttpsFetch.h"
#include "Oidc.h"
#include "StoreLimits.h"
#include "MessageLimit.h"
#include "LogDayCap.h"
#include "PastDays.h"
#include "RecordGaps.h"
#include "ScheduledHours.h"
#include "Serve.h"
#include "ServeE2E.h"
#include "Token.h"
#include "common/Cli.h"
#include "common/Proto.h"
#include "common/OsRandom.h"
#include "common/JsonSafe.h"
#include "common/DataDir.h"
#include "common/E2E.h"
#include "common/Sink.h"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

using namespace std;
namespace fs = std::filesystem;

// Short help by default; the full reference is behind --help --verbose.
static void printHelp(bool verbose) {
    if (!verbose) {
        cout <<
            "AnchorBolt - TrussC installation ops tool, fleet server (command: anchorbolt-server)\n"
            "\n"
            "USAGE\n"
            "  anchorbolt-server serve [options]          dashboard + ingest + control\n"
            "  anchorbolt-server token agent|operator ... mint/revoke tokens\n"
            "  anchorbolt-server approvals [list|approve [id]|deny [id]]\n"
            "                                             decide queued AI calls\n"
            "  anchorbolt-server where                    list what anchorbolt keeps on this machine\n"
            "\n"
            "COMMON SERVE OPTIONS\n"
            "  --data <dir>       storage directory (default ./anchorbolt-data)\n"
            "  --port <n>         HTTP port (default 54722)\n"
            "  --open             no sign-in: anyone who can reach this port is admin, while\n"
            "                     no operator is registered. For a trusted network or a trial\n"
            "                     on one machine. Default: a sign-in is always required\n"
            "                     With operators registered, a sign-in is required now.\n"
            "                     If the last operator is revoked, anyone who can reach this\n"
            "                     port becomes admin; remove --open to stay closed.\n"
            "  --require-auth     accepted for older service files; a sign-in is the default\n"
            "\n"
            "The venue side (start, deploy, setup-autostart, " << kKioskCommand << ") is the separate binary anchorbolt.\n"
            "\n"
            "Run 'anchorbolt-server --help --verbose' for every option (retention, approvals,\n"
            "authentication, threads, live view, command groups, ...).\n";
        return;
    }
    cout <<
        "AnchorBolt - TrussC installation ops tool, fleet server (command: anchorbolt-server)\n"
        "\n"
        "USAGE\n"
        "  anchorbolt-server serve [options]          fleet server: dashboard + ingest + command channel\n"
        "  anchorbolt-server token agent new|revoke <app-id>      [--data <dir>]\n"
        "  anchorbolt-server token operator new <name> --role viewer|operator|admin [--scope a,app:b]\n"
        "                                             (an existing name is replaced, and the AI\n"
        "                                             clients it connected are disconnected)\n"
        "  anchorbolt-server token operator revoke <name>\n"
        "  anchorbolt-server token operator bind-oidc <name> --issuer <url> --subject <sub> [--replace] [--data <dir>]\n"
        "  anchorbolt-server token operator unbind-oidc <name> [--data <dir>]\n"
        "                                             (a different binding needs --replace;\n"
        "                                             replacing or unbinding ends sessions)\n"
        "  anchorbolt-server token renew <name>       re-mint an operator's token, keeping its\n"
        "                                             role + scope + AI clients (recovery / rotation)\n"
        "  anchorbolt-server token oauth list|revoke <id>  AI clients connected from a browser\n"
        "  anchorbolt-server token list               mint/revoke tokens\n"
        "  anchorbolt-server approvals [list|approve [id]|deny [id]] [--data <dir>]\n"
        "  anchorbolt-server where                    list what anchorbolt keeps on this machine\n"
        "  The venue side (start, deploy, setup-autostart, " << kKioskCommand << ") is the separate binary\n"
        "  anchorbolt; see 'anchorbolt --help'.\n"
        "\n"
        "SERVE OPTIONS\n"
        "  --port <n>         HTTP port (default 54722 - 'truss' on the number row)\n"
        "  --data <dir>       storage directory for heartbeats/thumbnails\n"
        "                     (default ./anchorbolt-data)\n"
        "  --keep-days <n>    retention default for all kinds and approved entries\n"
        "                     (default 90; 0 = keep forever; days: 0-36500).\n"
        "                     Independent of the app-side --log-keep.\n"
        "  --keep-log-days <n>       log JSONL retention\n"
        "  --keep-heartbeat-days <n> heartbeat JSONL retention\n"
        "  --keep-event-days <n>     event (alert) JSONL retention\n"
        "  --keep-image-days <n>     thumbnails, status images, other-kind records\n"
        "                     Each defaults to --keep-days; 0 = keep forever.\n"
        "                     Serve-wide. N keeps about N days.\n"
        "                     Daily JSONL older than 24h is stored as .jsonl.lz4\n"
        "                     (lz4cat).\n"
        "  --thumb-full-hours <h>  thumbnails/status images stay complete for this\n"
        "                     long, then thin to one per hour (default 24; 0-8760;\n"
        "                     0 = thin everything older than now).\n"
        "  --auto-approve     execute mutating /mcp calls (restart_app, reboot_machine,\n"
        "                     clear_today_log, mutating app_call) immediately. Default: they\n"
        "                     queue for human approval - dashboard Approvals badge, or here:\n"
        "                     'anchorbolt-server approvals list|approve [id]|deny [id]'\n"
        "                     (unique id prefixes ok; id optional when one pending).\n"
        "                     With it an AI client with the operator role can also clear\n"
        "                     an app's log stored today with no person in between.\n"
        "  --approval-ttl <sec>  pending approvals expire after this (default 900)\n"
        "  --offline-after <sec> silence from the venue before an app counts as\n"
        "                     offline - fires the offline notification AND turns the\n"
        "                     wall dot red, one threshold (default 60)\n"
        "  --notify-within <sec>  notify an event only if it happened at most this long\n"
        "                     ago; older ones (resent after a gap) are stored, and one\n"
        "                     summary per resend burst is sent instead (default 600)\n"
        "  --messages-per-min <n>  alert and note events stored per app per minute;\n"
        "                     over it they are accepted from the venue but not stored,\n"
        "                     listed or notified, and when the minute ends one summary\n"
        "                     event with the real counts is stored (and notified if it\n"
        "                     includes alerts) (default 1000; 0 = no limit)\n"
        "  --max-log-mb-per-day <n>  log stored per app per day (this server's local\n"
        "                     date), in MB of 1048576 bytes; over it lines are accepted\n"
        "                     from the venue but not stored until midnight, the log says\n"
        "                     where it stops and how many were not stored, and one alert\n"
        "                     event is stored and notified (default 0 = no limit; 0-100000)\n"
        "  --bind <addr>      IPv4 address to listen on, for both the HTTP port and the\n"
        "                     command channel (default: all interfaces). E.g. 127.0.0.1\n"
        "                     behind a reverse proxy on the same machine.\n"
        "  --public-url <url> the address people open this server at, such as\n"
        "                     https://ops.example.com. Used in the sign-in of AI clients\n"
        "                     (OAuth). Default: taken from each request (Host and\n"
        "                     X-Forwarded-Proto); set it when the proxy changes those.\n"
        "  --open             no sign-in: anyone who can reach this port is admin, while\n"
        "                     no operator is registered. For a trusted network or a trial\n"
        "                     on one machine. Default: a sign-in is always required\n"
        "                     With operators registered, a sign-in is required now.\n"
        "                     If the last operator is revoked, anyone who can reach this\n"
        "                     port becomes admin; remove --open to stay closed.\n"
        "  --require-auth     accepted for older service files; a sign-in is the default\n"
        "  --proto-min <0.n>  Refuse venues older than this protocol.\n"
        "                     Must be within this build's protocol range.\n"
        "  --threads <n>      HTTP worker threads kept running (default 8, any machine).\n"
        "                     Under load the pool grows to 4x this; the extra threads\n"
        "                     exit when idle. Raise it for a server with many open\n"
        "                     dashboards or many venues per box.\n"
        "                     Connections beyond the workers wait in a queue twice\n"
        "                     that size (smaller if the open-file limit requires it);\n"
        "                     past it they are closed without a reply. POSIX raises the\n"
        "                     soft file limit when possible; see ulimit -n / LimitNOFILE=.\n"
        "  --max-held-polls <n>  control polls held open at once (0-2048, default 256).\n"
        "                     One HTTP worker each on top of the pool above; further\n"
        "                     venues are answered at once and poll every 3 s.\n"
        "                     0 = hold none.\n"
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
        "  --e2e-preview      allow first enable of tenant E2E state on disposable servers.\n"
        "                     Venues do not encrypt yet.\n"
        "  --e2e-tenant-id <id>  1..64 a-z, 0-9 or -; the saved chain takes precedence.\n"
        "\n"
        "  OpenID Connect sign-in (requires an https --public-url):\n"
        "  --oidc-issuer <url>   https issuer identifier; paired with --oidc-client-id\n"
        "  --oidc-client-id <id> registered client id (1..255 printable ASCII bytes)\n"
        "  --oidc-client-secret-file <path>  secret file, trimmed (1..1024 bytes)\n"
        "                     Or set ANCHORBOLT_OIDC_CLIENT_SECRET; never give both.\n"
        "  --oidc-ca-file <pem>  use this CA bundle instead of system trust\n"
        "  --oidc-same-origin    require both endpoints on the issuer's origin and S256\n"
        "\n"
        "  Fleet-wide notifications: <data>/config/notify.json (edited on the dashboard's\n"
        "  Notify tab; same engine + presets as the venue-side 'sinks' config, plus\n"
        "  per-sink 'scope' [groups / app:<id>] and serve-only events approval /\n"
        "  offline / online).\n";
}

// `anchorbolt-server where`: the state dir and the serve pointer. The venue
// binary's `where` lists the venue side's files as well.
static int cmdServerWhere(const vector<string>& args) {
    for (const string& a : args) {
        if (a == "-h" || a == "--help") {
            cout << "USAGE\n  anchorbolt-server where\n\n"
                    "Shows anchorbolt's state directory on this machine and the serve\n"
                    "pointer (where 'anchorbolt-server serve' last kept its data). The data\n"
                    "directory itself (--data) holds the tokens, logs and images.\n";
            return 0;
        }
    }
    fs::path base = datadir::stateBase();
    error_code ec;
    cout << "anchorbolt state directory:\n  " << base.string() << "\n";
    if (!fs::exists(base, ec))
        cout << "  (does not exist: anchorbolt has written nothing there for this user)\n";
    datadir::printServePointer(cout);
    cout << "\nVenue-side files (paired identities, logs, autostart): 'anchorbolt where'." << endl;
    return 0;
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
    // serve has no usage text of its own; its options are in the top-level
    // help (--verbose for the full list).
    if (cmd == "serve" && cli::wantsHelp(args)) {
        printHelp(any_of(args.begin(), args.end(),
                         [](const string& a) { return a == "--verbose"; }));
        return 0;
    }
    if (cmd.size() < 9 || cmd.compare(cmd.size() - 9, 9, "-selftest") != 0) {
        string why;
        if (!osrandom::selfCheck(why)) {
            cerr << "anchorbolt-server: cannot read the operating system's random source: " << why << endl;
            return 1;
        }
    }
    try {
        vector<string> rest(args.begin() + 1, args.end());
        if (cmd == "serve") return cmdServe(rest);
        if (cmd == "token") return cmdToken(rest);
        if (cmd == "approvals") return cmdApprovals(rest);
        if (cmd == "where") return cmdServerWhere(rest);
        // Not in the help: protocol ranges and upgrade advice.
        if (cmd == "proto-selftest") return proto::cmdSelftest(rest);
        // Not in the help: OS random source and temp-file collision checks.
        if (cmd == "random-selftest") return osrandom::cmdSelftest(rest);
        // Not in the help: JSON nesting limits.
        if (cmd == "json-selftest") return jsafe::cmdSelftest(rest);
        // Not in the help: the E2E core's known-answer and negative tests
        // (scripts/dev/e2e-smoke.sh).
        if (cmd == "e2e-state-selftest") return e2estate::cmdSelftest(rest);
        if (cmd == "e2e-selftest") return e2e::cmdSelftest(rest);
        // Not in the help: which Host values serve answers in open mode.
        if (cmd == "host-selftest") return hostcheck::cmdSelftest(rest);
        // Not in the help either: the scheduled hours rules (ScheduledHours.h).
        if (cmd == "hours-selftest") return hours::cmdSelftest(rest);
        // Not in the help either: daily stored-log limits (LogDayCap.h).
        if (cmd == "log-day-cap-selftest") return logcap::cmdSelftest(rest);
        // Not in the help either: per-app venue message windows (MessageLimit.h).
        if (cmd == "message-limit-selftest") return msglimit::cmdSelftest(rest);
        // Not in the help either: the server retention limits (StoreLimits.h).
        if (cmd == "limits-selftest") return limits::cmdSelftest(rest);
        // Not in the help either: reading stored days back (PastDays.h).
        if (cmd == "past-days-selftest") return pastday::cmdSelftest(rest);
        // Not in the help: signed login assertions and their claim boundaries.
        if (cmd == "assertion-selftest") return assertion::cmdSelftest(rest);
        // Not in the help: HTTPS policy and OpenID Connect claim/flow checks.
        if (cmd == "fetch-selftest") return httpsfetch::cmdSelftest(rest);
        if (cmd == "oidc-selftest") return oidc::cmdSelftest(rest);
        // Not in the help: held control polls and tolerant command result readers.
        if (cmd == "control-selftest") return cmdControlSelftest(rest);
        if (cmd == "relay-selftest") return cmdRelaySelftest(rest);
        if (cmd == "record-gaps-selftest") return recgaps::cmdSelftest(rest);
        // Not in the help: exact cookies, cookie attributes and HTTP route tags.
        if (cmd == "auth-selftest") return httpauth::cmdSelftest(rest);
        // Not in the help: token registry locking and single-use codes.
        if (cmd == "token-selftest") return token::cmdSelftest(rest);
        // Not in the help either: notification retries and queue overflow summaries.
        if (cmd == "sink-selftest") return sink::cmdSelftest(rest);
        int rc = cli::rejectOtherBinary(true, cmd);
        if (rc >= 0) return rc;

        cerr << "anchorbolt-server: unknown command '" << cmd << "'\n" << endl;
        printHelp(false);
        return 1;
    } catch (const osrandom::Unavailable& e) {
        cerr << "anchorbolt-server: cannot read the operating system's random source: " << e.what() << endl;
        return 1;
    }
}
