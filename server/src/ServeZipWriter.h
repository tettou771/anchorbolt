#pragma once

// In-memory ZIP writer for the log download (GET /api/logdownload/<id>).

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace serveimpl {

using namespace std;

// Minimal in-memory ZIP writer (STORE / no compression). The payload is logs +
// already-compressed JPEGs, so deflate would buy almost nothing and a real zip
// library would be a heavy dependency — a stored archive opens on every OS.
struct ZipWriter {
    string buf;
    struct Ent { string name; uint32_t crc, size, offset; };
    vector<Ent> ents;
    static uint32_t crc32(const string& s) {
        static uint32_t T[256];
        static bool init = false;
        if (!init) {
            for (uint32_t i = 0; i < 256; i++) {
                uint32_t c = i;
                for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
                T[i] = c;
            }
            init = true;
        }
        uint32_t c = 0xFFFFFFFFu;
        for (unsigned char ch : s) c = T[(c ^ ch) & 0xFF] ^ (c >> 8);
        return c ^ 0xFFFFFFFFu;
    }
    static void put16(string& b, uint16_t v) { b += char(v & 0xFF); b += char((v >> 8) & 0xFF); }
    static void put32(string& b, uint32_t v) {
        b += char(v & 0xFF); b += char((v >> 8) & 0xFF);
        b += char((v >> 16) & 0xFF); b += char((v >> 24) & 0xFF);
    }
    void add(const string& name, const string& data) {
        Ent e{name, crc32(data), (uint32_t)data.size(), (uint32_t)buf.size()};
        put32(buf, 0x04034b50); put16(buf, 20); put16(buf, 0); put16(buf, 0);  // ver, flags, store
        put16(buf, 0); put16(buf, 0x21);                                       // dummy time/date (1980-01-01)
        put32(buf, e.crc); put32(buf, e.size); put32(buf, e.size);
        put16(buf, (uint16_t)name.size()); put16(buf, 0);
        buf += name; buf += data;
        ents.push_back(std::move(e));
    }
    string finish() {
        uint32_t cdStart = (uint32_t)buf.size();
        for (auto& e : ents) {
            put32(buf, 0x02014b50); put16(buf, 20); put16(buf, 20); put16(buf, 0); put16(buf, 0);
            put16(buf, 0); put16(buf, 0x21); put32(buf, e.crc); put32(buf, e.size); put32(buf, e.size);
            put16(buf, (uint16_t)e.name.size()); put16(buf, 0); put16(buf, 0);  // name, extra, comment len
            put16(buf, 0); put16(buf, 0); put32(buf, 0);                        // disk, internal, external attrs
            put32(buf, e.offset); buf += e.name;
        }
        uint32_t cdSize = (uint32_t)buf.size() - cdStart;
        put32(buf, 0x06054b50); put16(buf, 0); put16(buf, 0);
        put16(buf, (uint16_t)ents.size()); put16(buf, (uint16_t)ents.size());
        put32(buf, cdSize); put32(buf, cdStart); put16(buf, 0);
        return buf;
    }
};

} // namespace serveimpl
