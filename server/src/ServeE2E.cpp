#include "ServeE2E.h"
#include "Token.h"
#include "common/FileUtil.h"
#include "common/JsonSafe.h"
#include <algorithm>
#include <cerrno>
#include <fstream>

using namespace std;
using namespace tc;
namespace fs = filesystem;

namespace e2estate {
namespace {
bool integer(const Json& j, const char* key) {
    auto it = j.find(key);
    return it != j.end() && it->is_number_integer() &&
           (!it->is_number_unsigned() || it->get<uint64_t>() <= uint64_t(INT64_MAX));
}
string id(const e2e::TenantPublic& key) { return e2e::hex(e2e::keyId(key)); }
string message(const string& code) {
    if (code == "bad_keys") return "Provide valid tenant public keys.";
    if (code == "already_on") return "Encryption is already on with another key.";
    if (code == "needs_statement") return "Provide a signed rotation to a new key.";
    if (code == "bad_statement") return "Provide a valid encoded rotation or off statement.";
    if (code == "wrong_tenant") return "The statement belongs to another tenant.";
    if (code == "not_from_head") return "The statement must come from an allowed key.";
    if (code == "old_generation") return "Sign a statement with a higher generation.";
    if (code == "generation_step_too_large") return "Increase the generation by at most " + to_string(kGenerationStep) + ".";
    if (code == "chain_full") return "The chain already contains " + to_string(kMaxEntries) + " entries.";
    if (code == "shortcut_used") return "This earlier key has already signed a shortcut to the current head.";
    if (code == "generation_too_high") return "The generation must be below 4294967296.";
    if (code == "key_used_before") return "Choose a key that has not appeared in this chain.";
    if (code == "expired") return "Sign an off statement with a valid lifetime and current time.";
    if (code == "bad_signature") return "The statement did not pass signature verification.";
    if (code == "tenant_id_changed") return "Make the keys using the current tenant id.";
    if (code == "not_supported") return "Deleting existing records is not supported.";
    if (code == "not_available") return "First enable requires the e2e preview switch.";
    if (code == "sign_in_required") return "Sign in with a dashboard session.";
    if (code == "forbidden") return "An admin who sees every app is required.";
    if (code == "unreadable") return "The encryption chain cannot be read and must be restored.";
    if (code == "not_confirmed") return "The change is visible but its directory flush must be retried.";
    if (code == "could_not_save") return "The encryption chain could not be saved.";
    if (code == "server_error") return "The server could not complete this request.";
    return "Provide the required JSON fields with their expected types.";
}
Json failure(int& status, int http, const string& code) {
    status = http;
    return {{"error", code}, {"message", message(code)}};
}
// The server does not check how recent the sign-in is. This reports no check
// and never blocks a request or claims that a check was performed.
string signInCheck() { return "not_checked"; }
bool syncDirectory(const fs::path& path) {
    if (fileutil::syncPath(path, true)) return true;
#ifdef _WIN32
    return false;
#else
    return errno == EINVAL || errno == ENOTSUP || errno == EOPNOTSUPP;
#endif
}
bool readFile(const fs::path& path, string& text) {
    ifstream in(path, ios::binary);
    if (!in) return false;
    text.assign(istreambuf_iterator<char>(in), istreambuf_iterator<char>());
    return !in.bad();
}
}

bool validTenantId(const string& id) {
    return !id.empty() && id.size() <= 64 && all_of(id.begin(), id.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
    });
}

