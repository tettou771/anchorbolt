#include "ConfigKeys.h"
#include "StartInternal.h"

#include <chrono>
#include <set>
#include <thread>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace std;
using namespace tc;

namespace startimpl {
namespace {
string atPath(const string& path, const string& value) {
    auto dot = path.find('.');
    string head = path.substr(0, dot);
    string body = dot == string::npos ? value : atPath(path.substr(dot + 1), value);
    if (head.size() >= 2 && head.substr(head.size() - 2) == "[]") {
        head.resize(head.size() - 2);
        body = "[" + body + "]";
    }
    return "{" + Json(head).dump() + ":" + body + "}";
}
Json validValue(const ConfigKey& key) {
    if (key.path == "tokenFile") return "anchorbolt.token";
    if (key.path == "log") return Json{{"dir", "fixture"}};
    if (key.path == "spool") return Json{{"maxMB", 19}};
    if (key.path == "thumb") return Json{{"interval", 19}};
    if (key.path == "notify" || key.path == "sinks") return Json::array({{{"url", "https://example.invalid/notify"}}});
    if (key.path == "notify[]" || key.path == "sinks[]") return Json{{"url", "https://example.invalid/notify"}};
    switch (key.type) {
        case ConfigType::Boolean: return true;
        case ConfigType::Number: case ConfigType::Integer: return 19;
        case ConfigType::String: return "fixture";
        case ConfigType::Strings: return Json::array({"fixture"});
        case ConfigType::Object: return Json::object();
        case ConfigType::Array: return Json::array();
        case ConfigType::Any: return nullptr;
    }
    return nullptr;
}
bool validType(ConfigType type, const Json& value) {
    switch (type) {
        case ConfigType::Any: return true;
        case ConfigType::Boolean: return value.is_boolean();
        case ConfigType::Number: return value.is_number() || value.is_boolean();
        case ConfigType::Integer: return value.is_number_integer();
        case ConfigType::String: return value.is_string();
        case ConfigType::Object: return value.is_object();
        case ConfigType::Array: return value.is_array();
        case ConfigType::Strings:
            return value.is_array() && all_of(value.begin(), value.end(), [](const Json& v) { return v.is_string(); });
    }
    return false;
}
Json applied(const StartOptions& o) {
    return {{"cwd", o.cwd}, {"port", o.port}, {"args", o.appArgs},
        {"denyCall", o.denyCall}, {"denyRestart", o.denyRestart}, {"denyUpdate", o.denyUpdate},
        {"denyReboot", o.denyReboot}, {"monitorOnly", o.monitorOnly}, {"noScreenshots", o.noScreenshots},
        {"noDisk", o.noDisk}, {"mcpToken", o.mcpToken}, {"update", o.updateCmds},
        {"grace", o.graceSec}, {"watchdogTimeout", o.watchdogTimeoutSec}, {"updateTimeout", o.updateTimeoutSec},
        {"log.dir", o.logDir}, {"log.keepDays", o.logKeepDays}, {"spool.keepDays", o.spoolKeepDays},
        {"spool.maxMB", o.spoolMaxMB}, {"thumb.interval", o.thumbIntervalSec},
        {"thumb.width", o.thumbWidth}, {"thumb.quality", o.thumbQuality}};
}
void collectKeys(const Json& json, const string& path, set<string>& keys) {
    if (json.is_object()) {
        for (auto it = json.begin(); it != json.end(); ++it) {
            string next = path + (path.empty() ? "" : ".") + it.key();
            keys.insert(next);
            collectKeys(it.value(), next, keys);
        }
    } else if (json.is_array() && (path == "notify" || path == "sinks")) {
        for (const auto& value : json) {
            keys.insert(path + "[]");
            collectKeys(value, path + "[]", keys);
        }
    }
}
vector<string> spellings(const string& name) {
    string lower, upper, kebab, snake, title;
    for (size_t i = 0; i < name.size(); ++i) {
        unsigned char c = name[i];
        bool capital = c >= 'A' && c <= 'Z';
        char lo = capital ? c + 'a' - 'A' : c;
        char up = lo >= 'a' && lo <= 'z' ? lo + 'A' - 'a' : lo;
        lower += lo; upper += up;
        if (capital && i) { kebab += '-'; snake += '_'; title += '-'; }
        kebab += lo; snake += lo; title += (i == 0 || capital) ? up : lo;
    }
    return {lower, upper, kebab, snake, title};
}
// Which file `start` reads, and what its relative paths count from. Changes the current folder.
int startConfigSelftest(const fs::path& root, const function<void(const string&, bool)>& expect) {
    int skipped = 0;
    auto write = [](const fs::path& path, const string& text) {
        fs::create_directories(path.parent_path());
        ofstream out(path, ios::binary);
        out << text;
        if (!out) throw runtime_error("cannot write fixture");
    };
    struct Run { bool ok; StartOptions opt; string errors; };
    auto run = [](const vector<string>& args) {
        ostringstream errors;
        auto* saved = cerr.rdbuf(errors.rdbuf());
        Run r;
        r.ok = loadStartConfig(args, r.opt) && parseArgs(args, r.opt);
        cerr.rdbuf(saved);
        r.errors = errors.str();
        return r;
    };
    auto reads = [&](const vector<string>& args, fs::path file) {
        auto r = run(args);
        return r.ok && r.opt.configPath == file.make_preferred().string();
    };
    const string name = "anchorbolt.json";
    const fs::path home = root / "home", app = root / "app", other = root / "other", bare = root / "bare";
    for (const auto& dir : {home, app, other, bare}) fs::create_directories(dir);
    write(app / name, R"({"denyCall":true})");
    write(app / "bin/app", "fixture");
    write(bare / "bin/bare", "fixture");
    const vector<string> withApp{"-p", app.string()};

    for (const auto& [given, wanted] : vector<pair<string, string>>{
             {"a/", "a"}, {"a//", "a"}, {"a", "a"}, {"./", "."}, {"", ""}, {"/", "/"}}) {
        fs::path input = given, expected = wanted;
        expect("trim trailing separators: " + given,
            withoutTrailingSeparator(input.make_preferred()).string() == expected.make_preferred().string());
    }
    fs::current_path(home);
    write(home / name, "{broken");
    for (const string flag : {"-p", "--path"}) {
        auto empty = run({flag, ""});
        expect("empty " + flag + " stops before reading config", !empty.ok &&
            empty.errors == "anchorbolt start: " + flag + " needs a value\n");
        empty = run({flag, "", "-p", app.string()});
        expect("empty " + flag + " before another -p stops before reading config", !empty.ok &&
            empty.errors == "anchorbolt start: " + flag + " needs a value\n");
    }
    fs::remove(home / name);
    auto r = run(withApp);
    expect("-p folder config is read from another cwd", r.ok && r.opt.denyCall &&
        r.opt.configPath == (app / name).string() && unreadConfigWarning(r.opt.runPath, r.opt.configPath).empty());
    fs::path appSlash = app / "";
    expect("-p folder with a trailing separator reads the same config", reads({"-p", appSlash.string()}, app / name));
    vector<string> trimmedTried;
    const fs::path trimmedBinary = resolveApp(withoutTrailingSeparator(appSlash), trimmedTried);
    expect("trimmed -p folder keeps its install folder name", !trimmedBinary.empty() &&
        installFolderName(trimmedBinary) == installFolderName(resolveApp(app, trimmedTried)));
    expect("trimmed -p binary finds the same binary",
        resolveApp(withoutTrailingSeparator(app / "bin/app/"), trimmedTried) == app / "bin/app");
    write(home / name, R"({"denyUpdate":true})");
    r = run(withApp);
    expect("-p folder config wins over the current folder", r.ok && r.opt.denyCall && !r.opt.denyUpdate);
    string here;
    unreadConfigWarning(r.opt.runPath, r.opt.configPath, &here);
    expect("the line about the current folder's config is given apart", here.find((home / name).string() + " is not read") == 0);
    here.clear();
    unreadConfigWarning(app, "", &here);
    expect("the line about another config is not", here.find((app / name).string()) == string::npos);
    expect("the losing config is warned about once", unreadConfigWarning(r.opt.runPath, r.opt.configPath) == vector<string>{
        (home / name).string() + " is not read (config: " + (app / name).string() + "); to use it, pass --config " +
        (home / name).string()});
    r = run({"-p", bare.string()});
    expect("current folder config is not read with -p, also when its folder has none", r.ok &&
        r.opt.configPath.empty() && !r.opt.denyUpdate && r.opt.configExpected == (bare / name).string());
    expect("that config is warned about once", unreadConfigWarning(r.opt.runPath, r.opt.configPath) == vector<string>{
        (home / name).string() + " is not read (config: none); to use it, pass --config " + (home / name).string()});
#ifndef _WIN32
    fs::path odd = root / "odd\n\xff" "name";
    error_code oddError;
    fs::create_directory(odd, oddError);
    if (oddError) {
        odd = root / "odd\nname";
        fs::create_directory(odd, oddError);
    }
    if (!oddError) {
        write(odd / name, "{}");
        fs::current_path(odd);
        r = run(withApp);
        string note, raw = (odd / name).string(), clean = (root / "oddname" / name).string();
        auto warnings = unreadConfigWarning(r.opt.runPath, r.opt.configPath, &note);
        expect("current config paths are cleaned only in the note", r.ok &&
            note == clean + " is not read (config: " + (app / name).string() + "); to use it, pass --config " + clean &&
            note.find('\xff') == string::npos && warnings == vector<string>{raw + " is not read (config: " +
                (app / name).string() + "); to use it, pass --config " + raw});
        fs::current_path(home);
        fs::remove_all(odd);
    } else {
        ++skipped;
        cout << "SKIP 1 current config note (folder name refused)" << endl;
    }
#else
    ++skipped;
    cout << "SKIP 1 current config note (POSIX only)" << endl;
#endif
    expect("current folder config is read without -p", reads({}, home / name));
    expect("the last -p counts", reads({"-p", bare.string(), "--path", app.string()}, app / name));
    expect("-p after the separator is the app's", reads({"--", "-p", app.string()}, home / name));
    r = run({"--", "-p", ""});
    expect("empty -p after the separator is the app's", r.ok && r.opt.configPath == (home / name).string() &&
        r.opt.appArgs == vector<string>{"-p", ""});
    expect("empty --config still counts as not given", reads({"--config", ""}, home / name));
    write(other / "x.json", "{}");
    expect("--config wins over both", reads({"-p", app.string(), "--config", (other / "x.json").string()}, other / "x.json"));
    fs::current_path(other);
    expect("relative --config counts from the current folder", reads({"-p", app.string(), "--config", "x.json"}, other / "x.json"));
    fs::current_path(app);
    for (const string path : {".", "./", "../app"}) {
        r = run({"-p", path});
        expect("-p folder is the current one " + path, r.ok && r.opt.configPath == (app / name).string() &&
            unreadConfigWarning(r.opt.runPath, r.opt.configPath).empty());
    }

    fs::current_path(home);
    const string binary = (app / "bin/app").string();
    expect("-p binary in bin reads the project folder", reads({"-p", binary}, app / name));
    write(app / "bin" / name, "{}");
    r = run({"-p", binary});
    expect("-p binary reads the folder it is in", r.ok && r.opt.configPath == (app / "bin" / name).string());
    auto warnings = unreadConfigWarning(r.opt.runPath, r.opt.configPath);
    expect("the project folder's config loses and is named", warnings.size() == 2 &&
        warnings[0].find((app / name).string() + " is not read") == 0);
    fs::current_path(app / "bin");
    for (const string path : {"app", "./app", "../bin/app"})
        expect("-p relative binary " + path, reads({"-p", path}, app / "bin" / name));
    fs::remove(app / "bin" / name);
    for (const string path : {"app", "./app", "../bin/app"})
        expect("-p relative binary in bin " + path, reads({"-p", path}, app / name));
    fs::current_path(home);
    write(app / "tool/app", "fixture");
    expect("-p binary elsewhere does not read the folder above", run({"-p", (app / "tool/app").string()}).opt.configPath.empty());
    fs::create_directories(app / "bundles/x.app/Contents/MacOS");
    write(app / "bundles" / name, "{}");
    expect("-p .app bundle reads the folder it is in", reads({"-p", (app / "bundles/x.app").string()}, app / "bundles" / name));
    expect("-p .app bundle with a trailing separator reads the folder it is in",
        reads({"-p", (app / "bundles/x.app/").make_preferred().string()}, app / "bundles" / name));
    fs::create_directories(app / "bin/x.app/Contents/MacOS");
    expect("-p .app bundle in bin reads the project folder", reads({"-p", (app / "bin/x.app").string()}, app / name));
    expect("-p .app bundle in bin with a trailing separator reads the project folder",
        reads({"-p", (app / "bin/x.app/").make_preferred().string()}, app / name));

    // A binary inside a bundle counts as the bundle, whatever is next to it.
    for (const auto& [bundle, expected] : vector<pair<string, fs::path>>{
             {"bundles/x.app", app / "bundles" / name}, {"bin/x.app", app / name}}) {
        const fs::path inner = app / bundle / "Contents/MacOS/x";
        write(inner, "fixture");
        write(inner.parent_path() / name, "{}");
        expect("-p binary inside a bundle reads what -p .app reads: " + bundle, reads({"-p", inner.string()}, expected));
        fs::current_path(inner.parent_path());
        expect("-p relative binary inside a bundle: " + bundle, reads({"-p", "./x"}, expected) &&
            reads({"-p", "../MacOS/x"}, expected));
        fs::current_path(home);
    }
    write(app / "plain/Contents/MacOS/x", "fixture");
    write(app / "plain/Contents/MacOS" / name, "{}");
    expect("-p binary in a MacOS folder outside a bundle reads the folder it is in",
        reads({"-p", (app / "plain/Contents/MacOS/x").string()}, app / "plain/Contents/MacOS" / name));
    for (const string path : {"bin/bare", "bin/x.app", "bin/x.app/Contents/MacOS/x"}) {
        r = run({"-p", (bare / path).string()});
        expect("without a config the project folder is where one would be: " + path, r.ok && r.opt.configPath.empty() &&
            r.opt.configExpected == (bare / name).string());
    }

    write(app / name, R"({"cwd":"work","log":{"dir":"logs"}})");
    r = run(withApp);
    expect("relative cwd counts from the config folder", r.opt.cwd == (app / "work").string());
    expect("relative log.dir counts from the config folder", r.opt.logDir == (app / "logs").string());
    r = run({"--config", "../app/" + name});
    expect("relative paths count from the folder of a relative --config",
        fs::path(r.opt.cwd).lexically_normal() == app / "work" && fs::path(r.opt.cwd).is_absolute());
    write(app / name, Json{{"cwd", other.string()}, {"log", {{"dir", home.string()}}}}.dump());
    r = run(withApp);
    expect("absolute cwd and log.dir unchanged", r.opt.cwd == other.string() && r.opt.logDir == home.string());
    write(app / name, R"({"cwd":"","log":{"dir":""}})");
    r = run(withApp);
    expect("empty cwd and log.dir stay not given", r.ok && r.opt.cwd.empty() && r.opt.logDir.empty());
    r = run({"-p", app.string(), "--cwd", "work", "--log-dir", "logs"});
    expect("relative --cwd and --log-dir count from the current folder", r.opt.cwd == "work" && r.opt.logDir == "logs");
    write(app / "notify.url", "https://example.invalid/file\n");
    write(app / name, R"({"notify":[{"urlFile":"notify.url"}]})");
    expect("urlFile next to the -p folder's config", run(withApp).opt.sinks.size() == 1);
    fs::current_path(app);
    expect("urlFile next to an automatically found config", run({}).opt.sinks.size() == 1);

    // The path of the app names its state folder: the same spelling as `cd <folder> && start`.
    write(bare / "bin/player", "fixture");
    write(app / name, R"({"app":"./bin/player"})");
    write(app / "bin/player", "fixture");
    write(other / name, R"({"app":"./bin/player"})");
    write(other / "bin/player", "fixture");
    vector<string> tried;
    fs::current_path(other);
    const string inFolder = installFolderName(resolveApp(run({}).opt.runPath, tried));
    fs::current_path(home);
    r = run({"-p", other.string()});
    expect("config app used when the -p folder has no app", r.ok && resolveApp(r.opt.runPath, tried).empty() &&
        fs::equivalent(configAppInFolder(r.opt), other / "bin/player"));
    expect("config app in the -p folder keeps the install folder name",
        installFolderName(resolveApp(configAppInFolder(r.opt), tried)) == inFolder);
    r = run({"-p", (other / "").string()});
    expect("config app with a trailing separator keeps the install folder name", r.ok &&
        resolveApp(r.opt.runPath, tried).empty() && resolveApp(withoutTrailingSeparator(r.opt.runPath), tried).empty() &&
        installFolderName(resolveApp(configAppInFolder(r.opt), tried)) == inFolder);
    r = run(withApp);
    expect("-p app wins over config app", r.ok && resolveApp(r.opt.runPath, tried) == app / "bin/app");
    const fs::path both = root / "both";
    write(both / name, R"({"app":"./bin/player"})");
    write(both / "bin/player", "fixture");
    write(both / "bin/both", "fixture");
    r = run({"-p", (both / "").string()});
    expect("-p folder with a trailing separator has an app of its own besides the config's", r.ok &&
        !configAppInFolder(r.opt).empty() && resolveApp(r.opt.runPath, tried).empty() &&
        resolveApp(withoutTrailingSeparator(r.opt.runPath), tried) == both / "bin/both");
    // As start -p does: as spelled, without the separator at its end, the config's app.
    for (const auto& folder : {both, both / ""})
        expect("own app before the config's: " + folder.string(), startResolveApp(folder, tried) == both / "bin/both");
    for (const auto& folder : {other, other / ""})
        expect("config's app without an own one: " + folder.string(),
            installFolderName(startResolveApp(folder, tried)) == inFolder);
    r = run({"-p", bare.string(), "--config", (other / name).string()});
    expect("config app of another folder is not used for the -p folder", r.ok && configAppInFolder(r.opt).empty());
    r = run({"--config", (other / name).string()});
    expect("config app without -p needs no fallback", r.ok && configAppInFolder(r.opt).empty());

    // FNV-1a of the absolute path as spelled, written out: the folder names must not change.
    auto folderName = [](const string& path) {
        uint64_t h = 1469598103934665603ull;
        for (unsigned char c : path) { h ^= c; h *= 1099511628211ull; }
        char hex[17];
        snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)h);
        return fs::path(path).stem().string() + "-" + hex;
    };
    auto keeps = [&](const string& what, const vector<string>& args, fs::path spelled) {
        auto got = run(args);
        expect("install folder name unchanged " + what, got.ok &&
            installFolderName(resolveApp(got.opt.runPath, tried)) == folderName(spelled.make_preferred().string()) &&
            (!got.opt.runPathSet || startResolveApp(got.opt.runPath, tried) == resolveApp(got.opt.runPath, tried)));
    };
    fs::current_path(root);
    keeps("plain", {"-p", "app"}, root / "app/bin/app");
    // With a separator at the end an app is found by the name in the build cache or as the
    // only .app in bin, not by the folder name. Two separators stay in the spelling.
    const string cache = "build-linux/CMakeCache.txt", bundle = "bin/N.app/Contents/MacOS/N";
    write(root / "cached" / cache, "TC_APP_OUTPUT_NAME:INTERNAL=player\n");
    write(root / "cached/bin/player", "fixture");
    write(root / "only" / bundle, "fixture");
    write(root / "mixed/bin/mixed", "fixture");
    write(root / "mixed" / bundle, "fixture");
    write(root / "stale" / cache, "TC_APP_OUTPUT_NAME:INTERNAL=gone\n");
    write(root / "stale/bin/stale", "fixture");
    write(root / "stale" / bundle, "fixture");
    for (const auto& [folder, plain, slash] : vector<array<string, 3>>{
             {"cached", "bin/player", "bin/player"}, {"only", bundle, bundle},
             {"mixed", "bin/mixed", bundle}, {"stale", "bin/stale", bundle}}) {
        keeps(folder, {"-p", folder}, root / folder / plain);
        fs::path spelled = folder + "/";
        keeps(folder + "/", {"-p", spelled.make_preferred().string()}, root / folder / slash);
#ifndef _WIN32
        keeps(folder + "//", {"-p", folder + "//"}, root / (folder + "//") / slash);
#endif
    }
#ifdef _WIN32
    skipped += 4;
    cout << "SKIP 4 install folders of a path with two separators at its end (POSIX only)" << endl;
#endif
    keeps("binary inside a bundle", {"-p", "app/bin/x.app/Contents/MacOS/x"}, root / "app/bin/x.app/Contents/MacOS/x");
#ifndef _WIN32
    keeps("./", {"-p", "./app"}, root / "./app/bin/app");
    keeps("..", {"-p", "home/../app"}, root / "home/../app/bin/app");
    fs::current_path(other);
    keeps("\"app\": \"./bin/x\"", {}, other / "./bin/player");
    fs::current_path(root);
    keeps("--config ./other", {"--config", "./other/" + name}, root / "./other/./bin/player");
#else
    skipped += 4;   // fs::absolute takes the "." and ".." out there
    cout << "SKIP 4 spelled paths of install folders (POSIX only)" << endl;
#endif
    // "-p ." is no -p: the same app, config and install folder in every layout.
    for (const auto& [path, current] : vector<pair<string, bool>>{
             {".", true}, {"./", true}, {"./.", true}, {"", false}, {"..", false}, {"./..", false}, {"app", false},
             {"app/.", false}, {"/", false}})
        expect("current folder spelled '" + path + "'", isCurrentFolder(fs::path(path).make_preferred()) == current);
    fs::create_directories(root / "empty");
    write(bare / "bin" / name, "{}");
    const string player = R"({"app":"bin/player"})";
    write(root / "cachedconfig" / cache, "TC_APP_OUTPUT_NAME:INTERNAL=named\n");
    write(root / "cachedconfig/bin/named", "fixture");
    write(root / "cachedconfig/bin/player", "fixture");
    write(root / "cachedconfig" / name, player);
    write(root / "onlyconfig" / bundle, "fixture");
    write(root / "onlyconfig/bin/player", "fixture");
    write(root / "onlyconfig" / name, player);
    write(root / "noconfigapp/bin/noconfigapp", "fixture");
    write(root / "noconfigapp" / name, player);
    write(both / name, player);
    auto found = [&](const StartOptions& opt) {
        return findApp(opt.runPath, opt, [&](const fs::path& path) { return resolveApp(path, tried); });
    };
    for (const auto& [folder, binary] : vector<pair<string, string>>{
             {"bare", "bin/bare"}, {"other", "./bin/player"}, {"cached", "bin/player"}, {"only", bundle},
             {"mixed", "bin/mixed"}, {"stale", "bin/stale"}, {"both", "bin/player"}, {"cachedconfig", "bin/player"},
             {"onlyconfig", "bin/player"}, {"noconfigapp", ""}, {"empty", ""}}) {
        fs::current_path(root / folder);
        const auto none = run({});
        const fs::path app = found(none.opt);
        fs::path kept = (root / folder / binary).make_preferred();
#ifdef _WIN32
        kept = kept.lexically_normal();   // fs::absolute takes the "." out there
#endif
        expect("no -p in " + folder, none.ok &&
            (binary.empty() ? app.empty() : installFolderName(app) == folderName(kept.string())) &&
            startResolveApp({}, tried) == app);
        for (const string dot : {".", "./", "./.", ".//"}) {
            const string path = fs::path(dot).make_preferred().string();
            r = run({"-p", path});
            expect("-p " + dot + " as no -p in " + folder, r.ok && !r.opt.runPathSet && r.opt.runPath == none.opt.runPath &&
                r.opt.configPath == none.opt.configPath && r.opt.configExpected == none.opt.configExpected &&
                found(r.opt) == app && startResolveApp(path, tried) == app &&
                unreadConfigWarning(r.opt.runPath, r.opt.configPath) == unreadConfigWarning(none.opt.runPath, none.opt.configPath));
        }
    }
    fs::current_path(both);
    expect("-p . after another -p counts as none", found(run({"-p", bare.string(), "--path", "."}).opt) == both / "bin/player");
    expect("another -p after -p . counts", found(run({"-p", ".", "-p", bare.string()}).opt) == bare / "bin/bare");
    expect("the whole path of the current folder is a -p folder", found(run({"-p", both.string()}).opt) == both / "bin/both");
    fs::current_path(bare);
    for (const auto& args : vector<vector<string>>{{}, {"-p", "."}})
        expect("--config of another folder brings its app, " + string(args.empty() ? "no -p" : "-p ."), [&] {
            auto given = args;
            given.insert(given.end(), {"--config", (other / name).string()});
            return installFolderName(found(run(given).opt)) == inFolder;
        }());
    fs::current_path(both);
    write(both / name, "{broken");
    expect("a config that cannot be read does not hide the app of the current folder",
        startResolveApp({}, tried) == both / "bin/both" && startResolveApp(".", tried) == both / "bin/both");
    fs::remove(bare / "bin" / name);
    fs::current_path(root);
    for (const string folder : {"bin", "Bin", "BIN"}) {
        fs::path project = root / ("case-" + folder);
        write(project / folder / "x", "fixture");
        write(project / name, "{}");
        bool above = folder == "bin";
#ifdef _WIN32
        above = true;
#endif
        r = run({"-p", (project / folder / "x").string()});
        expect("the folder above " + folder, r.ok && r.opt.configPath == (above ? (project / name).string() : ""));
    }

