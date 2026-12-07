// Source image decoding. Custom TIFF/BigTIFF decoder (uncompressed, LZW, Deflate,
// PackBits, horizontal predictor) with no third-party code, plus a fallback to the
// Windows Imaging Component (part of Windows) for PNG/JPEG/BMP/etc.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

// Receives decoded pixels. rgb points to `rows` rows of `width` pixels, 3 bytes per pixel
// (R,G,B, 8 bits each), tightly packed (row stride = width * 3). Rows y0 .. y0+rows-1.
// May be called concurrently from several threads, always with disjoint row ranges.
// Every row of the image is delivered exactly once. The buffer is only valid during the call.
using RowSink = std::function<void(uint32_t y0, uint32_t rows, const uint8_t* rgb)>;

class SourceImage {
public:
    virtual ~SourceImage() = default;
    virtual uint32_t Width() const = 0;
    virtual uint32_t Height() const = 0;
    // Short human-readable description, e.g. "BigTIFF deflate+predictor 8-bit RGB".
    virtual std::string Describe() const = 0;
    // Decodes the whole image, delivering rows to sink. threads >= 1. If cancel becomes
    // true, returns false promptly with *err = "cancelled". Returns false with *err set on error.
    virtual bool DecodeAll(const RowSink& sink, int threads, const std::atomic<bool>* cancel,
                           std::string* err) = 0;
};

// Opens path (TIFF via the custom decoder, anything else via WIC).
// Returns nullptr and sets *err on failure. Requires COM initialised on the calling thread
// for the WIC path (DecodeAll may be called from the same thread).
std::unique_ptr<SourceImage> OpenSourceImage(const std::wstring& path, std::string* err);
