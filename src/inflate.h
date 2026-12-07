// Self-contained zlib (RFC 1950) / deflate (RFC 1951) decoder. No third-party code.
// Thread-safe: no shared mutable state (the fixed-Huffman tables are built once, thread-safely).
#pragma once
#include <cstddef>
#include <cstdint>

// Decompresses a zlib stream (2-byte header, deflate data, Adler-32 trailer) into dst.
// If src does not start with a valid zlib header it is decoded as raw deflate.
// The Adler-32 trailer is verified when present (a missing trailer is tolerated).
// Returns true when the final deflate block was decoded without error and the output fit
// into dst; *written receives the number of bytes produced (may be < dstLen; callers that
// need an exact size must compare). On failure returns false and, if err is non-null,
// sets *err to a static description. Never reads outside src or writes outside dst.
bool ZlibDecompress(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen,
                    size_t* written, const char** err = nullptr);

// Same, but src is always treated as raw deflate data (no header/trailer).
bool RawInflate(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen,
                size_t* written, const char** err = nullptr);

// Adler-32 checksum (start with adler = 1).
uint32_t Adler32(uint32_t adler, const uint8_t* data, size_t len);