    error_code ec;
    fs::create_symlink(root / "nowhere", root / "probe", ec);
    if (!ec) {
        fs::path hanging = root / "hanging", real = root / "real";
        write(hanging / "bin/hanging", "fixture");
        fs::create_symlink(root / "nowhere", hanging / name);
        auto refused = [&](const vector<string>& args, const fs::path& link,
                           const string& reason = "is a link whose target does not exist") {
            auto got = run(args);
            return !got.ok && got.errors == "anchorbolt start: cannot read config " + link.string() + ": " + reason + "\n";
        };
        string text = "old contents";
        expect("read a config link that leads nowhere", readConfigFile(hanging / name, text) ==
            "is a link whose target does not exist" && text.empty());
        fs::path loop = root / "config-loop";
        fs::create_symlink(loop.filename(), loop);
        expect("a config link to itself keeps the read error", readConfigFile(loop, text) == "cannot read file" &&
            text.empty() && refused({"--config", loop.string()}, loop, "cannot read file"));
        fs::remove(loop);
        fs::current_path(home);
        expect("a config link that leads nowhere stops start, -p folder", refused({"-p", hanging.string()}, hanging / name));
        expect("a config link that leads nowhere stops start, above bin",
            refused({"-p", (hanging / "bin/hanging").string()}, hanging / name));
        expect("a config link that leads nowhere stops start, --config",
            refused({"--config", (hanging / name).string()}, hanging / name));
        fs::current_path(hanging);
        expect("a config link that leads nowhere stops start, current folder", refused({}, hanging / name));
        string here;
        r = run({"-p", bare.string()});
        expect("a config link that leads nowhere is named when it is not read", r.ok &&
            unreadConfigWarning(r.opt.runPath, r.opt.configPath, &here) == vector<string>{(hanging / name).string() +
                " is not read (config: none); to use it, pass --config " + (hanging / name).string()} && !here.empty());
        expect("a config link that leads nowhere is named once", unreadConfigWarning(hanging, "").size() == 1);
        fs::current_path(home);
        write(real / "bin/real", "fixture");
        write(real / name, "{}");
        fs::create_symlink(real / "bin" / "real", bare / "tool");
        auto found = unreadConfigWarning(bare / "tool", "");
        expect("the config above the bin of a linked binary is named", any_of(found.begin(), found.end(),
            [&](const string& w) { return w.find((real / name).string() + " is not read") == 0; }));
        fs::remove(bare / "tool");
        fs::remove_all(hanging);
    } else {
        skipped += 9;
        cout << "SKIP 9 config links (no symlinks)" << endl;
    }
#ifdef _WIN32
    {   // A junction needs no privilege, and is not a symlink to the standard library.
        fs::path target = root / "junction-target", junction = root / "junction";
        fs::create_directory(target);
        const string make = "mklink /J \"" + junction.make_preferred().string() + "\" \"" +
            target.make_preferred().string() + "\" >nul 2>&1";
        (void)system(make.c_str());
        string text;
        ec.clear();
        if (fs::symlink_status(junction, ec).type() == fs::file_type::junction) {
            expect("a config junction to a folder is a directory", readConfigFile(junction, text) == "is a directory");
            fs::remove(target);
            expect("read a config junction that leads nowhere", readConfigFile(junction, text) ==
                "is a link whose target does not exist" && text.empty());
            r = run({"--config", junction.string()});
            expect("a config junction that leads nowhere stops start", !r.ok && r.errors == "anchorbolt start: cannot read config " +
                junction.string() + ": is a link whose target does not exist\n");
            fs::remove(junction, ec);
        } else {
            skipped += 3;
            cout << "SKIP 3 config junctions (mklink /J made none)" << endl;
        }
    }
#else
    skipped += 3;
    cout << "SKIP 3 config junctions (Windows only)" << endl;
#endif
    ec.clear();
    fs::current_path(root);
    fs::create_directory_symlink(root, root / "link", ec);
    if (!ec) {
        keeps("through a symlink", {"-p", "link/app"}, root / "link/app/bin/app");
        expect("-p through a symlink reads its config", reads({"-p", "link/app"}, root / "link/app" / name));
    } else {
        skipped += 2;
        cout << "SKIP 2 install folder through a symlink (no symlinks)" << endl;
    }

