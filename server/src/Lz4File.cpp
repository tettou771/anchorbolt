#include "Lz4File.h"
#include "common/FileUtil.h"

#include <TrussC.h>
#include <tc/utils/tcCompress.h>

#include <algorithm>
#include <deque>
#include <fstream>
#include <istream>
#include <iterator>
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
constexpr size_t kPlainPiece = 256 * 1024;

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

// A string as a stream, without copying it.
struct StringBuf : streambuf {
    explicit StringBuf(const string& s) {
        char* p = const_cast<char*>(s.data());
        setg(p, p, p + s.size());
    }
};

// Write one frame holding the rest of `in`, a block at a time. `taken` counts
// the bytes read. False if the block codec, reading or `write` fails.
bool writeFrame(istream& in, const function<bool(string_view)>& write, uint64_t& taken) {
    string head;
    put32(head, kFrameMagic);
    head.append((const char*)kDescriptor, sizeof(kDescriptor));
    if (!write(head)) return false;
    vector<char> buf(trussc::compressBound(kMaxBlock, trussc::Codec::LZ4)), rows(kMaxBlock);
    size_t have = 0;
    for (;;) {
        in.read(rows.data() + have, (streamsize)(kMaxBlock - have));
        taken += (uint64_t)in.gcount();
        have += (size_t)in.gcount();
        if (in.bad()) return false;
        if (have == 0) break;
        // Blocks end on a line boundary where one fits, so a block holds whole rows.
        size_t len = have;
        if (have == kMaxBlock && in.peek() != char_traits<char>::eof()) {
            size_t nl = string_view(rows.data(), have).rfind('\n');
            if (nl != string_view::npos) len = nl + 1;
        }
        if (in.bad()) return false;
        int n = trussc::compress(rows.data(), len, buf.data(), buf.size(), trussc::Codec::LZ4);
        if (n < 0) return false;
        bool shrank = (size_t)n < len;   // else stored as is
        head.clear();
        put32(head, shrank ? (uint32_t)n : (uint32_t)len | kStoredBit);
        if (!write(head) || !write(shrank ? string_view(buf.data(), (size_t)n) : string_view(rows.data(), len)))
            return false;
        move(rows.begin() + (ptrdiff_t)len, rows.begin() + (ptrdiff_t)have, rows.begin());
        have -= len;
    }
    head.clear();
    put32(head, 0);   // EndMark
    return write(head);
}

} // namespace

bool appendFrame(string& out, const string& data) {
    StringBuf buf(data);
    istream in(&buf);
    uint64_t taken = 0;
    return writeFrame(in, [&](string_view b) { out += b; return true; }, taken);
}

namespace {

// Decode every frame of `in`: `bytes` gets each block's content (never
// empty), `frameDone` runs after each complete frame. At most one block is
// held. False on a malformed stream, after what decoded before the error.
bool decodeFrames(istream& in, const function<void(string_view)>& bytes, const function<void()>& frameDone) {
    auto read = [&](char* to, size_t n) {
        in.read(to, (streamsize)n);
        return (size_t)in.gcount() == n;
    };
    string four(4, 0);
    auto read32 = [&](uint32_t& v) {
        if (!read(four.data(), 4)) return false;
        v = get32(four, 0);
        return true;
    };
    vector<char> buf, block;
    while (in.peek() != char_traits<char>::eof()) {
        uint32_t magic = 0;
        if (!read32(magic)) return false;
        if ((magic & 0xFFFFFFF0u) == kSkippableMagic) {
            uint32_t n = 0;
            if (!read32(n)) return false;
            in.ignore((streamsize)n);
            if ((uint64_t)in.gcount() != n) return false;
            continue;
        }
        char header[16];
        if (magic != kFrameMagic || !read(header, 2)) return false;
        unsigned char flg = (unsigned char)header[0], bd = (unsigned char)header[1];
        if ((flg >> 6) != 1) return false;                // version
        if (!(flg & 0x20)) return false;                  // linked blocks: not supported
        if (flg & 0x01) return false;                     // dictionary: not supported
        bool blockSum = flg & 0x10, contentSum = flg & 0x04;
        if (!read(header, ((flg & 0x08) ? 8 : 0) + 1)) return false;   // [size] HC
        int bsid = (bd >> 4) & 7;
        if (bsid < 4) return false;
        size_t maxBlock = (size_t)1 << (8 + 2 * bsid);   // 4:64K 5:256K 6:1M 7:4M
        if (buf.size() < maxBlock) buf.resize(maxBlock);
        for (;;) {
            uint32_t sz = 0;
            if (!read32(sz)) return false;
            if (sz == 0) break;   // EndMark
            size_t len = sz & ~kStoredBit;
            if (len > maxBlock) return false;
            if (block.size() < len) block.resize(len);
            if (!read(block.data(), len)) return false;
            string_view content(block.data(), len);
            if (!(sz & kStoredBit)) {
                int n = trussc::decompress(block.data(), len, buf.data(), maxBlock, trussc::Codec::LZ4);
                if (n < 0) return false;
                content = string_view(buf.data(), (size_t)n);
            }
            if (!content.empty()) bytes(content);
            if (blockSum && !read(header, 4)) return false;
        }
        if (contentSum && !read(header, 4)) return false;
        frameDone();
    }
    return true;
}

// Decode a day's .lz4 and tell how many leading bytes of its plain file are
// the content of the last frame: if the plain file starts with that, the frame
// was made from these very bytes and the plain file was not removed afterwards
// (a crash between the two steps, or a reader that opened it just before), and
// those rows are packed already. Each frame is compared with the start of the
// plain file while it is decoded, so no more than a block is held.
bool decodeDay(istream& packed, ifstream& plain, const function<void(string_view)>& bytes, uint64_t& already) {
    bool same = true;
    uint64_t frameBytes = 0;
    string start;
    already = 0;
    return decodeFrames(packed, [&](string_view b) {
        already = 0;
        if (same) {
            start.resize(b.size());
            same = plain.read(start.data(), (streamsize)b.size()) && start == b;
        }
        frameBytes += b.size();
        bytes(b);
    }, [&] {
        already = same ? frameBytes : 0;
        same = true;
        frameBytes = 0;
        plain.clear();
        plain.seekg(0);
    });
}

} // namespace

