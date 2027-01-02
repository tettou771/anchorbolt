#pragma once

// The dashboard's web files (server/dashboard/), embedded in the binary at
// build time: server/embed-dashboard.cmake writes DashboardFiles.cpp into the
// build directory (server/local.cmake runs it whenever one of them changes).

#include <cstddef>
#include <string>
#include <string_view>

namespace dashboard {

struct File {
    const char* name;  // file name in server/dashboard/, e.g. "index.html"
    // URL path of an asset (CSS, JS, icon): /assets/<stem>.<16 hex of SHA-256>.<ext>,
    // as the pages name it. Empty for a page (.html), which has its own route.
    const char* path;
    const unsigned char* data;
    size_t size;
};

extern const File kFiles[];
extern const size_t kFileCount;

// An asset's URL path by its file name; empty when there is none.
inline const char* assetPath(std::string_view name) {
    for (size_t i = 0; i < kFileCount; i++)
        if (*kFiles[i].path && name == kFiles[i].name) return kFiles[i].path;
    return "";
}

// The icons' <link> tags for a page built in C++ (apple-touch-icon: the iOS home
// screen); empty when there is no icon, so no page sends href="".
inline std::string iconLink() {
    const char* path = assetPath("favicon.svg");
    const char* touch = assetPath("apple-touch-icon.png");
    if (!*path || !*touch) return "";
    return std::string("<link rel=\"icon\" type=\"image/svg+xml\" href=\"") + path +
           "\"><link rel=\"apple-touch-icon\" href=\"" + touch + "\">";
}

} // namespace dashboard
