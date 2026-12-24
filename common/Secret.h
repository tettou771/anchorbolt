#pragma once

#include "OsRandom.h"
#include <string>

namespace secret {

// 32 bytes from the OS source via osrandom, as 64 lowercase hex digits.
// Throws osrandom::Unavailable when unavailable; no other source is used.
// The source of every minted token (serve) and of secrets that are never
// stored hashed, such as the per-launch app MCP token of `start --mcp-token`.
inline std::string mint() {
    return osrandom::hex(32);
}

} // namespace secret
