#include "RefusalRecord.h"
#include "StartInternal.h"
#include "FleetPush.h"

namespace startimpl {
namespace {

const char* keys[] = {"denyCall", "denyRestart", "denyUpdate", "denyReboot", "monitorOnly", "noScreenshots"};
const char* flags[] = {"--deny-call", "--deny-restart", "--deny-update", "--deny-reboot", "--monitor-only", "--no-screenshots"};
const char* groups[] = {"call", "restart", "update", "reboot", "monitorOnly", "images"};
mutex recordMutex;
fs::path recordFile;
RefusalRecord currentRecord;
bool rebootAccepted = false;

bool on(const RefusalSettings& s, const string& key) {
    auto i = s.find(key);
    return i != s.end() && (i->second.commandLine || i->second.config);
}
bool effective(const RefusalSettings& s, int i) {
    return on(s, keys[i]) || (i < 4 && on(s, "monitorOnly"));
}
bool sameApp(const fs::path& a, const fs::path& b) {
    error_code ec;
    auto x = fs::weakly_canonical(a, ec);
    if (ec) return false;
    auto y = fs::weakly_canonical(b, ec);
    return !ec && x == y;
}
vector<fs::path> stateFolders(const fs::path& base) {
    vector<fs::path> folders;
    error_code ec;
    fs::directory_iterator it(base, ec), end;
    while (!ec && it != end) {
        if (it->is_directory(ec)) folders.push_back(it->path());
        it.increment(ec);
    }
    sort(folders.begin(), folders.end());
    return folders;
}
int64_t lockPid(const fs::path& folder) {
    ifstream in(folder / "supervisor.lock");
    char buf[32] = {};
    in.getline(buf, sizeof(buf));
    if (in.fail()) return 0;
    try {
        size_t n = 0;
        auto pid = stoll(buf, &n);
        return n == strlen(buf) && pid > 0 && pid <= numeric_limits<int>::max() ? pid : 0;
    } catch (...) { return 0; }
}
vector<pair<fs::path, RecordRead>> previousRecords(const fs::path& own, const fs::path& app, const StartLive& live) {
    vector<pair<fs::path, RecordRead>> records;
    auto folders = stateFolders(own.parent_path());
    if (find(folders.begin(), folders.end(), own) == folders.end()) folders.push_back(own);
    for (const auto& folder : folders) {
        auto file = folder / "refusals.json";
        auto read = readRefusalRecord(file);
        if (!read.exists) continue;
        if (folder != own && (read.record.app.empty() || !sameApp(read.record.app, app) ||
                             live(folder / "supervisor.lock", lockPid(folder)))) continue;
        records.push_back({file, std::move(read)});
    }
    return records;
}
string source(const RefusalSettings& s, int i) {
    auto it = s.find(keys[i]);
    if (it == s.end()) return "";
    string text;
    if (it->second.commandLine) text = flags[i];
    if (it->second.config) {
        if (!text.empty()) text += "; ";
        text += string("config \"") + keys[i] + "\": true";
    }
    return text;
}
void join(string& out, const string& text, const string& sep = ", ") {
    if (!out.empty()) out += sep;
    out += text;
}
Json readConfig(const fs::path& file, string& error, bool& exists) {
    ifstream in(file);
    exists = bool(in);
    error_code ec;
    if (!in) {
        if (fs::exists(file, ec) || ec) error = "cannot open file";
        return Json::object();
    }
    try {
        Json j = jsafe::parseOrThrow(in, jsafe::kMaxNesting, true);
        error = refusalConfigError(j);
        return j;
    } catch (...) { error = "parse error"; return Json::object(); }
}
bool saveCurrent() {
    currentRecord.written = time(nullptr);
    return !recordFile.empty() && writeRefusalRecord(recordFile, currentRecord);
}
string othersReboot(const vector<LiveStart>& starts, const vector<AutostartEntry>& entries) {
    string text;
    for (const auto& s : starts) {
        const auto& r = s.read.record;
        string why;
        if (!s.read.usable() || r.pid != s.pid)
            why = "the start that runs in " + refusalText(s.folder.string()) +
                  " has no current record of its refusals (it is starting, or runs an older AnchorBolt); restart it to allow reboots";
        // Without a refusal there, an update cannot take one away.
        else if (r.updating && !r.settings.empty())
            why = "an update of " + refusalText(r.app) + " is running; wait for it to finish";
        else {
            auto missing = autostartMissingOptions(r.settings, r.app, entries);
            for (auto& m : missing) m.subject = refusalText(r.app);
            why = autostartRebootRefusal(missing);
        }
        if (!why.empty()) join(text, why, "; ");
    }
    return text;
}
string othersUpdating(const vector<LiveStart>& starts) {
    for (const auto& s : starts)
        if (s.read.usable() && s.read.record.pid == s.pid && s.read.record.rebooting)
            return "a reboot asked for " + refusalText(s.read.record.app) + " is in progress; try again after it";
    return "";
}

} // namespace

string refusalText(const string& text) {
    string out;
    for (size_t i = 0; i < text.size();) {
        unsigned char c = text[i];
        size_t n = c < 0x80 ? 1 : c >= 0xc2 && c <= 0xdf ? 2 : c <= 0xef && c >= 0xe0 ? 3 :
                   c >= 0xf0 && c <= 0xf4 ? 4 : 0;
        if (!n || i + n > text.size()) { ++i; continue; }
        uint32_t code = c & (n == 1 ? 0x7f : (1 << (7 - n)) - 1);
        bool valid = true;
        for (size_t j = 1; j < n; ++j) {
            unsigned char next = text[i + j];
            if ((next & 0xc0) != 0x80) { valid = false; break; }
            code = (code << 6) | (next & 0x3f);
        }
        if (!valid || (n == 3 && code < 0x800) || (n == 4 && code < 0x10000) ||
            (code >= 0xd800 && code <= 0xdfff) || code > 0x10ffff) { ++i; continue; }
        if (code >= 0x20 && !(code >= 0x7f && code <= 0x9f) && code != 0x2028 && code != 0x2029) {
            if (out.size() + n > 512) break;
            out.append(text, i, n);
        }
        i += n;
    }
    return out;
}

RefusalSettings refusalSettings(const StartOptions& opt) {
    RefusalSettings s;
    const bool values[] = {opt.denyCall, opt.denyRestart, opt.denyUpdate, opt.denyReboot, opt.monitorOnly, opt.noScreenshots};
    for (int i = 0; i < 6; ++i) {
        auto it = opt.refusalSources.find(keys[i]);
        if (it != opt.refusalSources.end() && (it->second.commandLine || it->second.config)) s[keys[i]] = it->second;
        else if (values[i] && !(i < 4 && opt.monitorOnly)) s[keys[i]] = {true, false};
    }
    return s;
}
Json refusalConfig(const RefusalSettings& s) {
    Json j = Json::object();
    for (const auto& key : keys) if (on(s, key)) j[key] = true;
    return j;
}

RecordRead readRefusalRecord(const fs::path& file) {
    RecordRead out;
    error_code ec;
    out.exists = fs::exists(file, ec);
    if (ec) { out.exists = true; out.error = "cannot inspect file"; return out; }
    if (!out.exists) return out;
    ifstream in(file, ios::binary);
    if (!in) { out.error = "cannot open file"; return out; }
    string data(65537, '\0');
    in.read(data.data(), data.size());
    data.resize(in.gcount());
    if (data.size() > 65536) { out.error = "larger than 64 KiB"; return out; }
    if (in.bad()) { out.error = "read failed"; return out; }
    Json j = jsafe::parse(data);
    if (j.is_discarded()) { out.error = "parse error"; return out; }
    auto bad = [&](const string& field) { out.error = "invalid " + field; return out; };
    if (!j.is_object()) return bad("object");
    if (j.contains("app") && j["app"].is_string()) out.record.app = j["app"].get<string>();
    if (!j.contains("format") || !j["format"].is_number_integer() || j["format"] != 1) return bad("format");
    for (const char* key : {"app", "config"})
        if (!j.contains(key) || !j[key].is_string()) return bad(key);
    for (const char* key : {"pid", "written"})
        if (!j.contains(key) || !j[key].is_number_integer() || j[key] < 0 || j[key] > INT64_MAX) return bad(key);
    if (j["pid"] == 0 || j["pid"] > numeric_limits<int>::max()) return bad("pid");
    if (!j.contains("settings") || !j["settings"].is_object()) return bad("settings");
    for (const char* key : {"updating", "rebooting"})
        if (j.contains(key) && !j[key].is_boolean()) return bad(key);
    auto& r = out.record;
    r.app = j["app"].get<string>();
    if (!fs::path(r.app).is_absolute()) return bad("app");
    r.config = j["config"].get<string>();
    r.pid = j["pid"].get<int64_t>();
    r.written = j["written"].get<int64_t>();
    for (const char* key : keys) {
        if (!j["settings"].contains(key)) continue;
        const auto& s = j["settings"][key];
        if (!s.is_object() || !s.contains("commandLine") || !s["commandLine"].is_boolean() ||
            !s.contains("config") || !s["config"].is_boolean()) return bad(string("settings.") + key);
        if (s["commandLine"] == true || s["config"] == true)
            r.settings[key] = {s["commandLine"].get<bool>(), s["config"].get<bool>()};
    }
    r.updating = j.value("updating", false);
    r.rebooting = j.value("rebooting", false);
    return out;
}

bool writeRefusalRecord(const fs::path& file, const RefusalRecord& r) {
    try {
        Json settings = Json::object();
        for (const auto& [key, s] : r.settings)
            if (s.commandLine || s.config) settings[key] = {{"commandLine", s.commandLine}, {"config", s.config}};
        Json j = {{"format", 1}, {"app", r.app}, {"pid", r.pid}, {"written", r.written},
                  {"settings", settings}, {"config", r.config}};
        if (r.updating) j["updating"] = true;
        if (r.rebooting) j["rebooting"] = true;
        return fileutil::writeAtomic(file, j.dump() + "\n");
    } catch (const exception&) { return false; }
}

bool supervisorLive(const fs::path& lock, int64_t pid) {
#ifdef __linux__
    if (pid <= 0 || pid > numeric_limits<int>::max() || (kill((pid_t)pid, 0) != 0 && errno != EPERM)) return false;
    error_code ec;
    auto path = fs::canonical(lock, ec);
    if (ec) return false;
    fs::directory_iterator it(fs::path("/proc") / to_string(pid) / "fd", ec), end;
    while (!ec && it != end) {
        error_code linkError;
        auto target = fs::canonical(it->path(), linkError);
        if (!linkError && target == path) return true;
        it.increment(ec);
    }
#else
    (void)lock; (void)pid;
#endif
    return false;
}
vector<LiveStart> liveStarts(const fs::path& base, const fs::path& own, const StartLive& live) {
    vector<LiveStart> out;
    for (const auto& folder : stateFolders(base)) {
        if (folder == own) continue;
        int64_t pid = lockPid(folder);
        if (pid && live(folder / "supervisor.lock", pid))
            out.push_back({folder, pid, readRefusalRecord(folder / "refusals.json")});
    }
    return out;
}

string lostRefusals(const RefusalSettings& before, const RefusalSettings& after, const fs::path& config) {
    string text, restore, monitor;
    for (int i : {0, 1, 2, 3, 5}) {
        if (!effective(before, i) || effective(after, i)) continue;
        if (i < 4 && on(before, "monitorOnly")) { join(monitor, groups[i]); continue; }
        join(text, string(i == 5 ? "images are sent again" : string(groups[i]) + " is not refused any more") +
                   " (was set by " + source(before, i) + ")");
        join(restore, string("\"") + keys[i] + "\": true");
    }
    if (!monitor.empty()) {
        join(text, "monitorOnly is off: " + monitor + " are not refused any more (was set by " + source(before, 4) + ")");
        join(restore, "\"monitorOnly\": true");
    }
    if (text.empty()) return "";
    return "this start refuses less than the last one: " + text + "; to keep it, write " + restore + " in " + refusalText(config.string());
}

void beginRefusalRecord(const StartOptions& opt, PushSender* push) {
    fs::path own = pairTokenFile(opt.runPath).parent_path();
    fs::path config = opt.configPath.empty() ? fs::absolute("anchorbolt.json") : fs::path(opt.configPath);
    for (const auto& e : autostartEntries())
        if (autostartEntryCoversApp(e.app, opt.runPath)) { config = e.workDir / "anchorbolt.json"; break; }
    RefusalSettings previous;
    vector<fs::path> remove;
    for (const auto& [file, read] : previousRecords(own, opt.runPath, supervisorLive)) {
        if (!read.usable()) {
            string text = "the record of the last start's refusals " + refusalText(file.string()) +
                          " cannot be read (" + read.error + "); it is replaced";
            logWarning("anchorbolt") << text;
            eventLog(text);
        } else {
            for (const auto& [key, s] : read.record.settings) {
                previous[key].commandLine |= s.commandLine;
                previous[key].config |= s.config;
            }
        }
        if (file.parent_path() != own) remove.push_back(file);
    }
    auto settings = refusalSettings(opt);
    string text = lostRefusals(previous, settings, config);
    if (!text.empty()) {
        logWarning("anchorbolt") << text;
        eventLog(text);
        if (push) push->alert("note", text);
    }
    lock_guard<mutex> lock(recordMutex);
    recordFile = own / "refusals.json";
#ifdef _WIN32
    int64_t pid = GetCurrentProcessId();
#else
    int64_t pid = getpid();
#endif
    currentRecord = {fs::absolute(opt.runPath).string(), opt.configPath, pid, time(nullptr), std::move(settings)};
    rebootAccepted = false;
    if (!saveCurrent()) {
        // The app still runs. The last record stays, so the next start compares
        // with it again; other starts find no current one and refuse a reboot.
        string failed = "cannot write the record of this start's refusals " + refusalText(recordFile.string());
        logWarning("anchorbolt") << failed;
        eventLog(failed);
        return;
    }
    for (const auto& file : remove) { error_code ec; fs::remove(file, ec); }
}

string otherStartRebootRefusal(const StartOptions& opt) {
    if (opt.runPath.empty()) return "";
    auto own = pairTokenFile(opt.runPath).parent_path();
    return othersReboot(liveStarts(own.parent_path(), own), autostartEntries());
}
string acceptedRebootRefusal() {
    lock_guard<mutex> lock(recordMutex);
    return rebootAccepted ? "a reboot was accepted and may still happen; restart anchorbolt start to allow updates" : "";
}
string beginRefusalUpdate(const StartOptions& opt) {
    {
        lock_guard<mutex> lock(recordMutex);
        if (rebootAccepted) return "a reboot was accepted and may still happen; restart anchorbolt start to allow updates";
        if (currentRecord.rebooting || g_rebootPending) return "a reboot is in progress; try again after it";
        currentRecord.updating = true;
        if (!saveCurrent()) eventLog("cannot note the update in the record of this start's refusals");
        if (currentRecord.settings.empty()) return "";   // nothing an update could take away
    }
    auto own = pairTokenFile(opt.runPath).parent_path();
    string why = othersUpdating(liveStarts(own.parent_path(), own));
    if (!why.empty()) endRefusalUpdate();
    return why;
}
void endRefusalUpdate() {
    lock_guard<mutex> lock(recordMutex);
    currentRecord.updating = false;
    if (!saveCurrent()) eventLog("cannot clear updating in the record of this start's refusals");
}
void setRefusalRebooting(bool on) {
    lock_guard<mutex> lock(recordMutex);
    currentRecord.rebooting = on || rebootAccepted;
    if (!saveCurrent()) eventLog("cannot note the reboot in the record of this start's refusals");
}
void acceptRefusalReboot() {
    lock_guard<mutex> lock(recordMutex);
    // Only for a start with refusals: an update could take their keys away.
    rebootAccepted = !currentRecord.settings.empty();
}

static void printRefusalPlanAt(ostream& out, const fs::path& app, const fs::path& config,
                               const fs::path& base, const StartLive& isLive) {
    string error;
    bool exists;
    Json j = readConfig(config, error, exists);
    string list;
    if (!error.empty()) list = "not valid (" + error + ")";
    else if (!exists) list = "the file does not exist yet";
    else {
        for (const char* key : keys) if (j.value(key, false)) join(list, key);
        if (list.empty()) list = "none";
    }
    out << "  refusal settings in it now: " << list << "\n";
    for (const auto& folder : stateFolders(base)) {
        auto read = readRefusalRecord(folder / "refusals.json");
        if (!read.usable() || !sameApp(read.record.app, app)) continue;
        auto missing = missingRefusalOptions(read.record.settings, j);
        if (missing.empty()) continue;
        string lacks, restore;
        for (const auto& m : missing) {
            int i = 0;
            while (i < 6 && m.key != keys[i]) ++i;
            if (i == 6) continue;
            join(lacks, string(groups[i]) + " (" + source(read.record.settings, i) + ")");
            join(restore, "\"" + m.key + "\": true");
        }
        bool live = read.record.pid == lockPid(folder) && isLive(folder / "supervisor.lock", read.record.pid);
        out << "  " << (live ? "the start running now refuses " : "the last start refused ") << lacks
            << ", which that file lacks: at login it would not be refused; write " << restore << " in " << refusalText(config.string()) << "\n";
    }
}
void printRefusalPlan(ostream& out, const fs::path& app, const fs::path& config) {
    printRefusalPlanAt(out, app, config, pairTokenFile(app).parent_path().parent_path(), supervisorLive);
}
void refusalRecordsForWhere(ostream& out, const fs::path& base) {
    out << "\nRefusal records (the running or last start of each app):\n";
    bool any = false;
    for (const auto& folder : stateFolders(base)) {
        auto r = readRefusalRecord(folder / "refusals.json");
        if (!r.exists) continue;
        any = true;
        out << "  " << refusalText(folder.string()) << "\n      app: "
            << (r.usable() ? refusalText(r.record.app) : "cannot read (" + r.error + ")") << "\n";
    }
    if (!any) out << "  (none)\n";
}


void refusalRecordSelftest(const function<void(const string&, bool)>& expect) {
    struct Temp {
        fs::path path;
        ~Temp() { error_code ec; fs::remove_all(path, ec); }
    } temp{fs::temp_directory_path() / ("anchorbolt-refusals-" + randomId())};
    try {
        fs::create_directories(temp.path);
        auto write = [](const fs::path& file, const string& text) { ofstream out(file); out << text; };
        fs::path base = temp.path / "state", folder = base / "other", own = base / "own";
        fs::create_directories(folder);
        fs::create_directories(own);
        fs::path app = temp.path / "app", config = temp.path / "anchorbolt.json", file = folder / "refusals.json";
        write(app, "fixture");
        RefusalSettings call{{"denyCall", {true, false}}}, images{{"noScreenshots", {false, true}}};
        RefusalSettings monitor{{"monitorOnly", {true, true}}}, singles;
        for (int i = 0; i < 4; ++i) singles[keys[i]] = {true, false};
        auto strong = call;
        strong.insert(images.begin(), images.end());
        expect("equal record settings", lostRefusals(call, call, config).empty());
        expect("stronger record settings", lostRefusals(call, strong, config).empty());
        expect("weaker record settings", lostRefusals(call, {}, config) ==
            "this start refuses less than the last one: call is not refused any more (was set by --deny-call); to keep it, write \"denyCall\": true in " + config.string());
        expect("monitor to single options", lostRefusals(monitor, singles, config).empty());
        expect("single options to monitor", lostRefusals(singles, monitor, config).empty());
        auto partial = lostRefusals(monitor, call, config);
        expect("partial monitor loss groups", partial.find("restart, update, reboot") != string::npos && partial.find("call,") == string::npos);
        expect("image loss", lostRefusals(strong, call, config).find("images are sent again") != string::npos);
        expect("UTF-8 printable text", refusalText("é\xc2\x85\xe2\x80\xa8日本") == "é日本");
        expect("UTF-8 byte boundary", refusalText(string(511, 'x') + "é") == string(511, 'x'));
        expect("printable record text", refusalText(string("a\n\r\t\033\177b") + string(600, 'x')) == "ab" + string(510, 'x'));
        RefusalRecord r{app.string(), config.string(), 123, 456, strong, true, true};
        expect("record write", writeRefusalRecord(file, r));
        auto read = readRefusalRecord(file);
        expect("record round trip", read.usable() && read.record.app == r.app && read.record.config == r.config &&
            read.record.pid == 123 && read.record.written == 456 && read.record.updating && read.record.rebooting &&
            refusalConfig(read.record.settings) == refusalConfig(strong) && read.record.settings.at("denyCall").commandLine &&
            read.record.settings.at("noScreenshots").config);
#ifndef _WIN32
        expect("record owner only", (fs::status(file).permissions() & fs::perms::mask) == (fs::perms::owner_read | fs::perms::owner_write));
#endif
        ifstream in(file);
        Json original = jsafe::parse(in);
        for (const string field : {"format", "app", "pid", "written", "settings", "config", "updating", "rebooting"}) {
            Json j = original;
            j[field] = Json::array();
            write(file, j.dump());
            expect("wrong record type " + field, !readRefusalRecord(file).usable());
        }
        for (const string field : {"commandLine", "config"}) {
            Json j = original;
            j["settings"]["denyCall"][field] = "true";
            write(file, j.dump());
            expect("wrong setting source " + field, !readRefusalRecord(file).usable());
        }
        Json j = original;
        j["settings"]["denyCall"] = true;
        write(file, j.dump());
        expect("wrong setting object", !readRefusalRecord(file).usable());
        j = original; j["future"] = Json::array(); j["settings"]["future"] = 7;
        write(file, j.dump());
        expect("unknown record fields ignored", readRefusalRecord(file).usable());
        write(file, string(65537, ' '));
        expect("large record", readRefusalRecord(file).error == "larger than 64 KiB");
        write(file, "{broken");
        expect("broken record", !readRefusalRecord(file).usable());
        error_code ec;
        fs::create_symlink(app, temp.path / "alias", ec);
        if (!ec) expect("same app through symlink", sameApp(app, temp.path / "alias"));
        write(folder / "supervisor.lock", "123\n");
        StartLive live = [](const fs::path&, int64_t pid) { return pid == 123; };
        StartLive dead = [](const fs::path&, int64_t) { return false; };
        r.settings = call; r.updating = false; r.rebooting = false;
        writeRefusalRecord(file, r);
        expect("not live ignored for reboot", liveStarts(base, own, dead).empty());
        expect("same-app dead record compared", previousRecords(own, app, dead).size() == 1);
        expect("same-app live record not consumed", previousRecords(own, app, live).empty());
        if (!ec) expect("symlink record compared", previousRecords(own, temp.path / "alias", dead).size() == 1);
        vector<AutostartEntry> entries{{app.string(), temp.path, temp.path / "entry.desktop", ""}};
        auto checkReboot = [&] { return othersReboot(liveStarts(base, own, live), entries); };
        write(config, "{}");
        auto why = checkReboot();
        expect("other live app missing key", why.find("a reboot would start " + app.string() + " without --deny-call") != string::npos &&
            why.find(config.string()) != string::npos);
        write(config, "{\"denyCall\":true}");
        expect("other live app key present", checkReboot().empty());
        expect("other app without entry", othersReboot(liveStarts(base, own, live), {}).empty());
        r.updating = true; writeRefusalRecord(file, r);
        expect("other updating", checkReboot() == "an update of " + app.string() + " is running; wait for it to finish");
        r.settings.clear(); writeRefusalRecord(file, r);
        expect("other updating without refusals", checkReboot().empty());
        r.settings = call; r.updating = false; r.rebooting = true; writeRefusalRecord(file, r);
        expect("other rebooting", othersUpdating(liveStarts(base, own, live)) ==
            "a reboot asked for " + app.string() + " is in progress; try again after it");
        expect("dead reboot ignored", othersUpdating(liveStarts(base, own, dead)).empty());
        r.pid = 124; writeRefusalRecord(file, r);
        expect("pid differs", checkReboot().find("has no current record") != string::npos);
        expect("stale reboot ignored", othersUpdating(liveStarts(base, own, live)).empty());
        fs::remove(file);
        expect("missing live record", checkReboot().find("has no current record") != string::npos);
        write(file, "{}");
        expect("unusable live record", checkReboot().find("has no current record") != string::npos);
        r.pid = 123; r.rebooting = false; writeRefusalRecord(file, r);
        auto plan = [&](const StartLive& testLive) {
            ostringstream out;
            printRefusalPlanAt(out, app, config, base, testLive);
            return out.str();
        };
        write(config, "{\"denyCall\":true,\"noScreenshots\":true}");
        expect("plan both keys", plan(live).find("refusal settings in it now: denyCall, noScreenshots") != string::npos);
        expect("plan covered settings", plan(live).find("which that file lacks") == string::npos);
        write(config, "{\"noScreenshots\":true}");
        expect("plan config keys", plan(live).find("refusal settings in it now: noScreenshots") != string::npos);
        expect("plan running missing key", plan(live).find("the start running now refuses call (--deny-call), which that file lacks") != string::npos);
        expect("plan last start", plan(dead).find("the last start refused call (--deny-call)") != string::npos);
        write(config, "{}");
        expect("plan no settings", plan(dead).find("refusal settings in it now: none") != string::npos);
        write(config, "{\"denyCall\":7}");
        expect("plan invalid", plan(dead).find("not valid (") != string::npos);
        fs::remove(config);
        expect("plan no config", plan(dead).find("the file does not exist yet") != string::npos);
        {
            struct Restore {
                fs::path file = recordFile;
                RefusalRecord record = currentRecord;
                bool accepted = rebootAccepted;
                ~Restore() { recordFile = file; currentRecord = record; rebootAccepted = accepted; }
            } restore;
            recordFile = file; currentRecord = r; rebootAccepted = false;
            setRefusalRebooting(true);
            expect("reboot flag written", readRefusalRecord(file).record.rebooting);
            setRefusalRebooting(false);
            expect("failed reboot flag cleared", !readRefusalRecord(file).record.rebooting);
            setRefusalRebooting(true);
            acceptRefusalReboot();
            setRefusalRebooting(false);
            expect("accepted reboot survives later failure", readRefusalRecord(file).record.rebooting);
            StartOptions opt;
            expect("accepted reboot refuses updates", beginRefusalUpdate(opt) ==
                "a reboot was accepted and may still happen; restart anchorbolt start to allow updates");
            rebootAccepted = false;
            currentRecord.rebooting = false;
            currentRecord.settings.clear();
            setRefusalRebooting(true);
            acceptRefusalReboot();
            setRefusalRebooting(false);
            expect("accepted reboot without refusals ends", acceptedRebootRefusal().empty() &&
                !readRefusalRecord(file).record.rebooting && beginRefusalUpdate(opt).empty());
            expect("update flag written", readRefusalRecord(file).record.updating);
            endRefusalUpdate();
            expect("update end clears flag", !readRefusalRecord(file).record.updating);
        }
#ifdef __linux__
        fs::path dir = temp.path / "app % $ space ' quote\" slash\\dir";
        fs::create_directory(dir);
        fs::path binary = dir / "app";
        write(binary, "fixture");
        for (bool unit : {false, true}) {
            fs::path entry = temp.path / (unit ? "entry.service" : "entry.desktop");
            string content = autostartContent(binary, "/moved folder/anchorbolt", unit);
            string key = unit ? "ExecStart=" : "Exec=", pathKey = unit ? "WorkingDirectory=" : "Path=";
            write(entry, content);
            expect("entry as written", readAutostartEntry(entry, unit).changed.empty());
            for (const string option : {" --extra", " --config x.json"}) {
                string changed = content;
                changed.insert(changed.find('\n', changed.find(key)), option);
                write(entry, changed);
                expect("entry extra option", readAutostartEntry(entry, unit).changed == "the command line differs");
            }
            string changed = content;
            changed.insert(changed.find(key) + key.size(), "wrapper ");
            write(entry, changed);
            expect("entry wrapper", readAutostartEntry(entry, unit).changed == "the command line differs");
            write(entry, content + key + "/fixture/anchorbolt start -p x\n");
            expect("two exec lines", readAutostartEntry(entry, unit).changed == "the command line differs");
            changed = content;
            size_t at = changed.find(pathKey), end = changed.find('\n', at);
            changed.replace(at, end - at, pathKey + "/another/folder");
            write(entry, changed);
            expect("entry other folder", readAutostartEntry(entry, unit).changed == "the working directory differs");
            write(entry, content + pathKey + dir.string() + "\n");
            expect("two directory lines", readAutostartEntry(entry, unit).changed == "the working directory differs");
            write(entry, content);
            if (unit) {
                fs::create_directory(entry.string() + ".d");
                write(fs::path(entry.string() + ".d") / "extra.conf", "[Service]\n");
                expect("entry drop-in", readAutostartEntry(entry, unit).changed == "it has drop-in files");
            }
        }
        auto entry = readAutostartEntry(temp.path / "entry.service", true);
        auto missing = autostartMissingOptions(call, binary.string(), {entry});
        expect("changed entry refuses", autostartRebootRefusal(missing).find("was changed by hand") != string::npos);
        expect("changed entry without refusals", autostartMissingOptions({}, binary.string(), {entry}).empty());
#endif
    } catch (const exception& e) { expect(string("refusal record fixture: ") + e.what(), false); }
}

} // namespace startimpl
