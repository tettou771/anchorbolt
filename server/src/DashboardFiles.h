#pragma once

// The dashboard's web files (server/dashboard/), embedded in the binary at
// build time: server/embed-dashboard.cmake writes DashboardFiles.cpp into the
// build directory (server/local.cmake runs it whenever one of them changes).

#include <cstddef>

namespace dashboard {

struct File {
    const char* name;  // file name in server/dashboard/, e.g. "index.html"
    // URL path of an asset (CSS, JS): /assets/<stem>.<16 hex of SHA-256>.<ext>,
    // as the pages name it. Empty for a page (.html), which has its own route.
    const char* path;
    const unsigned char* data;
    size_t size;
};

extern const File kFiles[];
extern const size_t kFileCount;

} // namespace dashboard
