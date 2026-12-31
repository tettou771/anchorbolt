// anchorbolt start: the push sender (records and logs to the fleet server).
#pragma once
#include "StartInternal.h"
#include "VenueStore.h"
#include "OlderFolders.h"

namespace startimpl {
namespace detail {
inline thread_local function<void()> senderPassForTest;
inline thread_local chrono::milliseconds olderTurnForTest{0};
}


// --- push sender ---------------------------------------------------------------
// Every request to the fleet server runs on this one thread, so a slow or hung
// server (each request may take its full 10s timeout) never delays the
// supervision loop's health poll and watchdog. The loop only hands work over
// and returns at once:
//   - heartbeats, events, thumbnails, status images: records, put into the
//     store's spool on the caller's thread (RecordStore) before anything is sent
//   - logs: a nudge per poll cycle; the shippers, their cursor and the log
//     pruning (which must see the cursors) live on this thread
// Live first: before each request the sender looks for records of the last
// ten minutes the server does not hold yet and sends those first (oldest
// first), so the dashboard's current state and fresh events never wait
// behind a backlog. The backlog (older records, in order) and log batches
// take turns in the time left over. The server dedups by sequence number,
// so a record that goes both ways is stored once.
//
// Everything sits in a Core the thread co-owns: when the exit drain overruns
// (a request already in flight cannot be aborted), the thread is detached
// rather than making exit wait out its timeout.
class PushSender {
public:
    PushSender(const StartOptions& opt, VenueStore& store,
               function<void(const string&)> onIdentity = {}, OlderFoldersOptions older = {});
    ~PushSender() { shutdown(); }
    PushSender(const PushSender&) = delete;
    PushSender& operator=(const PushSender&) = delete;

    void heartbeat(Json hb);
    void thumbnail(const vector<unsigned char>& jpg) { image("", jpg); }
    void image(const string& name, const vector<unsigned char>& jpg);
    void alert(const string& event, const string& text, const string& origin = "", int64_t atMs = 0);
    // The remote desktop report (RemoteDesktop.h), a record of its own.
    void remoteDesktop(Json report);
    // Once per poll cycle: ship what the logs gained.
    void shipLogs();
    void prune(int keepDays);
    // Before a reboot: the spool on disk, then up to `sec` for the server to
    // confirm everything recorded so far. The sender keeps running (the
    // reboot may fail and supervision go on).
    void deliverNow(int sec);
    // Final events and logs get kDrainSec in total, then the cursor is saved
    // and the thread joined. False when the drain overran and the thread was
    // left running (a request in flight cannot be aborted). Idempotent.
    bool shutdown();

private:
    friend bool recordPositionSelftest(const fs::path& root);
    static constexpr int kDrainSec = 3;
    static constexpr size_t kMaxImageBytes = 4 * 1024 * 1024;   // serve's limit

    struct Core;

    shared_ptr<Core> core_;
    thread thread_;
    bool clean_ = true;
};

// StartInbox.cpp
void drainMessages(const fs::path& inbox, Notifier* notifier, PushSender* push, int keepDays);

} // namespace startimpl
