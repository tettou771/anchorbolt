#include "StartInternal.h"

using namespace std;

namespace startimpl {

int updateMarkerSelftest(const fs::path& root, const function<void(const string&, bool)>& expect) {
    int skipped = 0;
    struct Reset {
        bool failed = g_updateFailed;
        vector<SuperviseEvent> events = takeSuperviseEvents();
        function<uint32_t()> tempName = fileutil::detail::tempNameForTest;
        ~Reset() {
            useUpdateMarker({}, "");
            g_updateFailed = failed;
            fileutil::detail::tempNameForTest = std::move(tempName);
            takeSuperviseEvents();
            for (const auto& event : events) queueSuperviseEvent(event.kind, event.text);
        }
    } reset;
    fs::path dir = root / "markers", binary = dir / "app", prev = dir / "app.prev";
    fs::path file = dir / "state" / "update.json";
    auto write = [](const fs::path& path, const string& data) {
        ofstream out(path, ios::binary);
        out << data;
        out.close();
        if (!out) throw runtime_error("cannot write marker fixture");
    };
    auto read = [](const fs::path& path) {
        ifstream in(path, ios::binary);
        return string(istreambuf_iterator<char>(in), istreambuf_iterator<char>());
    };
    auto fresh = [&]() {
        useUpdateMarker({}, "");
        fs::remove_all(dir);
        fs::create_directories(file.parent_path());
        write(binary, "original");
        g_updateFailed = false;
        takeSuperviseEvents();
    };
    const string keepText = "an update was interrupted; the previous binary is in place. The next Update builds it again";
    const string restoredText = "an update was interrupted; the previous binary was put back. The next Update builds it again";
    const string noBackupText = "an update was interrupted and there is no previous binary; the app may not run until the next Update";
    const string uncheckedText = "the first-run check of the last update did not finish; the new binary is started.";
    const string unreadableText = "the record of the last update could not be read; the binary was left as it is";
    auto eventIs = [&](const string& text) {
        auto events = takeSuperviseEvents();
        return text.empty() ? events.empty() : events.size() == 1 && events[0].kind == "alert" && events[0].text == text;
    };
    try {
        fresh();
        UpdateMarker m{binary.string(), UpdatePhase::Building, true, pair<uint64_t, int64_t>{123, -456}, "abc", "def"}, out;
        for (auto phase : {UpdatePhase::Pulling, UpdatePhase::Building, UpdatePhase::Checking, UpdatePhase::Failed}) {
            m.phase = phase;
            expect("marker write phase " + to_string((int)phase), writeUpdateMarker(file, m));
            expect("marker round trip phase " + to_string((int)phase),
                readUpdateMarker(file, m.binary, out) == MarkerRead::Ok && out.binary == m.binary &&
                out.phase == phase && out.backup && out.before == m.before && out.from == "abc" && out.to == "def");
        }
#ifndef _WIN32
        expect("marker owner only", (fs::status(file).permissions() & fs::perms::mask) ==
            (fs::perms::owner_read | fs::perms::owner_write));
#else
        ++skipped;
        cout << "SKIP 1 marker owner only (POSIX permissions)" << endl;
#endif
        Json valid = jsafe::parse(read(file));
        for (const char* key : {"format", "binary", "phase", "backup", "size", "mtime", "from", "to"}) {
            Json j = valid;
            j.erase(key);
            write(file, j.dump());
            bool optional = string(key) == "from" || string(key) == "to";
            expect(string("marker missing ") + key, readUpdateMarker(file, m.binary, out) ==
                (optional ? MarkerRead::Ok : MarkerRead::Unreadable));
            for (const auto& bad : vector<Json>{nullptr, Json::array(), Json::object(), true, 7, 1.5, "wrong"}) {
                j = valid;
                j[key] = bad;
                bool typeOK = string(key) == "backup" ? bad.is_boolean() :
                    string(key) == "binary" || string(key) == "from" || string(key) == "to" ? bad.is_string() :
                    string(key) == "size" || string(key) == "mtime" ? bad.is_number_integer() : false;
                if (typeOK) continue;
                write(file, j.dump());
                expect(string("marker wrong ") + key + " " + bad.dump(), readUpdateMarker(file, m.binary, out) == MarkerRead::Unreadable);
            }
        }
        for (auto [key, value] : vector<pair<string, Json>>{{"format", 2}, {"phase", "future"}, {"size", -1},
                {"mtime", UINT64_MAX}}) {
            auto j = valid;
            j[key] = value;
            write(file, j.dump());
            expect("marker invalid " + key, readUpdateMarker(file, m.binary, out) == MarkerRead::Unreadable);
        }
        auto j = valid;
        j.erase("size"); j.erase("mtime"); j.erase("from"); j.erase("to");
        j["future"] = Json::array({1, "ignored"});
        write(file, j.dump());
        expect("marker optional fields and extra key", readUpdateMarker(file, m.binary, out) == MarkerRead::Ok &&
            !out.before && out.from.empty() && out.to.empty());
        j = valid;
        j["size"] = UINT64_MAX;
        j["mtime"] = INT64_MIN;
        write(file, j.dump());
        expect("marker integer bounds", readUpdateMarker(file, m.binary, out) == MarkerRead::Ok &&
            out.before->first == UINT64_MAX && out.before->second == INT64_MIN);
        expect("marker another binary", readUpdateMarker(file, "another", out) == MarkerRead::Other);
        for (const auto& data : vector<string>{"{", "null", "[]", string(65537, ' ')}) {
            write(file, data);
            expect("marker malformed or too large", readUpdateMarker(file, m.binary, out) == MarkerRead::Unreadable);
        }
        fs::remove(file);
        expect("marker absent", readUpdateMarker(file, m.binary, out) == MarkerRead::None);
        fs::create_directory(file);
        expect("marker directory", readUpdateMarker(file, m.binary, out) == MarkerRead::Unreadable);
        fs::remove(file);
        m.from = string("\001a\n\r\t\177") + string(200, 'b');
        m.to = string("\033\177") + string(200, 'c');
        expect("marker untrusted text write", writeUpdateMarker(file, m));
        expect("marker untrusted text read", readUpdateMarker(file, m.binary, out) == MarkerRead::Ok &&
            out.from == "a" + string(62, 'b') && out.to == string(63, 'c'));

        auto before = binaryStamp(binary);
        expect("binary known stamp", before.has_value());
        expect("binary same", foundBinary(binary, before) == FoundBinary::Same);
        expect("binary unknown stamp", foundBinary(binary, nullopt) == FoundBinary::Changed);
        write(binary, "different size");
        expect("binary changed size", foundBinary(binary, before) == FoundBinary::Changed);
        write(binary, "original");
        auto time = fs::last_write_time(binary);
        before = binaryStamp(binary);
        fs::last_write_time(binary, time + chrono::seconds(10));
        expect("binary changed time", foundBinary(binary, before) == FoundBinary::Changed);
        fs::remove(binary);
        expect("binary missing", !binaryStamp(binary) && foundBinary(binary, before) == FoundBinary::Missing);
        fs::create_directory(binary);
        expect("binary directory", !binaryStamp(binary) && foundBinary(binary, before) == FoundBinary::Missing);

        for (auto phase : {UpdatePhase::Pulling, UpdatePhase::Building, UpdatePhase::Checking, UpdatePhase::Failed})
            for (auto found : {FoundBinary::Missing, FoundBinary::Same, FoundBinary::Changed})
                for (bool backup : {false, true}) {
                    MarkerAction action;
                    if (phase == UpdatePhase::Failed) action = MarkerAction::None;
                    else if (phase == UpdatePhase::Checking) action = MarkerAction::StartUnchecked;
                    else if (found == FoundBinary::Same || (phase == UpdatePhase::Pulling && found == FoundBinary::Changed)) action = MarkerAction::Keep;
                    else action = backup ? MarkerAction::PutBack : MarkerAction::NoBackup;
                    string name = to_string((int)phase) + "/" + to_string((int)found) + "/" + to_string(backup);
                    expect("marker action " + name, markerAction(phase, found, backup) == action);
                    fresh();
                    before = binaryStamp(binary);
                    if (found == FoundBinary::Missing) fs::remove(binary);
                    if (found == FoundBinary::Changed) write(binary, "new binary");
                    if (backup) write(prev, "previous");
                    string original = read(binary);
                    m = {binary.string(), phase, backup, before, "abc", "def"};
                    expect("recovery fixture " + name, writeUpdateMarker(file, m));
                    StartOptions opt;
                    opt.runPath = binary.string();
                    auto launch = recoverUpdate(opt, file.parent_path());
                    string text = action == MarkerAction::Keep ? keepText : action == MarkerAction::PutBack ? restoredText :
                        action == MarkerAction::NoBackup ? noBackupText : action == MarkerAction::StartUnchecked ?
                        uncheckedText + (backup ? " Roll back is available" : "") : "";
                    expect("recovery event " + name, eventIs(text));
                    expect("recovery flags " + name, launch == (action != MarkerAction::StartUnchecked ? FirstLaunch::Normal :
                        backup ? FirstLaunch::UncheckedBackup : FirstLaunch::Unchecked) &&
                        g_updateFailed == (action != MarkerAction::StartUnchecked));
                    expect("recovery binary " + name, read(binary) == (action == MarkerAction::PutBack ? "previous" : original) &&
                        fs::is_regular_file(binary) == (found != FoundBinary::Missing || action == MarkerAction::PutBack));
                    expect("recovery backup " + name, fs::exists(prev) == backup && (!backup || read(prev) == "previous"));
                    auto result = readUpdateMarker(file, m.binary, out);
                    expect("recovery marker " + name, result == MarkerRead::Ok && (action == MarkerAction::StartUnchecked ?
                        out.phase == UpdatePhase::Checking && out.backup == backup && out.before == before :
                        out.phase == UpdatePhase::Failed &&
                        (action == MarkerAction::None || (!out.backup && !out.before && out.from == "abc" && out.to == "def"))));
                }

        for (int option = 0; option < 3; ++option) for (int leftovers = 0; leftovers < 8; ++leftovers) {
            fresh();
            fs::remove(binary);
            write(prev, "previous");
            if (leftovers & 1) write(binary.string() + ".old", "cut old");
            if (leftovers & 2) write(binary.string() + ".rollback", "cut rollback");
            if (leftovers & 4) write(binary.string() + ".prev.new", "cut copy");
            m = {binary.string(), UpdatePhase::Building, true, nullopt, "abc", "def"};
            writeUpdateMarker(file, m);
            StartOptions opt;
            opt.runPath = binary.string();
            opt.denyUpdate = option == 1;
            opt.monitorOnly = option == 2;
            expect("cut replacement recovery", recoverUpdate(opt, file.parent_path()) == FirstLaunch::Normal && read(binary) == "previous" &&
                read(prev) == "previous" && !fs::exists(binary.string() + ".prev.new") && g_updateFailed &&
                readUpdateMarker(file, m.binary, out) == MarkerRead::Ok && out.phase == UpdatePhase::Failed && eventIs(restoredText));
        }
        fresh();
        fs::remove(binary);
        write(binary.string() + ".old", "cut old");
        write(binary.string() + ".rollback", "cut rollback");
        m = {binary.string(), UpdatePhase::Building, true, nullopt, "", ""};
        writeUpdateMarker(file, m);
        StartOptions opt;
        opt.runPath = binary.string();
        expect("no backup does not use cut files", recoverUpdate(opt, file.parent_path()) == FirstLaunch::Normal && !fs::exists(binary) &&
            g_updateFailed && eventIs(noBackupText) && readUpdateMarker(file, m.binary, out) == MarkerRead::Ok &&
            out.phase == UpdatePhase::Failed && read(binary.string() + ".old") == "cut old" &&
            read(binary.string() + ".rollback") == "cut rollback");

        // An older .prev beside an update that kept none of its own; a second cut
        // before the launch is judged; a cut while .prev is put back.
        for (bool backup : {false, true}) {
            fresh();
            write(prev, "previous");
            m = {binary.string(), UpdatePhase::Checking, backup, nullopt, "abc", "def"};
            writeUpdateMarker(file, m);
            string kept = read(file);
            for (int cut = 0; cut < 2; ++cut)
                expect("unchecked launch, backup " + to_string(backup) + ", start " + to_string(cut + 1),
                    recoverUpdate(opt, file.parent_path()) == (backup ? FirstLaunch::UncheckedBackup : FirstLaunch::Unchecked) &&
                    read(file) == kept && read(binary) == "original" && !g_updateFailed && eventIs(uncheckedText + " Roll back is available"));
            if (!backup) continue;
            setUpdatePhase(UpdatePhase::Building, true);
            expect("put back keeps commits", readUpdateMarker(file, m.binary, out) == MarkerRead::Ok &&
                out.phase == UpdatePhase::Building && out.backup && !out.before && out.from == "abc" && out.to == "def");
            fs::rename(binary, binary.string() + ".old");
            expect("cut while the previous binary is put back", recoverUpdate(opt, file.parent_path()) == FirstLaunch::Normal &&
                read(binary) == "previous" && g_updateFailed && eventIs(restoredText) &&
                readUpdateMarker(file, m.binary, out) == MarkerRead::Ok && out.phase == UpdatePhase::Failed);
        }

        fresh();
        write(prev, "previous");
        m = {binary.string(), UpdatePhase::Checking, true, binaryStamp(binary), "abc", "def"};
        writeUpdateMarker(file, m);
        useUpdateMarker(file, m.binary);
        vector<pair<UpdateMarker, string>> atWrite;
        uint32_t writes = 0;
        bool markersRead = true;
        fileutil::detail::tempNameForTest = [&]() -> uint32_t {
            UpdateMarker marker;
            markersRead &= readUpdateMarker(file, m.binary, marker) == MarkerRead::Ok;
            atWrite.push_back({marker, read(binary)});
            fs::copy_file(file, dir / ("marker-at-write-" + to_string(++writes)));
            return writes;
        };
        bool restored;
        string reason;
        {
            lock_guard<mutex> lock(g_updateBinaryMutex);
            restored = restoreUpdateBackup(m.binary, reason);
        }
        fileutil::detail::tempNameForTest = reset.tempName;
        expect("first-run restore marks failed", restored && g_updateFailed &&
            readUpdateMarker(file, m.binary, out) == MarkerRead::Ok && out.phase == UpdatePhase::Failed);
        expect("first-run restore writes building before replacing the binary", markersRead && atWrite.size() == 2 &&
            atWrite[0].first.phase == UpdatePhase::Checking && atWrite[0].second == "original" &&
            atWrite[1].first.phase == UpdatePhase::Building && atWrite[1].first.backup && !atWrite[1].first.before &&
            atWrite[1].first.from == "abc" && atWrite[1].first.to == "def" && atWrite[1].second == "previous");
        fs::copy_file(dir / "marker-at-write-2", file, fs::copy_options::overwrite_existing);
        g_updateFailed = false;
        expect("cut after first-run restore recovers", recoverUpdate(opt, file.parent_path()) == FirstLaunch::Normal &&
            read(binary) == "previous" && g_updateFailed && eventIs(restoredText) &&
            readUpdateMarker(file, m.binary, out) == MarkerRead::Ok && out.phase == UpdatePhase::Failed);

        for (int marker = 0; marker < 3; ++marker) for (bool failed : {false, true}) {
            fresh();
            write(prev, "previous");
            fs::path blocked = binary.string() + ".rollback";
            fs::create_directory(blocked);
            write(blocked / "kept", "occupied");
            m = {binary.string(), marker == 0 ? UpdatePhase::Checking : UpdatePhase::Failed,
                 marker == 0, binaryStamp(binary), "abc", "def"};
            if (marker != 2) writeUpdateMarker(file, m);
            string kept = read(file);
            useUpdateMarker(file, m.binary);
            g_updateFailed = failed;
            reason.clear();
            {
                lock_guard<mutex> lock(g_updateBinaryMutex);
                restored = restoreUpdateBackup(m.binary, reason);
            }
            expect("failed first-run restore keeps marker " + to_string(marker) + "/" + to_string(failed),
                !restored && !reason.empty() && (marker == 2 ? !fs::exists(file) : read(file) == kept) &&
                read(binary) == "original" && g_updateFailed == failed);
        }

        // Missing in the pull: the copy is the binary that ran, .prev is older.
        for (bool older : {false, true}) for (int copy = 0; copy < 4; ++copy) {
            fresh();
            before = binaryStamp(binary);
            fs::remove(binary);
            if (older) write(prev, "previous");
            if (copy) write(binary.string() + ".prev.new", copy == 1 ? "original" : copy == 2 ? "cut" : "original");
            m = {binary.string(), UpdatePhase::Pulling, true, copy == 3 ? nullopt : before, "abc", "def"};
            writeUpdateMarker(file, m);
            string result = copy == 1 ? "original" : older ? "previous" : "";
            string name = to_string(older) + "/" + to_string(copy);
            expect("pulling missing backup " + name, updateBackup(m, binary.string()) ==
                (result.empty() ? fs::path{} : copy == 1 ? fs::path(binary.string() + ".prev.new") : prev));
            expect("pulling missing " + name, recoverUpdate(opt, file.parent_path()) == FirstLaunch::Normal &&
                read(binary) == result && fs::exists(prev) == older && (!older || read(prev) == "previous") &&
                !fs::exists(binary.string() + ".prev.new") && g_updateFailed &&
                eventIs(result.empty() ? noBackupText : restoredText));
        }
        // No binary there, and one cannot be put back. Windows moves a directory at
        // its path aside, so the name of the temporary copy is occupied there.
#ifdef _WIN32
        fs::path blocked = binary.string() + ".rollback";
#else
        fs::path blocked = binary;
#endif
        auto block = [&]() {
            fs::remove(binary);
            fs::create_directory(blocked);
            write(blocked / "kept", "occupied");
        };
        fresh();
        before = binaryStamp(binary);
        block();
        write(binary.string() + ".prev.new", "original");
        m = {binary.string(), UpdatePhase::Pulling, true, before, "", ""};
        writeUpdateMarker(file, m);
        expect("failed recovery keeps the copy", recoverUpdate(opt, file.parent_path()) == FirstLaunch::Normal &&
            read(binary.string() + ".prev.new") == "original" && g_updateFailed &&
            readUpdateMarker(file, m.binary, out) == MarkerRead::Ok && out.phase == UpdatePhase::Pulling);

        fresh();
        write(binary.string() + ".prev.new", "cut copy");
        m.phase = UpdatePhase::Pulling;
        writeUpdateMarker(file, m);
        expect("keep drops staged copy", recoverUpdate(opt, file.parent_path()) == FirstLaunch::Normal && read(binary) == "original" &&
            !fs::exists(binary.string() + ".prev.new") && eventIs(keepText));
        fresh();
        block();
        write(prev, "previous");
        m.phase = UpdatePhase::Building;
        writeUpdateMarker(file, m);
        string markerBefore = read(file);
        expect("failed recovery keeps building marker", recoverUpdate(opt, file.parent_path()) == FirstLaunch::Normal &&
            read(blocked / "kept") == "occupied" && !fs::is_regular_file(binary) &&
            read(prev) == "previous" && read(file) == markerBefore && g_updateFailed &&
            eventIs("an update was interrupted and the previous binary could not be put back; the reason is in the log"));

        fresh();
        write(binary.string() + ".prev.new", "cut copy");
        expect("recovery no marker", recoverUpdate(opt, file.parent_path()) == FirstLaunch::Normal && !g_updateFailed && eventIs(""));
        expect("recovery without a marker drops staged copy", !fs::exists(binary.string() + ".prev.new") && read(binary) == "original");
        m.binary = "another binary";
        writeUpdateMarker(file, m);
        markerBefore = read(file);
        expect("recovery another binary", recoverUpdate(opt, file.parent_path()) == FirstLaunch::Normal && read(file) == markerBefore &&
            read(binary) == "original" && !g_updateFailed && eventIs(""));
        fresh();
        vector<pair<fs::path, string>> unreadable;
        for (int i = 1; i <= 2; ++i) {
            g_updateFailed = false;
            write(file, "broken" + to_string(i));
            expect("unreadable recovery", recoverUpdate(opt, file.parent_path()) == FirstLaunch::Normal &&
                readUpdateMarker(file, binary.string(), out) == MarkerRead::Ok && out.phase == UpdatePhase::Failed &&
                g_updateFailed && read(binary) == "original" && eventIs(unreadableText));
            vector<fs::path> files;
            for (const auto& entry : fs::directory_iterator(file.parent_path()))
                if (entry.path() != file) files.push_back(entry.path());
            expect("unreadable records not replaced", files.size() == (size_t)i);
            for (const auto& [path, data] : unreadable) expect("unreadable record preserved", read(path) == data);
            unreadable.clear();
            for (const auto& path : files) {
                expect("unreadable name", path.filename().string().find("update.unreadable-") == 0 && path.extension() == ".json");
                unreadable.push_back({path, read(path)});
            }
        }

        fresh();
        m = {binary.string(), UpdatePhase::Building, true, binaryStamp(binary), "abc", "def"};
        useUpdateMarker(file, m.binary);
        for (auto phase : {UpdatePhase::Pulling, UpdatePhase::Building, UpdatePhase::Checking, UpdatePhase::Failed}) {
            m.phase = phase;
            expect("set marker", setUpdateMarker(m));
            closeUpdateCheck();
            expect("close only checking", readUpdateMarker(file, m.binary, out) ==
                (phase == UpdatePhase::Checking ? MarkerRead::None : MarkerRead::Ok));
        }
        m.phase = UpdatePhase::Checking;
        setUpdateMarker(m);
        write(file, "unreadable");
        closeUpdateCheck();
        expect("close check uses memory", !fs::exists(file));
        setUpdateMarker(m);
        markUpdateFailed();
        expect("mark failed preserves commits", g_updateFailed && readUpdateMarker(file, m.binary, out) == MarkerRead::Ok &&
            out.phase == UpdatePhase::Failed && !out.backup && !out.before && out.from == "abc" && out.to == "def");
        clearUpdateMarker();
        expect("clear marker", !fs::exists(file));
        setUpdateMarker(m);
        fileutil::detail::tempNameForTest = []() -> uint32_t { throw runtime_error("test"); };
        expect("failed marker write removes old phase", !setUpdateMarker(m) && !fs::exists(file));
        fileutil::detail::tempNameForTest = reset.tempName;

        setUpdateMarker(m);
        markerBefore = read(file);
        useUpdateMarker({}, m.binary);
        expect("empty marker path", readUpdateMarker({}, m.binary, out) == MarkerRead::None && writeUpdateMarker({}, m));
        expect("empty active marker write", setUpdateMarker(m));
        closeUpdateCheck();
        markUpdateFailed();
        clearUpdateMarker();
        expect("empty path leaves disk alone", read(file) == markerBefore);
        opt.noDisk = true;
        g_updateFailed = false;
        expect("no disk recovery leaves disk alone", recoverUpdate(opt, file.parent_path()) == FirstLaunch::Normal && read(file) == markerBefore &&
            !g_updateFailed && eventIs(""));
        setUpdateMarker(m);
        clearUpdateMarker();
        expect("no disk recovery disables marker writes", read(file) == markerBefore);
        ++skipped;
        cout << "SKIP 1 runStep live thread after main thread exit (not portable)" << endl;
    } catch (const exception& e) { expect(string("marker fixture: ") + e.what(), false); }
    return skipped;
}

} // namespace startimpl
