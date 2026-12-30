#include "AppIdentity.h"
#include "StartInternal.h"

namespace startimpl {

WhoamiAnswer whoamiAnswer(int status, const string& body) {
    if (status == 0) return {WhoamiKind::NoAnswer, "", "server unreachable"};
    Json j = jsafe::parse(body);
    string id = jsafe::str(j, "app");
    if (status == 200) {
        if (proto::validId(id)) return {WhoamiKind::Id, id, ""};
        string text = id.empty() ? "whoami reply without an app id" :
            "whoami reply has an invalid app id ([A-Za-z0-9._-]{1,64} expected)";
        return {WhoamiKind::NotFleet, "", text + "; is --server a fleet server?"};
    }
    // Classify without negotiating protocol state; the sender handles that separately.
    string why;
    if (jsafe::str(j, "error") == proto::kErrVersionMismatch)
        why = proto::venueMismatch(j, proto::processRange());
    else if (status == 404) why = proto::kNoVenueApi;
    WhoamiKind kind = WhoamiKind::NotFleet;
    if (!why.empty()) kind = WhoamiKind::Mismatch;
    else if (status == 401 || status == 403) kind = WhoamiKind::Refused;
    else if ((status >= 500 && status <= 599) || status == 429 || status == 408)
        kind = WhoamiKind::Busy;
    if (why.empty()) why = replyError(j, body);
    string text = "whoami failed (HTTP " + to_string(status) + "): " + why;
    if (kind == WhoamiKind::Refused)
        text += "; the server does not know this token: it was revoked, or --server is another server";
    if (kind == WhoamiKind::NotFleet) text += "; is --server a fleet server?";
    return {kind, "", text};
}

chrono::seconds whoamiWait(WhoamiKind kind, int attempt) {
    int seconds = 60;
    if (kind == WhoamiKind::NoAnswer || kind == WhoamiKind::Busy)
        seconds = attempt >= 4 ? 60 : 5 << max(0, attempt);
    if (const char* value = getenv("ANCHORBOLT_TEST_WHOAMI_SEC")) {
        char* end = nullptr;
        long n = strtol(value, &end, 10);
        if (end != value && !*end && n >= 1 && n <= 60) seconds = min(seconds, (int)n);
    }
    return chrono::seconds(seconds);
}

WhoamiWaiting::Step WhoamiWaiting::next(WhoamiKind kind, chrono::steady_clock::time_point now) {
    constexpr auto kTemporarySayInterval = chrono::minutes(10);
    auto temporary = [](WhoamiKind k) { return k == WhoamiKind::NoAnswer || k == WhoamiKind::Busy; };
    if (lastKind_ != kind && !(lastKind_ && temporary(*lastKind_) && temporary(kind))) attempt_ = 0;
    bool say = saidKind_ != kind && !(saidKind_ && temporary(*saidKind_) && temporary(kind) &&
        now - lastSaid_ < kTemporarySayInterval);
    if (say) { saidKind_ = kind; lastSaid_ = now; }
    lastKind_ = kind;
    auto wait = whoamiWait(kind, attempt_);
    attempt_ = min(attempt_ + 1, 4);
    return {say, wait};
}

string AppIdentity::id() { lock_guard<mutex> lock(mutex_); return id_; }
uint64_t AppIdentity::generation() { lock_guard<mutex> lock(mutex_); return generation_; }
bool AppIdentity::inDoubt() { lock_guard<mutex> lock(mutex_); return doubt_; }
void AppIdentity::trust() { lock_guard<mutex> lock(mutex_); doubt_ = false; }
void AppIdentity::set(const string& id) {
    lock_guard<mutex> lock(mutex_);
    if (id_ != id) { id_ = id; ++generation_; }
    doubt_ = false;
}
void AppIdentity::refused(const string& usedId) {
    lock_guard<mutex> lock(mutex_);
    if (!id_.empty() && id_ == usedId) doubt_ = true;
}
bool savedIdentityGivesId(const SavedIdentity& saved, const string& token, const string& server) {
    return proto::validId(saved.appId) && saved.token == token &&
        (saved.serverUrl.empty() || saved.serverUrl == server);
}

function<void(const string&)> identityCallback(const fs::path& file, const fs::path& runPath,
    const string& token, const string& server, shared_ptr<Notifier> notifier) {
    return [file, runPath, token, server, notifier](const string& id) {
        if (!proto::validId(id)) return;
        if (savePairTokenFile(file, id, token, server, runPath))
            logNotice("anchorbolt") << "paired identity saved to " << file.string();
        else logWarning("anchorbolt") << "could not write paired identity to " << file.string();
        if (notifier) notifier->setApp(id);
    };
}
}
