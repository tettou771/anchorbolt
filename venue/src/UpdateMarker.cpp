#include "StartInternal.h"
#include "UpdateMarker.h"

using namespace std;

namespace startimpl {
namespace {
const char* phases[] = {"pulling", "building", "checking", "failed"};
mutex markerMutex;
fs::path markerFile;
string markerBinary;
optional<UpdateMarker> currentMarker;

string safeCommit(const string& value) {
    string out;
    for (unsigned char c : value) {
        if (c >= 0x20 && c != 0x7f) out += (char)c;
        if (out.size() == 63) break;
    }
    return out;
}
void removeMarker() {
    if (markerFile.empty()) return;
    error_code ec;
    fs::remove(markerFile, ec);
    fileutil::syncPath(markerFile.parent_path(), true);
}
bool saveMarker(UpdateMarker marker) {
    marker.binary = markerBinary;
    currentMarker = std::move(marker);
    if (markerFile.empty()) return true;
    if (writeUpdateMarker(markerFile, *currentMarker)) return true;
    removeMarker();
    return false;
}
void writeWarning(const fs::path& file) {
    eventLog("[update] cannot write the marker " + file.string() +
             ": when this update is cut off, the next start does not repair it");
}
void recovered(const string& text) {
    eventLog("[update] " + text);
    queueSuperviseEvent("alert", text);
}
}

MarkerRead readUpdateMarker(const fs::path& file, const string& binary, UpdateMarker& out) {
    try {
        if (file.empty()) return MarkerRead::None;
        error_code ec;
        auto status = fs::symlink_status(file, ec);
        if (ec == errc::no_such_file_or_directory || (!ec && !fs::exists(status))) return MarkerRead::None;
        if (ec || !fs::is_regular_file(status)) return MarkerRead::Unreadable;
        ifstream in(file, ios::binary);
        if (!in) return MarkerRead::Unreadable;
        string data(65537, '\0');
        in.read(data.data(), data.size());
        data.resize(in.gcount());
        if (in.bad() || data.size() > 65536) return MarkerRead::Unreadable;
        Json j = jsafe::parse(data);
        if (!j.is_object() || !j.contains("format") || !j["format"].is_number_integer() || j["format"] != 1 ||
            !j.contains("binary") || !j["binary"].is_string() ||
            !j.contains("phase") || !j["phase"].is_string() ||
            !j.contains("backup") || !j["backup"].is_boolean()) return MarkerRead::Unreadable;
        UpdateMarker m;
        m.binary = j["binary"].get<string>();
        auto phase = find(begin(phases), end(phases), j["phase"].get<string>());
        if (phase == end(phases)) return MarkerRead::Unreadable;
        m.phase = (UpdatePhase)(phase - begin(phases));
        m.backup = j["backup"].get<bool>();
        if (j.contains("size") != j.contains("mtime")) return MarkerRead::Unreadable;
        if (j.contains("size")) {
            if (!j["size"].is_number_unsigned() || !j["mtime"].is_number_integer() ||
                (j["mtime"].is_number_unsigned() && j["mtime"].get<uint64_t>() > INT64_MAX)) return MarkerRead::Unreadable;
            m.before = pair<uint64_t, int64_t>{j["size"].get<uint64_t>(), j["mtime"].get<int64_t>()};
        }
        for (const char* key : {"from", "to"})
            if (j.contains(key) && !j[key].is_string()) return MarkerRead::Unreadable;
        m.from = safeCommit(j.value("from", string()));
        m.to = safeCommit(j.value("to", string()));
        if (m.binary != binary) return MarkerRead::Other;
        out = std::move(m);
        return MarkerRead::Ok;
    } catch (...) { return MarkerRead::Unreadable; }
}

bool writeUpdateMarker(const fs::path& file, const UpdateMarker& m) {
    try {
        if (file.empty()) return true;
        Json j = {{"format", 1}, {"binary", m.binary}, {"phase", phases[(int)m.phase]},
                  {"backup", m.backup}, {"from", m.from}, {"to", m.to}};
        if (m.before) { j["size"] = m.before->first; j["mtime"] = m.before->second; }
        error_code ec;
        fs::create_directories(file.parent_path(), ec);
        return !ec && fileutil::writeDurable(file, j.dump() + "\n");
    } catch (...) { return false; }
}

optional<pair<uint64_t, int64_t>> binaryStamp(const fs::path& binary) {
    error_code ec;
    // Not left to file_size: for a directory it can give a size without an error.
    if (!fs::is_regular_file(binary, ec)) return nullopt;
    auto size = fs::file_size(binary, ec);
    if (ec) return nullopt;
    auto time = fs::last_write_time(binary, ec);
    if (ec) return nullopt;
    return pair<uint64_t, int64_t>{size, time.time_since_epoch().count()};
}
FoundBinary foundBinary(const fs::path& binary, const optional<pair<uint64_t, int64_t>>& before) {
    error_code ec;
    if (!fs::is_regular_file(binary, ec)) return FoundBinary::Missing;
    return before && binaryStamp(binary) == before ? FoundBinary::Same : FoundBinary::Changed;
}
MarkerAction markerAction(UpdatePhase phase, FoundBinary binary, bool backup) {
    if (phase == UpdatePhase::Failed) return MarkerAction::None;
    if (phase == UpdatePhase::Checking) return MarkerAction::StartUnchecked;
    // Until the backup is committed, .prev belongs to the update before; no build has run.
    if ((phase == UpdatePhase::Pulling && binary != FoundBinary::Missing) || binary == FoundBinary::Same)
        return MarkerAction::Keep;
    return backup ? MarkerAction::PutBack : MarkerAction::NoBackup;
}
fs::path updateBackup(const UpdateMarker& marker, const string& binary) {
    error_code ec;
    // Until the backup is committed, the copy beside it is the binary that ran.
    fs::path copy = binary + ".prev.new", prev = binary + ".prev";
    if (marker.phase == UpdatePhase::Pulling && marker.before && fs::is_regular_file(copy, ec) &&
        fs::file_size(copy, ec) == marker.before->first && !ec) return copy;
    if (marker.backup && fs::is_regular_file(prev, ec)) return prev;
    return {};
}

void useUpdateMarker(const fs::path& file, const string& binary) {
    lock_guard<mutex> lock(markerMutex);
    markerFile = file;
    markerBinary = binary;
    currentMarker.reset();
    UpdateMarker m;
    if (readUpdateMarker(file, binary, m) == MarkerRead::Ok) currentMarker = std::move(m);
}
bool setUpdateMarker(UpdateMarker marker) {
    bool ok;
    fs::path file;
    {
        lock_guard<mutex> lock(markerMutex);
        ok = saveMarker(std::move(marker));
        if (!ok) file = markerFile;
    }
    if (!ok) writeWarning(file);
    return ok;
}
void clearUpdateMarker() {
    lock_guard<mutex> lock(markerMutex);
    removeMarker();
    currentMarker.reset();
}
void closeUpdateCheck() {
    lock_guard<mutex> lock(markerMutex);
    if (currentMarker && currentMarker->phase == UpdatePhase::Checking) {
        removeMarker();
        currentMarker.reset();
    }
}
void setUpdatePhase(UpdatePhase phase, bool backup) {
    bool ok;
    fs::path file;
    {
        lock_guard<mutex> lock(markerMutex);
        UpdateMarker m;
        m.phase = phase;
        m.backup = backup;
        if (currentMarker) { m.from = currentMarker->from; m.to = currentMarker->to; }
        ok = saveMarker(std::move(m));
        if (!ok) file = markerFile;
    }
    if (!ok) writeWarning(file);
}
void markUpdateFailed() {
    g_updateFailed = true;
    setUpdatePhase(UpdatePhase::Failed, false);
}

bool restoreUpdateBackup(const string& binary, string& reason) {
    optional<UpdateMarker> kept;
    {
        lock_guard<mutex> lock(markerMutex);
        kept = currentMarker;
    }
    setUpdatePhase(UpdatePhase::Building, true);
    bool restored = false;
    try { restored = restorePreviousBinary(binary, reason); }
    catch (const exception& e) { reason = e.what(); }
    catch (...) { reason = "unknown exception"; }
    if (restored) markUpdateFailed();
    else if (kept) setUpdateMarker(std::move(*kept));
    else clearUpdateMarker();
    return restored;
}

FirstLaunch recoverUpdate(const StartOptions& opt, const fs::path& stateFolder) {
    try {
        fs::path file = opt.noDisk ? fs::path{} : stateFolder / "update.json";
        useUpdateMarker(file, opt.runPath);
        if (opt.noDisk) return FirstLaunch::Normal;
        UpdateMarker m;
        auto read = readUpdateMarker(file, opt.runPath, m);
        fs::path from = read == MarkerRead::Ok ? updateBackup(m, opt.runPath) : fs::path{};
        auto action = MarkerAction::None;
        if (read == MarkerRead::Ok) action = markerAction(m.phase, foundBinary(opt.runPath, m.before), !from.empty());
        // The copy of an update that was cut off, unless it is what is put back.
        if (action != MarkerAction::PutBack || from.extension() != ".new") dropCurrentBinary(opt.runPath);
        if (read == MarkerRead::None) return FirstLaunch::Normal;
        if (read == MarkerRead::Other) {
            eventLog("[update] the record of the last update belongs to another binary; ignored");
            return FirstLaunch::Normal;
        }
        if (read == MarkerRead::Unreadable) {
            string name = "update.unreadable-" + localStamp("%Y%m%d-%H%M%S");
            fs::path aside = stateFolder / (name + ".json");
            error_code ec;
            for (unsigned n = 2;; ++n) {
                auto status = fs::symlink_status(aside, ec);
                if (ec == errc::no_such_file_or_directory) ec.clear();
                if (ec || !fs::exists(status)) break;
                aside = stateFolder / (name + "-" + to_string(n) + ".json");
            }
            if (!ec) fs::rename(file, aside, ec);
            if (ec) eventLog("[update] cannot move the unreadable record: " + ec.message());
            else fileutil::syncPath(stateFolder, true);
            // Nobody knows which commit the binary is from: the next Update builds.
            if (ec) g_updateFailed = true;
            else markUpdateFailed();
            recovered("the record of the last update could not be read; the binary was left as it is");
            return FirstLaunch::Normal;
        }
        switch (action) {
            case MarkerAction::None:
                g_updateFailed = true;
                break;
            case MarkerAction::Keep:
                markUpdateFailed();
                recovered("an update was interrupted; the previous binary is in place. The next Update builds it again");
                break;
            case MarkerAction::PutBack: {
                lock_guard<mutex> lock(g_updateBinaryMutex);
                string reason;
                if (restorePreviousBinary(opt.runPath, reason, from)) {
                    markUpdateFailed();
                    dropCurrentBinary(opt.runPath);
                    recovered("an update was interrupted; the previous binary was put back. The next Update builds it again");
                } else {
                    g_updateFailed = true;
                    eventLog("[update] cannot put the previous binary back: " + reason);
                    recovered("an update was interrupted and the previous binary could not be put back; the reason is in the log");
                }
                break;
            }
            case MarkerAction::NoBackup:
                markUpdateFailed();
                recovered("an update was interrupted and there is no previous binary; the app may not run until the next Update");
                break;
            case MarkerAction::StartUnchecked: {
                // The marker stays until this launch is judged.
                error_code ec;
                recovered("the first-run check of the last update did not finish; the new binary is started." +
                          string(fs::is_regular_file(opt.runPath + ".prev", ec) ? " Roll back is available" : ""));
                return from.empty() ? FirstLaunch::Unchecked : FirstLaunch::UncheckedBackup;
            }
        }
    } catch (const exception& e) { eventLog(string("[update] cannot recover the last update: ") + e.what()); }
    catch (...) { eventLog("[update] cannot recover the last update: unknown exception"); }
    return FirstLaunch::Normal;
}

} // namespace startimpl