string applyTo(Chain& chain, const Json& entry, int64_t nowMs) {
    if (!validTenantId(chain.tenantId) || !entry.is_object() || !integer(entry, "atMs") ||
        !entry.contains("by") || !entry["by"].is_string()) return "bad_statement";
    if (chain.entries.size() >= kMaxEntries) return "chain_full";
    string type = jsafe::str(entry, "type");
    Json row = {{"type", type}, {"atMs", entry["atMs"]}, {"by", entry["by"]}};
    auto addKey = [&](const e2e::TenantPublic& key, const e2e::Key32& hash) {
        chain.keys.push_back(key);
        chain.hashes.push_back(hash);
        chain.on = true;
        chain.shortcuts.clear();
    };
    if (type == "enable" || type == "reset") {
        if (type == "enable" && !chain.keys.empty()) return chain.on ? "already_on" : "needs_statement";
        if (type == "reset" && chain.keys.empty()) return "needs_statement";
        auto bytes = e2e::base64urlDecode(jsafe::str(entry, "keys"));
        auto key = bytes ? e2e::decodeKeys(chain.tenantId, *bytes) : nullopt;
        if (!key) return "bad_keys";
        auto hash = e2e::tenantKeyHash(*key);
        if (!hash) return "bad_keys";
        if (find(chain.hashes.begin(), chain.hashes.end(), *hash) != chain.hashes.end()) return "key_used_before";
        if (type == "reset") {
            if (!jsafe::boolean(entry, "unsigned") || !integer(entry, "generation") ||
                jsafe::u64(entry, "generation", UINT64_MAX) != chain.generation) return "old_generation";
            row["fromKeyId"] = id(chain.keys.back());
            row["unsigned"] = true;
            chain.replacedByReset.push_back(chain.keys.size() - 1);
            chain.newestReset = chain.keys.size();
        }
        addKey(*key, *hash);
    } else if (type == "rotation" || type == "off") {
        auto bytes = e2e::base64urlDecode(jsafe::str(entry, "statement"));
        if (!bytes) return "bad_statement";
        auto rotation = type == "rotation" ? e2e::decodeRotation(*bytes) : nullopt;
        auto off = type == "off" ? e2e::decodeOff(*bytes) : nullopt;
        if (!rotation && !off) return "bad_statement";
        if ((rotation ? rotation->tenantId : off->tenantId) != chain.tenantId) return "wrong_tenant";
        uint64_t generation = rotation ? rotation->generation : off->generation;
        if (generation >= (1ULL << 32)) return "generation_too_high";
        if (generation <= chain.generation) return "old_generation";
        if (generation - chain.generation > kGenerationStep) return "generation_step_too_large";
        auto from = rotation ? rotation->fromHash : off->fromHash;
        auto found = find(chain.hashes.begin(), chain.hashes.end(), from);
        if (found == chain.hashes.end()) return "not_from_head";
        size_t index = size_t(found - chain.hashes.begin());
        bool shortcut = index + 1 != chain.keys.size();
        e2e::Holder holder;
        holder.generation = chain.generation;
        holder.maxGenerationStep = kGenerationStep;
        holder.seenKeys = chain.hashes;
        holder.nowMs = nowMs;
        if (rotation) {
            e2e::TenantPublic key{chain.tenantId, rotation->newKem, rotation->newSig};
            auto decoded = e2e::decodeKeys(chain.tenantId, e2e::encodeKeys(key));
            if (!decoded) return "bad_keys";
            auto hash = e2e::tenantKeyHash(key);
            if (!hash) return "bad_keys";
            if (shortcut) {
                if (e2e::encodeKeys(key) != e2e::encodeKeys(chain.keys.back())) return "not_from_head";
                if (chain.newestReset && index < *chain.newestReset &&
                    find(chain.replacedByReset.begin(), chain.replacedByReset.end(), index) == chain.replacedByReset.end())
                    return "not_from_head";
                if (find(chain.shortcuts.begin(), chain.shortcuts.end(), index) != chain.shortcuts.end())
                    return "shortcut_used";
                holder.seenKeys.clear();
            } else if (find(chain.hashes.begin(), chain.hashes.end(), *hash) != chain.hashes.end())
                return "key_used_before";
            if (!e2e::verifyRotation(*bytes, chain.keys[index], holder)) return "bad_signature";
            if (shortcut) { row["shortcut"] = true; chain.shortcuts.push_back(index); }
            else addKey(key, *hash);
        } else {
            if (shortcut) return "not_from_head";
            if (off->timeMs <= 0 || off->expiresMs <= off->timeMs ||
                uint64_t(off->expiresMs) - uint64_t(off->timeMs) > uint64_t(e2e::kOffMaxLifetimeMs) ||
                (off->timeMs > nowMs && uint64_t(off->timeMs) - uint64_t(nowMs) > uint64_t(e2e::kOffMaxAheadMs)) ||
                nowMs >= off->expiresMs) return "expired";
            if (!e2e::verifyOff(*bytes, chain.keys[index], holder)) return "bad_signature";
            chain.on = false;
            row["expiresMs"] = off->expiresMs;
        }
        chain.generation = generation;
        row["fromKeyId"] = id(chain.keys[index]);
    } else return "bad_statement";
    row["toKeyId"] = id(chain.keys.back());
    row["generation"] = chain.generation;
    chain.entries.push_back(entry);
    chain.summary.push_back(row);
    return "";
}

