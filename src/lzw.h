// TIFF LZW decoder (TIFF 6.0 section 13: MSB-first codes, 9..12 bits, ClearCode 256,
// EndOfInformation 257, code width increases one code early). No third-party code.
#pragma once
#include <cstddef>
#include <cstdint>

// Decodes src into dst. Decoding stops at EndOfInformation, at the end of the input, or
// when dst is exactly full. Returns true on success with *written = bytes produced (may be
// < dstLen if the stream ended early; callers needing an exact size must compare).
// Returns false on a corrupt stream or if the data does not fit in dst, setting *err (if
// non-null) to a static description. Old-style (pre-TIFF 6, LSB-first) LZW is rejected.
// Never reads outside src or writes outside dst. Thread-safe.
bool LzwDecode(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen, size_t* written,
               const char** err = nullptr);
