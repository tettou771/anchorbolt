#pragma once
// The command channel between `anchorbolt start` (venue) and
// `anchorbolt-server serve`, over plain HTTP. Every request carries the protocol number and the
// venue's version (Proto.h): the control poll in its JSON body, a live frame
// in the X-Anchorbolt-Proto / X-Anchorbolt-Version headers.
//
// The venue polls POST /api/control/<id> (every 3 s, every 0.5 s while busy)
// and, while a browser watches, POSTs live frames to /api/liveframe/<id>. The
// reply of either carries the commands for this venue; the venue acknowledges
// them in its next request and posts results on the control endpoint.
//
// Command ids are "<serve epoch>-<n>": unique across serve restarts, so the
// venue can drop a repeat by id alone. Every request names the `start` run
// (a random id per process): serve never hands a command delivered to one
// run to another, so a restarted venue never runs a command twice.

#include "common/Proto.h"

namespace control {

// Live frame request headers (the body is the raw JPEG).
inline const char* const kHdrRun   = "X-Anchorbolt-Run";
inline const char* const kHdrFrame = "X-Anchorbolt-Frame";   // frame number within the run
inline const char* const kHdrAck   = "X-Anchorbolt-Ack";     // comma-separated command ids
inline const char* const kHdrUptime = "X-Anchorbolt-Uptime"; // venue machine uptime, seconds
inline const char* const kHdrStep  = "X-Anchorbolt-Live-Step"; // the venue's live step (0 = sharpest)
// A full-resolution crop of the same frame follows the frame's JPEG in the
// body: "<crop bytes>,<x>,<y>,<w>,<h>,<sourceWidth>,<sourceHeight>", the
// crop's rect and the window's size in px. Sent only while the reply's
// live.focus says a browser's mouse is over the frame, which only servers
// that read this header send.
inline const char* const kHdrCrop  = "X-Anchorbolt-Live-Crop";
// The app's window for this frame: "<width>,<height>,<dpiScale>", the size in
// points (what tc_mouse_* takes) and px per point (0 = not known). From the
// capture's own metadata (sourceWidth / dpiScale), else the app's health.
// Absent when neither says. The dashboard maps clicks on the frame with it.
inline const char* const kHdrWindow = "X-Anchorbolt-Live-Window";

// Live frame width (px). serve's reply caps it with `live.maxWidth`: its
// --live-max-width (default kLiveDefaultMaxWidth) or less when a browser
// asks for less. The venue takes caps up to kLiveMaxWidthLimit, so the
// default can be raised later without a venue update.
constexpr int kLiveMinWidth = 320;
constexpr int kLiveDefaultMaxWidth = 1920;
constexpr int kLiveMaxWidthLimit = 3840;

constexpr int kIdlePollMs = 3000;   // venue: control poll when nothing is going on
constexpr int kFastPollMs = 500;    // venue: after a command, while live, when serve asks
constexpr int kFastForSec = 30;     // venue: fast poll lasts this long after a command
constexpr int kReachableSec = 10;   // serve: a venue polled within this is reachable
constexpr int kMaxCmdsPerReply = 32;

}  // namespace control
