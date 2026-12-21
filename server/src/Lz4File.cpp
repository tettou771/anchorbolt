#include "Lz4File.h"
#include "common/FileUtil.h"

#include <TrussC.h>
#include <tc/utils/tcCompress.h>

#include <fstream>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

using namespace std;
using namespace tc;
namespace fs = std::filesystem;

namespace lz4file {

namespace {

constexpr uint32_t kFrameMagic = 0x184D2204;
constexpr uint32_t kSkippableMagic = 0x184D2A50;   // low 4 bits are free
constexpr uint32_t kStoredBit = 0x80000000;
constexpr size_t kMaxBlock = 4 * 1024 * 1024;

// Frame descriptor we always write:
//   FLG 0x60 = version 01, block independence, no block checksum,
//              no content size, no content checksum, no dict id
//   BD  0x70 = block max size 4 MB
//   HC  0x73 = (XXH32({0x60, 0x70}, seed 0) >> 8) & 0xFF. Fixed because the
//              descriptor is fixed; checked against liblz4's LZ4F_compressFrame
//              output for the same settings.
constexpr unsigned char kDescriptor[3] = {0x60, 0x70, 0x73};

void put32(string& b, uint32_t v) {
    b += char(v & 0xFF); b += char((v >> 8) & 0xFF);
    b += char((v >> 16) & 0xFF); b += char((v >> 24) & 0xFF);
}

uint32_t get32(const string& b, size_t p) {
    return (uint32_t)(unsigned char)b[p] | ((uint32_t)(unsigned char)b[p + 1] << 8) |
           ((uint32_t)(unsigned char)b[p + 2] << 16) | ((uint32_t)(unsigned char)b[p + 3] << 24);
}

bool slurp(ifstream& in, string& out) {
    out.assign(istreambuf_iterator<char>(in), istreambuf_iterator<char>());
    return !in.bad();
}

bool slurp(const fs::path& p, string& out) {
    out.clear();
    ifstream in(p, ios::binary);
    if (!in) return false;
    return slurp(in, out);
}

// Make a rename/unlink in `dir` durable before the next step depends on it.
void syncDir(const fs::path& dir) {
#ifndef _WIN32
    int fd = ::open(dir.c_str(), O_RDONLY);
    if (fd < 0) return;
    ::fsync(fd);
    ::close(fd);
#else
    (void)dir;
#endif
}

fs::path packedPath(const fs::path& plain) {
    fs::path p = plain;
    p += ".lz4";
    return p;
}

// If `rows` starts with the content of the .lz4's last frame, that frame was
// made from these very bytes and the plain file was not removed afterwards
// (a crash between the two steps, or a reader that opened it just before).
// Return how many leading bytes of `rows` are already packed.
size_t alreadyPacked(const string& packedText, size_t lastFrameAt, const string& rows) {
    if (lastFrameAt >= packedText.size()) return 0;
    size_t n = packedText.size() - lastFrameAt;
    if (rows.size() < n || rows.compare(0, n, packedText, lastFrameAt, n) != 0) return 0;
    return n;
}

} // namespace

bool appendFrame(string& out, const string& data) {
    put32(out, kFrameMagic);
    out.append((const char*)kDescriptor, sizeof(kDescriptor));
    vector<char> buf(trussc::compressBound(kMaxBlock, trussc::Codec::LZ4));
    size_t pos = 0;
    while (pos < data.size()) {
        // Blocks end on a line boundary where one fits, so a block holds whole rows.
        size_t len = min(kMaxBlock, data.size() - pos);
        if (pos + len < data.size()) {
            size_t nl = data.rfind('\n', pos + len - 1);
            if (nl != string::npos && nl >= pos) len = nl + 1 - pos;
        }
        int n = trussc::compress(data.data() + pos, len, buf.data(), buf.size(), trussc::Codec::LZ4);
        if (n < 0) return false;
        if ((size_t)n < len) {
            put32(out, (uint32_t)n);
            out.append(buf.data(), (size_t)n);
        } else {
            put32(out, (uint32_t)len | kStoredBit);   // did not shrink: stored as is
            out.append(data, pos, len);
        }
        pos += len;
    }
    put32(out, 0);   // EndMark
    return true;
}

bool decode(const string& in, string& out, size_t* lastFrameAt) {
    size_t p = 0;
    vector<char> buf;
    while (p < in.size()) {
        if (in.size() - p < 4) return false;
        uint32_t magic = get32(in, p);
        p += 4;
        if ((magic & 0xFFFFFFF0u) == kSkippableMagic) {
            if (in.size() - p < 4) return false;
            uint32_t n = get32(in, p);
            p += 4;
            if (in.size() - p < n) return false;
            p += n;
            continue;
        }
        if (magic != kFrameMagic || in.size() - p < 3) return false;
        unsigned char flg = (unsigned char)in[p], bd = (unsigned char)in[p + 1];
        if ((flg >> 6) != 1) return false;                // version
        if (!(flg & 0x20)) return false;                  // linked blocks: not supported
        if (flg & 0x01) return false;                     // dictionary: not supported
        bool blockSum = flg & 0x10, contentSum = flg & 0x04;
        size_t header = 2 + ((flg & 0x08) ? 8 : 0) + 1;   // FLG BD [size] HC
        if (in.size() - p < header) return false;
        p += header;
        int bsid = (bd >> 4) & 7;
        if (bsid < 4) return false;
        size_t maxBlock = (size_t)1 << (8 + 2 * bsid);   // 4:64K 5:256K 6:1M 7:4M
        if (buf.size() < maxBlock) buf.resize(maxBlock);
        size_t frameAt = out.size();
        for (;;) {
            if (in.size() - p < 4) return false;
            uint32_t sz = get32(in, p);
            p += 4;
            if (sz == 0) break;   // EndMark
            size_t len = sz & ~kStoredBit;
            if (len > maxBlock || in.size() - p < len) return false;
            if (sz & kStoredBit) {
                out.append(in, p, len);
            } else {
                int n = trussc::decompress(in.data() + p, len, buf.data(), maxBlock, trussc::Codec::LZ4);
                if (n < 0) return false;
                out.append(buf.data(), (size_t)n);
            }
            p += len;
            if (blockSum) {
                if (in.size() - p < 4) return false;
                p += 4;
            }
        }
        if (contentSum) {
            if (in.size() - p < 4) return false;
            p += 4;
        }
        if (lastFrameAt) *lastFrameAt = frameAt;
    }
    return true;
}

// Lock-free against packDay(), which renames the new .lz4 into place and only
// then removes the plain file. The plain file is opened FIRST and read LAST:
//   - .lz4 read before the rename: it lacks the plain rows, which the open
//     plain file still has (an open file stays readable after removal);
//   - .lz4 read after the rename: its last frame equals the plain file we
//     hold, and alreadyPacked() drops that copy.
// Rows appended after the rename go to a new plain file, which a later read sees.
string readDay(const fs::path& plain) {
    ifstream plainIn(plain, ios::binary);
    string out;
    size_t lastFrameAt = string::npos;
    string packed;
    fs::path pp = packedPath(plain);
    if (slurp(pp, packed) && !packed.empty()) {
        if (!decode(packed, out, &lastFrameAt))
            logWarning("anchorbolt") << pp.string() << " is damaged; showing the part that decodes";
    }
    string rows;
    if (plainIn) slurp(plainIn, rows);
    if (lastFrameAt != string::npos) rows.erase(0, alreadyPacked(out, lastFrameAt, rows));
    if (!out.empty() && out.back() != '\n' && !rows.empty()) out += '\n';
    out += rows;
    return out;
}

bool dayExists(const fs::path& plain) {
    error_code ec;
    return fs::exists(plain, ec) || fs::exists(packedPath(plain), ec);
}

// Crash ordering: (1) the new .lz4 (old frames + one frame of the plain rows)
// is written to a temp file, fsynced and renamed over the old one; (2) the
// directory is fsynced; (3) the plain file is removed. A crash before (1)
// completes leaves the old .lz4 and the plain file: nothing lost, the next
// pass repeats. A crash between (1) and (3) leaves the plain rows twice; the
// next pass (and every reader) sees that the last frame equals the start of
// the plain file and does not take those rows again. No row is lost or
// duplicated in either case.
bool packDay(const fs::path& plain, PackStats& st) {
    string rows;
    {
        ifstream in(plain, ios::binary);
        if (!in) return true;   // nothing to fold
        if (!slurp(in, rows)) {
            logWarning("anchorbolt") << "retention: could not read " << plain.string();
            return false;
        }
    }
    fs::path pp = packedPath(plain);
    string packed;
    error_code ec;
    if (fs::exists(pp, ec)) {
        if (!slurp(pp, packed)) {
            logWarning("anchorbolt") << "retention: could not read " << pp.string();
            return false;
        }
        string text;
        size_t lastFrameAt = string::npos;
        if (!decode(packed, text, &lastFrameAt)) {
            logWarning("anchorbolt") << "retention: " << pp.string()
                                     << " is damaged; leaving " << plain.filename().string()
                                     << " uncompressed next to it";
            return false;
        }
        if (lastFrameAt != string::npos) rows.erase(0, alreadyPacked(text, lastFrameAt, rows));
    }
    size_t was = packed.size();
    if (!rows.empty()) {
        if (!appendFrame(packed, rows)) {
            logWarning("anchorbolt") << "retention: could not compress " << plain.string();
            return false;
        }
        if (!fileutil::writeAtomic(pp, packed)) {
            logWarning("anchorbolt") << "retention: could not write " << pp.string();
            return false;
        }
        syncDir(pp.parent_path());
    }
    if (!fs::remove(plain, ec) && ec) {
        logWarning("anchorbolt") << "retention: could not remove " << plain.string()
                                 << " after compressing it (" << ec.message() << ")";
        return false;
    }
    if (!rows.empty()) {
        ++st.files;
        st.before += rows.size();
        st.after += packed.size() - was;
    }
    return true;
}

} // namespace lz4file
