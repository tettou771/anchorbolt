#pragma once

#include "common/E2E.h"
#include <TrussC.h>
#include <impl/httplib.h>
#include <filesystem>
#include <mutex>

namespace e2estate {

bool validTenantId(const std::string& id);
struct Chain {
    std::string tenantId;
    tc::Json entries = tc::Json::array(), summary = tc::Json::array();
    std::vector<e2e::TenantPublic> keys;
    std::vector<e2e::Key32> hashes;
    std::vector<size_t> replacedByReset;
    std::optional<size_t> newestReset;
    bool on = false;
    uint64_t generation = 0;
};
struct Applied {
    std::optional<Chain> state;
    std::string reason;
};
// Pure transition, shared by requests and replay. nowMs is entry.atMs on replay.
Applied apply(const Chain& chain, const tc::Json& entry, int64_t nowMs);
void error(httplib::Response& res, int status, const std::string& code,
           const std::string& detail = "");
// Called by both the pre-body gate and handler. GET also requires a session.
bool authorize(const std::string& dataDir, const std::string& credential,
               bool write, httplib::Response& res);

class Store {
public:
    Store(const std::filesystem::path& dataDir, bool preview, const std::string& tenantId);
    void announce() const;
    tc::Json get();
    // Returns GET plus changed, or an error object with status set.
    tc::Json post(bool enable, const tc::Json& body, const std::string& by,
                  int64_t nowMs, int& status);
private:
    mutable std::mutex mutex_;
    std::filesystem::path file_;
    Chain chain_;
    bool preview_, unreadable_ = false, syncOwed_ = false;
    std::string configuredId_;
    tc::Json view() const;
    bool tenantId();
    std::string save(const Chain& next);
    std::string confirm();
};
int cmdSelftest(const std::vector<std::string>& args);
} // namespace e2estate
