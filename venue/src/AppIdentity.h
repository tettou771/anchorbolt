#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

class Notifier;
namespace startimpl {
using namespace std;

struct SavedIdentity;
enum class WhoamiKind { Id, NoAnswer, Busy, Mismatch, Refused, NotFleet };
struct WhoamiAnswer {
    WhoamiKind kind;
    string id;
    string text;
};
WhoamiAnswer whoamiAnswer(int status, const string& body);
chrono::seconds whoamiWait(WhoamiKind kind, int attempt);

// Sender thread only: temporary failures share backoff and limit reason-change lines.
class WhoamiWaiting {
public:
    struct Step { bool say; chrono::seconds wait; };
    Step next(WhoamiKind kind, chrono::steady_clock::time_point now);
    bool everWaited() const { return lastKind_.has_value(); }
private:
    optional<WhoamiKind> lastKind_, saidKind_;
    int attempt_ = 0;
    chrono::steady_clock::time_point lastSaid_{};
};

// Shared by the sender and command channel; an old request cannot put a new id in doubt.
class AppIdentity {
public:
    string id();
    uint64_t generation();
    void set(const string& id);
    void refused(const string& usedId);
    bool inDoubt();
    void trust();
private:
    mutex mutex_;
    string id_;
    uint64_t generation_ = 0;
    bool doubt_ = false;
};
bool savedIdentityGivesId(const SavedIdentity& saved, const string& token, const string& server);
// Own every value: the sender may finish this callback after cmdStart returns.
function<void(const string&)> identityCallback(const filesystem::path& file,
    const filesystem::path& runPath, const string& token, const string& server,
    shared_ptr<Notifier> notifier);
int cmdAppIdSelftest(const vector<string>& args);
}
