// Table-driven deflate decoder (RFC 1951) with zlib wrapper (RFC 1950).
//
// Bits are kept in a 64-bit little-endian bit buffer that is refilled to >= 56 valid bits
// before each symbol, which is enough for a literal/length code (15) + length extra (5) +
// distance code (15) + distance extra (13) = 48 bits. Past the end of the input the buffer
// is padded with zero bytes; the number of bits actually consumed is checked against the
// real input length at the end of the stream (and before stored blocks).
//
// Huffman decoding uses a two-level lookup table: a root table indexed by the next
// rootBits bits, and per-prefix subtables for longer codes.
#include "inflate.h"

#include <cstring>
#include <new>

namespace {

// Table entry. op: < 0x20 = length/distance base with `op` extra bits; LIT = literal;
// EOB = end of block; SUB|bits = link to subtable (val = offset, bits = subtable index bits);
// BAD = invalid code.
struct Entry {
    uint16_t val;
    uint8_t len;  // bits to consume (for SUB: root bits)
    uint8_t op;
};
constexpr uint8_t OP_LIT = 0x20;
constexpr uint8_t OP_EOB = 0x40;
constexpr uint8_t OP_BAD = 0x60;
constexpr uint8_t OP_SUB = 0x80;

constexpr int LIT_ROOT = 10;
constexpr int DIST_ROOT = 8;
constexpr int CL_ROOT = 7;
constexpr size_t LIT_CAP = (1u << LIT_ROOT) + 288 * (1u << (15 - LIT_ROOT));
constexpr size_t DIST_CAP = (1u << DIST_ROOT) + 32 * (1u << (15 - DIST_ROOT));
constexpr size_t CL_CAP = 1u << CL_ROOT;

const uint16_t kLenBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                               31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                               2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t kDistBase[30] = {1,    2,    3,    4,    5,    7,     9,     13,    17,  25,
                                33,   49,   65,   97,   129,  193,   257,   385,   513, 769,
                                1025, 1537, 2049, 3073, 4097, 6145,  8193,  12289, 16385, 24577};
const uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
const uint8_t kClOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

enum class Kind { LitLen, Dist, CodeLen };

inline Entry SymbolEntry(Kind kind, int sym) {
    Entry e{0, 0, OP_BAD};
    if (kind == Kind::LitLen) {
        if (sym < 256) e = {static_cast<uint16_t>(sym), 0, OP_LIT};
        else if (sym == 256) e = {0, 0, OP_EOB};
        else if (sym < 286) e = {kLenBase[sym - 257], 0, kLenExtra[sym - 257]};
    } else if (kind == Kind::Dist) {
        if (sym < 30) e = {kDistBase[sym], 0, kDistExtra[sym]};
    } else {
        e = {static_cast<uint16_t>(sym), 0, OP_LIT};
    }
    return e;
}

// Builds a lookup table for the canonical Huffman code given by lens[0..n).
// Over-subscribed codes are rejected; incomplete codes are allowed (unused entries are BAD).
bool BuildTable(Kind kind, const uint8_t* lens, int n, int rootBits, Entry* table, size_t cap) {
    int count[16] = {0};
    for (int i = 0; i < n; ++i) count[lens[i]]++;
    count[0] = 0;
    int maxLen = 0;
    int left = 1;
    for (int l = 1; l <= 15; ++l) {
        left <<= 1;
        left -= count[l];
        if (left < 0) return false;  // over-subscribed
        if (count[l]) maxLen = l;
    }
    int next[16];
    int code = 0;
    next[0] = 0;
    for (int l = 1; l <= 15; ++l) {
        code = (code + count[l - 1]) << 1;
        next[l] = code;
    }
    const size_t rootSize = size_t(1) << rootBits;
    const int subBits = maxLen > rootBits ? maxLen - rootBits : 0;
    const size_t subSize = size_t(1) << subBits;
    const Entry bad{0, 1, OP_BAD};
    for (size_t i = 0; i < rootSize; ++i) table[i] = bad;
    size_t used = rootSize;
    for (int sym = 0; sym < n; ++sym) {
        const int L = lens[sym];
        if (!L) continue;
        const unsigned c = static_cast<unsigned>(next[L]++);
        unsigned rev = 0;
        for (int b = 0; b < L; ++b) rev |= ((c >> b) & 1u) << (L - 1 - b);
        Entry e = SymbolEntry(kind, sym);
        if (L <= rootBits) {
            e.len = static_cast<uint8_t>(L);
            for (size_t i = rev; i < rootSize; i += size_t(1) << L) table[i] = e;
        } else {
            const size_t root = rev & (rootSize - 1);
            if (!(table[root].op & OP_SUB)) {
                if (used + subSize > cap) return false;
                table[root] = {static_cast<uint16_t>(used), static_cast<uint8_t>(rootBits),
                               static_cast<uint8_t>(OP_SUB | subBits)};
                for (size_t i = 0; i < subSize; ++i) table[used + i] = bad;
                used += subSize;
            }
            const size_t base = table[root].val;
            const int sl = L - rootBits;
            e.len = static_cast<uint8_t>(sl);
            for (size_t i = rev >> rootBits; i < subSize; i += size_t(1) << sl) table[base + i] = e;
        }
    }
    return true;
}

struct FixedTables {
    Entry lit[LIT_CAP];
    Entry dist[DIST_CAP];
    FixedTables() {
        uint8_t lens[320];
        int i = 0;
        for (; i < 144; ++i) lens[i] = 8;
        for (; i < 256; ++i) lens[i] = 9;
        for (; i < 280; ++i) lens[i] = 7;
        for (; i < 288; ++i) lens[i] = 8;
        BuildTable(Kind::LitLen, lens, 288, LIT_ROOT, lit, LIT_CAP);
        for (i = 0; i < 30; ++i) lens[i] = 5;
        // Distance codes 30/31 have length 5 too (they are invalid but part of the code).
        lens[30] = lens[31] = 5;
        BuildTable(Kind::Dist, lens, 32, DIST_ROOT, dist, DIST_CAP);
    }
};

const FixedTables& Fixed() {
    static const FixedTables t;  // thread-safe magic static
    return t;
}

inline uint64_t Load64LE(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, 8);
    return v;  // x86/x64 are little-endian
}