    write(app / name, "{broken");
    fs::current_path(home);
    r = run(withApp);
    expect("broken -p folder config stops start", !r.ok && r.errors.find((app / name).string() + ": config parse error") != string::npos);
    fs::remove(app / name);
    fs::create_directory(app / name);
    expect("unreadable -p folder config stops start", !run(withApp).ok);
#ifndef _WIN32
    if (geteuid() != 0) {
        fs::remove(app / name);
        write(app / name, "{}");
        fs::permissions(home, fs::perms::none);
        r = run(withApp);
        bool warned = !unreadConfigWarning(r.opt.runPath, r.opt.configPath).empty();
        auto here = run({});
        fs::permissions(home, fs::perms::owner_all);
        expect("current folder that cannot be entered, with -p", r.ok && !warned && r.opt.configPath == (app / name).string());
        expect("current folder that cannot be entered, without -p", !here.ok &&
            here.errors.find("anchorbolt start: cannot ") == 0);
    } else {
        skipped += 2;
        cout << "SKIP 2 current folder that cannot be entered (not checked as root)" << endl;
    }
    fs::path gone = root / "gone";
    fs::create_directory(gone);
    fs::current_path(gone);
    fs::remove(gone, ec);
    if (!ec) {
        write(app / name, "{}");
        expect("deleted current folder, with -p", reads(withApp, app / name));
        expect("deleted current folder, without -p", run({}).errors == "anchorbolt start: cannot tell the current directory\n");
    } else {
        skipped += 2;
        cout << "SKIP 2 deleted current folder" << endl;
    }
    skipped += 2;
    cout << "SKIP 2 drive-relative and rooted paths (Windows only)" << endl;
#else
    skipped += 4;
    cout << "SKIP 4 current folder that cannot be entered or was deleted (POSIX only)" << endl;
    fs::remove(app / name);
    write(app / name, R"({"cwd":"\\work"})");
    fs::current_path(app);
    string drive = app.root_name().string();
    expect("drive-relative -p", drive.size() != 2 || reads({"-p", drive + "bin\\app"}, app / name));
    expect("rooted path without a drive in the config",
        fs::path(run(withApp).opt.cwd) == app.root_name() / "\\work");
#endif
    fs::current_path(root);
    return skipped;
}
} // namespace

