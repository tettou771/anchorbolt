#include "common/MessageText.h"

#include <cstdint>

using namespace std;

namespace msgtext {
namespace {

// Consume one scalar, or one maximal valid prefix of a broken sequence.
bool next(const string& in, size_t& pos, uint32_t& cp) {
    unsigned char lead = (unsigned char)in[pos++];
    cp = lead;
    if (lead < 0x80) return true;
    int count;
    if (lead >= 0xc2 && lead <= 0xdf) { count = 1; cp &= 0x1f; }
    else if (lead >= 0xe0 && lead <= 0xef) { count = 2; cp &= 0x0f; }
    else if (lead >= 0xf0 && lead <= 0xf4) { count = 3; cp &= 0x07; }
    else return false;
    for (int i = 0; i < count; ++i) {
        if (pos == in.size()) return false;
        unsigned char c = (unsigned char)in[pos];
        if (c < 0x80 || c > 0xbf) return false;
        if (i == 0 && ((lead == 0xe0 && c < 0xa0) || (lead == 0xed && c > 0x9f) ||
                       (lead == 0xf0 && c < 0x90) || (lead == 0xf4 && c > 0x8f)))
            return false;
        cp = (cp << 6) | (c & 0x3f);
        ++pos;
    }
    return true;
}

} // namespace

string utf16ToUtf8Lenient(const u16string& in) noexcept try {
    string out;
    for (size_t i = 0; i < in.size(); ++i) {
        uint32_t cp = in[i];
        if (cp >= 0xd800 && cp <= 0xdbff) {
            if (i + 1 < in.size() && in[i + 1] >= 0xdc00 && in[i + 1] <= 0xdfff) {
                cp = 0x10000 + ((cp - 0xd800) << 10) + (in[++i] - 0xdc00);
            } else cp = 0xfffd;
        } else if (cp >= 0xdc00 && cp <= 0xdfff) cp = 0xfffd;
        if (cp < 0x80) out += (char)cp;
        else {
            if (cp < 0x800) out += (char)(0xc0 | (cp >> 6));
            else {
                if (cp < 0x10000) out += (char)(0xe0 | (cp >> 12));
                else {
                    out += (char)(0xf0 | (cp >> 18));
                    out += (char)(0x80 | ((cp >> 12) & 0x3f));
                }
                out += (char)(0x80 | ((cp >> 6) & 0x3f));
            }
            out += (char)(0x80 | (cp & 0x3f));
        }
    }
    return out;
} catch (...) {
    return {};
}

string utf8Lenient(const string& in) noexcept try {
    string out;
    for (size_t pos = 0; pos < in.size();) {
        size_t start = pos;
        uint32_t cp;
        if (next(in, pos, cp)) out.append(in, start, pos - start);
        else out += "\xef\xbf\xbd";
    }
    return out;
} catch (...) {
    return {};
}

bool validUtf8(const string& in) {
    for (size_t pos = 0; pos < in.size();) {
        uint32_t cp;
        if (!next(in, pos, cp)) return false;
    }
    return true;
}

string clean(const string& in) {
    string out;
    bool space = false;
    for (size_t pos = 0; pos < in.size();) {
        size_t start = pos;
        uint32_t cp;
        bool valid = next(in, pos, cp);
        if (!valid) cp = 0xfffd;
        if (cp == '\r' || cp == '\n' || cp == '\t' ||
            cp == 0x85 || cp == 0x2028 || cp == 0x2029) cp = ' ';
        if (cp < 0x20 || (cp >= 0x7f && cp <= 0x9f) ||
            cp == 0x61c || cp == 0x200e || cp == 0x200f ||
            cp == 0x200b || cp == 0xfeff ||
            (cp >= 0x202a && cp <= 0x202e) || (cp >= 0x2066 && cp <= 0x2069))
            continue;
        if (cp == ' ') { space = !out.empty(); continue; }
        if (space) { out += ' '; space = false; }
        if (!valid) out += "\xef\xbf\xbd";
        else out.append(in, start, pos - start);
    }
    return out;
}

} // namespace msgtext