class Inflater {
public:
    Inflater(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen)
        : src_(src), len_(srcLen), dst_(dst), out_(dst), end_(dst + dstLen) {}

    const char* err = nullptr;

    // Decodes deflate blocks until the final block. Returns false on error.
    bool Run(size_t startPos) {
        pos_ = startPos;
        for (;;) {
            Refill();
            const unsigned final = static_cast<unsigned>(bitbuf_ & 1);
            const unsigned type = static_cast<unsigned>((bitbuf_ >> 1) & 3);
            Drop(3);
            bool ok;
            if (type == 0) ok = Stored();
            else if (type == 1) ok = Huffman(Fixed().lit, Fixed().dist);
            else if (type == 2) ok = Dynamic();
            else return Fail("invalid deflate block type");
            if (!ok) return false;
            if (final) break;
        }
        if (Overrun()) return Fail("deflate stream truncated");
        return true;
    }

    size_t Written() const { return static_cast<size_t>(out_ - dst_); }

    // Byte position just after the deflate data (after aligning to a byte boundary).
    size_t AlignedPos() const {
        const uint64_t consumedBits = uint64_t(pos_) * 8 - bitcnt_;
        return static_cast<size_t>((consumedBits + 7) / 8);
    }

private:
    const uint8_t* src_;
    size_t len_;
    size_t pos_ = 0;
    uint64_t bitbuf_ = 0;
    unsigned bitcnt_ = 0;
    uint8_t* dst_;
    uint8_t* out_;
    uint8_t* end_;
    Entry lit_[LIT_CAP];
    Entry dist_[DIST_CAP];

    bool Fail(const char* m) {
        err = m;
        return false;
    }
    bool Overrun() const { return uint64_t(pos_) * 8 - bitcnt_ > uint64_t(len_) * 8; }

