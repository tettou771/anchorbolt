// anchorbolt start: the venue's end of the command channel.
#pragma once
#include "StartInternal.h"

namespace startimpl {

// The venue's end of the command channel (Control.h): plain HTTP to the fleet
// server, so it goes wherever the records go (proxies included).
//
// Threads, each with its own connection so none waits on another:
//   - control: polls POST /api/v/<id>/control every 3 s (0.5 s for 30 s after a
//     command, while live, or when the server asks), carrying the ids of
//     received commands (ack) and finished results; the reply carries commands
//   - runners: one runs the commands that ask the app (tool calls, live
//     input), one at a time in arrival order; the other runs the rest
//     (restart, reboot, update, rollback) at once, so a hung app never holds
//     them up. A tool call may wait 10 s on the app, live input 2 s; input
//     older than a few seconds, or queued while input fails, is dropped
//   - live: captures screenshots at the requested fps (30 at most; the
//     mode's step may cap it lower) while the server says a browser is watching; a call
//     takes longer than a frame interval, so up to kMaxCaptures run at once
//     (each on its own capture thread and connection). Upload slots, 2 to
//     kMaxUploadSlots by the round trip, POST them (framed, Frames.h) to
//     /api/v/<id>/live, so a slow round trip does not cut the frame rate.
//     Width, quality and the fps cap follow the uplink and the server's
//     live.mode (LiveLadder), capped by the server's live.maxWidth (liveCap). While the reply's live.focus says a browser's
//     mouse is over the frame, each capture also takes a full-resolution
//     crop there (livecrop; its quality follows the step too) and the crop
//     rides in the same POST.
//     Their replies carry commands too: live input lands with the next frame.
// Restart and reboot are handed to the supervision loop (g_restartRequested,
// g_rebootRequested); the loop answers reboot through reply().
//
// Everything lives in a Core the threads co-own. At exit the last control
// request (marked closing, so the server hands it nothing new) waits for the
// command in progress and carries its result; shutdown() says whether every
// thread finished within the drain, and the caller ends the process at once
// if not (a request in flight cannot be aborted).
class CommandChannel {
public:
    CommandChannel(const StartOptions& opt, const string& run);
    ~CommandChannel() { shutdown(); }
    CommandChannel(const CommandChannel&) = delete;
    CommandChannel& operator=(const CommandChannel&) = delete;

    // Answer a command that the supervision loop finished (reboot).
    void reply(const string& id, bool ok, const string& text);

    // Exit, in two steps so the record sender's drain runs meanwhile: stop()
    // tells the threads, shutdown() waits for the last results to go out (at
    // most kDrainSec from stop()).
    void stop();
    bool shutdown();

private:
    static constexpr int kDrainSec = 2;
    static constexpr chrono::seconds kRemoteRestartInterval{60};
    // The most a command result may take in a control poll (its JSON); a
    // bigger one is answered as an error. Well under serve's 16 MiB.
    static constexpr size_t kMaxResultBytes = 8 * 1024 * 1024;
    static Json resultTooLarge(const Json& r, size_t n) {
        return Json{{"id", jsafe::str(r, "id")}, {"ok", false},
                    {"error", "result too large (" + to_string(n) + " bytes)"}};
    }

    struct Core;

    shared_ptr<Core> core_;
};

// CommandChannel.cpp
string windowsRebootCommand(const string& directory);
bool rebootSupported();
string rebootCommand(string* error = nullptr);
string runReboot();
string rebootFailure(const string& cmd, int status, const string& out);

} // namespace startimpl
