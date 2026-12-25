// anchorbolt start: the live view's policy (mode, step ladder, crop).
#pragma once
#include "StartInternal.h"

namespace startimpl {

// The live view's mode (the server's live.mode; who picks it is the server's
// business): what to give up first when the link is short.
//   speed     fps first: the target is 30, or the app's own fps from health
//             when lower; width (at most 1280) and quality step down to hold
//             it, and only at the bottom step does the frame rate fall
//   balanced  the default: 30 fps at the full width (at most 1920), down to
//             20, 15 and 10 fps before the width steps down; 10 fps is held
//             down to the bottom step
//   detail    the frame is never scaled down below the cap (the window's own
//             px; the cap ignores serve's default --live-max-width but keeps
//             one set explicitly), quality 80, and the frame rate is what the
//             link carries: a frame is captured only when an upload slot is
//             free for it
enum class LiveMode { Speed, Balanced, Detail };

inline const char* liveModeName(LiveMode m) {
    switch (m) {
        case LiveMode::Speed: return "speed";
        case LiveMode::Detail: return "detail";
        default: return "balanced";
    }
}
// The server's live.mode; anything but speed or detail = balanced, the
// server's default.
inline LiveMode parseLiveMode(const Json& live) {
    string m = jsafe::str(live, "mode");
    if (m == "speed") return LiveMode::Speed;
    if (m == "detail") return LiveMode::Detail;
    return LiveMode::Balanced;
}

string liveWidthText(int want, int nativePx);   // LivePolicy.cpp

// The live view's step ladder: frame width, JPEG quality and frame rate cap,
// picked from the venue's own upload measurements (a browser's limit arrives
// separately, as the server's live.maxWidth, and caps every step's width).
// Each mode has its own steps (width 0 = the cap):
//
//   speed   0 cap 70 · 1 960 60 (start) · 2 640 55 · 3 480 50 · 4 320 45, all at 30 fps
//           (cap = min(1280, maxWidth)); crop quality (livecrop) 80 down to
//           640 px, 65 at 480, 55 at 320 (the same in balanced)
//   balanced  0-3: the cap (min(1920, maxWidth)) at quality 75 and 30, 20,
//           15 (start), 10 fps; 4 1280 70 · 5 960 60 · 6 640 55 · 7 480 50 ·
//           8 320 45, all at 10 fps
//   detail  one step: the cap, quality 80, crop quality 80, 30 fps at most
//
// `native` below is the window's px width (0 = not known), for the log
// lines only (liveWidthText).
//
// The frame rate is the target (the server's live.fps; in speed also the
// app's fps when lower) or the step's cap, whichever is lower. "The target
// fps" below is that rate at the current step, so 10 fps at balanced step 3
// is not "too few".
//
// Once a second, from that second's frames:
//   - down one step when for 2 s in a row the frames' transfer took longer
//     on average than the frame interval (the link carries less than the
//     target fps; one second alone may be a round trip that just changed), or when for 3 s
//     in a row fewer than 80 % of the target fps reached the server while
//     captured frames found every upload slot busy
//   - up one step after 10 s in a row with room to spare: no frame found all
//     slots busy, the target fps reached the server, and the transfer,
//     scaled by the step above's frame area and quality (a wider, finer
//     frame takes longer; qualityBytes), took less than 3/4 of the step
//     above's frame interval
//   - nothing moves for 5 s after a change or a (re)start
// "Transfer" is the POST time minus the round trip, taken as the quickest
// request of the last 5 s (control polls included, every 0.5 s while live),
// so a far server alone does not push the step down. The window is short so
// a round trip that grows (a route change) costs at most one step. A slow app (few frames captured, slots idle)
// does not either: it would not get faster from a smaller frame.
//
// Each mode keeps its own step for this run: switching back resumes there.
//
// Not thread-safe: the command channel calls it with its mutex held.
class LiveLadder {
public:
    using Clock = chrono::steady_clock;

    LiveMode mode() const { return mode_; }
    int step() const { return step_; }
    int steps() const { return table().count; }
    int width(int cap) const { return width(step_, cap); }
    int quality() const { return table().steps[step_].quality; }
    int cropQuality() const { return table().steps[step_].cropQuality; }
    // The frame rate at this step for the target fps.
    int fps(int target) const { return fps(step_, target); }
    // The round trip floor of the last 5 s, ms (0 = none measured yet).
    double roundTripMs() const { return floorMs_; }