    // Ensures bitcnt_ >= 56.
    inline void Refill() {
        if (pos_ + 8 <= len_) {
            bitbuf_ |= Load64LE(src_ + pos_) << bitcnt_;
            pos_ += (63 - bitcnt_) >> 3;
            bitcnt_ |= 56;
        } else {
            while (bitcnt_ <= 56) {
                const uint64_t b = pos_ < len_ ? src_[pos_] : 0;
                ++pos_;
                bitbuf_ |= b << bitcnt_;
                bitcnt_ += 8;
            }
        }
    }
    inline void Drop(unsigned n) {
        bitbuf_ >>= n;
        bitcnt_ -= n;
    }
    inline unsigned Bits(unsigned n) const {
        return static_cast<unsigned>(bitbuf_ & ((uint64_t(1) << n) - 1));
    }

    inline Entry Decode(const Entry* t, int rootBits) {
        Entry e = t[bitbuf_ & ((1u << rootBits) - 1)];
        if (e.op & OP_SUB) {
            Drop(e.len);
            e = t[e.val + Bits(e.op & 0x1F)];
        }
        return e;
    }

    bool Stored() {
        Drop(bitcnt_ & 7);
        pos_ -= bitcnt_ >> 3;  // give back whole bytes still in the buffer
        bitbuf_ = 0;
        bitcnt_ = 0;
        if (pos_ > len_ || len_ - pos_ < 4) return Fail("truncated stored block");
        const unsigned n = src_[pos_] | (src_[pos_ + 1] << 8);
        const unsigned nn = src_[pos_ + 2] | (src_[pos_ + 3] << 8);
        pos_ += 4;
        if ((n ^ 0xFFFFu) != nn) return Fail("stored block length mismatch");
        if (len_ - pos_ < n) return Fail("truncated stored block");
        if (static_cast<size_t>(end_ - out_) < n) return Fail("output buffer too small");
        std::memcpy(out_, src_ + pos_, n);
        out_ += n;
        pos_ += n;
        return true;
    }

    bool Dynamic() {
        Refill();
        const unsigned hlit = Bits(5) + 257;
        Drop(5);
        const unsigned hdist = Bits(5) + 1;
        Drop(5);
        const unsigned hclen = Bits(4) + 4;
        Drop(4);
        if (hlit > 286 || hdist > 30) return Fail("too many length or distance symbols");
        uint8_t cl[19] = {0};
        Refill();  // 19*3 = 57 bits max; refill midway
        for (unsigned i = 0; i < hclen; ++i) {
            if (i == 10) Refill();
            cl[kClOrder[i]] = static_cast<uint8_t>(Bits(3));
            Drop(3);
        }
        Entry clt[CL_CAP];
        if (!BuildTable(Kind::CodeLen, cl, 19, CL_ROOT, clt, CL_CAP))
            return Fail("invalid code length code");
        uint8_t lens[286 + 30];
        const unsigned total = hlit + hdist;
        unsigned i = 0;
        while (i < total) {
            Refill();
            const Entry e = clt[Bits(CL_ROOT)];
            if (e.op == OP_BAD) return Fail("invalid code length symbol");
            Drop(e.len);
            const unsigned sym = e.val;
            if (sym < 16) {
                lens[i++] = static_cast<uint8_t>(sym);
                continue;
            }
            unsigned rep;
            uint8_t v = 0;
            if (sym == 16) {
                if (i == 0) return Fail("repeat with no previous length");
                v = lens[i - 1];
                rep = 3 + Bits(2);
                Drop(2);
            } else if (sym == 17) {
                rep = 3 + Bits(3);
                Drop(3);
            } else {
                rep = 11 + Bits(7);
                Drop(7);
            }
            if (i + rep > total) return Fail("code length repeat overflows");
            while (rep--) lens[i++] = v;
        }
        if (lens[256] == 0) return Fail("missing end-of-block code");
        if (!BuildTable(Kind::LitLen, lens, static_cast<int>(hlit), LIT_ROOT, lit_, LIT_CAP))
            return Fail("invalid literal/length code");
        if (!BuildTable(Kind::Dist, lens + hlit, static_cast<int>(hdist), DIST_ROOT, dist_, DIST_CAP))
            return Fail("invalid distance code");
        return Huffman(lit_, dist_);
    }