int cmdConfigSelftest(const vector<string>&) {
    int checks = 0, failed = 0, skipped = 0;
    auto skip = [&](int count, const string& what, const string& reason) {
        skipped += count;
        cout << "SKIP " << count << " " << what << " (" << reason << ")" << endl;
    };
    auto expect = [&](const string& name, bool ok) {
        ++checks;
        if (!ok) { ++failed; cerr << "FAIL config: " << name << endl; }
    };
    for (const auto& [url, shown] : vector<pair<string, string>>{
             {"https://user:password@fleet.example:443/base?token=secret#private", "https://fleet.example:443/base"},
             {"http://user:p@ss@fleet.example", "http://fleet.example"},
             {"HTTP://user:password@host/path?secret", "HTTP://host/path"},
             {"HTTPS://user:password@host/path#secret", "HTTPS://host/path"},
             {"hTtP://user:password@host", "hTtP://host"},
             {"hTtPs://user:password@host", "hTtPs://host"},
             {"hTtPs://user:pass/word@host", "hTtPs://..."},
             {"alice://secret@host", "..."},
             {"ftp://user:password@host", "..."},
             {"httpsx://secret@host", "..."},
             {"https://:password@fleet.example/", "https://fleet.example/"},
             {"https://@fleet.example", "https://fleet.example"},
             {"//user:password@[::1]:54722/path?q=secret", "//[::1]:54722/path"},
             {"user:p@ss@[2001:db8::1]:54722/path#private", "[2001:db8::1]:54722/path"},
             {"fleet.example:54722/path?q=secret", "fleet.example:54722/path"},
             {"fleet.example/path//kept@path?q=secret", "..."},
             {"fleet.example/path://kept@path", "..."},
             {"http://[::1]:54722", "http://[::1]:54722"},
             {"https://user:password@fleet.example/path@kept", "https://..."},
             {"https://fleet.example/path@kept?secret@hidden", "https://..."},
             {"http://user:password@fleet.example#private?secret", "http://fleet.example"},
             {"http://user:password@", "http://"},
             {"not a URL", "not a URL"},
             {"bad scheme://user:p@ss@host/path", "..."},
             {"https://u:p/w@host/", "https://..."},
             {"https://u:p?w@host", "https://..."},
             {"https://u:p#w@host", "https://..."},
             {"https://host/path@name", "https://..."},
             {"https://host/?email=u@host", "https://..."},
             {"https://host/#u@host", "https://..."},
             {"//u:p/w@host/", "//..."},
             {"u:p/w@host/", "..."},
             {"u:p@ss://w@host/", "..."},
             {"", ""}}) {
        string original = url;
        expect("URL display", urlForDisplay(url) == shown && url == original);
    }
    struct TempDir {
        fs::path path;
        ~TempDir() { if (!path.empty()) { error_code ec; fs::remove_all(path, ec); } }
    } temp;
    try {
        for (int i = 0; i < 10 && temp.path.empty(); ++i) {
            auto path = fs::temp_directory_path() / ("anchorbolt-config-selftest-" + randomId());
            // Canonical: the folder may be reached through a link, which current_path() resolves.
            if (fs::create_directory(path)) temp.path = fs::canonical(path);
        }
        if (temp.path.empty()) throw runtime_error("cannot create temp directory");
        fs::path file = temp.path / "anchorbolt.json";
        auto write = [&](const fs::path& path, const string& text) {
            ofstream out(path, ios::binary); out.write(text.data(), text.size());
            if (!out) throw runtime_error("cannot write fixture");
        };
        struct NotifyEnv {
            string name = "ANCHORBOLT_CONFIG_SELFTEST_" + randomId();
            string previous;
            bool existed = false;
            NotifyEnv() {
                if (const char* value = getenv(name.c_str())) { previous = value; existed = true; }
#ifdef _WIN32
                int rc = _putenv_s(name.c_str(), "https://example.invalid/environment");
#else
                int rc = setenv(name.c_str(), "https://example.invalid/environment", 1);
#endif
                if (rc) throw runtime_error("cannot set notification fixture environment");
            }
            ~NotifyEnv() {
#ifdef _WIN32
                _putenv_s(name.c_str(), previous.c_str());
#else
                if (existed) setenv(name.c_str(), previous.c_str(), 1);
                else unsetenv(name.c_str());
#endif
            }
        } notifyEnv;
        write(temp.path / "anchorbolt.token", "fixture-token\r\n");
        write(temp.path / "notify.url", "https://example.invalid/file\n");
        for (const auto& key : configKeys()) {
            Json value = validValue(key);
            Json fixture = jsafe::parse(atPath(key.path, value.dump()));
            auto entry = key.path.find("[].");
            if (entry != string::npos) {
                string name = key.path.substr(entry + 3);
                Json& sink = fixture[key.path.substr(0, entry)][0];
                sink["url"] = "https://example.invalid/notify";
                if (name == "url") value = sink["url"];
                if (name == "preset") value = sink[name] = "ntfy";
                if (name == "urlFile") { sink.erase("url"); value = sink[name] = "notify.url"; }
                if (name == "urlEnv") { sink.erase("url"); value = sink[name] = notifyEnv.name; }
            }
            auto result = parseConfig(fixture.dump());
            expect(key.path + " accepted", result.error.empty() && result.warnings.empty() && result.mistakes.empty());
            StartOptions opt;
            applyConfig(result.json, opt, file);
            auto snapshot = applied(opt);
            if (key.path == "cwd" || key.path == "log.dir") value = (temp.path / "fixture").string();
            if (snapshot.contains(key.path)) expect(key.path + " applied", snapshot[key.path] == value);
            else if (key.path == "app") expect("app resolved next to config", opt.runPath == (temp.path / "fixture").string());
            else if (key.path == "tokenFile") expect("tokenFile read", opt.token == "fixture-token");
            else if (key.path == "log") expect("log applied", opt.logDir == (temp.path / "fixture").string());
            else if (key.path == "spool") expect("spool applied", opt.spoolMaxMB == 19 && opt.spoolMaxSet);
            else if (key.path == "thumb") expect("thumb applied", opt.thumbIntervalSec == 19);
            else if (key.state != ConfigState::Retired) {
                expect(key.path + " sink applied", opt.sinks.size() == 1);
                if (opt.sinks.size() == 1 && entry != string::npos) {
                    const auto& s = opt.sinks[0];
                    Json fields = {{"preset", s.contentType == "text/plain" ? "ntfy" : ""},
                        {"url", s.url}, {"urlFile", s.url == "https://example.invalid/file" ? "notify.url" : ""},
                        {"urlEnv", s.url == "https://example.invalid/environment" ? notifyEnv.name : "unexpected"},
                        {"method", s.method}, {"contentType", s.contentType}, {"body", s.bodyTemplate},
                        {"interval", s.intervalSec}, {"events", s.events}, {"scope", s.scope}};
                    expect(key.path + " field applied", fields.at(key.path.substr(entry + 3)) == value);
                }
            }
            if (key.path == "port") expect("port explicit", opt.portExplicit);
            if (key.path == "update") expect("update custom", opt.updateCustom);
            if (key.path == "log.keepDays") expect("log keep explicit", opt.logKeepSet);
            if (key.path == "spool.maxMB") expect("spool max explicit", opt.spoolMaxSet);
            if (opt.refusalSources.count(key.path)) expect(key.path + " source", opt.refusalSources.at(key.path).config);
            for (const Json& wrong : {Json(), Json(false), Json(7), Json(1.5), Json("value"),
                                      Json::array(), Json::object(), Json::array({false}), Json::array({"ok", 1})}) {
                if (validType(key.type, wrong)) continue;
                auto bad = parseConfig(atPath(key.path, wrong.dump()));
                bool ignored = key.ignoredType || ((key.path == "args" || key.path == "update") && !wrong.is_array());
                expect(key.path + " wrong " + wrong.type_name(), ignored ? bad.error.empty() && bad.warnings.size() == 1 : !bad.error.empty());
                if (bad.error.empty()) {
                    for (const char* name : {"notify", "sinks"})
                        if (bad.json.contains(name) && bad.json[name].is_array())
                            for (auto& sink : bad.json[name]) if (sink.is_object()) sink["url"] = "https://example.invalid";
                    StartOptions other; applyConfig(bad.json, other, file);
                }
            }
            if (key.path.find("[]") == key.path.size() - 2) continue;
            auto dot = key.path.find_last_of('.');
            string parent = dot == string::npos ? "" : key.path.substr(0, dot + 1);
            string name = key.path.substr(dot == string::npos ? 0 : dot + 1);
            for (const auto& spelling : spellings(name)) {
                if (spelling == name) continue;
                for (const Json& v : {value, Json(false)}) {
                    auto bad = parseConfig(atPath(parent + spelling, v.dump()));
                    expect(key.path + " spelling " + spelling, bad.error.empty() && bad.warnings.size() == 1 && bad.warnings[0].find("is not a setting of this version; it is ignored (did you mean") != string::npos);
                }
            }
        }
        auto warning = [&](const string& text, const string& message) {
            auto result = parseConfig(text);
            expect(text, result.error.empty() && result.warnings == vector<string>{message});
        };
        for (const auto& spelling : spellings("noServer"))
            for (const Json& v : {Json(true), Json(false), Json::object()})
                warning(atPath(spelling, v.dump()), "\"" + spelling +
                    "\" is not a setting of this version; it is ignored (use the option --no-server)");
        warning(R"({"noServer":false})", "\"noServer\" is not a setting of this version; it is ignored (use the option --no-server)");
        warning(R"({"thumb":{"no_server":false}})", "\"thumb.no_server\" is not a setting of this version; it is ignored (use the option --no-server)");
        for (const auto& pair : vector<pair<string, string>>{
            {R"({"deny-call":true})", "\"deny-call\" is not a setting of this version; it is ignored (did you mean \"denyCall\"?)"},
            {R"({"thumb":{"no_screenshots":false}})", "\"thumb.no_screenshots\" is not a setting of this version; it is ignored (did you mean \"noScreenshots\"?)"},
            {R"({"thumb":{"denyCall":false}})", "\"thumb.denyCall\" is not a setting of this version; it is ignored (\"denyCall\" belongs at the top level)"},
            {R"({"thumb":{"Interval":false}})", "\"thumb.Interval\" is not a setting of this version; it is ignored (did you mean \"interval\"?)"},
            {R"({"notify":[{"Events":false}]})", "\"notify[0].Events\" is not a setting of this version; it is ignored (did you mean \"events\"?)"},
            {R"({"update":false})", "\"update\" must be an array of strings (got a boolean); it is ignored; to refuse updates write \"denyUpdate\": true"},
            {R"({"thumb":false})", "\"thumb\" must be an object (got a boolean); it is ignored"}})
            warning(pair.first, pair.second);
        for (const auto& pair : vector<pair<string, string>>{
            {R"({"args":[false]})", "\"args\" must be an array of strings (got an array)"},
            {R"({"update":[false]})", "\"update\" must be an array of strings (got an array); to refuse updates write \"denyUpdate\": true"},
            {"[]", "config must be an object (got array)"}})
            expect(pair.first, parseConfig(pair.first).error == pair.second);
        auto unknown = parseConfig(R"({"noScreenshot":true,"watchdogtimeout":5,"spool":{"maxmb":7},"notify":[{"foo":1,"url":"https://example.invalid"},{"foo":2,"url":"https://example.invalid"}]})");
        expect("unknown keys once per entry", unknown.error.empty() && unknown.warnings.size() == 5);
        write(file, unknown.json.dump());
        StartOptions warnedOptions;
        expect("warnings load", loadConfig(file, warnedOptions));
        expect("warnings retained once", warnedOptions.configWarnings.size() == 5);
        expect("warning includes config path", find(warnedOptions.configWarnings.begin(), warnedOptions.configWarnings.end(),
            "config " + file.string() + ": \"noScreenshot\" is not a setting of this version; it is ignored") != warnedOptions.configWarnings.end());
        expect("setting suggestion", find(unknown.warnings.begin(), unknown.warnings.end(),
            "\"watchdogtimeout\" is not a setting of this version; it is ignored (did you mean \"watchdogTimeout\"?)") != unknown.warnings.end());
        for (const string name : {"thumb.interval", "notify[]", "notify[].events"}) {
            auto r = parseConfig(Json{{name, false}}.dump());
            expect("literal path is unknown " + name, r.error.empty() && r.warnings.size() == 1);
        }
        expect("nested names count in their own object", parseConfig(R"({"spool":{"interval":5},"Events":[]})").error.empty() &&
            parseConfig(R"({"spool":{"interval":5},"Events":[]})").warnings.size() == 2);
        expect("heartbeat events", parseConfig(R"({"notify":[{"preset":"uptime-kuma","url":"https://example.invalid","events":["down"]}]})").warnings ==
            vector<string>{"\"notify[0].events\" is ignored: uptime-kuma sends a heartbeat while the app is healthy"});
        expect("unknown object named once", parseConfig(R"({"future":{"x":1,"x":2}})").warnings.size() == 1);
        {
            fs::path project = temp.path / "project";
            fs::create_directories(project / "bin");
            write(project / "bin/project", "fixture");
            write(project / "bin/anchorbolt.json", "{}");
            auto warnings = unreadConfigWarning(project, "");
            expect("config next to the binary is named", any_of(warnings.begin(), warnings.end(), [&](const string& w) {
                return w.find((project / "bin" / "anchorbolt.json").string()) == 0; }));
        }
        expect("parse error without the text", parseConfig("{\"a\": secret}").reason() == "parse error");
        expect("unknown object reports refusal hints", parseConfig(R"({"future":{"deny-call":true}})").mistakes.size() == 1);
        expect("overwritten wrong type last counts", parseConfig(R"({"denyCall":"yes","denyCall":true})").error.empty());
        expect("last duplicate wrong type fails", !parseConfig(R"({"denyCall":true,"denyCall":"yes"})").error.empty());
        expect("separate entries", parseConfig(R"({"notify":[{"events":["up"]},{"events":["down"]}]})").warnings.empty());
        auto interval = parseConfig(R"({"notify":[{"Interval":5}]})");
        expect("notification interval spelling warns", interval.error.empty() && interval.warnings == vector<string>{
            "\"notify[0].Interval\" is not a setting of this version; it is ignored (did you mean \"interval\"?)"});
        expect("misplaced setting suggestion", parseConfig(R"({"thumb":{"watchdogtimeout":5}})").warnings == vector<string>{
            "\"thumb.watchdogtimeout\" is not a setting of this version; it is ignored (did you mean \"watchdogTimeout\"?)"});
        expect("unknown repeated key warns once", parseConfig(R"({"foo":1,"foo":2,"foo":3})").warnings.size() == 2);
        for (const string path : {"denyCall", "thumb.interval", "notify[].events", "sinks[].events"}) {
            auto dot = path.find_last_of('.');
            string name = path.substr(dot == string::npos ? 0 : dot + 1);
            string parent = dot == string::npos ? "" : path.substr(0, dot);
            bool events = name == "events";
            string a = events ? "[\"down\"]" : "0", b = events ? "[\"up\"]" : "1";
            if (path == "denyCall") { a = "false"; b = "true"; }
            for (bool same : {false, true}) {
                string body = "{\"" + name + "\":" + a + ",\"" + name + "\":" + (same ? a : b) + ",\"" + name + "\":" + a + "}";
                auto r = parseConfig(parent.empty() ? body : atPath(parent, body));
                expect(path + " duplicate", r.error.empty() && r.warnings.size() == 1 && r.warnings[0].find("is given twice; the last one counts") != string::npos);
            }
        }
        for (const string text : {R"({"port":1,"port":2,"port":3})", R"({"log":{"keepDays":1,"keepDays":2}})",
                                  R"({"thumb":{"interval":0},"thumb":{"interval":0}})", R"({"notify":[{"body":"a","body":"b"}]})"})
            expect("duplicate warning " + text, parseConfig(text).warnings.size() == 1 && parseConfig(text).error.empty());
        expect("equal JSON numbers", parseConfig(R"({"thumb":{"interval":1,"interval":1.0}})").warnings.size() == 1 &&
            parseConfig(R"({"thumb":{"interval":1,"interval":1.0}})").error.empty());
        StartOptions last;
        applyConfig(parseConfig(R"({"port":1,"port":2,"port":3})").json, last, file);
        expect("last duplicate applied", last.port == 3 && last.portExplicit);
        auto duplicate = parseConfig(R"({"thumb":{"interval":0},"thumb":{"interval":1},"denyCall":true,"denyCall":false})");
        applyConfig(duplicate.json, last, file);
        expect("duplicate object and setting last counts", duplicate.error.empty() && duplicate.warnings.size() == 2 && last.thumbIntervalSec == 1 && !last.denyCall);
        auto both = parseConfig(R"({"notify":[],"sinks":[{"url":"https://example.invalid"}]})");
        StartOptions opt; applyConfig(both.json, opt, file);
        expect("notify wins", both.error.empty() && both.warnings.size() == 1 && opt.sinks.empty());
        expect("BOM and comments", parseConfig(string("\xef\xbb\xbf") + "/* config */ {\"denyCall\":false // line\n}").error.empty());
        expect("parse error", parseConfig("{").error.find("config parse error:") == 0);
        auto clean = parseConfig(atPath(string("bad\n\033") + string(200, 'x'), "false"));
        expect("clean names", clean.warnings.size() == 1 && clean.warnings[0].find('\n') == string::npos && clean.warnings[0].find('\033') == string::npos && clean.warnings[0].find('"', 1) == 101);
        {
            const string singular = "the config has a mistake in a key that refuses commands or images: ";
            const string plural = "the config has mistakes in keys that refuse commands or images: ";
            const string ending = "; see this start's log";
            auto note = [&](const string& text) { return configMistakeNote(parseConfig(text).mistakes); };
            auto names = [](const ConfigResult& result) {
                vector<string> out;
                for (const auto& mistake : result.mistakes) out.push_back(mistake.parent + mistake.key);
                return out;
            };
            for (const string key : {"denyCall", "denyRestart", "denyUpdate", "denyReboot", "monitorOnly", "noScreenshots"}) {
                for (const string parent : {"", "log", "thumb", "spool", "notify[]", "sinks[]",
                        "refuse", "refuse[]", "refuse.child", "refuse[].child", "log.refuse", "notify[].refuse"}) {
                    string prefix = parent.empty() ? "" : parent + ".";
                    string shown = prefix;
                    auto index = shown.find("[]");
                    if (index != string::npos) shown.replace(index, 2, "[0]");
                    vector<string> outerWarnings;
                    auto unknownAt = shown.find("refuse");
                    if (unknownAt != string::npos)
                        outerWarnings.push_back("\"" + shown.substr(0, unknownAt + 6) +
                            "\" is not a setting of this version; it is ignored");
                    auto expectedWarnings = [&](const string& warning) {
                        auto out = outerWarnings;
                        out.push_back(warning);
                        return out;
                    };
                    if (!parent.empty()) {
                        auto r = parseConfig(atPath(prefix + key, "false"));
                        expect("misplaced refusal " + prefix + key, r.error.empty() && r.mistakes.size() == 1 &&
                            r.mistakes[0].kind == ConfigMistakeKind::TopLevel &&
                            configMistakeNote(r.mistakes) == singular + "\"" + shown + key + "\" (belongs at the top level)" + ending);
                        expect("misplaced warning unchanged " + prefix + key, r.warnings == expectedWarnings(
                            "\"" + shown + key + "\" is not a setting of this version; it is ignored (\"" + key + "\" belongs at the top level)"));
                    }
                    for (const auto& spelling : spellings(key)) {
                        auto r = parseConfig(atPath(prefix + spelling, "false"));
                        expect("refusal hint " + prefix + spelling, r.error.empty() && r.mistakes.size() == 1 &&
                            r.mistakes[0].kind == ConfigMistakeKind::Hint &&
                            configMistakeNote(r.mistakes) == singular + "\"" + shown + spelling + "\" (did you mean \"" + key + "\"?)" + ending);
                        expect("hint warning unchanged " + prefix + spelling, r.warnings == expectedWarnings(
                            "\"" + shown + spelling + "\" is not a setting of this version; it is ignored (did you mean \"" + key + "\"?)"));
                    }
                    for (const string spelling : {"denyFoo", "DENYfoo", "d-e_N-y_foo", "_--deny", "deny"}) {
                        auto r = parseConfig(atPath(prefix + spelling, "true"));
                        expect("unknown refusal " + prefix + spelling, r.error.empty() && r.mistakes.size() == 1 &&
                            r.mistakes[0].kind == ConfigMistakeKind::Unknown &&
                            configMistakeNote(r.mistakes) == singular + "\"" + shown + spelling + "\" (not a setting; ignored)" + ending);
                        expect("unknown warning unchanged " + prefix + spelling, r.warnings == expectedWarnings(
                            "\"" + shown + spelling + "\" is not a setting of this version; it is ignored"));
                    }
                }
                for (const string values : {"false,false", "false,true", "false,true,false", "false,false,true", "true,true,true"}) {
                    string fixture = "{", value;
                    istringstream parts(values);
                    while (getline(parts, value, ',')) {
                        if (fixture.size() > 1) fixture += ",";
                        fixture += Json(key).dump() + ":" + value;
                    }
                    fixture += "}";
                    auto r = parseConfig(fixture);
                    bool different = values.find("false") != string::npos && values.find("true") != string::npos;
                    expect("duplicate finding " + key + values, r.error.empty() && r.mistakes.size() == size_t(different) &&
                        configMistakeNote(r.mistakes) == (different ? singular + "\"" + key +
                            "\" (given twice with different values; the last one counts)" + ending : ""));
                    expect("duplicate warning unchanged " + key + values, r.warnings == vector<string>{
                        "\"" + key + "\" is given twice; the last one counts"});
                }
            }
            // Container values must be classified at their end, before the last value overwrites them.
            for (const string value : {"null", "0", "\"private-value\"", "[]", "[false]", "{}", "{\"x\":1}"}) {
                auto r = parseConfig("{\"denyCall\":" + value + ",\"denyCall\":true}");
                expect("overwritten JSON value " + value, r.error.empty() && r.mistakes.size() == 1 &&
                    r.mistakes[0].kind == ConfigMistakeKind::DifferentValues);
            }
            for (const string value : {"null", "0", "\"private-value\"", "[]", "[false]", "{}", "{\"x\":1}"}) {
                auto r = parseConfig("{\"denyCall\":" + value + ",\"denyCall\":" + value + "}");
                expect("equal JSON value only warns " + value, r.mistakes.empty() && r.warnings == vector<string>{
                    "\"denyCall\" is given twice; the last one counts"});
            }
            for (const string values : {
                    R"("denyCall":1,"denyCall":1.0)",
                    R"("denyCall":9007199254740992.0,"denyCall":9007199254740992,"denyCall":9007199254740993)",
                    R"("denyCall":null,"denyCall":[],"denyCall":{"x":1})"}) {
                auto invalid = parseConfig("{" + values + "}");
                expect("non-boolean repeats need no finding " + values,
                    !invalid.error.empty() && invalid.mistakes.empty());
                auto valid = parseConfig("{" + values + ",\"denyCall\":true}");
                expect("boolean after non-boolean repeats gives one finding " + values,
                    valid.error.empty() && valid.mistakes.size() == 1 &&
                    valid.mistakes[0].kind == ConfigMistakeKind::DifferentValues);
            }
            string repeats = "{";
            while (repeats.size() < 1000000) repeats += "\"denyCall\":1,";
            repeats += "\"denyCall\":true}";
            auto beforeRepeats = chrono::steady_clock::now();
            auto repeatedValues = parseConfig(repeats);
            expect("one MB repeated refusal parsed within two seconds with one finding",
                chrono::steady_clock::now() - beforeRepeats < chrono::seconds(2) &&
                repeatedValues.error.empty() && repeatedValues.mistakes.size() == 1 &&
                repeatedValues.mistakes[0].kind == ConfigMistakeKind::DifferentValues);
            for (const string text : {
                    "{}", R"({"noScreenshot":true,"watchdogtimeout":5})",
                    R"({"noServer":true,"thumb":{"no_server":false}})",
                    R"({"args":["deny-call","denyFoo"],"cwd":"monitor_only"})",
                    R"({"args":[{"denyCall":true}],"update":[{"denyFoo":true}]})",
                    R"({"server":{"denyCall":true},"token":[{"denyFoo":true}]})",
                    R"({"denyCall":{"denyFoo":true},"noScreenshots":[{"deny-call":true}]})",
                    R"({"notify":[{"scope":{"denyCall":true},"events":[{"denyFoo":true}]}]})",
                    R"({"log":[{"denyCall":true}],"notify":[[{"denyRestart":true}]]})",
                    R"({"refuse":{"watchdogtimeout":5,"noServer":true,"port":7,"x":{"interval":1}}})"}) {
                auto r = parseConfig(text);
                expect("opaque values and negative " + text, r.mistakes.empty());
                expect("no note " + text, configMistakeNote(r.mistakes).empty());
            }
            for (const auto& key : configKeys()) {
                if (key.type == ConfigType::Object) continue;
                auto r = parseConfig(atPath(key.path, R"({"denyCall":true,"denyFoo":{"deny-call":true}})"));
                expect("wrong-type known setting remains opaque " + key.path, r.mistakes.empty() &&
                    none_of(r.warnings.begin(), r.warnings.end(), [](const string& w) {
                        return w.find("belongs at") != string::npos || w.find("did you mean") != string::npos;
                    }));
            }
            expect("unknown keys only compare refusal names", parseConfig(
                R"({"refuse":{"watchdogtimeout":5,"noServer":true,"port":7,"child":{"interval":1}}})").warnings ==
                vector<string>{"\"refuse\" is not a setting of this version; it is ignored"});
            auto unknownRepeated = parseConfig(R"({"future":{"deny-call":true,"denyFoo":false,"denyCall":true,"denyCall":false},"future":{"denyCall":true},"deny-call":{"denyFoo":true}})");
            expect("unknown findings deduplicated across duplicate objects", names(unknownRepeated) == vector<string>{
                "future.deny-call", "future.denyFoo", "future.denyCall", "deny-call", "deny-call.denyFoo"});
            auto literalPaths = parseConfig(R"({"refuse":{"a.b":{"denyCall":true},"a":{"b":{"denyCall":true}},"a[0]":{"denyCall":true},"a":[{"denyCall":true}],"deny[0]":true,"deny.Call":true}})");
            // The duplicate literal "a" above is intentional; both occurrences are inspected.
            expect("literal dots and brackets keep distinct locations", names(literalPaths) == vector<string>{
                "refuse.a.b.denyCall", "refuse.a.b.denyCall", "refuse.a[0].denyCall", "refuse.a[0].denyCall",
                "refuse.deny[0]", "refuse.deny.Call"});
            expect("literal unknown root paths do not become schema paths", names(parseConfig(
                R"({"log.dir":{"denyCall":true},"notify[0]":{"denyCall":true}})")) ==
                vector<string>{"log.dir.denyCall", "notify[0].denyCall"});
            for (const string path : {"refuse.a.b.denyCall", "refuse.a.b.c.denyCall", "refuse.a.b.c.d.denyCall"}) {
                auto r = parseConfig(atPath(path, "true"));
                bool beyond = path == "refuse.a.b.c.d.denyCall";
                expect("unknown traversal depth " + path, r.error.empty() && r.mistakes.size() == size_t(!beyond) &&
                    r.warnings.size() == size_t(beyond ? 1 : 2));
            }
            // Explicit nested arrays: atPath handles one array per component.
            for (int depth : {3, 4, 5}) {
                string fixture = R"({"denyCall":true})";
                for (int i = 1; i < depth; ++i) fixture = "[" + fixture + "]";
                auto r = parseConfig("{\"refuse\":" + fixture + "}");
                expect("array edge depth " + to_string(depth), r.error.empty() && r.mistakes.size() == size_t(depth <= 4));
            }
            for (int position : {1000, 1001}) {
                string fixture = "{\"refuse\":{";
                for (int i = 1; i < position; ++i) fixture += "\"x" + to_string(i) + "\":0,";
                fixture += R"("denyCall":true},"other":{"denyRestart":true},"log":{"denyUpdate":true}})";
                auto r = parseConfig(fixture);
                expect("unknown key budget " + to_string(position), r.error.empty() && names(r) ==
                    (position == 1000 ? vector<string>{"refuse.denyCall", "log.denyUpdate"} : vector<string>{"log.denyUpdate"}));
            }
            string hidden = "{\"refuse\":{\"a\":{\"b\":{\"c\":{\"d\":{";
            for (int i = 0; i < 1001; ++i) {
                if (i) hidden += ",";
                hidden += "\"deny" + to_string(i) + "\":true";
            }
            hidden += R"(}}}},"denyCall":true}})";
            expect("keys beyond depth do not consume key budget", names(parseConfig(hidden)) == vector<string>{"refuse.denyCall"});
            for (int count : {20, 21, 1000, 1001}) {
                string fixture = "{\"refuse\":{";
                for (int i = 0; i < count; ++i) {
                    if (i) fixture += ",";
                    fixture += "\"deny" + to_string(i) + "\":\"private-value\"";
                }
                fixture += R"(},"other":{"denyCall":true},"log":{"denyRestart":true}})";
                auto r = parseConfig(fixture);
                size_t total = min(count + 1, 1000);
                string rendered = configMistakeNote(r.mistakes);
                expect("unknown finding retention " + to_string(count), r.error.empty() && r.mistakes.size() == 21 &&
                    r.mistakes[19].additional == total - 20 && r.mistakes.back().parent == "log." &&
                    rendered.find(" and " + to_string(total + 1 - 5) + " more") != string::npos && rendered.size() < 700);
                expect("one overflow warning " + to_string(count), r.warnings.size() == 24 && r.warnings.back() ==
                    to_string(total - 20) + " more keys inside unknown objects are not settings of this version; they are ignored");
                expect("no unknown values in diagnostics", rendered.find("private-value") == string::npos &&
                    all_of(r.warnings.begin(), r.warnings.end(), [](const string& w) { return w.find("private-value") == string::npos; }));
            }
            for (int count : {20, 21}) {
                string fixture = "{\"refuse\":[";
                for (int i = 0; i < count; ++i) fixture += (i ? "," : "") + string(R"({"denyCall":true})");
                auto r = parseConfig(fixture + "]}");
                expect("exact finding boundary " + to_string(count), r.error.empty() && r.mistakes.size() == 20 &&
                    r.mistakes.back().additional == size_t(count - 20) && r.warnings.size() == size_t(count == 20 ? 21 : 22) &&
                    configMistakeNote(r.mistakes).find(" and " + to_string(count - 5) + " more") != string::npos);
            }
            string deep = R"({"denyCall":true})";
            for (int i = 0; i < 60; ++i) deep = "{\"x\":" + deep + "}";
            auto deepResult = parseConfig("{\"refuse\":" + deep + "}");
            expect("very deep unknown object stays bounded", deepResult.error.empty() && deepResult.mistakes.empty() && deepResult.warnings.size() == 1);
            string tooDeep = "{\"refuse\":" + string(10000, '[') + "0" + string(10000, ']') + "}";
            expect("existing JSON depth limit retained", parseConfig(tooDeep).unparsed);
            string large = "{\"refuse\":{";
            for (int i = 0; i < 50000; ++i) {
                if (i) large += ",";
                large += "\"ordinary" + to_string(i) + "\":0";
            }
            large += ",\"padding\":\"" + string(1000000 - large.size() - 16, 'x') + "\"}}";
            auto beforeLarge = chrono::steady_clock::now();
            auto largeResult = parseConfig(large);
            auto elapsed = chrono::steady_clock::now() - beforeLarge;
            expect("one MB unknown object stays quiet", large.size() >= 999990 && largeResult.error.empty() &&
                largeResult.mistakes.empty() && largeResult.warnings.size() == 1);
            expect("one MB unknown object parsed within two seconds", elapsed < chrono::seconds(2));
            string longParent(200000, 'p');
            string wide = "{" + Json(longParent).dump() + ":{";
            for (int i = 0; i < 40000; ++i) {
                if (i) wide += ",";
                wide += "\"ordinary" + to_string(i) + "\":0";
            }
            wide += "}}";
            auto beforeWide = chrono::steady_clock::now();
            auto wideResult = parseConfig(wide);
            expect("long ancestor does not multiply unrelated path work", wideResult.error.empty() && wideResult.mistakes.empty() &&
                wideResult.warnings.size() == 1 && chrono::steady_clock::now() - beforeWide < chrono::seconds(2));
            auto ordered = parseConfig(R"({"denyReboot":true,"deny-call":true,"log":{"denyCall":true},"denyReboot":false,"denyFoo":true,"monitor_only":true,"no-screenshots":true})");
            expect("findings follow offending occurrences", names(ordered) == vector<string>{
                "deny-call", "log.denyCall", "denyReboot", "denyFoo", "monitor_only", "no-screenshots"});
            expect("mixed reasons and plural", configMistakeNote(ordered.mistakes) == plural +
                "\"deny-call\" (did you mean \"denyCall\"?), \"log.denyCall\" (belongs at the top level), "
                "\"denyReboot\" (given twice with different values; the last one counts), "
                "\"denyFoo\" (not a setting; ignored), \"monitor_only\" (did you mean \"monitorOnly\"?) and 1 more" + ending);
            auto repeated = parseConfig(R"({"denyFoo":true,"denyFoo":false,"deny-call":true,"deny-call":true,"log":{"denyCall":true},"log":{"denyCall":false},"DENYfoo":true,"notify":[{"denyFoo":true,"denyFoo":false},{"denyFoo":true}]})");
            expect("one finding per spelling and location", names(repeated) == vector<string>{
                "denyFoo", "deny-call", "log.denyCall", "DENYfoo", "notify[0].denyFoo", "notify[1].denyFoo"});
            expect("deduplicate before name cleaning", parseConfig(R"({"deny!":true,"deny?":true})").mistakes.size() == 2);
            for (const auto& [key, cleaned] : vector<pair<string, string>>{
                    {string("deny\n\r\t\033\"\\/") + '\0', "deny????????"},
                    {"deny\xc3\xa9\xe6\x97\xa5", "deny?????"},
                    {"deny_A.z-9", "deny_A.z-9"}, {"deny[12]", "deny?12?"},
                    {"deny" + string(36, 'x'), "deny" + string(36, 'x')},
                    {"deny" + string(37, 'x'), "deny" + string(36, 'x') + "..."},
                    {"deny" + string(35, 'x') + "\xc3\xa9", "deny" + string(35, 'x') + "?..."},
                    {"deny" + string(200, 'x'), "deny" + string(36, 'x') + "..."}}) {
                expect("byte cleaning " + cleaned, note(Json{{key, "private-value"}}.dump()) ==
                    singular + "\"" + cleaned + "\" (not a setting; ignored)" + ending);
            }
            expect("only odd bytes", configMistakeNote({{"\n\"\xc3\xa9", "", ConfigMistakeKind::Unknown, ""}}) ==
                singular + "\"????\" (not a setting; ignored)" + ending);
            expect("index preserved and literal brackets cleaned", note(R"({"notify":[{}, {"deny[3]":true}]})") ==
                singular + "\"notify[1].deny?3?\" (not a setting; ignored)" + ending);
            expect("whole displayed path is bounded", note(atPath("notify[].deny" + string(80, 'x'), "true")) ==
                singular + "\"..." + string(40, 'x') + "\" (not a setting; ignored)" + ending);
            for (size_t length : {size_t(30), size_t(31), size_t(32), size_t(40), size_t(41)}) {
                string key = "deny" + string(length - 4, 'x');
                string path = "notify[0]." + key;
                string displayed = path.size() > 40 ? "..." + path.substr(path.size() - 40) : path;
                expect("parented note clipping boundary " + to_string(length), note(atPath("notify[]." + key, "true")) ==
                    singular + "\"" + displayed + "\" (not a setting; ignored)" + ending);
            }
            string longName(200, 'p');
            auto longPath = parseConfig(Json{{longName, Json{{"denyCall", "private-value"}}}}.dump());
            expect("long parent leaves refusal key visible", configMistakeNote(longPath.mistakes) ==
                singular + "\"..." + string(31, 'p') + ".denyCall\" (belongs at the top level)" + ending);
            expect("unknown warning path bounded like other warnings", longPath.warnings.size() == 2 &&
                longPath.warnings[1] == "\"" + string(100, 'p') +
                    "\" is not a setting of this version; it is ignored (\"denyCall\" belongs at the top level)");
            expect("unknown finding retains only parent tail", longPath.mistakes.size() == 1 &&
                longPath.mistakes[0].parent == string(39, 'p') + "." && longPath.mistakes[0].parentTruncated);
            for (const string& ancestor : {string(200000, 'p'), string(200, '\n') + "visible",
                    string(99, 'p') + "\xc3\xa9", string(98, 'p') + "\xe6\x97\xa5"}) {
                string fullParent = ancestor + ".[0].nested.";
                auto r = parseConfig(Json{{ancestor, Json{{"", Json::array({Json{{"nested", Json{{"deny[3]", true}}}}})}}}}.dump());
                string cleaned = refusalText(fullParent + "deny[3]");
                if (cleaned.size() > 100) {
                    size_t end = 100;
                    while (end && (static_cast<unsigned char>(cleaned[end]) & 0xc0) == 0x80) --end;
                    cleaned.resize(end);
                }
                expect("bounded parent preserves warning and note " + to_string(ancestor.size()),
                    r.error.empty() && r.mistakes.size() == 1 && r.mistakes[0].parent.size() <= 40 &&
                    r.warnings.back() == "\"" + cleaned + "\" is not a setting of this version; it is ignored" &&
                    configMistakeNote(r.mistakes) == configMistakeNote({{"deny[3]", fullParent, ConfigMistakeKind::Unknown, ""}}));
            }
            for (int count : {5, 6, 100}) {
                string fixture = "{", expected = plural;
                for (int i = 0; i < count; ++i) {
                    string key = "deny" + to_string(i);
                    if (i) fixture += ",";
                    fixture += Json(key).dump() + ":\"private-value\"";
                    if (i < 5) {
                        if (i) expected += ", ";
                        expected += "\"" + key + "\" (not a setting; ignored)";
                    }
                }
                fixture += "}";
                if (count > 5) expected += " and " + to_string(count - 5) + " more";
                auto r = parseConfig(fixture);
                expect("finding cap " + to_string(count), r.mistakes.size() == size_t(count) &&
                    configMistakeNote(r.mistakes) == expected + ending);
            }
            // A conservative bound: even five truncated names with the longest reason
            // and the largest possible decimal count fit (real duplicate keys are shorter).
            vector<ConfigMistake> longest(6, {string(100, 'x'), "", ConfigMistakeKind::DifferentValues, ""});
            string longestText = configMistakeNote(longest);
            expect("longest possible note under 700 bytes", longestText.size() +
                to_string(numeric_limits<size_t>::max()).size() - 1 < 700);
            write(file, R"({"deny-call":"private-value","denyCall":{"private-object":true},"denyCall":false})");
            StartOptions loaded;
            expect("loaded findings retained", loadConfig(file, loaded) && loaded.configMistakes.size() == 2);
            string loadedNote = configMistakeNote(loaded.configMistakes);
            expect("no values or file path in note", loadedNote.find("private-value") == string::npos &&
                loadedNote.find("private-object") == string::npos && loadedNote.find(file.string()) == string::npos &&
                loadedNote.find(temp.path.string()) == string::npos);
            expect("CLI options retain findings", parseArgs({"--monitor-only", "--no-server"}, loaded) &&
                loaded.monitorOnly && loaded.noServer && configMistakeNote(loaded.configMistakes) == loadedNote);
            write(file, "{}");
            expect("clean loaded config has no stale findings", loadConfig(file, loaded) && loaded.configMistakes.empty());
        }
        ostringstream printed;
        auto* output = cout.rdbuf(printed.rdbuf());
        printConfigTemplate();
        cout.rdbuf(output);
        expect("printed template", printed.str() == configTemplate());
        string expanded, line;
        istringstream source(configTemplate());
        while (getline(source, line)) {
            auto first = line.find_first_not_of(" \t");
            if (first != string::npos && line.compare(first, 4, "// \"") == 0) line.erase(first, 3);
            expanded += line + "\n";
        }
        for (const auto& text : {configTemplate(), expanded}) {
            auto r = parseConfig(text);
            expect("template accepted", r.error.empty() && r.warnings.empty());
            write(file, text);
            StartOptions loaded;
            expect("template loads", loadConfig(file, loaded) && loaded.configWarnings.empty());
        }
        set<string> templateKeys, currentKeys;
        collectKeys(parseConfig(expanded).json, "", templateKeys);
        for (const auto& key : configKeys()) if (key.state == ConfigState::Current) currentKeys.insert(key.path);
        expect("template key set", templateKeys == currentKeys);
        string bytes;
        expect("missing file", readConfigFile(temp.path / "missing", bytes) == "cannot read file" && bytes.empty());
        expect("directory", readConfigFile(temp.path, bytes) == "is a directory" && bytes.empty());
        for (const auto& text : {string(), string("{}\r\n"), string("{}") + string(1024 * 1024 + 1, ' ')}) {
            write(file, text);
            expect("whole file read", readConfigFile(file, bytes).empty() && bytes == text);
        }
        StartOptions large;
        expect("config over 1 MiB loads", loadConfig(file, large));
        for (const auto& text : {string("{}") + '\0' + "{broken", string("{\"app\":\"") + '\0' + "\"}",
                                string("{} // ") + '\0' + "comment"}) {
            write(file, text);
            expect("NUL bytes read unchanged", readConfigFile(file, bytes).empty() && bytes == text);
            auto result = parseConfig(bytes);
            expect("raw NUL rejected", result.error == "contains a NUL byte" && result.reason() == "parse error" && result.json.is_null());
            StartOptions nul;
            expect("NUL config does not load", !loadConfig(file, nul));
        }
        write(file, R"({"args":["a\u0000b"]})");
        StartOptions escaped;
        expect("escaped NUL loads", loadConfig(file, escaped) && escaped.appArgs == vector<string>{string("a\0b", 3)});
        for (const string name : {"notify", "sinks"}) {
            auto result = parseConfig(atPath(name + "[].events", "[]"));
            expect("empty events " + name, result.error.empty() && result.warnings == vector<string>{
                "\"" + name + "[0].events\" is empty, which means every event"});
        }
        for (const string name : {"notify", "sinks"}) {
            for (const Json& events : {Json(false), Json::array({false}), Json::array({"down", false})}) {
                Json sink = {{"url", "https://example.invalid"}, {"events", events}};
                auto result = parseConfig(Json{{name, Json::array({sink})}}.dump());
                StartOptions options;
                applyConfig(result.json, options, file);
                bool mixed = events.is_array() && events.size() == 2;
                expect(name + " malformed events warns truthfully", result.error.empty() && result.warnings.size() == 1 &&
                    result.warnings[0].find(mixed ? "only the strings count" : "which means every event") != string::npos &&
                    options.sinks.size() == 1 && options.sinks[0].events == (mixed ? vector<string>{"down"} : vector<string>{}));
            }
        }
        RefusalSettings call{{"denyCall", {true, false}}};
        for (const string key : {"denyCall", "denyRestart", "denyUpdate", "denyReboot", "monitorOnly", "noScreenshots"}) {
            Json invalid{{"denyCall", true}};
            invalid[key] = "yes";
            expect("wrong refusal covers nothing " + key, missingRefusalOptions(call, invalid).size() == 1);
            auto result = parseConfig(invalid.dump());
            expect("invalid parse returns empty JSON " + key, !result.error.empty() && result.json.is_null() &&
                missingRefusalOptions(call, result.json).size() == 1);
        }
        expect("nonobject covers nothing", missingRefusalOptions(call, Json::array()).size() == 1);
        expect("parsed refusal covers call", missingRefusalOptions(call, parseConfig(R"({"denyCall":true})").json).empty());
        for (const auto& row : vector<pair<vector<string>, string>>{
                {{"--config"}, "--config needs a value"},
                {{"--config", "one", "--config"}, "--config needs a value"}}) {
            ostringstream errors;
            auto* saved = cerr.rdbuf(errors.rdbuf());
            fs::path path;
            bool ok = configArgument(row.first, path);
            cerr.rdbuf(saved);
            expect("config argument " + row.second, !ok && errors.str() == "anchorbolt start: " + row.second + "\n");
            StartOptions invalid;
            expect("parseArgs rejects " + row.second, !parseArgs(row.first, invalid));
        }
        // The options read before parseArgs must see the same arguments as parseArgs does:
        // every option alone, and the forms that decide where an option ends.
        auto agree = [&](const vector<string>& args) {
            ostringstream errors;
            auto* saved = cerr.rdbuf(errors.rdbuf());
            StartOptions parsed;
            fs::path path, config;
            bool early = pathArgument(args, path) && configArgument(args, config), ok = parseArgs(args, parsed);
            cerr.rdbuf(saved);
            return early && ok && path == fs::path(parsed.runPath) ? path.string() : "no";
        };
        write(temp.path / "1", "fixture-token\n");
        for (const auto& [flag, value] : startFlags()) {
            vector<string> args{"-p", "first", flag};
            if (value) args.push_back(flag == "--token-file" ? (temp.path / "1").string() : "1");
            args.insert(args.end(), {"-p", "last"});
            expect("arguments are read alike after " + flag, agree(args) == "last");
        }
        expect("arguments are read alike, --path", agree({"-p", "one", "--path", "two"}) == "two");
        expect("arguments are read alike, separator", agree({"-p", "one", "--", "-p", "two", "-p"}) == "one");
        expect("arguments are read alike, no -p", agree({"--no-server", "--", "-p", "two"}).empty());
        expect("arguments are read alike, -p as a value", agree({"-p", "one", "--cwd", "-p"}) == "one" &&
            agree({"--config", "-p", "-p", "two"}) == "two" && agree({"-p", "--config", "--no-server"}) == "--config");
        for (const string flag : {"-p", "--path"}) {
            write(file, "{broken");
            ostringstream errors;
            auto* saved = cerr.rdbuf(errors.rdbuf());
            StartOptions unread, parsed;
            bool loads = loadStartConfig({"--config", file.string(), flag}, unread), parses = parseArgs({flag}, parsed);
            cerr.rdbuf(saved);
            expect(flag + " without a value reads no config", !loads && !parses &&
                errors.str().find("anchorbolt start: " + flag + " needs a value\n") == 0);
        }
        StartOptions timeout;
        expect("update timeout default", timeout.updateTimeoutSec == 0);
        for (int seconds : {45, 1800, 0, -1})
            expect("update timeout flag " + to_string(seconds),
                parseArgs({"--update-timeout", to_string(seconds)}, timeout) && timeout.updateTimeoutSec == seconds);
        fs::path selected;
        StartOptions repeated;
        expect("repeated config last counts", configArgument({"--config", "one", "--config", "two"}, selected) && selected == "two");
        expect("repeated config warns once", parseArgs({"--config", "one", "--config", "two", "--config", "three"}, repeated) &&
            repeated.configWarnings == vector<string>{"--config is given twice; the last one counts"});
        write(file, R"({"tokenFile":"missing-token"})");
        StartOptions unreadableToken;
        expect("unreadable tokenFile fails", !loadConfig(file, unreadableToken));
        expect("one config argument", configArgument({"--config", "one"}, selected) && selected == "one");
        expect("config after separator", configArgument({"--", "--config", "one", "--config"}, selected) && selected.empty());
        expect("second config after separator", configArgument({"--config", "one", "--", "--config"}, selected) && selected == "one");
        {
            ostringstream errors;
            auto* saved = cerr.rdbuf(errors.rdbuf());
            StartOptions invalid;
            bool ok = loadConfig(temp.path, invalid);
            cerr.rdbuf(saved);
            expect("load read error", !ok && errors.str() == "anchorbolt start: cannot read config " + temp.path.string() + ": is a directory\n");
        }
        constexpr int permissionChecks = 1;
#ifndef _WIN32
        if (geteuid() != 0) {
            int before = checks;
            fs::permissions(file, fs::perms::none);
            expect("unreadable file", readConfigFile(file, bytes) == "cannot read file");
            fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write);
            if (checks - before != permissionChecks) expect("permission check count", false);
        } else skip(permissionChecks, "config permissions", "not checked as root");
#else
        skip(permissionChecks, "config permissions", "POSIX only");
#endif
        constexpr int fifoChecks = 2;
#ifndef _WIN32
        {
            int before = checks;
            fs::path fifo = temp.path / "pipe";
            bool created = ::mkfifo(fifo.c_str(), 0600) == 0;
            expect("create config FIFO", created);
            if (created) {
                thread writer([&] { write(fifo, R"({"denyCall":true})"); });
                StartOptions piped;
                bool loaded = loadConfig(fifo, piped);
                writer.join();
                expect("config FIFO loads", loaded && piped.denyCall);
            }
            if (checks - before != fifoChecks) expect("FIFO check count", false);
        }
#else
        skip(fifoChecks, "config FIFO", "POSIX only");
#endif
        struct RestoreCwd {
            fs::path path = fs::current_path();
            ~RestoreCwd() { error_code ec; fs::current_path(path, ec); }
        } restore;
        fs::path current = temp.path / "current", appDir = temp.path / "selected";
        fs::create_directory(current);
        fs::create_directory(appDir);
        fs::current_path(current);
        write(current / "anchorbolt.json", "{}");
        write(appDir / "anchorbolt.json", "{}");
        write(file, R"({"app":"selected"})");
        StartOptions pathOpt;
        expect("config selects app", loadConfig(file, pathOpt) && parseArgs({}, pathOpt) && pathOpt.runPath == appDir.string());
        auto warnings = unreadConfigWarning(pathOpt.runPath, pathOpt.configPath);
        expect("selected app and current folder warn", warnings.size() == 2 &&
            warnings[0].find((appDir / "anchorbolt.json").string()) == 0 &&
            warnings[1].find((current / "anchorbolt.json").string()) == 0);
        expect("path flag overrides config app", parseArgs({"-p", current.string()}, pathOpt) && pathOpt.runPath == current.string());
        expect("same folder warns once", unreadConfigWarning(pathOpt.runPath, pathOpt.configPath).size() == 1);
        StartOptions argumentOpt;
        expect("app arguments preserved", parseArgs({"--", "-p", "elsewhere", "--config"}, argumentOpt) &&
            argumentOpt.runPath.empty() && argumentOpt.appArgs == vector<string>{"-p", "elsewhere", "--config"});
        expect("no app uses current folder", unreadConfigWarning({}, "") == unreadConfigWarning(current, ""));
        expect("relative loaded path", unreadConfigWarning({}, "anchorbolt.json").empty());
        expect("loaded app config leaves current warning", unreadConfigWarning(appDir, (appDir / "anchorbolt.json").string()).size() == 1);
        expect("loaded current config leaves app warning", unreadConfigWarning(appDir, "anchorbolt.json").size() == 1);
        expect("warning says how to use the file", unreadConfigWarning(current, "") == vector<string>{
            (current / "anchorbolt.json").string() + " is not read (config: none); to use it, pass --config " +
            (current / "anchorbolt.json").string()});
        write(appDir / "app", "fixture");
        expect("binary folder", unreadConfigWarning(appDir / "app", "") == unreadConfigWarning(appDir, ""));
        constexpr int symlinkChecks = 2;
        error_code ec;
        fs::create_directory_symlink(current, temp.path / "alias", ec);
        if (!ec) {
            int before = checks;
            expect("symlink folder warns once", unreadConfigWarning(temp.path / "alias", "").size() == 1);
            expect("symlink loaded file", unreadConfigWarning({}, (temp.path / "alias/anchorbolt.json").string()).empty());
            if (checks - before != symlinkChecks) expect("symlink check count", false);
        } else skip(symlinkChecks, "config symlinks", "no symlinks");
        skipped += startConfigSelftest(temp.path / "start", expect);
        fs::current_path(temp.path);
        write(temp.path / "app", "fixture");
        constexpr int entryChecks = 4;
#ifdef __linux__
        int entryBefore = checks;
        write(file, R"({"deny-call":true})");
        RefusalSettings settings{{"denyCall", {true, false}}};
        vector<AutostartEntry> entries{{(temp.path / "app").string(), temp.path / "entry.desktop", ""}};
        auto missing = autostartMissingOptions(settings, (temp.path / "app").string(), entries);
        expect("autostart near miss is missing setting", missing.size() == 1 && missing[0].invalidReason.empty() &&
            missing[0].options.size() == 1 && missing[0].options[0].flag == "--deny-call");
        write(file, R"({"denyCall":false,"denyCall":true})");
        expect("autostart duplicate last counts", autostartMissingOptions(settings, (temp.path / "app").string(), entries).empty());
        write(file, string("{}") + '\0' + "{broken");
        missing = autostartMissingOptions(settings, (temp.path / "app").string(), entries);
        expect("autostart NUL is parse error", missing.size() == 1 && missing[0].invalidReason == "parse error");
        write(file, string(R"({"denyCall":true})") + string(1024 * 1024 + 1, ' '));
        expect("autostart large config accepted", autostartMissingOptions(settings, (temp.path / "app").string(), entries).empty());
        if (checks - entryBefore != entryChecks) expect("entry check count", false);
#else
        skip(entryChecks, "config autostart entries", "Linux only");
#endif
    } catch (const exception& e) { expect(string("fixture exception: ") + e.what(), false); }
    cout << "config-selftest: " << checks - failed << " passed, " << failed << " failed, " << skipped << " skipped" << endl;
    return failed ? 1 : 0;
}
} // namespace startimpl