    // Another mode: back to the step it had in this run. Returns a log line
    // when the mode changed, else "".
    string setMode(LiveMode m, Clock::time_point now, int target, int cap, int native) {
        if (m == mode_) return "";
        saved_[(int)mode_] = step_;
        LiveMode from = mode_;
        mode_ = m;
        step_ = saved_[(int)m];
        restart(now);
        return "live view: mode " + string(liveModeName(from)) + " -> " + liveModeName(m) + ", step " +
               to_string(step_) + " (" + liveWidthText(width(cap), native) + ", quality " + to_string(quality()) +
               ", " + to_string(fps(target)) + " fps)";
    }

    // A (re)start of the stream, or a capture backoff: measure afresh.
    void restart(Clock::time_point now) {
        hold_ = now + kHold;
        slow_ = low_ = spare_ = 0;
        resetWindow(now);
    }
    // A captured frame; allBusy = it had to wait for an upload slot.
    void captured(bool allBusy) {
        ++captured_;
        if (allBusy) busy_ = true;
    }
    // An upload slot finished a frame (ok = the server took it).
    void posted(double ms, bool ok) {
        if (!ok) return;
        ++sent_;
        postMs_ += ms;
        roundTrip(ms);
    }
    // Any request that reached the server (round trip floor).
    void roundTrip(double ms) { winMin_ = min(winMin_, ms); }

    // Called often; decides once a second. target = the target fps (above).
    // Returns a log line when the step changed, else "".
    string tick(Clock::time_point now, int target, int cap, int native) {
        double secs = chrono::duration<double>(now - winStart_).count();
        if (secs < 1.0) return "";
        while (!mins_.empty() && now - mins_.front().first > kFloorWindow) mins_.pop_front();
        if (winMin_ < kNone) mins_.emplace_back(now, winMin_);
        double floorMs = 0;
        if (!mins_.empty()) {
            floorMs = kNone;
            for (auto& m : mins_) floorMs = min(floorMs, m.second);
        }
        floorMs_ = floorMs;
        const int count = steps();
        const int rate = fps(target);
        double intervalMs = 1000.0 / max(1, rate);
        double upIntervalMs = step_ > 0 ? 1000.0 / max(1, fps(step_ - 1, target)) : intervalMs;
        double sentFps = sent_ / secs;
        double xferMs = sent_ ? max(0.0, postMs_ / sent_ - floorMs) : 0;
        bool slow = sent_ > 0 && xferMs > intervalMs;
        bool starved = sentFps < 0.8 * rate && busy_;
        // Room for the step above: the transfer scaled by the step above's
        // frame area first (step 0 has none above; it never steps up).
        bool fits;
        if (step_ == 0) {
            fits = xferMs < upIntervalMs / 2;
        } else {
            // A frame's bytes go with its area and its quality: 960 q60 ->
            // 1280 q70 is ~1.78 x 1.25.
            double k = (double)width(step_ - 1, cap) / max(1, width(step_, cap));
            double q = qualityBytes(table().steps[step_ - 1].quality) / qualityBytes(table().steps[step_].quality);
            fits = xferMs * k * k * q < upIntervalMs * 0.75;
        }
        bool roomy = captured_ > 0 && sent_ > 0 && !busy_ && sentFps >= 0.8 * rate && fits;
        resetWindow(now);
        if (now < hold_) return "";
        slow_ = slow ? slow_ + 1 : 0;
        low_ = starved ? low_ + 1 : 0;
        spare_ = roomy ? spare_ + 1 : 0;

        char why[160];
        int to = step_;
        if (slow_ >= kSlowSec && step_ < count - 1) {
            to = step_ + 1;
            snprintf(why, sizeof why, "transfer %.0f ms > frame interval %.0f ms", xferMs, intervalMs);
        } else if (low_ >= kLowSec && step_ < count - 1) {
            to = step_ + 1;
            snprintf(why, sizeof why, "%.1f fps of %d for %d s, every upload slot busy",
                     sentFps, rate, kLowSec);
        } else if (spare_ >= kSpareSec && step_ > 0) {
            to = step_ - 1;
            snprintf(why, sizeof why, "room to spare for %d s (%.1f fps, transfer %.0f ms)",
                     kSpareSec, sentFps, xferMs);
        }
        if (to == step_) return "";
        string line = "live view: step " + to_string(step_) + " -> " + to_string(to) + " (" +
                      liveModeName(mode_) + ", " +
                      liveWidthText(width(to, cap), native) + ", quality " + to_string(table().steps[to].quality) +
                      ", " + to_string(fps(to, target)) + " fps): " + why;
        step_ = to;
        restart(now);
        return line;
    }

private:
    struct Step { int width; int quality; int cropQuality; int fps; };   // width 0 = the cap
    struct Table { const Step* steps; int count; int start; };
    static constexpr Step kSpeed[] = {{0, 70, 80, 30},   {960, 60, 80, 30}, {640, 55, 80, 30},
                                      {480, 50, 65, 30}, {320, 45, 55, 30}};
    static constexpr Step kBalanced[] = {{0, 75, 80, 30},    {0, 75, 80, 20},   {0, 75, 80, 15},
                                         {0, 75, 80, 10},    {1280, 70, 80, 10}, {960, 60, 80, 10},
                                         {640, 55, 80, 10},  {480, 50, 65, 10}, {320, 45, 55, 10}};
    static constexpr Step kDetail[] = {{0, 80, 80, 30}};
    static constexpr Table kTables[3] = {{kSpeed, 5, 1}, {kBalanced, 9, 2}, {kDetail, 1, 0}};
    static constexpr auto kHold = chrono::seconds(5);
    static constexpr auto kFloorWindow = chrono::seconds(5);
    static constexpr int kSlowSec = 2, kLowSec = 3, kSpareSec = 10;
    static constexpr double kNone = 1e18;