bool decode(const string& in, string& out, size_t* lastFrameAt) {
    StringBuf buf(in);
    istream stream(&buf);
    size_t frameAt = out.size();
    return decodeFrames(stream, [&](string_view b) { out += b; }, [&] {
        if (lastFrameAt) *lastFrameAt = frameAt;
        frameAt = out.size();
    });
}

// Lock-free against packDay(), which renames the new .lz4 into place and only
// then removes the plain file. The plain file is opened FIRST and read LAST:
//   - .lz4 read before the rename: it lacks the plain rows, which the open
//     plain file still has (an open file stays readable after removal);
//   - .lz4 read after the rename: its last frame equals the plain file we
//     hold, and decodeDay() finds that copy.
// Rows appended after the rename go to a new plain file, which a later read sees.
static void readPieces(const fs::path& plain, const function<void(string_view)>& piece) {
    ifstream plainIn(plain, ios::binary);
    char last = '\n';
    uint64_t already = 0;
    fs::path pp = packedPath(plain);
    if (ifstream packed(pp, ios::binary); packed) {
        if (!decodeDay(packed, plainIn, [&](string_view b) { last = b.back(); piece(b); }, already))
            logWarning("anchorbolt") << pp.string() << " is damaged; showing the part that decodes";
    }
    if (!plainIn.is_open()) return;
    plainIn.clear();
    plainIn.seekg((streamoff)already);
    string rows(kPlainPiece, 0);
    while (plainIn.read(rows.data(), (streamsize)rows.size()) || plainIn.gcount() > 0) {
        if (last != '\n') piece("\n");
        last = '\n';
        piece(string_view(rows).substr(0, (size_t)plainIn.gcount()));
    }
}

string readDay(const fs::path& plain) {
    string out;
    readPieces(plain, [&](string_view b) { out += b; });
    return out;
}

uint64_t eachLine(const fs::path& plain, const function<void(string_view)>& line) {
    uint64_t total = 0;
    string begun;        // a line that goes on in the next piece
    bool skip = false;   // ... and is longer than kMaxLine
    readPieces(plain, [&](string_view b) {
        total += b.size();
        while (!b.empty()) {
            size_t nl = b.find('\n');
            string_view part = b.substr(0, nl);
            if (begun.size() + part.size() > kMaxLine) { skip = true; begun.clear(); }
            if (nl == string_view::npos) {
                if (!skip) begun += part;
                return;
            }
            if (!skip && begun.empty() && !part.empty()) line(part);
            else if (!skip && !begun.empty()) line(begun += part);
            begun.clear();
            skip = false;
            b.remove_prefix(nl + 1);
        }
    });
    if (!begun.empty()) line(begun);
    return total;
}

