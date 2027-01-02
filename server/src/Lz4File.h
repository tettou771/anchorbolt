#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

// Old daily JSONL files on the fleet server are stored as `<name>.jsonl.lz4`:
// the standard LZ4 frame format (readable with `lz4cat`), written by hand
// around TrussC's LZ4 block codec (tc/utils/tcCompress.h).
//
// A day may also have a plain `<name>.jsonl` next to its `.lz4`: rows that
// arrived for that day after it was compressed (a venue resending a backlog).
// The next retention pass folds them into the `.lz4` as one more frame
// (concatenated frames are a valid LZ4 stream). Readers use readDay(), which
// returns both parts as one text, or eachLine().

namespace lz4file {

// Append one LZ4 frame holding `data` to `out`. Never fails for inputs that
// fit in memory; returns false only if the block codec reports an error.
bool appendFrame(std::string& out, const std::string& data);

// Decode every frame in `in` and append the content to `out`. When
// `lastFrameAt` is given it receives the offset in `out` where the content of
// the last frame begins. Returns false on a malformed stream (what decoded
// before the error is kept in `out`). Frames written by the stock `lz4` tool
// are accepted as long as their blocks are independent.
bool decode(const std::string& in, std::string& out, std::size_t* lastFrameAt = nullptr);

// The whole content of a day: `<plain>.lz4` (if any) followed by `<plain>`
// (if any). `plain` is the `.jsonl` path. Safe against a concurrent packDay()
// without holding its lock (see Lz4File.cpp).
std::string readDay(const std::filesystem::path& plain);

// The same text line by line, without the empty lines, holding a few
// blocks (4 MB) at most however large the day is. A line over kMaxLine, which
// is more than serve takes in one request, is left out. Returns the size of the text.
constexpr std::size_t kMaxLine = 16 * 1024 * 1024;
std::uint64_t eachLine(const std::filesystem::path& plain, const std::function<void(std::string_view)>& line);

// The last `lines` lines of a day, at most maxBytes of them (but always the
// last one). Of a plain day only the end is read.
std::vector<std::string> lastLines(const std::filesystem::path& plain, std::size_t lines, std::size_t maxBytes);

// True if the day has any stored content (plain or packed).
bool dayExists(const std::filesystem::path& plain);

struct PackStats {
    int files = 0;
    std::uintmax_t before = 0;   // plain bytes folded in
    std::uintmax_t after = 0;    // bytes those rows take in the .lz4
};

// Fold `<plain>` into `<plain>.lz4` (creating it) and remove `<plain>`.
// The caller holds the lock of the code that appends to `plain`. Returns
// false (and logs) if the day could not be packed; it is then left as it was.
bool packDay(const std::filesystem::path& plain, PackStats& st);

} // namespace lz4file