    const Table& table() const { return kTables[(int)mode_]; }
    // A JPEG's bytes per pixel at quality q, relative: about 1 / (110 - q)
    // over the qualities used here (q60 -> q70 ~1.25x, q70 -> q75 ~1.14x).
    static double qualityBytes(int q) { return 1.0 / max(10, 110 - q); }
    int width(int step, int cap) const {
        int w = table().steps[step].width;
        return w == 0 ? cap : min(w, cap);
    }
    int fps(int step, int target) const { return std::clamp(target, 1, table().steps[step].fps); }
    void resetWindow(Clock::time_point now) {
        winStart_ = now;
        captured_ = sent_ = 0;
        postMs_ = 0;
        busy_ = false;
        winMin_ = kNone;
    }

    LiveMode mode_ = LiveMode::Balanced;
    int step_ = kTables[(int)LiveMode::Balanced].start;
    int saved_[3] = {kTables[0].start, kTables[1].start, kTables[2].start};
    Clock::time_point hold_{}, winStart_{};
    int slow_ = 0, low_ = 0, spare_ = 0;   // seconds in a row
    // this second
    int captured_ = 0, sent_ = 0;
    double postMs_ = 0, winMin_ = kNone;
    double floorMs_ = 0;   // the round trip floor at the last decision
    bool busy_ = false;
    deque<pair<Clock::time_point, double>> mins_;   // per-second quickest request
};

// The live view's full-resolution crop: while a browser has its mouse over
// the frame (the server's live.focus, 0-1 on the image) and the frame is
// scaled down, each capture also asks tc_get_screenshot for `crop` (TrussC
// #2002): a square of kSidePx image px around the focus, at native
// resolution, taken from the same frame. The reply then carries the full
// image + its metadata, then the crop image + its metadata.
namespace livecrop {

constexpr int kSidePx = 256;    // the crop's side in image px; its JPEG
                                // quality follows the step (LiveLadder)

// One tc_get_screenshot reply, as callToolOnce folded it (the second image
// and its text under "crop"). The metadata key names are TrussC's; this is
// the one place that reads them.
struct Shot {
    string jpg;                          // the full frame
    int sourceWidth = 0, sourceHeight = 0;   // the window in px; 0 = not said
    double dpiScale = 0;                 // px per point; 0 = not said
    bool hasCrop = false;                // a second image came back
    string cropJpg;                      // ...decoded (empty = unusable)
    int x = 0, y = 0, w = 0, h = 0;      // its rect after clipping, px
    int cropSourceWidth = 0, cropSourceHeight = 0;   // 0 = not said
};

Shot parse(const Json& out);
array<double, 4> rect(double fx, double fy, double winW, double winH, double dpi);

}  // namespace livecrop

} // namespace startimpl
