// =============================================================================
// anchorbolt-server serve — dashboard files (embedded)
// =============================================================================

#include "ServeInternal.h"

#include "Serve.h"
#include "DashboardFiles.h"
#include "HostCheck.h"
#include "HttpAuth.h"
#include "StoreLimits.h"
#include "MessageLimit.h"
#include "OAuth.h"
#include "Oidc.h"
#include "ScheduledHours.h"
#include "Token.h"
#include "common/Control.h"
#include "common/MessageText.h"

#include <TrussC.h>
#include <impl/httplib.h>

#include <functional>
#include <future>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <limits>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>

#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/select.h>
#include <sys/stat.h>
#endif

#include "common/DataDir.h"
#include "common/Sink.h"
#include "common/JsonSafe.h"
#include "common/FileUtil.h"
#include "common/Secret.h"
#include "Lz4File.h"
#include "common/Records.h"
#include "common/Proto.h"
#include "common/Frames.h"
#include "common/Version.h"
#include "common/RemoteDesktopIds.h"
#include <tcxCurl.h>    // sink test button: one direct delivery, outcome reported

using namespace std;
using namespace tc;
namespace fs = std::filesystem;

namespace serveimpl {


// Dashboard: server/dashboard/ (index.html, dashboard.css, dashboard.js),
// embedded at build time (DashboardFiles.h); nothing loads from elsewhere.
// Polls /api/apps and refreshes each card's thumbnail whenever its upload
// sequence changes. Clicking a card opens a detail view: live thumbnail,
// app-published status values, time-series graphs (fps / memory / mode=graph
// customs, fed by /api/history), and custom statusImage streams.
// A page by its file name; null when there is none.
const dashboard::File* dashboardPage(const string& name) {
    for (size_t i = 0; i < dashboard::kFileCount; i++)
        if (!*dashboard::kFiles[i].path && name == dashboard::kFiles[i].name) return &dashboard::kFiles[i];
    return nullptr;
}

// An asset (CSS, JS) by its URL path, /assets/<stem>.<hash>.<ext>; null when
// there is none.
const dashboard::File* dashboardAsset(const string& path) {
    for (size_t i = 0; i < dashboard::kFileCount; i++)
        if (*dashboard::kFiles[i].path && path == dashboard::kFiles[i].path) return &dashboard::kFiles[i];
    return nullptr;
}

// The pages' Content Security Policy: scripts, styles, images, fetches and
// workers from this server only, no inline script or style (the files carry
// none), no plugins, frames, base or foreign form targets. blob: images
// are the live view's frames; data: images the tool console's image results
// (a Screenshot download is an a[download] link, which img-src does not
// govern).
// Trusted Types: no string reaches an HTML or script sink (innerHTML and
// the like); the script builds its DOM with DOM calls and <template>s.
const char* kDashboardCsp =
    "default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self' blob: data:; "
    "connect-src 'self'; worker-src 'self'; frame-ancestors 'none'; base-uri 'none'; "
    "form-action 'self'; require-trusted-types-for 'script'";

void replyDashboardFile(httplib::Response& res, const dashboard::File& f) {
    string name = f.name;
    auto ends = [&](const char* sfx) {
        size_t n = strlen(sfx);
        return name.size() > n && name.compare(name.size() - n, n, sfx) == 0;
    };
    const char* type = ends(".css")  ? "text/css; charset=utf-8"
                     : ends(".js")   ? "text/javascript; charset=utf-8"
                     : "text/html; charset=utf-8";
    // X-Content-Type-Options comes with every reply (post-routing handler).
    if (*f.path) {
        // An asset's path names its content: a new build serves new bytes
        // under a new path, which the page it comes with names.
        res.set_header("Cache-Control", "public, max-age=31536000, immutable");
    } else {
        // A page is fetched again each time, so after an upgrade it names
        // the new assets at once.
        res.set_header("Cache-Control", "no-cache");
        res.set_header("Content-Security-Policy", kDashboardCsp);
        res.set_header("Cross-Origin-Opener-Policy", "same-origin");
        res.set_header("Referrer-Policy", "no-referrer");
        res.set_header("X-Frame-Options", "DENY");
    }
    res.set_content(reinterpret_cast<const char*>(f.data), f.size, type);
}

} // namespace serveimpl
