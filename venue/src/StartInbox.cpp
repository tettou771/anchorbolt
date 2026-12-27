// anchorbolt start: the send-message inbox (messages from `anchorbolt send-message`).
#include "common/JsonSafe.h"
#include "FleetPush.h"

using namespace std;
using namespace tc;

namespace startimpl {

// Match the fleet server's default --notify-within: older alerts are recorded only.
constexpr int64_t kMessageNotifyWithinMs = 600 * 1000;

// The inbox is independent of app health and never uses the supervisor lock.
void drainMessages(const fs::path& inbox, Notifier* notifier, PushSender* push, int keepDays) {
    error_code ec;
    if (!fs::is_directory(inbox, ec)) return;
    const int64_t now = unixMs();
#ifdef _WIN32
    const auto pid = GetCurrentProcessId();
#else
    const auto pid = getpid();
#endif
    fileutil::writeAtomic(inbox / ".supervisor",
                         Json{{"pid", pid}, {"at", now}, {"server", push != nullptr}}.dump() + "\n", false);
    auto files = msginbox::take(inbox, now, [](const string& msg) { eventLog(msg); });
    for (const auto& file : files) {
        string name = "<unreadable name>";
        try {
            name = msginbox::pathText(file.filename());
            string why, raw;
            msginbox::read(file, raw, why);
            // Close before deleting (also on Windows); never deliver a file we
            // could not remove, or it would be delivered on every subsequent poll.
            if (!fs::remove(file, ec)) {
                if (ec) eventLog("[send-message] cannot remove inbox file " + name + ": " + ec.message());
                continue;
            }
            Json j;
            string level, text;
            if (why.empty()) {
                j = jsafe::parse(raw);
                if (!j.is_object()) why = "not a JSON object";
                else if (!j.contains("v") || !j["v"].is_number() || j["v"] != 1) why = "unsupported version";
                else {
                    level = jsafe::str(j, "level");
                    if (level != "note" && level != "alert") why = "invalid level";
                    else if (!j.contains("text") || !j["text"].is_string()) why = "text is not a string";
                    else {
                        text = msgtext::clean(j["text"].get<string>());
                        if (text.empty()) why = "text is empty after cleaning";
                        else if (!msgtext::withinLimit(text)) why = "text exceeds 1000 bytes after cleaning";
                    }
                }
            }
            if (!why.empty()) {
                eventLog("[send-message] dropped inbox file " + name + ": " + why);
                continue;
            }
            double suppliedAt = jsafe::num(j, "at");
            const int64_t drainedAt = unixMs();
            bool replaced = suppliedAt < 1 || suppliedAt > drainedAt + 300000.0 ||
                            (keepDays > 0 && suppliedAt < drainedAt - (int64_t)keepDays * 86400000);
            int64_t at = replaced ? drainedAt : (int64_t)suppliedAt;
            string timeNote;
            if (replaced) {
                string was = j.contains("at") && j["at"].is_number() ?
                             j["at"].dump() + " ms since epoch" : "missing or invalid";
                timeNote = " (time replaced: was " + was + ")";
            }
            eventLog("[send-message] " + level + ": " + text + timeNote);
            if (push) push->alert(level, text, "cli", at);
            if (level == "alert" && notifier && at >= drainedAt - kMessageNotifyWithinMs)
                notifier->notify("alert", "send-message: " + text);
        } catch (const exception& e) {
            eventLog("[send-message] failed inbox file " + name + ": " + e.what());
        } catch (...) {
            eventLog("[send-message] failed inbox file " + name + ": unknown exception");
        }
    }
}

} // namespace startimpl
