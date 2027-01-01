#include "ConfigKeys.h"
#include "StartInternal.h"

#include <set>

using namespace std;
using namespace tc;

namespace startimpl {
namespace {

template<class T>
ConfigKey member(const char* path, ConfigType type, T StartOptions::*field,
                 bool StartOptions::*given = nullptr) {
    return {path, type, false, ConfigState::Current,
        [=](const Json& value, StartOptions& opt, const fs::path&) {
            opt.*field = value.get<T>();
            if (given) opt.*given = true;
        }};
}
// A folder; a relative one counts from the config's folder, an empty one is not given.
ConfigKey folderKey(const char* path, string StartOptions::*field) {
    return {path, ConfigType::String, false, ConfigState::Current,
        [=](const Json& value, StartOptions& opt, const fs::path& file) {
            fs::path folder = value.get<string>();
            opt.*field = folder.empty() ? "" : (file.parent_path() / folder).string();
        }};
}
ConfigKey refusal(const char* path, bool StartOptions::*field) {
    auto key = member(path, ConfigType::Boolean, field);
    key.apply = [=](const Json& value, StartOptions& opt, const fs::path&) {
        opt.*field = value.get<bool>();
        opt.refusalSources[path].config = opt.*field;
    };
    return key;
}
string cleanKey(const string& text) {
    string out = refusalText(text);
    if (out.size() > 100) {
        size_t end = 100;
        while (end && (static_cast<unsigned char>(out[end]) & 0xc0) == 0x80) --end;
        out.resize(end);
    }
    return out;
}
string quoteKey(const string& text) { return "\"" + cleanKey(text) + "\""; }
string folded(const string& text) {
    string out;
    for (unsigned char c : text)
        if (c != '-' && c != '_') out += (c >= 'A' && c <= 'Z') ? char(c + 'a' - 'A') : char(c);
    return out;
}
string leaf(const string& path) { return path.substr(path.find_last_of('.') + 1); }
bool refusalKey(const string& name) {
    return name == "denyCall" || name == "denyRestart" || name == "denyUpdate" ||
           name == "denyReboot" || name == "monitorOnly" || name == "noScreenshots";
}
const ConfigKey* findKey(const string& path) {
    for (const auto& key : configKeys()) if (key.path == path) return &key;
    return nullptr;
}
bool accepts(ConfigType type, const Json& value) {
    switch (type) {
        case ConfigType::Any: return true;
        case ConfigType::Boolean: return value.is_boolean();
        case ConfigType::Number: return value.is_number() || value.is_boolean();   // false = 0, as ever
        case ConfigType::Integer: return value.is_number_integer();
        case ConfigType::String: return value.is_string();
        case ConfigType::Object: return value.is_object();
        case ConfigType::Array: return value.is_array();
        case ConfigType::Strings:
            return value.is_array() && all_of(value.begin(), value.end(), [](const Json& v) { return v.is_string(); });
    }
    return false;
}
string typeName(ConfigType type) {
    switch (type) {
        case ConfigType::Boolean: return "true or false";
        case ConfigType::Number: return "a number";
        case ConfigType::Integer: return "a whole number";
        case ConfigType::String: return "a string";
        case ConfigType::Object: return "an object";
        case ConfigType::Array: return "an array";
        case ConfigType::Strings: return "an array of strings";
        case ConfigType::Any: return "any value";
    }
    return "";
}
bool binFolder(const fs::path& folder) {
    string name = folder.filename().string();
#ifdef _WIN32
    for (char& c : name) c = (char)tolower((unsigned char)c);   // as the file system compares
#endif
    return name == "bin";
}
bool isLink(const fs::path& path) {
    error_code ec;
    const auto status = fs::symlink_status(path, ec);
#ifdef _WIN32
    if (status.type() == fs::file_type::junction) return true;   // is_symlink() is false for it
#endif
    return fs::is_symlink(status);
}
// A link that leads nowhere is there, too: it cannot be read.
bool isThere(const fs::path& file, error_code& ec) {
    auto status = fs::symlink_status(file, ec);
    if (fs::status_known(status)) ec.clear();
    return fs::exists(status);
}
// The folders whose anchorbolt.json counts for -p, in order: a folder itself; for a binary
// or a .app the folder it is in, then the one above a "bin". A binary inside a bundle counts
// as the .app. Only these paths lose "." and "..": the app keeps its spelling, which names
// its state folder.
vector<fs::path> configFolders(const fs::path& app) {
    error_code ec;
    fs::path folder = fs::absolute(withoutTrailingSeparator(app), ec);
    if (ec) return {};
    bool binary = folder.extension() == ".app" || !fs::is_directory(folder, ec);
    if (binary) folder = folder.parent_path();
    if (find(folder.begin(), folder.end(), "..") == folder.end()) folder = folder.lexically_normal();
    else if (auto real = fs::canonical(folder, ec); !ec) folder = real;
    if (!folder.has_filename()) folder = folder.parent_path();
    fs::path contents = folder.parent_path(), bundle = contents.parent_path();
    if (binary && folder.filename() == "MacOS" && contents.filename() == "Contents" && bundle.extension() == ".app")
        folder = bundle.parent_path();
    if (binary && binFolder(folder)) return {folder, folder.parent_path()};
    return {folder};
}
} // namespace

const vector<ConfigKey>& configKeys() {
    static const vector<ConfigKey> keys = [] {
        vector<ConfigKey> out = {
            {"app", ConfigType::String, false, ConfigState::Current,
                [](const Json& v, StartOptions& o, const fs::path& p) {
                    fs::path app = v.get<string>();
                    o.runPath = (app.is_absolute() ? app : p.parent_path() / app).string();
                    o.configApp = app.string();
                }},
            member("args", ConfigType::Strings, &StartOptions::appArgs),
            folderKey("cwd", &StartOptions::cwd),
            member("port", ConfigType::Number, &StartOptions::port, &StartOptions::portExplicit),
            refusal("denyCall", &StartOptions::denyCall),
            refusal("denyRestart", &StartOptions::denyRestart),
            refusal("denyUpdate", &StartOptions::denyUpdate),
            refusal("denyReboot", &StartOptions::denyReboot),
            refusal("monitorOnly", &StartOptions::monitorOnly),
            refusal("noScreenshots", &StartOptions::noScreenshots),
            member("noDisk", ConfigType::Boolean, &StartOptions::noDisk),
            member("mcpToken", ConfigType::Boolean, &StartOptions::mcpToken),
            member("update", ConfigType::Strings, &StartOptions::updateCmds, &StartOptions::updateCustom),
            member("grace", ConfigType::Number, &StartOptions::graceSec),
            member("watchdogTimeout", ConfigType::Number, &StartOptions::watchdogTimeoutSec),
            member("updateTimeout", ConfigType::Number, &StartOptions::updateTimeoutSec),
            {"log", ConfigType::Object, true},
            folderKey("log.dir", &StartOptions::logDir),
            member("log.keepDays", ConfigType::Number, &StartOptions::logKeepDays, &StartOptions::logKeepSet),
            {"spool", ConfigType::Object, true},
            member("spool.keepDays", ConfigType::Number, &StartOptions::spoolKeepDays),
            member("spool.maxMB", ConfigType::Number, &StartOptions::spoolMaxMB, &StartOptions::spoolMaxSet),
            {"thumb", ConfigType::Object, true},
            member("thumb.interval", ConfigType::Number, &StartOptions::thumbIntervalSec),
            member("thumb.width", ConfigType::Number, &StartOptions::thumbWidth),
            member("thumb.quality", ConfigType::Number, &StartOptions::thumbQuality),
            {"notify", ConfigType::Array, true, ConfigState::Current,
                [](const Json& v, StartOptions& o, const fs::path& p) { o.sinks = parseSinks(v, p.parent_path()); }},
            {"tokenFile", ConfigType::String, false, ConfigState::Current,
                [](const Json& v, StartOptions& o, const fs::path& p) {
                    fs::path file = p.parent_path() / fs::path(v.get<string>());
                    ifstream in(file);
                    string token;
                    if (!in || !getline(in, token)) throw runtime_error("cannot read tokenFile " + file.string());
                    while (!token.empty() && (token.back() == '\r' || token.back() == ' ')) token.pop_back();
                    o.token = token;
                }},
            {"token", ConfigType::Any, false, ConfigState::Retired,
                [](const Json&, StartOptions&, const fs::path&) {
                    cerr << "anchorbolt start: config contains a 'token' key - refusing to read it.\n"
                         << "Configs end up in git; put the token in a separate file and point\n"
                         << "'tokenFile' at it (or use the ANCHORBOLT_TOKEN env var)." << endl;
                }},
            {"server", ConfigType::Any, false, ConfigState::Retired,
                [](const Json&, StartOptions&, const fs::path&) {
                    cerr << "anchorbolt start: config's 'server' key is no longer read.\n"
                         << "The fleet URL is remembered per-install in the token file;\n"
                         << "pass --server <url> once (or --no-server) instead." << endl;
                }}
        };
        for (const char* name : {"wsPort", "wsUrl"})
            out.push_back({name, ConfigType::Any, false, ConfigState::Retired,
                [name](const Json&, StartOptions&, const fs::path&) {
                    cerr << "anchorbolt start: config key '" << name << "' is ignored (0.10.0 has no"
                            " WebSocket; commands go over HTTP to the fleet server URL)" << endl;
                }});
        auto alias = *find_if(out.begin(), out.end(), [](const ConfigKey& k) { return k.path == "notify"; });
        alias.path = "sinks";
        alias.state = ConfigState::Alias;
        out.push_back(std::move(alias));
        for (const string name : {"notify", "sinks"}) {
            auto state = name == "notify" ? ConfigState::Current : ConfigState::Alias;
            out.push_back({name + "[]", ConfigType::Object, true, state});
            for (const auto& field : sinkFields())
                out.push_back({name + "[]." + field.name, field.type, true, state});
        }
        return out;
    }();
    return keys;
}

string readConfigFile(const fs::path& path, string& text) {
    text.clear();
    try {
        error_code ec;
        if (isLink(path) && fs::status(path, ec).type() == fs::file_type::not_found)
            return "is a link whose target does not exist";
        if (fs::is_directory(path, ec)) return "is a directory";
        if (ec) return "cannot read file";
        ifstream in(path, ios::binary);
        if (!in) return "cannot read file";
        string contents;
        char buffer[8192];
        while (in) {
            in.read(buffer, sizeof(buffer));
            if (in.bad() || (in.fail() && !in.eof())) return "cannot read file";
            contents.append(buffer, static_cast<size_t>(in.gcount()));
        }
        text.swap(contents);
        return "";
    } catch (...) { return "cannot read file"; }
}

ConfigResult parseConfig(const string& text) {
    ConfigResult result;
    if (text.find('\0') != string::npos) {
        result.error = "contains a NUL byte";
        result.unparsed = true;
        return result;
    }
    set<string> warned;
    auto warn = [&](const string& id, const string& message) {
        if (warned.insert(id).second) result.warnings.push_back(message);
    };
    auto fail = [&](const string& message) { if (result.error.empty()) result.error = message; };
    set<string> found;
    auto mistake = [&](const string& key, const string& parent, ConfigMistakeKind kind,
                       const string& suggestion = "") {
        if (found.insert(parent + key).second)
            result.mistakes.push_back({key, parent, kind, suggestion});
    };
    struct RefusalSeen { bool yes = false, no = false, other = false; };
    map<string, RefusalSeen> refusalSeen;
    // Each open container keeps its path and the keys already seen in that object.
    struct Frame {
        string path, schema, key;
        bool object;
        size_t index = 0;
        set<string> seen;
        const ConfigKey* definition = nullptr;
        bool root = false;
        int unknownDepth = 0;    // 1..4; zero means known or opaque
        size_t identity = 0;     // lazy structural identity, independent of displayed punctuation
    };
    vector<Frame> stack;
    auto child = [&](bool schema) {
        if (stack.empty()) return string();
        const auto& f = stack.back();
        string parent = schema ? f.schema : f.path;
        if (!f.object) return parent + (schema ? "[]" : "[" + to_string(f.index) + "]");
        return parent + (parent.empty() ? "" : ".") + f.key;
    };
    auto knownObject = [&](const Frame& f) {
        return f.object && (f.root || (f.definition && f.definition->type == ConfigType::Object));
    };
    auto childKey = [&]() -> const ConfigKey* {
        if (stack.empty()) return nullptr;
        const auto& parent = stack.back();
        if (parent.object) {
            if (!knownObject(parent) || parent.key.find_first_of(".[]") != string::npos) return nullptr;
        } else if (!parent.definition || parent.definition->type != ConfigType::Array) return nullptr;
        return findKey(child(true));
    };
    constexpr int maxUnknownDepth = 4;
    constexpr size_t maxUnknownKeys = 1000, maxUnknownFindings = 20;
    size_t unknownKeys = 0, unknownFindings = 0, lastUnknown = 0;
    // Intern individual edges only when a match needs deduplication. Cached frame
    // identities avoid repeatedly copying a long ancestor name for its children.
    map<pair<size_t, string>, size_t> identities;
    set<size_t> unknownFound;
    auto edgeIdentity = [&](size_t parent, const Frame& frame) {
        string edge = frame.object ? "k" + frame.key : "i" + to_string(frame.index);
        auto [it, inserted] = identities.emplace(make_pair(parent, std::move(edge)), identities.size() + 1);
        return it->second;
    };
    auto checkUnknownName = [&] {
        auto& f = stack.back();
        if (!f.unknownDepth || unknownKeys >= maxUnknownKeys) return;
        ++unknownKeys;
        string name = folded(f.key);
        const char* suggestion = nullptr;
        for (const char* key : {"denyCall", "denyRestart", "denyUpdate", "denyReboot", "monitorOnly", "noScreenshots"})
            if (folded(key) == name) { suggestion = key; break; }
        if (!suggestion && name.compare(0, 4, "deny") != 0) return;
        for (size_t i = 1; i < stack.size(); ++i)
            if (!stack[i].identity) stack[i].identity = edgeIdentity(stack[i - 1].identity, stack[i - 1]);
        if (!unknownFound.insert(edgeIdentity(f.identity, f)).second) return;
        if (++unknownFindings > maxUnknownFindings) {
            ++result.mistakes[lastUnknown].additional;
            return;
        }
        // No displayed path is assembled for unrelated keys or unlisted findings.
        string parent, warningPath;
        bool parentTruncated = false;
        auto appendParent = [&](const string& part) {
            // Warnings use the cleaned front; notes use the raw tail. Keep a
            // few extra warning bytes so cleanKey can cut at a UTF-8 boundary.
            if (warningPath.size() < 104) {
                warningPath += refusalText(part);
                if (warningPath.size() > 104) warningPath.resize(104);
            }
            if (parent.size() + part.size() > 40) {
                parentTruncated = true;
                if (part.size() >= 40) parent.clear();
                else parent.erase(0, parent.size() + part.size() - 40);
            }
            parent.append(part, part.size() > 40 ? part.size() - 40 : 0, 40);
        };
        for (size_t i = 0; i + 1 < stack.size(); ++i) {
            const auto& frame = stack[i];
            if (frame.object) {
                if (i) appendParent(".");
                appendParent(frame.key);
            } else appendParent("[" + to_string(frame.index) + "]");
        }
        appendParent(".");
        if (warningPath.size() < 104) warningPath += refusalText(f.key);
        string message = quoteKey(warningPath) + " is not a setting of this version; it is ignored";
        auto kind = ConfigMistakeKind::Unknown;
        if (suggestion) {
            if (f.key == suggestion) {
                kind = ConfigMistakeKind::TopLevel;
                message += " (" + quoteKey(f.key) + " belongs at the top level)";
            } else {
                kind = ConfigMistakeKind::Hint;
                message += " (did you mean " + quoteKey(suggestion) + "?)";
            }
        }
        result.warnings.push_back(std::move(message));
        lastUnknown = result.mistakes.size();
        result.mistakes.push_back({f.key, std::move(parent), kind,
            kind == ConfigMistakeKind::Hint ? suggestion : "", 0, parentTruncated});
    };
    auto checkName = [&] {
        const auto& f = stack.back();
        if (!knownObject(f)) { checkUnknownName(); return; }
        string path = child(false);
        if (childKey()) return;
        string name = folded(f.key);
        string message = quoteKey(path) + " is not a setting of this version; it is ignored";
        if (name == "noserver") {
            warn("unknown:" + path, message + " (use the option --no-server)");
            return;
        }
        const ConfigKey *local = nullptr, *top = nullptr, *other = nullptr;
        for (const auto& key : configKeys()) {
            if (folded(leaf(key.path)) != name) continue;
            if (!local && key.path == (f.schema.empty() ? "" : f.schema + ".") + leaf(key.path)) local = &key;
            if (!top && key.path == leaf(key.path)) top = &key;
            if (!other) other = &key;
        }
        const auto* suggestion = local ? local : top ? top : other;
        if (suggestion) {
            if (!local && f.key == leaf(suggestion->path)) {
                string location = suggestion == top ? "the top level" :
                    quoteKey(suggestion->path.substr(0, suggestion->path.find_last_of('.')));
                message += " (" + quoteKey(f.key) + " belongs at " + location + ")";
            } else message += " (did you mean " + quoteKey(local ? leaf(suggestion->path) : suggestion->path) + "?)";
        }
        warn("unknown:" + path, message);
        string parent = f.path.empty() ? "" : f.path + ".";
        if (suggestion && refusalKey(suggestion->path)) {
            bool misplaced = !local && f.key == leaf(suggestion->path);
            mistake(f.key, parent, misplaced ? ConfigMistakeKind::TopLevel : ConfigMistakeKind::Hint,
                    misplaced ? "" : suggestion->path);
        } else if (name.compare(0, 4, "deny") == 0) {
            mistake(f.key, parent, ConfigMistakeKind::Unknown);
        }
    };
    // Validate the retained JSON values: duplicates have always used the last value.
    function<void(const Json&, const string&, const string&, const ConfigKey*)> validate;
    validate = [&](const Json& value, const string& path, const string& schema, const ConfigKey* key) {
        if (key && !accepts(key->type, value)) {
            string message = quoteKey(path) + " must be " + typeName(key->type) + " (got " +
                (value.is_array() || value.is_object() ? "an " : "a ") + value.type_name() + ")";
            bool ignored = key->ignoredType ||
                ((key->path == "args" || key->path == "update") && !value.is_array());
            bool events = key->path == "notify[].events" || key->path == "sinks[].events";
            if (events && value.is_array()) {
                bool strings = any_of(value.begin(), value.end(), [](const Json& v) { return v.is_string(); });
                message += "; non-string elements are ignored; " + string(strings ? "only the strings count" : "no strings remain, which means every event");
            } else if (ignored) {
                message += "; it is ignored";
                if (events) message += ", which means every event";
            }
            if (key->path == "update") message += "; to refuse updates write \"denyUpdate\": true";
            if (ignored) warn("type:" + path, message);
            else fail(message);
        }
        if (key && (key->path == "notify[].events" || key->path == "sinks[].events") &&
            value.is_array() && value.empty())
            warn("empty:" + path, quoteKey(path) + " is empty, which means every event");
        if (key && (key->path == "notify[]" || key->path == "sinks[]") && jsafe::str(value, "preset") == "uptime-kuma" &&
            value.contains("events"))
            warn("heartbeat:" + path, quoteKey(path + ".events") + " is ignored: uptime-kuma sends a heartbeat while the app is healthy");
        if (value.is_object() && (!key || key->type == ConfigType::Object)) {
            for (auto it = value.begin(); it != value.end(); ++it) {
                if (it.key().find_first_of(".[]") != string::npos) continue;
                if (it.key() == "events" && (schema == "notify[]" || schema == "sinks[]") &&
                    jsafe::str(value, "preset") == "uptime-kuma") continue;
                string childSchema = schema + (schema.empty() ? "" : ".") + it.key();
                if (const auto* childDefinition = findKey(childSchema))
                    validate(it.value(), path + (path.empty() ? "" : ".") + it.key(), childSchema, childDefinition);
            }
        } else if (key && key->type == ConfigType::Array && value.is_array()) {
            if (const auto* childDefinition = findKey(schema + "[]"))
                for (size_t i = 0; i < value.size(); ++i)
                    validate(value[i], path + "[" + to_string(i) + "]", schema + "[]", childDefinition);
        }
    };
    auto complete = [&](const string& path, const Json& value) {
        if (stack.empty()) return;
        auto& parent = stack.back();
        if (parent.object) {
            if (knownObject(parent) && !parent.seen.insert(parent.key).second)
                warn("duplicate:" + path, quoteKey(path) + " is given twice; the last one counts");
            if (parent.root && refusalKey(parent.key) && !found.count(parent.key)) {
                auto& seen = refusalSeen[parent.key];
                if (!value.is_boolean()) seen.other = true;
                else if (value.get<bool>()) seen.yes = true;
                else seen.no = true;
                if (int(seen.yes) + int(seen.no) + int(seen.other) >= 2)
                    mistake(parent.key, "", ConfigMistakeKind::DifferentValues);
            }
        } else ++parent.index;
    };
    try {
        result.json = jsafe::parseOrThrow(text, jsafe::kMaxNesting, true,
            [&](int, Json::parse_event_t event, Json& value) {
                using Event = Json::parse_event_t;
                if (event == Event::key) {
                    auto& frame = stack.back();
                    if (knownObject(frame) || (frame.unknownDepth && unknownKeys < maxUnknownKeys)) {
                        frame.key = value.get<string>();
                        checkName();
                    }
                } else if (event == Event::object_start || event == Event::array_start) {
                    const auto* definition = childKey();
                    bool root = stack.empty();
                    bool knownParent = !root && knownObject(stack.back());
                    int unknownDepth = 0;
                    if (!root && unknownKeys < maxUnknownKeys) {
                        const auto& parent = stack.back();
                        if (knownParent && !definition) unknownDepth = 1;
                        else if (parent.unknownDepth && parent.unknownDepth < maxUnknownDepth)
                            unknownDepth = parent.unknownDepth + 1;
                    }
                    // Opaque values and unknown branches do not need schema paths.
                    string path = definition || knownParent ? child(false) : "";
                    string schema = definition ? definition->path : "";
                    stack.push_back({std::move(path), std::move(schema), "", event == Event::object_start,
                        0, {}, definition, root, unknownDepth});
                } else if (event == Event::object_end || event == Event::array_end) {
                    auto frame = std::move(stack.back());
                    stack.pop_back();
                    complete(frame.path, value);
                } else if (event == Event::value)
                    complete(!stack.empty() && knownObject(stack.back()) ? child(false) : "", value);
                return true;
            });
        if (!result.json.is_object())
            result.error = string("config must be an object (got ") + result.json.type_name() + ")";
        else {
            validate(result.json, "", "", nullptr);
            if (result.json.contains("notify") && result.json.contains("sinks"))
                warn("alias:sinks", "both \"notify\" and \"sinks\" are given; \"sinks\" is ignored");
        }
    } catch (const exception& e) {
        result.error = string("config parse error: ") + e.what();
        result.unparsed = true;
    }
    if (unknownFindings > maxUnknownFindings)
        result.warnings.push_back(to_string(unknownFindings - maxUnknownFindings) +
            " more keys inside unknown objects are not settings of this version; they are ignored");
    if (!result.error.empty()) result.json = Json();
    return result;
}

string configMistakeNote(const vector<ConfigMistake>& mistakes) {
    if (mistakes.empty()) return "";
    size_t count = mistakes.size();
    for (const auto& mistake : mistakes) count += mistake.additional;
    string text = count == 1 ?
        "the config has a mistake in a key that refuses commands or images: " :
        "the config has mistakes in keys that refuse commands or images: ";
    for (size_t i = 0; i < min(mistakes.size(), size_t(5)); ++i) {
        const auto& mistake = mistakes[i];
        // Take only the displayed bytes; a long parent must not hide the key.
        size_t length = mistake.parent.size() + mistake.key.size();
        size_t start = !mistake.parent.empty() && length > 40 ? length - 40 : 0;
        string name;
        if (start < mistake.parent.size()) name = mistake.parent.substr(start, 40);
        if (name.size() < 40)
            name += mistake.key.substr(start > mistake.parent.size() ? start - mistake.parent.size() : 0, 40 - name.size());
        for (size_t j = 0; j < name.size(); ++j) {
            unsigned char c = name[j];
            bool index = start + j < mistake.parent.size() && (c == '[' || c == ']');
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-' || index))
                name[j] = '?';
        }
        if (length > 40 || mistake.parentTruncated)
            name = mistake.parent.empty() ? name + "..." : "..." + name;
        if (i) text += ", ";
        text += "\"" + name + "\" (";
        switch (mistake.kind) {
            case ConfigMistakeKind::Hint:
                text += "did you mean \"" + mistake.suggestion + "\"?";
                break;
            case ConfigMistakeKind::TopLevel: text += "belongs at the top level"; break;
            case ConfigMistakeKind::DifferentValues:
                text += "given twice with different values; the last one counts";
                break;
            case ConfigMistakeKind::Unknown: text += "not a setting; ignored"; break;
        }
        text += ")";
    }
    if (count > 5) text += " and " + to_string(count - 5) + " more";
    return text + "; see this start's log";
}

void applyConfig(const Json& json, StartOptions& opt, const fs::path& path) {
    for (const auto& key : configKeys()) {
        if (!key.apply || key.path.find("[]") != string::npos) continue;
        if (key.path == "sinks" && json.contains("notify")) continue;
        const Json* value = &json;
        istringstream parts(key.path);
        string part;
        while (getline(parts, part, '.')) {
            if (!value->is_object() || !value->contains(part)) { value = nullptr; break; }
            value = &(*value)[part];
        }
        if (value && accepts(key.type, *value)) key.apply(*value, opt, path);
    }
}

void configWarning(StartOptions& opt, const string& warning) {
    logWarning("anchorbolt") << warning;
    opt.configWarnings.push_back(warning);
}

ConfigChoice findConfig(const fs::path& app) {
    error_code ec;
    vector<fs::path> folders;
    if (app.empty()) folders.push_back(fs::current_path(ec));
    else folders = configFolders(app);
    if (ec || folders.empty()) return {{}, false, "cannot tell the current directory"};
    for (const auto& folder : folders) {
        fs::path file = folder / "anchorbolt.json";
        if (isThere(file, ec)) return {file, true, ""};
        if (ec) return {file, false, "cannot look for " + file.string() + ": " + ec.message()};
    }
    return {folders.back() / "anchorbolt.json", false, ""};   // the project, not its bin
}

vector<string> unreadConfigWarning(const fs::path& app, const string& loaded, string* inCurrent) {
    vector<string> warnings;
    vector<fs::path> seen;
    if (!loaded.empty()) seen.emplace_back(loaded);
    auto same = [](const fs::path& a, const fs::path& b) {
        error_code ec;
        if (fs::equivalent(a, b, ec) && !ec) return true;
        // Two paths of one link that leads nowhere.
        return a.filename() == b.filename() && fs::equivalent(a.parent_path(), b.parent_path(), ec) && !ec;
    };
    // The folder given, the current one, and where the binary itself is.
    vector<string> tried;
    error_code resolveError;
    fs::path binary = resolveApp(app, tried);
    if (binary.empty()) {
        fs::path trimmed = withoutTrailingSeparator(app);
        if (trimmed.string() != app.string()) binary = resolveApp(trimmed, tried);
        if (binary.empty() && isCurrentFolder(app)) binary = resolveApp({}, tried);
    }
    vector<fs::path> folders;
    if (!app.empty()) folders = configFolders(app);
    const fs::path current = fs::current_path(resolveError);
    folders.push_back(current);
    if (!binary.empty()) {
        for (const auto& path : {binary, fs::weakly_canonical(binary, resolveError)}) {
            folders.push_back(path.parent_path());
            if (path.empty()) continue;
            for (const auto& folder : configFolders(path)) folders.push_back(folder);
        }
    }
    for (const auto& folder : folders) {
        if (folder.empty()) continue;
        error_code ec;
        fs::path file = folder / "anchorbolt.json";
        if (!isThere(file, ec)) continue;
        if (any_of(seen.begin(), seen.end(), [&](const fs::path& other) { return same(file, other); })) continue;
        seen.push_back(file);
        auto warning = [](const string& file, const string& config) {
            return file + " is not read (config: " + config + "); to use it, pass --config " + file;
        };
        warnings.push_back(warning(file.string(), loaded.empty() ? "none" : loaded));
        if (inCurrent && !current.empty() && same(file, current / "anchorbolt.json"))
            *inCurrent = warning(refusalText(file.string()), loaded.empty() ? "none" : refusalText(loaded));
    }
    return warnings;
}

} // namespace startimpl
