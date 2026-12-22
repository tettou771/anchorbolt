#pragma once

// The framed body of POST /api/v/<app>/records and /api/v/<app>/live
// (docs/PROTOCOL.md): a sequence of items
//
//   [u32 big-endian header length][header JSON][u32 big-endian body length][body bytes]
//
// The first item is the batch header (body length 0); every later item is
// one record (records) or one image (live). The same length-prefixed header
// as the browser's live stream, plus a body length.

#include <TrussC.h>  // tc::Json

#include <cstdint>
#include <string>
#include <vector>

namespace frames {

inline const char* const kContentType = "application/vnd.anchorbolt.frames";

// A header longer than this is malformed (headers are a few hundred bytes).
constexpr uint32_t kMaxHeaderBytes = 64 * 1024;

inline void putU32(std::string& out, uint32_t v) {
    out += (char)((v >> 24) & 0xff);
    out += (char)((v >> 16) & 0xff);
    out += (char)((v >> 8) & 0xff);
    out += (char)(v & 0xff);
}

// Append one item. `header` is a JSON text (one object).
inline void append(std::string& out, const std::string& header, const char* body, size_t bodyLen) {
    putU32(out, (uint32_t)header.size());
    out += header;
    putU32(out, (uint32_t)bodyLen);
    if (bodyLen) out.append(body, bodyLen);
}
inline void append(std::string& out, const std::string& header, const std::string& body = "") {
    append(out, header, body.data(), body.size());
}

struct Item {
    tc::Json header;          // always an object
    const char* body = nullptr;
    size_t size = 0;
    std::string bodyString() const { return std::string(body ? body : "", size); }
};

// Split `in` into items (bodies point into `in`). False with `err` set when
// a length runs past the end, a header is not a JSON object, the body is
// empty, or there are more than maxItems items (then *tooMany is set, and
// parsing stops there).
inline bool parse(const std::string& in, std::vector<Item>& out, std::string& err, size_t maxItems,
                  bool* tooMany = nullptr) {
    out.clear();
    size_t pos = 0;
    auto u32 = [&](uint32_t& v) {
        if (in.size() - pos < 4) return false;
        const unsigned char* p = (const unsigned char*)in.data() + pos;
        v = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
        pos += 4;
        return true;
    };
    if (in.empty()) { err = "empty body"; return false; }
    while (pos < in.size()) {
        if (out.size() >= maxItems) {
            err = "more than " + std::to_string(maxItems) + " items";
            if (tooMany) *tooMany = true;
            return false;
        }
        uint32_t hl = 0, bl = 0;
        if (!u32(hl)) { err = "item " + std::to_string(out.size()) + ": truncated header length"; return false; }
        if (hl == 0 || hl > kMaxHeaderBytes || hl > in.size() - pos) {
            err = "item " + std::to_string(out.size()) + ": bad header length " + std::to_string(hl);
            return false;
        }
        Item it;
        it.header = tc::Json::parse(in.begin() + (std::ptrdiff_t)pos,
                                    in.begin() + (std::ptrdiff_t)(pos + hl), nullptr, false);
        if (!it.header.is_object()) {
            err = "item " + std::to_string(out.size()) + ": header is not a JSON object";
            return false;
        }
        pos += hl;
        if (!u32(bl)) { err = "item " + std::to_string(out.size()) + ": truncated body length"; return false; }
        if (bl > in.size() - pos) {
            err = "item " + std::to_string(out.size()) + ": body length " + std::to_string(bl) +
                  " runs past the end";
            return false;
        }
        it.body = in.data() + pos;
        it.size = bl;
        pos += bl;
        out.push_back(std::move(it));
    }
    return true;
}

}  // namespace frames