vector<string> lastLines(const fs::path& plain, size_t lines, size_t maxBytes) {
    deque<string> tail;
    size_t bytes = 0;
    auto add = [&](string_view l) {
        tail.emplace_back(l);
        bytes += l.size();
        while (tail.size() > lines || (bytes > maxBytes && tail.size() > 1)) {
            bytes -= tail.front().size();
            tail.pop_front();
        }
    };
    // Opened before looking for the .lz4: a plain file alone holds the whole
    // day, also when packDay() takes it away now.
    ifstream in(plain, ios::binary);
    error_code ec;
    if (!in || fs::exists(packedPath(plain), ec) || ec) {
        eachLine(plain, add);
    } else {
        in.seekg(0, ios::end);
        uint64_t size = (uint64_t)max<streamoff>(0, in.tellg());
        // From the end, more at a time until enough lines are there. One line
        // more than the limits need, since the first may be cut.
        for (uint64_t span = kPlainPiece;; span *= 4) {
            string text((size_t)min(span, size), 0);
            in.clear();
            in.seekg((streamoff)(size - text.size()));
            in.read(text.data(), (streamsize)text.size());
            text.resize((size_t)in.gcount());
            size_t from = 0;
            if (span < size) {
                size_t nl = text.find('\n');
                from = nl == string::npos ? text.size() : nl + 1;
            }
            tail.clear();
            bytes = 0;
            size_t found = 0;
            for (size_t p = from; p < text.size();) {
                size_t end = min(text.find('\n', p), text.size());
                if (end > p) { add(string_view(text).substr(p, end - p)); ++found; }
                p = end + 1;
            }
            if (span >= size || found >= lines || span >= max<uint64_t>(maxBytes, kMaxLine)) break;
        }
    }
    return {make_move_iterator(tail.begin()), make_move_iterator(tail.end())};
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
//
// Neither file is held: the old .lz4 is decoded block by block to find those
// rows, then copied, and the new frame is written as the plain rows are read.
bool packDay(const fs::path& plain, PackStats& st) {
    ifstream in(plain, ios::binary);
    if (!in) return true;   // nothing to fold
    fs::path pp = packedPath(plain);
    error_code ec;
    uint64_t size = fs::file_size(plain, ec), already = 0;
    if (ec) {
        logWarning("anchorbolt") << "retention: could not read " << plain.string();
        return false;
    }
    ifstream packed;
    bool hasPacked = fs::exists(pp, ec);
    if (ec) {
        logWarning("anchorbolt") << "retention: could not read " << pp.string();
        return false;
    }
    if (hasPacked) {
        packed.open(pp, ios::binary);
        bool whole = packed && decodeDay(packed, in, [](string_view) {}, already);
        if (!packed.is_open() || packed.bad()) {
            logWarning("anchorbolt") << "retention: could not read " << pp.string();
            return false;
        }
        if (!whole) {
            logWarning("anchorbolt") << "retention: " << pp.string()
                                     << " is damaged; leaving " << plain.filename().string()
                                     << " uncompressed next to it";
            return false;
        }
    }
    uint64_t taken = 0, rowBytes = 0;
    if (size > already) {
        fs::path unread;   // the file that could not be read
        bool written = fileutil::writeAtomicPieces(pp, [&](const fileutil::WritePiece& write) {
            if (hasPacked) {
                packed.clear();
                packed.seekg(0);
                string piece(kPlainPiece, 0);
                while (packed.read(piece.data(), (streamsize)piece.size()) || packed.gcount() > 0)
                    if (!write(string_view(piece).substr(0, (size_t)packed.gcount()))) return false;
                if (packed.bad()) { unread = pp; return false; }
                packed.close();   // Windows does not replace an open file
            }
            in.clear();
            in.seekg((streamoff)already);
            auto frame = [&](string_view b) { rowBytes += b.size(); return write(b); };
            if (!writeFrame(in, frame, taken)) {
                if (in.bad()) unread = plain;
                return false;
            }
            // The plain file goes next: it must all be in the frame.
            if (taken == size - already) return true;
            unread = plain;
            return false;
        });
        if (!written) {
            logWarning("anchorbolt") << "retention: could not " << (unread.empty() ? "write " + pp.string() : "read " + unread.string());
            return false;
        }
        syncDir(pp.parent_path());
    }
    in.close();   // Windows does not remove an open file
    if (!fs::remove(plain, ec) && ec) {
        logWarning("anchorbolt") << "retention: could not remove " << plain.string()
                                 << " after compressing it (" << ec.message() << ")";
        return false;
    }
    if (taken > 0) {
        ++st.files;
        st.before += taken;
        st.after += rowBytes;
    }
    return true;
}

} // namespace lz4file
