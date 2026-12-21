#pragma once

#include <cstdint>
#include <random>
#include <string>

namespace secret {

// 32 random bytes from the OS CSPRNG as 64 lowercase hex digits, no prefix.
// The source of every minted token (serve) and of secrets that are never
// stored hashed, such as the per-launch app MCP token of `start --mcp-token`.
inline std::string mint() {
    std::random_device rd;  // /dev/urandom-backed on POSIX
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (int i = 0; i < 8; ++i) {
        uint32_t v = rd();
        for (int j = 28; j >= 0; j -= 4) out.push_back(hex[(v >> j) & 0xF]);
    }
    return out;
}

} // namespace secret
