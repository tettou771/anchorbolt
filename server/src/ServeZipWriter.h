#pragma once

// ZIP writer for the log download (GET /api/logdownload/<id>).

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace serveimpl {

using namespace std;

// Minimal ZIP writer (STORE / no compression) that passes the archive on as it
// is made. The payload is logs + already-compressed JPEGs, so deflate would buy
// almost nothing and a real zip library would be a heavy dependency — a stored
// archive opens on every OS. An entry's size and CRC stand in front of it, so
// they are known before its data is written. ZIP64 fields are used only past the
// limits of a plain archive (4 GB, 65,535 entries). Every call is false once
// `write` was.
class ZipWriter {
public:
    // The limits are parameters for the selftest.
    explicit ZipWriter(function<bool(string_view)> write, uint64_t maxBytes = 0xFFFFFFFFu, size_t maxEntries = 0xFFFF)
        : write_(std::move(write)), maxBytes_(maxBytes), maxEntries_(maxEntries) {}

    // The CRC of data that follows data with CRC `before`.
    static uint32_t crc32(string_view data, uint32_t before = 0) {
        static const array<uint32_t, 256> table = [] {
            array<uint32_t, 256> t{};
            for (uint32_t i = 0; i < 256; i++) {
                uint32_t c = i;
                for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
                t[i] = c;
            }
            return t;
        }();
        uint32_t c = before ^ 0xFFFFFFFFu;
        for (unsigned char ch : data) c = table[(c ^ ch) & 0xFF] ^ (c >> 8);
        return c ^ 0xFFFFFFFFu;
    }

    // begin(), then the data of exactly that size and CRC with data().
    bool begin(const string& name, uint32_t crc, uint64_t size) {
        Ent e{name, crc, size, at_};
        bool large = size >= maxBytes_;
        string b;
        put32(b, 0x04034b50); put16(b, large ? 45 : 20); put16(b, 0); put16(b, 0);   // ver, flags, store
        put16(b, 0); put16(b, 0x21);                                                  // dummy time/date (1980-01-01)
        put32(b, crc); put32(b, large ? kMax32 : (uint32_t)size); put32(b, large ? kMax32 : (uint32_t)size);
        put16(b, (uint16_t)name.size()); put16(b, large ? 20 : 0);
        b += name;
        if (large) { put16(b, 1); put16(b, 16); put64(b, size); put64(b, size); }
        ents_.push_back(std::move(e));
        return data(b);
    }
    bool data(string_view b) {
        at_ += b.size();
        return ok_ = ok_ && write_(b);
    }
    bool add(const string& name, string_view content) {
        return begin(name, crc32(content), content.size()) && data(content);
    }
    bool finish() {
        uint64_t start = at_;
        for (auto& e : ents_) {
            string extra;
            bool largeSize = e.size >= maxBytes_, farOffset = e.offset >= maxBytes_;
            if (largeSize) { put64(extra, e.size); put64(extra, e.size); }
            if (farOffset) put64(extra, e.offset);
            uint16_t version = extra.empty() ? 20 : 45;
            uint32_t size = largeSize ? kMax32 : (uint32_t)e.size;
            string b;
            put32(b, 0x02014b50); put16(b, version); put16(b, version); put16(b, 0); put16(b, 0);
            put16(b, 0); put16(b, 0x21); put32(b, e.crc); put32(b, size); put32(b, size);
            put16(b, (uint16_t)e.name.size());
            put16(b, (uint16_t)(extra.empty() ? 0 : extra.size() + 4)); put16(b, 0);  // name, extra, comment len
            put16(b, 0); put16(b, 0); put32(b, 0);                                    // disk, internal, external attrs
            put32(b, farOffset ? kMax32 : (uint32_t)e.offset); b += e.name;
            if (!extra.empty()) { put16(b, 1); put16(b, (uint16_t)extra.size()); b += extra; }
            if (!data(b)) return false;
        }
        uint64_t size = at_ - start, n = ents_.size(), end = at_;
        string b;
        bool many = n >= maxEntries_, large = many || start >= maxBytes_ || size >= maxBytes_;
        if (large) {
            put32(b, 0x06064b50); put64(b, 44); put16(b, 45); put16(b, 45); put32(b, 0); put32(b, 0);
            put64(b, n); put64(b, n); put64(b, size); put64(b, start);
            put32(b, 0x07064b50); put32(b, 0); put64(b, end); put32(b, 1);
        }
        put32(b, 0x06054b50); put16(b, 0); put16(b, 0);
        put16(b, large ? 0xFFFF : (uint16_t)n); put16(b, large ? 0xFFFF : (uint16_t)n);
        put32(b, large ? kMax32 : (uint32_t)size); put32(b, large ? kMax32 : (uint32_t)start); put16(b, 0);
        return data(b);
    }

private:
    static constexpr uint32_t kMax32 = 0xFFFFFFFFu;
    struct Ent { string name; uint32_t crc; uint64_t size, offset; };
    static void put(string& b, uint64_t v, int bytes) { for (int i = 0; i < bytes; ++i) b += char((v >> (8 * i)) & 0xFF); }
    static void put16(string& b, uint16_t v) { put(b, v, 2); }
    static void put32(string& b, uint32_t v) { put(b, v, 4); }
    static void put64(string& b, uint64_t v) { put(b, v, 8); }
    function<bool(string_view)> write_;
    uint64_t maxBytes_, at_ = 0;
    size_t maxEntries_;
    bool ok_ = true;
    vector<Ent> ents_;
};

} // namespace serveimpl
