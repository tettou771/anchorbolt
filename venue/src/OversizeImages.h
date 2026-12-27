#pragma once
#include "VenueStore.h"

namespace startimpl {

// Sender decisions; steady and wall times are supplied by the caller.
class OversizeImages {
public:
    static constexpr size_t kMaxWaiting = 1024;
    struct Held {
        SpoolRec rec;
        int64_t firstMs = 0;
        unsigned refusals = 0;
        bool failed = false;
        int64_t notBefore = 0;   // steady; its file could not be moved
    };
    struct Event { string kind, text; };
    struct Dropped { uint64_t count = 0; int64_t size = 0; };
    explicit OversizeImages(int hourSec = 3600);
    static bool tooLarge(const SpoolRec& rec, size_t sent, size_t accepted);
    bool filter(const SpoolRec& rec, int64_t steadyMs);
    // True permits give-up after this last try.
    bool refuse(const SpoolRec& rec, int64_t steadyMs, int64_t taken = 0, bool lastTry = false);
    optional<uint64_t> probe(int64_t steadyMs) const;
    // A probe or last try goes out: the next one if this gets no 413.
    void retry(int64_t steadyMs, bool lastTry = false);
    void takenRequest(int64_t bytes = 0);
    optional<Event> takenImage(uint64_t seq, int64_t bytes, int64_t steadyMs, int64_t wallMs);
    optional<uint64_t> lastTry(int64_t steadyMs) const;
    optional<Event> gaveUp(uint64_t seq, int64_t taken, int64_t wallMs, bool fileKept);
    optional<Event> dropped(uint64_t count, int64_t size, int64_t taken, int64_t wallMs);
    optional<Event> message(int64_t wallMs, bool fileKept);
    Dropped prune(const records::RangeSet& done, uint64_t from);
    void resetHeld() { held.clear(); }
    Json cursorJson() const;
    void load(const Json& state, int64_t wallMs);
    static string sizeText(int64_t bytes);
    map<uint64_t, Held> held;
    optional<int64_t> pathRefused;
    int64_t probeAt = 0;
    int64_t waitMs() const { return waitMs_; }

private:
    struct State {
        int64_t size = 0, taken = 0, sinceMs = 0, lastMs = 0, saidMs = 0;
        uint64_t count = 0, lost = 0;
    };
    optional<State> state_;
    int64_t hourMs_, firstWaitMs_, maxWaitMs_, dayMs_, waitMs_;
    int64_t pathTaken_ = 0;
    bool takenSinceRefusal_ = false;
    // Last tries in a row without a taken request between them.
    static constexpr int kLastTryRun = 16;
    int lastTryRun_ = kLastTryRun;   // none before the first taken request
    int64_t lastTryAt_ = 0;
    bool refusedProbe_ = false;
    bool due(const Held& h, int64_t steadyMs) const;
    void clamp(int64_t wallMs);
    static string kept(bool fileKept, bool first);
};

// Shared scheduling for ordinary backlog and held images.
struct RecordOrder {
    enum Turn { None, Logs, Backlog, Image };
    bool logTurn = false, imageTurn = true, skipLive = false;
    bool takeLive() {
        bool take = !skipLive;
        skipLive = false;
        return take;
    }
    Turn next(bool liveOnly, int& budget, bool logs, bool backlog, bool image) {
        if (liveOnly || budget <= 0) return None;
        if (logTurn && logs) { logTurn = false; return Logs; }
        if (!backlog && !image) return None;
        logTurn = true;
        --budget;
        if (image && (imageTurn || !backlog)) { imageTurn = false; return Image; }
        imageTurn = true;
        return Backlog;
    }
};

int cmdOversizeSelftest(const vector<string>& args);

} // namespace startimpl