Applied apply(const Chain& chain, const Json& entry, int64_t nowMs) {
    Chain next = chain;
    string reason = applyTo(next, entry, nowMs);
    if (!reason.empty()) return {nullopt, reason};
    return {std::move(next), ""};
}

string replay(Chain& chain, const Json& entries) {
    if (!entries.is_array()) return "bad_statement";
    for (const auto& entry : entries) {
        string reason = applyTo(chain, entry, jsafe::i64(entry, "atMs"));
        if (!reason.empty()) return reason;
    }
    return "";
}

void error(httplib::Response& res, int status, const string& code, const string& detail) {
    Json result = failure(res.status, status, code);
    if (!detail.empty()) result["message"] = detail;
    res.set_content(result.dump(), "application/json");
}
bool authorize(const string& dataDir, const string& credential, bool write, httplib::Response& res, bool* admin) {
    if (admin) *admin = false;
    if (!token::signInRequired(dataDir)) { error(res, 403, "sign_in_required"); return false; }
    bool unreadable = false;
    auto op = token::verifyOperator(dataDir, credential, &unreadable);
    if (unreadable) { error(res, 500, "server_error"); return false; }
    if (!op) { error(res, 401, "sign_in_required"); return false; }
    if (credential.rfind("os-", 0) != 0) { error(res, 403, "sign_in_required"); return false; }
    if (token::roleRank(op->role) < (write ? 3 : 1) ||
        (write && (op->scopeInvalid || !op->scope.empty()))) {
        error(res, 403, "forbidden"); return false;
    }
    if (admin) *admin = token::roleRank(op->role) >= 3;
    return true;
}

Store::Store(const fs::path& dataDir, bool preview, const string& tenantId)
    : file_(dataDir / "state" / "e2e" / "chain.json"), preview_(preview), configuredId_(tenantId) {
    error_code ec;
    auto st = fs::symlink_status(file_, ec);
    if (st.type() == fs::file_type::not_found && (!ec || ec == errc::no_such_file_or_directory)) {
        chain_.tenantId = tenantId;
        return;
    }
    unreadable_ = true;
    if (ec || !fs::is_regular_file(st)) return;
    string text;
    if (!readFile(file_, text)) return;
    Json j = jsafe::parse(text);
    if (!j.is_object() || !integer(j, "v") || jsafe::i64(j, "v") != 1 ||
        !validTenantId(jsafe::str(j, "tenantId")) || !j.contains("entries") ||
        !j["entries"].is_array() || j["entries"].empty()) return;
    Chain loaded;
    loaded.tenantId = jsafe::str(j, "tenantId");
    if (!replay(loaded, j["entries"]).empty()) return;
    chain_ = std::move(loaded);
    unreadable_ = false;
    syncOwed_ = true;   // A restarted retry also confirms the directory entry.
}

void Store::announce() const {
    lock_guard<mutex> lock(mutex_);
    if (unreadable_) { logError("anchorbolt") << file_.string() << ": unreadable E2E chain"; return; }
    if (!chain_.keys.empty() && !configuredId_.empty() && configuredId_ != chain_.tenantId)
        logWarning("anchorbolt") << "--e2e-tenant-id differs from the chain; using " << chain_.tenantId;
    if (preview_ || !chain_.keys.empty())
        logNotice("anchorbolt") << "E2E state: " << (chain_.keys.empty() ? "none" : chain_.on ? "on" : "off")
            << (chain_.keys.empty() ? "" : " " + e2e::pairingCode(chain_.keys.back()));
}

