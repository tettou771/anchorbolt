#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace osrandom {

// OS CSPRNG only. On failure the whole buffer is zeroed; no other source is used.
bool fill(void* buf, std::size_t n);
struct Unavailable : std::runtime_error { using runtime_error::runtime_error; };
void fillOrThrow(void* buf, std::size_t n);
// Uniform in [0, bound), by rejection sampling. bound must be at least 1.
std::uint32_t uniform(std::uint32_t bound);
bool uniform(std::uint32_t bound, std::uint32_t& out);
std::string hex(std::size_t nBytes);
bool selfCheck(std::string& why);
int cmdSelftest(const std::vector<std::string>& args);

} // namespace osrandom
