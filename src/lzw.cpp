#include "lzw.h"

#include <cstdlib>
#include <cstring>

namespace {

constexpr unsigned kClear = 256;
constexpr unsigned kEoi = 257;
constexpr unsigned kFirst = 258;
constexpr unsigned kMaxCodes = 4096;

struct Table {
    uint16_t prefix[kMaxCodes];
    uint16_t length[kMaxCodes];
    uint8_t suffix[kMaxCodes];
    uint8_t first[kMaxCodes];
};

}  // namespace

bool LzwDecode(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen, size_t* written,
               const char** err) {
    if (written) *written = 0;
    auto fail = [&](const char* m) {
        if (err) *err = m;
        return false;
    };
    if (srcLen >= 2 && src[0] == 0 && (src[1] & 1)) return fail("old-style LZW is not supported");

    Table t;  // ~24 KB on the stack
    for (unsigned i = 0; i < 256; ++i) {
        t.prefix[i] = 0;
        t.length[i] = 1;
        t.suffix[i] = static_cast<uint8_t>(i);
        t.first[i] = static_cast<uint8_t>(i);
    }

    uint8_t* out = dst;
    uint8_t* const end = dst + dstLen;
    // MSB-first bit buffer: valid bits are the top `cnt` bits of buf.
    uint64_t buf = 0;
    unsigned cnt = 0;
    size_t pos = 0;
    unsigned nbits = 9;
    unsigned next = kFirst;
    int old = -1;
    bool ok = true;

    for (;;) {
        if (out == end) break;  // all expected data produced (EOI may be absent)
        if (cnt < nbits) {
            if (pos + 8 <= srcLen) {
                uint64_t v;
                std::memcpy(&v, src + pos, 8);
                v = _byteswap_uint64(v);
                buf |= v >> cnt;
                pos += (63 - cnt) >> 3;
                cnt |= 56;
            } else {
                while (cnt <= 56) {
                    const uint64_t b = pos < srcLen ? src[pos] : 0;
                    ++pos;
                    buf |= b << (56 - cnt);
                    cnt += 8;
                }
            }
        }
        // Ran past the real input? Then the stream ended without EOI.
        if (uint64_t(pos) * 8 - cnt + nbits > uint64_t(srcLen) * 8) break;
        const unsigned code = static_cast<unsigned>(buf >> (64 - nbits));
        buf <<= nbits;
        cnt -= nbits;

        if (code == kEoi) break;
        if (code == kClear) {
            next = kFirst;
            nbits = 9;
            old = -1;
            continue;
        }
        if (old < 0) {
            if (code >= 256) {
                ok = fail("LZW: first code after clear is not a literal");
                break;
            }
            *out++ = static_cast<uint8_t>(code);
            old = static_cast<int>(code);
            continue;
        }
        uint8_t firstChar;
        if (code < next) {
            const unsigned L = t.length[code];
            if (static_cast<size_t>(end - out) < L) {
                ok = fail("LZW: output overflow");
                break;
            }
            if (code < 256) {
                *out = static_cast<uint8_t>(code);
            } else {
                uint8_t* p = out + L - 1;
                unsigned c = code;
                while (c >= kFirst) {
                    *p-- = t.suffix[c];
                    c = t.prefix[c];
                }
                *p = static_cast<uint8_t>(c);
            }
            out += L;
            firstChar = t.first[code];
        } else if (code == next) {
            const unsigned o = static_cast<unsigned>(old);
            const unsigned L = t.length[o] + 1u;
            if (static_cast<size_t>(end - out) < L) {
                ok = fail("LZW: output overflow");
                break;
            }
            firstChar = t.first[o];
            out[L - 1] = firstChar;
            uint8_t* p = out + L - 2;
            unsigned c = o;
            while (c >= kFirst) {
                *p-- = t.suffix[c];
                c = t.prefix[c];
            }
            *p = static_cast<uint8_t>(c);
            out += L;
        } else {
            ok = fail("LZW: invalid code");
            break;
        }
        if (next < kMaxCodes) {
            const unsigned o = static_cast<unsigned>(old);
            t.prefix[next] = static_cast<uint16_t>(o);
            t.suffix[next] = firstChar;
            t.length[next] = static_cast<uint16_t>(t.length[o] + 1);
            t.first[next] = t.first[o];
            ++next;
        }
        if (next >= (1u << nbits) - 1 && nbits < 12) ++nbits;
        old = static_cast<int>(code);
    }
    if (written) *written = static_cast<size_t>(out - dst);
    return ok;
}