    bool Huffman(const Entry* lit, const Entry* dist) {
        uint8_t* out = out_;
        uint8_t* const end = end_;
        uint8_t* const start = dst_;
        for (;;) {
            Refill();
            Entry e = Decode(lit, LIT_ROOT);
            Drop(e.len);
            if (e.op == OP_LIT) {
                if (out == end) {
                    out_ = out;
                    return Fail("output buffer too small");
                }
                *out++ = static_cast<uint8_t>(e.val);
                // A second literal (root table only) fits in the remaining >= 41 bits.
                e = lit[bitbuf_ & ((1u << LIT_ROOT) - 1)];
                if (e.op != OP_LIT) continue;
                Drop(e.len);
                if (out == end) {
                    out_ = out;
                    return Fail("output buffer too small");
                }
                *out++ = static_cast<uint8_t>(e.val);
                continue;
            }
            if (e.op == OP_EOB) break;
            if (e.op >= OP_LIT) {
                out_ = out;
                return Fail("invalid literal/length code");
            }
            size_t length = e.val + Bits(e.op);
            Drop(e.op);
            const Entry d = Decode(dist, DIST_ROOT);
            if (d.op >= OP_LIT) {
                out_ = out;
                return Fail("invalid distance code");
            }
            Drop(d.len);
            const size_t distance = d.val + Bits(d.op);
            Drop(d.op);
            if (distance > static_cast<size_t>(out - start)) {
                out_ = out;
                return Fail("distance too far back");
            }
            const size_t room = static_cast<size_t>(end - out);
            if (length > room) {
                out_ = out;
                return Fail("output buffer too small");
            }
            const uint8_t* s = out - distance;
            if (distance >= 8 && room >= length + 8) {
                uint8_t* o = out;
                uint8_t* const stop = out + length;
                do {
                    std::memcpy(o, s, 8);
                    o += 8;
                    s += 8;
                } while (o < stop);
            } else if (distance == 1) {
                std::memset(out, *s, length);
            } else {
                for (size_t k = 0; k < length; ++k) out[k] = s[k];
            }
            out += length;
        }
        out_ = out;
        return true;
    }
};

bool DoInflate(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen, size_t* written,
               const char** err, bool allowZlib) {
    if (written) *written = 0;
    size_t start = 0;
    bool zlib = false;
    if (allowZlib && srcLen >= 2) {
        const unsigned cmf = src[0], flg = src[1];
        if ((cmf & 0x0F) == 8 && (cmf >> 4) <= 7 && ((cmf << 8) | flg) % 31 == 0 && !(flg & 0x20)) {
            zlib = true;
            start = 2;
        }
    }
    // Inflater holds ~57 KB of tables: allocate it rather than using the stack.
    Inflater* h = new (std::nothrow) Inflater(src, srcLen, dst, dstLen);
    if (!h) {
        if (err) *err = "out of memory";
        return false;
    }
    bool ok = h->Run(start);
    const size_t produced = h->Written();
    if (written) *written = produced;
    if (!ok) {
        if (err) *err = h->err;
        delete h;
        return false;
    }
    if (zlib) {
        const size_t p = h->AlignedPos();
        if (p <= srcLen && srcLen - p >= 4) {
            const uint32_t want = (uint32_t(src[p]) << 24) | (uint32_t(src[p + 1]) << 16) |
                                  (uint32_t(src[p + 2]) << 8) | src[p + 3];
            if (Adler32(1, dst, produced) != want) {
                if (err) *err = "zlib Adler-32 checksum mismatch";
                delete h;
                return false;
            }
        }
    }
    delete h;
    return true;
}

}  // namespace

uint32_t Adler32(uint32_t adler, const uint8_t* data, size_t len) {
    uint32_t a = adler & 0xFFFF, b = adler >> 16;
    while (len) {
        size_t n = len < 5552 ? len : 5552;
        len -= n;
        while (n >= 8) {
            a += data[0]; b += a;
            a += data[1]; b += a;
            a += data[2]; b += a;
            a += data[3]; b += a;
            a += data[4]; b += a;
            a += data[5]; b += a;
            a += data[6]; b += a;
            a += data[7]; b += a;
            data += 8;
            n -= 8;
        }
        while (n--) {
            a += *data++;
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    return (b << 16) | a;
}

bool ZlibDecompress(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen,
                    size_t* written, const char** err) {
    return DoInflate(src, srcLen, dst, dstLen, written, err, true);
}

bool RawInflate(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen, size_t* written,
                const char** err) {
    return DoInflate(src, srcLen, dst, dstLen, written, err, false);
}
