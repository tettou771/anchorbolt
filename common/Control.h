#pragma once
// The command channel between `anchorbolt start` (venue) and
// `anchorbolt-server serve`, over plain HTTP (docs/PROTOCOL.md). Every
// request carries the protocol number, range and venue's version (Proto.h).
//
// The venue polls POST /api/v/<app>/control (JSON; every 3 s, every 0.5 s
// while busy) and, while a browser watches, POSTs live frames to
// /api/v/<app>/live (framed, Frames.h: a batch header {proto, protoMin,
// protoMax, version, run, uptime, ack}, then the frame {frame, at, step,
// window?} + JPEG and maybe the crop {crop:{x,y,w,h,sourceWidth,sourceHeight}} + JPEG). The reply of
// either is {proto, protoMin, protoMax, cmds, live, pollMs, want}: commands,
// whether to stream, how soon to poll, and what else the server wants (e.g.
// want.remoteDesktop). The venue acknowledges commands in its next request
// and posts results on the control endpoint.
// A control request can ask for waitSec seconds when there is nothing to
// hand over. Its reply includes the granted waitSec (0 if not held). A held
// poll displaced by a later control request also gets superseded: "run"
// for the same run, "other" for another run. Live replies are unchanged.
//
// Command ids are "<serve epoch>-<n>": unique across serve restarts, so the
// venue can drop a repeat by id alone. Every request names the `start` run
// (a random id per process): serve never hands a command delivered to one
// run to another, so a restarted venue never runs a command twice.

#include "common/Proto.h"

namespace control {

// The most live frames a venue sends per second (its mode's step may cap it
// lower).
constexpr int kLiveMaxFps = 30;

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
constexpr int kMaxWaitSec = 25;  // serve: the longest a control poll is held
constexpr int kHeldCheckMs = 1000; // serve: a held poll looks at its connection this often
constexpr int kMaxCmdsPerReply = 32;

}  // namespace control
