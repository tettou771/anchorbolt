#include "ConfigKeys.h"
#include "RefusalRecord.h"
#include "StartInternal.h"
#include "FleetPush.h"

namespace startimpl {
namespace {

const char* keys[] = {"denyCall", "denyRestart", "denyUpdate", "denyReboot", "monitorOnly", "noScreenshots"};
const char* flags[] = {"--deny-call", "--deny-restart", "--deny-update", "--deny-reboot", "--monitor-only", "--no-screenshots"};
const char* groups[] = {"call", "restart", "update", "reboot", "monitorOnly", "images"};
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
struct PreviousRecord { fs::path file; RecordRead read; };
vector<PreviousRecord> previousRecords(const fs::path& base, const fs::path& app, const fs::path& own = {}) {
    vector<PreviousRecord> records;
    auto folders = stateFolders(base);
    if (!own.empty() && find(folders.begin(), folders.end(), own) == folders.end()) folders.push_back(own);
    for (const auto& folder : folders) {
        auto file = folder / "refusals.json";
        auto read = readRefusalRecord(file);
        if (!read.exists) continue;
        if (folder != own && (read.record.app.empty() || !sameApp(read.record.app, app))) continue;
        records.push_back({file, std::move(read)});
    }
    return records;
}
const RefusalRecord* newestRecord(const vector<PreviousRecord>& records) {
    const RefusalRecord* newest = nullptr;
    for (const auto& entry : records)
        if (entry.read.usable() && (!newest || entry.read.record.written > newest->written))
            newest = &entry.read.record;
    return newest;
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
    error_code ec;
    auto status = fs::symlink_status(file, ec);   // a link that leads nowhere is there, too
    exists = fs::exists(status);
    if (!fs::status_known(status) || (exists && !fs::is_regular_file(file, ec))) {
        error = "cannot open file";
        return Json::object();
    }
    if (!exists) return Json();
    try {
        string text;
        error = readConfigFile(file, text);
        if (!error.empty()) return Json();
        auto result = parseConfig(text);
        error = result.reason();
        return std::move(result.json);
    } catch (...) { error = "parse error"; return Json(); }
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
    if (!fs::is_regular_file(file, ec)) { out.error = "cannot open file"; return out; }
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
    if (!j.contains("written") || !j["written"].is_number_integer() || j["written"] < 0 || j["written"] > INT64_MAX)
        return bad("written");
    if (!j.contains("settings") || !j["settings"].is_object()) return bad("settings");
    auto& r = out.record;
    r.app = j["app"].get<string>();
    if (!fs::path(r.app).is_absolute()) return bad("app");
    r.config = j["config"].get<string>();
    r.written = j["written"].get<int64_t>();
    for (auto it = j["settings"].begin(); it != j["settings"].end(); ++it)
        if (find(begin(keys), end(keys), it.key()) == end(keys)) return bad("settings." + it.key());
    for (const char* key : keys) {
        if (!j["settings"].contains(key)) continue;
        const auto& s = j["settings"][key];
        if (!s.is_object() || !s.contains("commandLine") || !s["commandLine"].is_boolean() ||
            !s.contains("config") || !s["config"].is_boolean()) return bad(string("settings.") + key);
        if (s["commandLine"] == true || s["config"] == true)
            r.settings[key] = {s["commandLine"].get<bool>(), s["config"].get<bool>()};
    }
    return out;
}

bool writeRefusalRecord(const fs::path& file, const RefusalRecord& r) {
    try {
        Json settings = Json::object();
        for (const auto& [key, s] : r.settings)
            if (s.commandLine || s.config) settings[key] = {{"commandLine", s.commandLine}, {"config", s.config}};
        Json j = {{"format", 1}, {"app", r.app}, {"written", r.written},
                  {"settings", settings}, {"config", r.config}};
        return fileutil::writeDurable(file, j.dump() + "\n");
    } catch (const exception&) { return false; }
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

// The file to write a refusal in so that the next start has it: an autostart entry's, if
// there is one for this app, else this start's.
fs::path refusalConfigFile(const StartOptions& opt, const vector<AutostartEntry>& entries) {
    for (const auto& e : entries)
        if (autostartEntryCoversApp(e.app, opt.runPath)) return findConfig(e.app).file;
    return opt.configPath.empty() ? opt.configExpected : opt.configPath;
}

void beginRefusalRecord(const StartOptions& opt, PushSender* push) {
    fs::path own = pairTokenFile(opt.runPath).parent_path();
    fs::path config = refusalConfigFile(opt, autostartEntries());
    auto records = previousRecords(own.parent_path(), opt.runPath, own);
    for (const auto& [file, read] : records) {
        if (!read.usable()) {
            string text = "the record of the last start's refusals " + refusalText(file.string()) +
                          " cannot be read (" + read.error + ")";
            logNotice("anchorbolt") << text;
            eventLog(text);
        }
    }
    const auto* previous = newestRecord(records);
    auto settings = refusalSettings(opt);
    string text = lostRefusals(previous ? previous->settings : RefusalSettings{}, settings, config);
    if (!text.empty()) {
        logNotice("anchorbolt") << text;
        eventLog(text);
        if (push) push->alert("note", text);
    }
    fs::path file = own / "refusals.json";
    RefusalRecord record{fs::absolute(opt.runPath).string(), opt.configPath, time(nullptr), std::move(settings)};
    if (!writeRefusalRecord(file, record)) {
        string failed = "cannot write the record of this start's refusals " + refusalText(file.string());
        logNotice("anchorbolt") << failed;
        eventLog(failed);
    }
}

static void printRefusalPlanAt(ostream& out, const fs::path& app, const fs::path& config,
                               const fs::path& base) {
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
    auto records = previousRecords(base, app);
    const auto* previous = newestRecord(records);
    if (!previous) return;
    auto missing = missingRefusalOptions(previous->settings, j);
    if (missing.empty()) return;
    string lacks, restore;
    for (const auto& m : missing) {
        int i = 0;
        while (i < 6 && m.key != keys[i]) ++i;
        if (i == 6) continue;
        join(lacks, string(groups[i]) + " (" + source(previous->settings, i) + ")");
        join(restore, "\"" + m.key + "\": true");
    }
    out << "  the last start of this app refused " << lacks
        << ", which that file does not have: started from this entry it would not be refused; to keep it, write "
        << restore << " in " << refusalText(config.string()) << "\n";
}
void printRefusalPlan(ostream& out, const fs::path& app, const fs::path& config) {
    printRefusalPlanAt(out, app, config, pairTokenFile(app).parent_path().parent_path());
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


int refusalRecordSelftest(const function<void(const string&, bool)>& report) {
    int checks = 0, skipped = 0;
    auto expect = [&](const string& what, bool ok) { ++checks; report(what, ok); };
    auto skip = [&](int count, const string& what, const string& reason) {
        skipped += count;
        cout << "SKIP " << count << " " << what << " (" << reason << ")" << endl;
    };
    struct Temp {
        fs::path path;
        ~Temp() { error_code ec; fs::remove_all(path, ec); }
    } temp{fs::temp_directory_path() / ("anchorbolt-refusals-" + randomId())};
    try {
        fs::create_directories(temp.path);
        auto write = [](const fs::path& file, const string& text) { ofstream out(file, ios::binary); out.write(text.data(), text.size()); };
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
        RefusalRecord r{app.string(), config.string(), 456, strong};
        expect("durable record write", writeRefusalRecord(file, r));
        auto read = readRefusalRecord(file);
        expect("record round trip", read.usable() && read.record.app == r.app && read.record.config == r.config &&
            read.record.written == 456 &&
            refusalConfig(read.record.settings) == refusalConfig(strong) && read.record.settings.at("denyCall").commandLine &&
            read.record.settings.at("noScreenshots").config);
        constexpr int permissionChecks = 1;
#ifndef _WIN32
        int permissionBefore = checks;
        expect("record owner only", (fs::status(file).permissions() & fs::perms::mask) == (fs::perms::owner_read | fs::perms::owner_write));
        if (checks - permissionBefore != permissionChecks) expect("record permission check count", false);
#else
        skip(permissionChecks, "record permissions", "POSIX only");
#endif
        ifstream in(file);
        Json original = jsafe::parse(in);
        in.close();
        expect("record fields", original.size() == 5 && original.contains("format") && original.contains("app") &&
            original.contains("written") && original.contains("settings") && original.contains("config"));
        for (const string field : {"format", "app", "written", "settings", "config"}) {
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
        j = original; j["future"] = Json::array();
        write(file, j.dump());
        expect("unknown record fields ignored", readRefusalRecord(file).usable());
        j["settings"]["future"] = {{"commandLine", true}, {"config", false}};
        write(file, j.dump());
        expect("unknown setting unusable", !readRefusalRecord(file).usable());
        write(file, string(65537, ' '));
        expect("large record", readRefusalRecord(file).error == "larger than 64 KiB");
        write(file, "{broken");
        expect("broken record", !readRefusalRecord(file).usable());
        error_code ec;
        fs::create_symlink(temp.path / "nowhere", temp.path / "hanging.json", ec);
        if (!ec) {
            string error;
            bool exists;
            readConfig(temp.path / "hanging.json", error, exists);
            expect("plan config link that leads nowhere", exists && error == "cannot open file");
        } else skip(1, "config links", "no symlinks");
        fs::create_symlink(app, temp.path / "alias", ec);
        if (!ec) expect("same app through symlink", sameApp(app, temp.path / "alias"));
        else skip(2, "record symlinks", "no symlinks");
        r.settings = call;
        writeRefusalRecord(file, r);
        auto records = previousRecords(base, app, own);
        expect("same app record compared", records.size() == 1 && newestRecord(records)->written == 456);
        if (!ec) expect("symlink record compared", previousRecords(base, temp.path / "alias", own).size() == 1);
        auto newer = r;
        newer.written = 789;
        newer.settings.clear();
        writeRefusalRecord(own / "refusals.json", newer);
        records = previousRecords(base, app, own);
        expect("newest own record wins", records.size() == 2 && newestRecord(records)->settings.empty());
        r.written = 900;
        writeRefusalRecord(file, r);
        records = previousRecords(base, app, own);
        expect("newest other record wins", newestRecord(records)->written == 900 &&
            !lostRefusals(newestRecord(records)->settings, {}, config).empty());
        expect("records retained", fs::exists(file) && fs::exists(own / "refusals.json"));
        auto unrelated = r;
        unrelated.app = (temp.path / "different-app").string();
        unrelated.written = 1000;
        fs::create_directory(base / "different");
        writeRefusalRecord(base / "different/refusals.json", unrelated);
        records = previousRecords(base, app, own);
        expect("newer unrelated record ignored", records.size() == 2 && newestRecord(records)->written == 900);
        write(own / "refusals.json", "{broken");
        records = previousRecords(base, app, own);
        expect("unreadable own record retained for reporting", records.size() == 2 && newestRecord(records)->written == 900 &&
            any_of(records.begin(), records.end(), [](const auto& entry) { return !entry.read.usable(); }));
        vector<AutostartEntry> entries{{app.string(), temp.path / "entry.desktop", ""}};
        constexpr int fifoChecks = 5;
        for (bool fifo : {false, true}) {
#ifdef _WIN32
            if (fifo) { skip(fifoChecks, "record and config FIFOs", "POSIX only"); continue; }
#endif
            for (const auto& nonregular : {file, config}) {
                fs::remove(nonregular);
#ifndef _WIN32
                if (fifo) expect("create FIFO", ::mkfifo(nonregular.c_str(), 0600) == 0);
                else
#endif
                    fs::create_directory(nonregular);
            }
            expect("nonregular record unreadable", !readRefusalRecord(file).usable());
            string error;
            bool exists;
            readConfig(config, error, exists);
            expect("nonregular plan config unreadable", !error.empty());
            auto missing = autostartMissingOptions(call, app.string(), entries);
            expect("nonregular entry config unreadable", missing.size() == 1 && missing[0].invalidReason == "cannot open file");
            for (const auto& nonregular : {file, config}) fs::remove(nonregular);
        }
        writeRefusalRecord(file, r);
        {
            fs::path dir = temp.path / "started";
            fs::create_directories(dir / "bin");
            write(dir / "bin/started", "fixture");
            write(dir / "anchorbolt.json", "{}");
            StartOptions opt;
            opt.runPath = (dir / "bin/started").string();
            expect("lost refusals name the -p folder's config", loadStartConfig({"-p", dir.string()}, opt) &&
                refusalConfigFile(opt, {}) == dir / "anchorbolt.json");
            expect("lost refusals name the config an entry reads", refusalConfigFile(StartOptions{opt},
                {{opt.runPath, dir / "entry.desktop", ""}}) == dir / "anchorbolt.json");
            fs::remove(dir / "anchorbolt.json");
            StartOptions none;
            none.runPath = opt.runPath;
            expect("lost refusals name the -p folder without a config", loadStartConfig({"-p", dir.string()}, none) &&
                none.configPath.empty() && refusalConfigFile(none, {}) == dir / "anchorbolt.json");
            StartOptions binary;
            binary.runPath = opt.runPath;
            expect("lost refusals name the project folder for a binary in bin", loadStartConfig({"-p", opt.runPath}, binary) &&
                refusalConfigFile(binary, {}) == dir / "anchorbolt.json" &&
                refusalConfigFile(binary, {{opt.runPath, dir / "entry.desktop", ""}}) == dir / "anchorbolt.json");
        }
        expect("failed record write", !writeRefusalRecord(base / "absent/refusals.json", r));
        auto plan = [&] {
            ostringstream out;
            printRefusalPlanAt(out, app, config, base);
            return out.str();
        };
        write(config, "{\"denyCall\":true,\"noScreenshots\":true}");
        expect("plan both keys", plan().find("refusal settings in it now: denyCall, noScreenshots") != string::npos);
        expect("plan covered settings", plan().find("which that file does not have") == string::npos);
        write(config, "{\"noScreenshots\":true}");
        expect("plan config keys", plan().find("refusal settings in it now: noScreenshots") != string::npos);
        expect("plan last start", plan().find("the last start of this app refused call (--deny-call), which that file does not have: "
            "started from this entry it would not be refused; to keep it, write \"denyCall\": true in " + config.string()) != string::npos);
        newer.written = 1001;
        writeRefusalRecord(own / "refusals.json", newer);
        expect("plan newest record wins", plan().find("the last start") == string::npos);
        write(config, "{}");
        expect("plan no settings", plan().find("refusal settings in it now: none") != string::npos);
        write(config, "{\"denyCall\":7}");
        expect("plan invalid", plan().find("not valid (") != string::npos);
        fs::remove(config);
        expect("plan no config", plan().find("the file does not exist yet") != string::npos);
        struct Shown { string key, value; bool unit; string shown; };
        const vector<Shown> shown = {
            {"ExecStart", R"("/a b/anchorbolt" start -p "/x y" --token tc-secret --port 4000)", true,
             R"("/a b/anchorbolt" start -p "/x y" --token *** --port 4000)"},
            {"ExecStart", R"(/a start --pair "12 secret" -p /x)", true, "/a start --pair *** -p /x"},
            {"ExecStart", "/a start --token=secret --pair='se cret'", true, "/a start --token=*** --pair='***'"},
            {"ExecStart", "/a start --token-file /x/file --token", true, "/a start --token-file /x/file --token"},
            {"ExecStart", R"(/bin/sh -c "ANCHORBOLT_TOKEN=secret /a start --token secret -p /x")", true,
             R"(/bin/sh -c "ANCHORBOLT_TOKEN=***")"},
            {"ExecStart", R"(/a start "-p" "/q\\"uote" --token secret)", true, "*** (a quote is not closed)"},
            {"ExecStart", R"(/a start -p "/q\\"uo te" --token secret)", false, R"(/a start -p "/q\\"uo te" --token ***)"},
            {"Exec", "env ANCHORBOLT_TOKEN=secret /a start --pair secret", false, "env ANCHORBOLT_TOKEN=*** /a start --pair ***"},
            {"Environment", R"("PATH=/usr/bin:/bin" "NAME=se cret" A=secret left)", true,
             R"("PATH=/usr/bin:/bin" "NAME=***" A=*** ***)"},
            {"Environment ", "PATHS=secret 'B=se cret' EMPTY=", true, "PATHS=*** 'B=***' EMPTY="},
            {"Environment", "A=plain", false, "A=plain"},
        };
        for (const auto& s : shown) {
            const string got = autostartShown(s.key, s.value, s.unit);
            expect("shown value of " + s.key + "= " + s.value, got == s.shown);
        }
        constexpr int entryChecks = 29;
#ifdef __linux__
        int entryBefore = checks + skipped;
        fs::path dir = temp.path / "app % $ space ' quote\" slash\\dir";
        fs::create_directory(dir);
        fs::path binary = dir / "app";
        write(binary, "fixture");
        for (bool unit : {false, true}) {
            fs::path entry = temp.path / (unit ? "entry.service" : "entry.desktop");
            string content = autostartContent(binary, "/moved folder/anchorbolt", unit);
            string key = unit ? "ExecStart=" : "Exec=", pathKey = unit ? "WorkingDirectory=" : "Path=";
            write(entry, content);
            auto parsed = readAutostartEntry(entry, unit);
            expect("entry command and working directory match", parsed.changed.empty());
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
            expect("two exec lines", readAutostartEntry(entry, unit).changed ==
                (unit ? "it runs other commands too" : "the command line differs"));
            changed = content;
            size_t at = changed.find(pathKey), end = changed.find('\n', at);
            changed.replace(at, end - at, pathKey + "/another/folder");
            write(entry, changed);
            expect("entry other folder", readAutostartEntry(entry, unit).changed == "the working directory differs");
            write(entry, content + pathKey + dir.string() + "\n");
            expect("two directory lines", readAutostartEntry(entry, unit).changed == "the working directory differs");
            write(entry, content);
            if (unit) {
                for (const string command : {"ExecStartPre", "ExecStartPost", "ExecStop", "ExecStopPost", "ExecReload", "ExecCondition", "ExecUnknown"}) {
                    write(entry, content + "  " + command + "=/bin/true\n");
                    expect("other unit command " + command, readAutostartEntry(entry, unit).changed == "it runs other commands too");
                }
                write(entry, content);
                fs::create_directory(entry.string() + ".d");
                write(fs::path(entry.string() + ".d") / "extra.conf", "[Service]\n");
                expect("entry drop-in", readAutostartEntry(entry, unit).changed == "it has drop-in files");
            }
        }
        auto entry = readAutostartEntry(temp.path / "entry.service", true);
        auto missing = autostartMissingOptions(call, binary.string(), {entry});
        expect("changed entry reported", missing.size() == 1 && missing[0].changed == "it has drop-in files");
        expect("changed entry without refusals", autostartMissingOptions({}, binary.string(), {entry}).empty());
        string trigger = autostartTriggerContent(binary);
        size_t unitAt = trigger.find("restart ") + 8;
        string triggerBase = trigger.substr(unitAt, trigger.find(".service", unitAt) - unitAt);
        fs::path triggerFile = temp.path / (triggerBase + ".desktop");
        write(triggerFile, trigger);
        auto parsedTrigger = readAutostartEntry(triggerFile, false);
        expect("exact trigger unchanged", parsedTrigger.trigger && parsedTrigger.changed.empty());
        string changedTrigger = trigger;
        changedTrigger.insert(unitAt, "other-");
        write(triggerFile, changedTrigger);
        expect("trigger other unit", readAutostartEntry(triggerFile, false).changed == "the command line differs");
        changedTrigger = trigger;
        changedTrigger.insert(changedTrigger.find('\n', changedTrigger.find("Exec=")), " extra");
        write(triggerFile, changedTrigger);
        expect("trigger extra words", readAutostartEntry(triggerFile, false).changed == "the command line differs");
        string unitContent = autostartContent(binary, "/fixture/anchorbolt", true);
        expect("unit has no install section", unitContent.find("[Install]") == string::npos && unitContent.find("WantedBy=") == string::npos);
        expect("trigger has no directory or skip", trigger.find("Path=") == string::npos && trigger.find("X-systemd-skip") == string::npos);
        if (checks + skipped - entryBefore != entryChecks) expect("written entry check count", false);
#else
        skip(entryChecks, "entries written by setup-autostart", "Linux only");
#endif
    } catch (const exception& e) { expect(string("refusal record fixture: ") + e.what(), false); }
    return skipped;
}

} // namespace startimpl