bool Store::tenantId() {
    if (!chain_.tenantId.empty() || !preview_ || unreadable_) return true;
    uint8_t random[16];
    if (!e2e::randomBytes(random, sizeof(random))) return false;
    string text = e2e::base32(random, sizeof(random));
    for (char& c : text) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    chain_.tenantId = "self-" + text;
    return true;
}
Json Store::view(bool operators) const {
    Json j = {{"state", unreadable_ ? "unreadable" : chain_.keys.empty() ? "none" : chain_.on ? "on" : "off"},
              {"canEnable", preview_ && !unreadable_ && chain_.keys.empty()},
              {"generation", chain_.generation}, {"chain", chain_.summary},
              {"entriesUsed", chain_.entries.size()}, {"entriesMax", kMaxEntries},
              {"signInCheck", signInCheck()}};
    if (!operators) for (auto& row : j["chain"]) row.erase("by");
    if (!chain_.tenantId.empty()) j["tenantId"] = chain_.tenantId;
    if (!chain_.keys.empty()) j["head"] = {{"keys", e2e::base64url(e2e::encodeKeys(chain_.keys.back()))},
                                          {"keyId", id(chain_.keys.back())}};
    return j;
}
Json Store::get(bool operators) {
    lock_guard<mutex> lock(mutex_);
    tenantId();
    return view(operators);
}
string Store::confirm() {
    if (!syncOwed_) return "";
    // Flush e2e/ and state/: the first creation of e2e/ must survive a crash.
    for (const auto& path : {file_.parent_path(), file_.parent_path().parent_path()}) {
        if (!syncDirectory(path)) {
            logWarning("anchorbolt") << path.string() << ": E2E change is saved but not confirmed";
            return "not_confirmed";
        }
    }
    syncOwed_ = false;
    return "";
}
string Store::save(const Chain& next) {
    if (!token::createRegistryDir(file_.parent_path().parent_path()) ||
        !token::createRegistryDir(file_.parent_path())) return "could_not_save";
    Json j = {{"v", 1}, {"tenantId", next.tenantId}, {"entries", next.entries}};
#ifdef _WIN32
    // writeDurable flushes the file and replaces it with MOVEFILE_WRITE_THROUGH.
    if (!fileutil::writeDurable(file_, j.dump(2) + "\n")) return "could_not_save";
#else
    if (!fileutil::writeAtomic(file_, j.dump(2) + "\n", true)) return "could_not_save";
#endif
    chain_ = next;
    syncOwed_ = true;
    string reason = confirm();
    const auto& last = chain_.entries.back();
    logNotice("anchorbolt") << "E2E " << jsafe::str(last, "type") << " by " << jsafe::str(last, "by")
                           << ": " << e2e::pairingCode(chain_.keys.back());
    return reason;
}
Json Store::post(bool enable, const Json& body, const string& by, int64_t nowMs, int& status) {
    lock_guard<mutex> lock(mutex_);
    status = 200;
    if (unreadable_) return failure(status, 500, "unreadable");
    if (enable && !preview_ && chain_.keys.empty()) return failure(status, 403, "not_available");
    if (!body.is_object()) return failure(status, 400, "bad_request");
    Json entry = {{"atMs", nowMs}, {"by", by}};
    bool duplicate = false;
    if (enable) {
        if (!tenantId()) return failure(status, 500, "could_not_save");
        if (!body.contains("deleteBefore") || !body["deleteBefore"].is_boolean())
            return failure(status, 400, "bad_request");
        if (jsafe::boolean(body, "deleteBefore")) return failure(status, 501, "not_supported");
        if (!body.contains("tenantId") || !body["tenantId"].is_string()) return failure(status, 400, "bad_request");
        if (jsafe::str(body, "tenantId") != chain_.tenantId) return failure(status, 409, "tenant_id_changed");
        auto bytes = e2e::base64urlDecode(jsafe::str(body, "keys"));
        if (!bytes || !e2e::decodeKeys(chain_.tenantId, *bytes)) return failure(status, 400, "bad_keys");
        if (!chain_.keys.empty() && !chain_.on) return failure(status, 409, "needs_statement");
        duplicate = !chain_.keys.empty() && *bytes == e2e::encodeKeys(chain_.keys.back());
        entry["type"] = "enable";
        entry["keys"] = jsafe::str(body, "keys");
    } else {
        string statement = jsafe::str(body, "statement");
        auto bytes = e2e::base64urlDecode(statement);
        if (!bytes) return failure(status, 400, "bad_statement");
        if (e2e::decodeRotation(*bytes)) entry["type"] = "rotation";
        else if (e2e::decodeOff(*bytes)) entry["type"] = "off";
        else return failure(status, 400, "bad_statement");
        entry["statement"] = statement;
        duplicate = !chain_.entries.empty() && jsafe::str(chain_.entries.back(), "statement") == statement;
    }
    if (duplicate) {
        string reason = confirm();
        if (!reason.empty()) return failure(status, 500, reason);
    } else {
        auto result = apply(chain_, entry, nowMs);
        if (!result.state) {
            bool malformed = result.reason == "bad_statement" || result.reason == "bad_keys" || result.reason == "generation_too_high";
            return failure(status, malformed ? 400 : 409, result.reason);
        }
        string reason = save(*result.state);
        if (!reason.empty()) return failure(status, 500, reason);
    }
    Json result = view(true);
    result["changed"] = !duplicate;
    return result;
}
} // namespace e2estate
