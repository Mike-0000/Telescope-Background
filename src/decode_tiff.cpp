// Custom TIFF / BigTIFF decoder: classic and BigTIFF, both byte orders, first IFD only,
// strips or tiles, compression none / LZW / Deflate / PackBits, horizontal predictor,
// 8 or 16 bits per sample, RGB(A) or grayscale, chunky planar configuration.
// The whole file is memory-mapped (x64: files larger than 4 GB are fine) and decoded in
// parallel; every offset and length is validated against the file size.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "decode_internal.h"
#include "inflate.h"
#include "lzw.h"

namespace {

std::string Win32Error(const char* what) {
    return std::string(what) + " (error " + std::to_string(GetLastError()) + ")";
}

class MappedFile {
public:
    MappedFile() = default;
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;
    ~MappedFile() {
        if (data_) UnmapViewOfFile(data_);
        if (map_) CloseHandle(map_);
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    }
    bool Open(const std::wstring& path, std::string* err) {
        file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) return *err = Win32Error("cannot open file"), false;
        LARGE_INTEGER sz;
        if (!GetFileSizeEx(file_, &sz)) return *err = Win32Error("cannot get file size"), false;
        size_ = static_cast<uint64_t>(sz.QuadPart);
        if (size_ < 16) return *err = "file too small to be a TIFF", false;
        map_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!map_) return *err = Win32Error("cannot map file"), false;
        data_ = static_cast<const uint8_t*>(MapViewOfFile(map_, FILE_MAP_READ, 0, 0, 0));
        if (!data_) return *err = Win32Error("cannot map view of file"), false;
        return true;
    }
    const uint8_t* Data() const { return data_; }
    uint64_t Size() const { return size_; }

private:
    HANDLE file_ = INVALID_HANDLE_VALUE;
    HANDLE map_ = nullptr;
    const uint8_t* data_ = nullptr;
    uint64_t size_ = 0;
};

enum : uint16_t {
    TAG_WIDTH = 256,
    TAG_HEIGHT = 257,
    TAG_BPS = 258,
    TAG_COMPRESSION = 259,
    TAG_PHOTOMETRIC = 262,
    TAG_FILLORDER = 266,
    TAG_STRIPOFFSETS = 273,
    TAG_SPP = 277,
    TAG_ROWSPERSTRIP = 278,
    TAG_STRIPBYTECOUNTS = 279,
    TAG_PLANAR = 284,
    TAG_PREDICTOR = 317,
    TAG_TILEWIDTH = 322,
    TAG_TILELENGTH = 323,
    TAG_TILEOFFSETS = 324,
    TAG_TILEBYTECOUNTS = 325,
    TAG_SAMPLEFORMAT = 339,
};

enum : uint32_t {
    COMP_NONE = 1,
    COMP_LZW = 5,
    COMP_DEFLATE = 8,
    COMP_PACKBITS = 32773,
    COMP_DEFLATE_OLD = 32946,
};

const char* CompressionName(uint32_t c) {
    switch (c) {
        case COMP_NONE: return "uncompressed";
        case COMP_LZW: return "LZW";
        case COMP_DEFLATE:
        case COMP_DEFLATE_OLD: return "deflate";
        case COMP_PACKBITS: return "PackBits";
        default: return "?";
    }
}

bool PackBitsDecode(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen, size_t* written) {
    size_t i = 0, o = 0;
    while (i < srcLen && o < dstLen) {
        const int n = static_cast<int8_t>(src[i++]);
        if (n >= 0) {
            const size_t cnt = static_cast<size_t>(n) + 1;
            if (srcLen - i < cnt || dstLen - o < cnt) return false;
            std::memcpy(dst + o, src + i, cnt);
            i += cnt;
            o += cnt;
        } else if (n != -128) {
            const size_t cnt = static_cast<size_t>(1 - n);
            if (i >= srcLen || dstLen - o < cnt) return false;
            std::memset(dst + o, src[i++], cnt);
            o += cnt;
        }
    }
    *written = o;
    return true;
}

struct WorkItem {
    uint32_t y0;
    uint32_t rows;
    uint32_t c0;  // strips: first strip; tiles: tile row index
    uint32_t c1;  // strips: one past last strip
};

struct WorkerBuffers {
    std::vector<uint8_t> band;
    std::vector<uint8_t> scratch;
};

class TiffImage final : public SourceImage {
public:
    bool Open(const std::wstring& path, std::string* err);

    uint32_t Width() const override { return w_; }
    uint32_t Height() const override { return h_; }
    std::string Describe() const override;
    bool DecodeAll(const RowSink& sink, int threads, const std::atomic<bool>* cancel,
                   std::string* err) override;

private:
    MappedFile f_;
    bool be_ = false;
    bool big_ = false;
    uint32_t w_ = 0, h_ = 0;
    uint32_t spp_ = 1, bps_ = 0, comp_ = COMP_NONE, photo_ = 0, pred_ = 1;
    bool tiled_ = false;
    uint32_t rps_ = 0;  // strips: rows per strip (clamped to height)
    uint32_t tw_ = 0, th_ = 0, tilesAcross_ = 0, tilesDown_ = 0;
    uint64_t numChunks_ = 0;
    std::vector<uint64_t> offsets_, counts_;
    uint32_t bytesPerSample_ = 1;
    uint64_t pixBytes_ = 0;     // raw bytes per pixel
    uint64_t rowBytes_ = 0;     // raw bytes per strip row (image width)
    uint64_t tileRowBytes_ = 0;  // raw bytes per tile row
    bool direct8_ = false;      // raw 8-bit RGB == output format
    std::vector<WorkItem> items_;

    // --- file reading (all bounds-checked) ---
    bool Rd16(uint64_t off, uint32_t* v) const {
        if (off > f_.Size() || f_.Size() - off < 2) return false;
        const uint8_t* p = f_.Data() + off;
        *v = be_ ? (uint32_t(p[0]) << 8 | p[1]) : (uint32_t(p[1]) << 8 | p[0]);
        return true;
    }
    bool Rd32(uint64_t off, uint32_t* v) const {
        if (off > f_.Size() || f_.Size() - off < 4) return false;
        const uint8_t* p = f_.Data() + off;
        uint32_t x;
        std::memcpy(&x, p, 4);
        *v = be_ ? _byteswap_ulong(x) : x;
        return true;
    }
    bool Rd64(uint64_t off, uint64_t* v) const {
        if (off > f_.Size() || f_.Size() - off < 8) return false;
        uint64_t x;
        std::memcpy(&x, f_.Data() + off, 8);
        *v = be_ ? _byteswap_uint64(x) : x;
        return true;
    }
    bool ReadValues(uint32_t type, uint64_t count, uint64_t fieldOff, std::vector<uint64_t>* out,
                    std::string* err) const;

    uint32_t StripRows(uint64_t s) const {
        const uint64_t y0 = s * rps_;
        return static_cast<uint32_t>(std::min<uint64_t>(rps_, h_ - y0));
    }
    bool Decompress(uint64_t chunk, uint8_t* dst, uint64_t expected, std::string* err) const;
    void PostProcess(uint8_t* raw, uint32_t rows, uint32_t rowPixels, uint64_t rowBytes) const;
    void ConvertRow(const uint8_t* raw, uint32_t npix, uint8_t* rgb) const;
    bool DoItem(const WorkItem& it, WorkerBuffers& wb, const RowSink& sink,
                const std::atomic<bool>* cancel, const std::atomic<bool>& stop, std::string* err) const;
    void Prefetch(uint64_t c0, uint64_t c1) const;
};

bool TiffImage::ReadValues(uint32_t type, uint64_t count, uint64_t fieldOff, std::vector<uint64_t>* out,
                           std::string* err) const {
    uint32_t size;
    switch (type) {
        case 1: case 6: case 7: size = 1; break;    // BYTE, SBYTE, UNDEFINED
        case 3: case 8: size = 2; break;            // SHORT, SSHORT
        case 4: case 9: case 13: size = 4; break;   // LONG, SLONG, IFD
        case 16: case 17: case 18: size = 8; break; // LONG8, SLONG8, IFD8
        default: return *err = "unsupported field type " + std::to_string(type), false;
    }
    if (count > f_.Size() / size) return *err = "tag value count too large", false;
    const uint64_t total = count * size;
    uint64_t dataOff = fieldOff;
    if (total > (big_ ? 8u : 4u)) {
        if (big_) {
            if (!Rd64(fieldOff, &dataOff)) return *err = "truncated IFD", false;
        } else {
            uint32_t o;
            if (!Rd32(fieldOff, &o)) return *err = "truncated IFD", false;
            dataOff = o;
        }
    }
    if (dataOff > f_.Size() || f_.Size() - dataOff < total) return *err = "tag data outside file", false;
    out->resize(static_cast<size_t>(count));
    const uint8_t* p = f_.Data() + dataOff;
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t v;
        if (size == 1) {
            v = p[i];
        } else if (size == 2) {
            uint32_t x;
            Rd16(dataOff + i * 2, &x);
            v = x;
        } else if (size == 4) {
            uint32_t x;
            Rd32(dataOff + i * 4, &x);
            v = x;
        } else {
            Rd64(dataOff + i * 8, &v);
        }
        (*out)[static_cast<size_t>(i)] = v;
    }
    return true;
}

bool TiffImage::Open(const std::wstring& path, std::string* err) {
    if (!f_.Open(path, err)) return false;
    const uint8_t* d = f_.Data();
    if (d[0] == 'I' && d[1] == 'I') be_ = false;
    else if (d[0] == 'M' && d[1] == 'M') be_ = true;
    else return *err = "not a TIFF file", false;
    uint32_t magic;
    Rd16(2, &magic);
    uint64_t ifd;
    if (magic == 42) {
        uint32_t o;
        Rd32(4, &o);
        ifd = o;
    } else if (magic == 43) {
        big_ = true;
        uint32_t bytesize, zero;
        Rd16(4, &bytesize);
        Rd16(6, &zero);
        if (bytesize != 8 || zero != 0) return *err = "bad BigTIFF header", false;
        Rd64(8, &ifd);
    } else {
        return *err = "bad TIFF magic number", false;
    }
    if (ifd < 8) return *err = "bad IFD offset", false;

    uint64_t n;
    uint64_t entryBase;
    const uint64_t entrySize = big_ ? 20 : 12;
    if (big_) {
        if (!Rd64(ifd, &n)) return *err = "IFD outside file", false;
        entryBase = ifd + 8;
    } else {
        uint32_t c;
        if (!Rd16(ifd, &c)) return *err = "IFD outside file", false;
        n = c;
        entryBase = ifd + 2;
    }
    if (n == 0 || n > 100000) return *err = "bad IFD entry count", false;
    if (entryBase > f_.Size() || (f_.Size() - entryBase) / entrySize < n) return *err = "IFD outside file", false;

    bool haveW = false, haveH = false, havePhoto = false, haveRps = false, havePlanar = false;
    bool haveTW = false, haveTH = false;
    uint64_t rps = 0xFFFFFFFFull, planar = 1, sampleFormat = 1, fillOrder = 1;
    std::vector<uint64_t> bpsv, stripOff, stripCnt, tileOff, tileCnt, sfv;
    bool haveStripCnt = false, haveTileCnt = false, haveStripOff = false, haveTileOff = false;
    std::vector<uint64_t> v;
    for (uint64_t i = 0; i < n; ++i) {
        const uint64_t e = entryBase + i * entrySize;
        uint32_t tag, type;
        Rd16(e, &tag);
        Rd16(e + 2, &type);
        uint64_t count;
        if (big_) {
            Rd64(e + 4, &count);
        } else {
            uint32_t c;
            Rd32(e + 4, &c);
            count = c;
        }
        const uint64_t field = e + (big_ ? 12 : 8);
        switch (tag) {
            case TAG_WIDTH: case TAG_HEIGHT: case TAG_BPS: case TAG_COMPRESSION: case TAG_PHOTOMETRIC:
            case TAG_FILLORDER: case TAG_STRIPOFFSETS: case TAG_SPP: case TAG_ROWSPERSTRIP:
            case TAG_STRIPBYTECOUNTS: case TAG_PLANAR: case TAG_PREDICTOR: case TAG_TILEWIDTH:
            case TAG_TILELENGTH: case TAG_TILEOFFSETS: case TAG_TILEBYTECOUNTS: case TAG_SAMPLEFORMAT:
                break;
            default:
                continue;  // tag not needed
        }
        std::string e2;
        if (!ReadValues(type, count, field, &v, &e2)) return *err = "tag " + std::to_string(tag) + ": " + e2, false;
        const bool isArray = tag == TAG_BPS || tag == TAG_STRIPOFFSETS || tag == TAG_STRIPBYTECOUNTS ||
                             tag == TAG_TILEOFFSETS || tag == TAG_TILEBYTECOUNTS || tag == TAG_SAMPLEFORMAT;
        if (v.empty()) return *err = "tag " + std::to_string(tag) + " has no value", false;
        if (!isArray && v.size() != 1) return *err = "tag " + std::to_string(tag) + " has multiple values", false;
        const uint64_t x = v[0];
        auto u32 = [&](uint32_t* dst) -> bool {
            if (x > 0xFFFFFFFFull) return *err = "tag " + std::to_string(tag) + " value too large", false;
            *dst = static_cast<uint32_t>(x);
            return true;
        };
        switch (tag) {
            case TAG_WIDTH: if (!u32(&w_)) return false; haveW = true; break;
            case TAG_HEIGHT: if (!u32(&h_)) return false; haveH = true; break;
            case TAG_BPS: bpsv = v; break;
            case TAG_COMPRESSION: if (!u32(&comp_)) return false; break;
            case TAG_PHOTOMETRIC: if (!u32(&photo_)) return false; havePhoto = true; break;
            case TAG_FILLORDER: fillOrder = x; break;
            case TAG_STRIPOFFSETS: stripOff = v; haveStripOff = true; break;
            case TAG_SPP: if (!u32(&spp_)) return false; break;
            case TAG_ROWSPERSTRIP: rps = x; haveRps = true; break;
            case TAG_STRIPBYTECOUNTS: stripCnt = v; haveStripCnt = true; break;
            case TAG_PLANAR: planar = x; havePlanar = true; break;
            case TAG_PREDICTOR: if (!u32(&pred_)) return false; break;
            case TAG_TILEWIDTH: if (!u32(&tw_)) return false; haveTW = true; break;
            case TAG_TILELENGTH: if (!u32(&th_)) return false; haveTH = true; break;
            case TAG_TILEOFFSETS: tileOff = v; haveTileOff = true; break;
            case TAG_TILEBYTECOUNTS: tileCnt = v; haveTileCnt = true; break;
            case TAG_SAMPLEFORMAT: sfv = v; break;
        }
    }
    (void)haveRps;
    (void)havePlanar;

    // --- validation ---
    if (!haveW || !haveH) return *err = "missing image width/height", false;
    if (w_ == 0 || h_ == 0) return *err = "image has zero size", false;
    if (w_ > 1000000 || h_ > 1000000) return *err = "image dimensions too large", false;
    if (spp_ < 1 || spp_ > 64) return *err = "unsupported SamplesPerPixel " + std::to_string(spp_), false;
    if (bpsv.empty()) return *err = "missing BitsPerSample (1-bit images are not supported)", false;
    bps_ = static_cast<uint32_t>(bpsv[0]);
    for (uint64_t b : bpsv)
        if (b != bps_) return *err = "BitsPerSample differs between samples", false;
    if (bps_ != 8 && bps_ != 16) return *err = "unsupported BitsPerSample " + std::to_string(bps_), false;
    for (uint64_t s : sfv)
        if (s != 1) return *err = "unsupported SampleFormat " + std::to_string(s) + " (only unsigned integer)", false;
    (void)sampleFormat;
    if (planar != 1) return *err = "planar configuration " + std::to_string(planar) + " is not supported", false;
    if (fillOrder != 1) return *err = "FillOrder 2 is not supported", false;
    if (comp_ != COMP_NONE && comp_ != COMP_LZW && comp_ != COMP_DEFLATE && comp_ != COMP_DEFLATE_OLD &&
        comp_ != COMP_PACKBITS)
        return *err = "unsupported compression " + std::to_string(comp_), false;
    if (pred_ == 3) return *err = "floating-point predictor is not supported", false;
    if (pred_ != 1 && pred_ != 2) return *err = "unsupported predictor " + std::to_string(pred_), false;
    if (!havePhoto) photo_ = spp_ >= 3 ? 2 : 1;
    if (photo_ == 2) {
        if (spp_ < 3) return *err = "RGB image with fewer than 3 samples per pixel", false;
    } else if (photo_ == 0 || photo_ == 1) {
        // grayscale; extra samples (alpha) are dropped
    } else {
        return *err = "unsupported photometric interpretation " + std::to_string(photo_), false;
    }
    bytesPerSample_ = bps_ / 8;
    pixBytes_ = uint64_t(spp_) * bytesPerSample_;
    rowBytes_ = pixBytes_ * w_;
    direct8_ = bps_ == 8 && spp_ == 3 && photo_ == 2;

    if (haveTW || haveTH || haveTileOff) {
        tiled_ = true;
        if (!haveTW || !haveTH || !haveTileOff) return *err = "incomplete tile tags", false;
        if (tw_ == 0 || th_ == 0 || tw_ > 65536 || th_ > 65536) return *err = "bad tile size", false;
        tilesAcross_ = (w_ + tw_ - 1) / tw_;
        tilesDown_ = (h_ + th_ - 1) / th_;
        numChunks_ = uint64_t(tilesAcross_) * tilesDown_;
        tileRowBytes_ = pixBytes_ * tw_;
        offsets_ = std::move(tileOff);
        if (haveTileCnt) counts_ = std::move(tileCnt);
        else if (comp_ != COMP_NONE) return *err = "missing TileByteCounts", false;
        else counts_.assign(static_cast<size_t>(numChunks_), tileRowBytes_ * th_);
    } else {
        if (!haveStripOff) return *err = "missing StripOffsets", false;
        if (rps == 0) return *err = "RowsPerStrip is zero", false;
        rps_ = static_cast<uint32_t>(std::min<uint64_t>(rps, h_));
        numChunks_ = (uint64_t(h_) + rps_ - 1) / rps_;
        offsets_ = std::move(stripOff);
        if (haveStripCnt) {
            counts_ = std::move(stripCnt);
        } else if (comp_ != COMP_NONE) {
            return *err = "missing StripByteCounts", false;
        } else {
            counts_.resize(static_cast<size_t>(numChunks_));
            for (uint64_t s = 0; s < numChunks_; ++s) counts_[static_cast<size_t>(s)] = StripRows(s) * rowBytes_;
        }
    }
    if (offsets_.size() < numChunks_) return *err = "too few strip/tile offsets", false;
    if (counts_.size() < numChunks_) return *err = "too few strip/tile byte counts", false;
    offsets_.resize(static_cast<size_t>(numChunks_));
    counts_.resize(static_cast<size_t>(numChunks_));
    for (uint64_t c = 0; c < numChunks_; ++c) {
        const uint64_t off = offsets_[static_cast<size_t>(c)], cnt = counts_[static_cast<size_t>(c)];
        if (off > f_.Size() || cnt > f_.Size() - off)
            return *err = "strip/tile " + std::to_string(c) + " lies outside the file", false;
        if (comp_ == COMP_NONE) {
            const uint64_t need = tiled_ ? tileRowBytes_ * th_ : StripRows(c) * rowBytes_;
            if (cnt < need) return *err = "uncompressed strip/tile " + std::to_string(c) + " is too short", false;
        }
    }

    // --- work items ---
    if (tiled_) {
        for (uint32_t ty = 0; ty < tilesDown_; ++ty) {
            const uint32_t y0 = ty * th_;
            items_.push_back({y0, std::min(th_, h_ - y0), ty, ty + 1});
        }
    } else if (comp_ == COMP_NONE) {
        // Any row range can be decoded independently: bands of 64 rows, cut at strip
        // boundaries when strips are tall (so most bands can be passed zero-copy).
        uint32_t y = 0;
        while (y < h_) {
            uint32_t end = std::min(h_, y + 64);
            if (rps_ >= 64) end = std::min<uint32_t>(end, static_cast<uint32_t>((uint64_t(y) / rps_ + 1) * rps_));
            items_.push_back({y, end - y, 0, 0});
            y = end;
        }
    } else {
        // Group consecutive small strips into batches of >= 64 rows.
        uint64_t s = 0;
        while (s < numChunks_) {
            const uint32_t y0 = static_cast<uint32_t>(s * rps_);
            uint32_t rows = 0;
            const uint64_t c0 = s;
            do {
                rows += StripRows(s);
                ++s;
            } while (s < numChunks_ && rows < 64);
            items_.push_back({y0, rows, static_cast<uint32_t>(c0), static_cast<uint32_t>(s)});
        }
    }
    return true;
}

std::string TiffImage::Describe() const {
    std::string s = big_ ? "BigTIFF" : "TIFF";
    s += be_ ? " (big-endian) " : " ";
    s += CompressionName(comp_);
    if (pred_ == 2) s += "+predictor";
    s += " " + std::to_string(bps_) + "-bit ";
    if (photo_ == 2) s += spp_ == 3 ? "RGB" : spp_ == 4 ? "RGBA" : "RGB+" + std::to_string(spp_ - 3);
    else s += photo_ == 0 ? "gray (WhiteIsZero)" : "gray";
    if (photo_ != 2 && spp_ > 1) s += "+" + std::to_string(spp_ - 1);
    if (tiled_)
        s += ", " + std::to_string(numChunks_) + " tiles of " + std::to_string(tw_) + "x" + std::to_string(th_);
    else
        s += ", " + std::to_string(numChunks_) + (numChunks_ == 1 ? " strip of " : " strips of ") +
             std::to_string(rps_) + " rows";
    return s;
}

bool TiffImage::Decompress(uint64_t chunk, uint8_t* dst, uint64_t expected, std::string* err) const {
    const uint8_t* src = f_.Data() + offsets_[static_cast<size_t>(chunk)];
    const size_t len = static_cast<size_t>(counts_[static_cast<size_t>(chunk)]);
    const size_t want = static_cast<size_t>(expected);
    size_t got = 0;
    const char* msg = nullptr;
    bool ok;
    switch (comp_) {
        case COMP_NONE:
            ok = len >= want;
            if (ok) std::memcpy(dst, src, want);
            got = want;
            if (!ok) msg = "uncompressed data too short";
            break;
        case COMP_LZW:
            ok = LzwDecode(src, len, dst, want, &got, &msg);
            break;
        case COMP_DEFLATE:
        case COMP_DEFLATE_OLD:
            ok = ZlibDecompress(src, len, dst, want, &got, &msg);
            break;
        case COMP_PACKBITS:
            ok = PackBitsDecode(src, len, dst, want, &got);
            if (!ok) msg = "corrupt PackBits data";
            break;
        default:
            ok = false;
            msg = "unsupported compression";
    }
    const char* kind = tiled_ ? "tile " : "strip ";
    if (!ok) {
        *err = kind + std::to_string(chunk) + ": " + (msg ? msg : "decode error");
        return false;
    }
    if (got != want) {
        *err = kind + std::to_string(chunk) + ": decompressed " + std::to_string(got) + " bytes, expected " +
               std::to_string(want);
        return false;
    }
    return true;
}

void TiffImage::PostProcess(uint8_t* raw, uint32_t rows, uint32_t rowPixels, uint64_t rowBytes) const {
    if (bps_ == 16 && be_) {
        const size_t n = static_cast<size_t>(rowBytes * rows) / 2;
        uint16_t* p = reinterpret_cast<uint16_t*>(raw);
        for (size_t i = 0; i < n; ++i) p[i] = _byteswap_ushort(p[i]);
    }
    if (pred_ != 2 || rowPixels < 2) return;
    const size_t spp = spp_;
    const size_t nsamp = size_t(rowPixels) * spp;
    for (uint32_t r = 0; r < rows; ++r) {
        uint8_t* row = raw + r * rowBytes;
        if (bps_ == 8) {
            if (spp == 3) {
                uint8_t a = row[0], b = row[1], c = row[2];
                for (size_t i = 3; i < nsamp; i += 3) {
                    a = static_cast<uint8_t>(a + row[i]);
                    b = static_cast<uint8_t>(b + row[i + 1]);
                    c = static_cast<uint8_t>(c + row[i + 2]);
                    row[i] = a;
                    row[i + 1] = b;
                    row[i + 2] = c;
                }
            } else {
                for (size_t i = spp; i < nsamp; ++i) row[i] = static_cast<uint8_t>(row[i] + row[i - spp]);
            }
        } else {
            uint16_t* p = reinterpret_cast<uint16_t*>(row);
            for (size_t i = spp; i < nsamp; ++i) p[i] = static_cast<uint16_t>(p[i] + p[i - spp]);
        }
    }
}

inline uint8_t To8(uint32_t v) { return static_cast<uint8_t>((v * 255u + 32767u) / 65535u); }

void TiffImage::ConvertRow(const uint8_t* raw, uint32_t npix, uint8_t* rgb) const {
    const size_t spp = spp_;
    if (bps_ == 8) {
        if (photo_ == 2) {
            if (spp == 3) {
                std::memcpy(rgb, raw, size_t(npix) * 3);
            } else {
                for (uint32_t i = 0; i < npix; ++i, raw += spp, rgb += 3) {
                    rgb[0] = raw[0];
                    rgb[1] = raw[1];
                    rgb[2] = raw[2];
                }
            }
        } else {
            const uint8_t x = photo_ == 0 ? 0xFF : 0;
            for (uint32_t i = 0; i < npix; ++i, raw += spp, rgb += 3) rgb[0] = rgb[1] = rgb[2] = raw[0] ^ x;
        }
    } else {
        const uint16_t* p = reinterpret_cast<const uint16_t*>(raw);
        if (photo_ == 2) {
            for (uint32_t i = 0; i < npix; ++i, p += spp, rgb += 3) {
                rgb[0] = To8(p[0]);
                rgb[1] = To8(p[1]);
                rgb[2] = To8(p[2]);
            }
        } else {
            const uint32_t x = photo_ == 0 ? 0xFFFF : 0;
            for (uint32_t i = 0; i < npix; ++i, p += spp, rgb += 3) rgb[0] = rgb[1] = rgb[2] = To8(p[0] ^ x);
        }
    }
}

void TiffImage::Prefetch(uint64_t c0, uint64_t c1) const {
    std::vector<WIN32_MEMORY_RANGE_ENTRY> r;
    for (uint64_t c = c0; c < c1; ++c) {
        const uint64_t cnt = counts_[static_cast<size_t>(c)];
        if (!cnt) continue;
        r.push_back({const_cast<uint8_t*>(f_.Data() + offsets_[static_cast<size_t>(c)]), static_cast<SIZE_T>(cnt)});
    }
    if (!r.empty()) PrefetchVirtualMemory(GetCurrentProcess(), r.size(), r.data(), 0);
}

bool TiffImage::DoItem(const WorkItem& it, WorkerBuffers& wb, const RowSink& sink,
                       const std::atomic<bool>* cancel, const std::atomic<bool>& stop, std::string* err) const {
    auto cancelled = [&]() { return (cancel && cancel->load(std::memory_order_relaxed)) || stop.load(std::memory_order_relaxed); };
    const size_t outStride = size_t(w_) * 3;
    const size_t bandBytes = outStride * it.rows;

    if (!tiled_ && comp_ == COMP_NONE) {
        const uint64_t s0 = it.y0 / rps_;
        const uint64_t s1 = (uint64_t(it.y0) + it.rows - 1) / rps_;
        auto rowPtr = [&](uint32_t y) {
            const uint64_t s = y / rps_;
            return f_.Data() + offsets_[static_cast<size_t>(s)] + (y - s * rps_) * rowBytes_;
        };
        if (direct8_ && pred_ == 1 && s0 == s1) {
            sink(it.y0, it.rows, rowPtr(it.y0));  // zero-copy straight from the mapped file
            return true;
        }
        Prefetch(s0, s1 + 1);
        wb.band.resize(bandBytes);
        if (!direct8_) wb.scratch.resize(static_cast<size_t>(rowBytes_));
        for (uint32_t r = 0; r < it.rows; ++r) {
            uint8_t* out = wb.band.data() + r * outStride;
            uint8_t* raw = direct8_ ? out : wb.scratch.data();
            std::memcpy(raw, rowPtr(it.y0 + r), static_cast<size_t>(rowBytes_));
            PostProcess(raw, 1, w_, rowBytes_);
            if (!direct8_) ConvertRow(raw, w_, out);
        }
        sink(it.y0, it.rows, wb.band.data());
        return true;
    }

    wb.band.resize(bandBytes);
    if (!tiled_) {
        Prefetch(it.c0, it.c1);
        for (uint64_t s = it.c0; s < it.c1; ++s) {
            if (cancelled()) return *err = "cancelled", false;
            const uint32_t rows = StripRows(s);
            const size_t yoff = static_cast<size_t>(s * rps_ - it.y0);
            const uint64_t expected = rows * rowBytes_;
            uint8_t* raw;
            if (direct8_) {
                raw = wb.band.data() + yoff * outStride;
            } else {
                wb.scratch.resize(static_cast<size_t>(expected));
                raw = wb.scratch.data();
            }
            if (!Decompress(s, raw, expected, err)) return false;
            PostProcess(raw, rows, w_, rowBytes_);
            if (!direct8_)
                for (uint32_t r = 0; r < rows; ++r)
                    ConvertRow(raw + r * rowBytes_, w_, wb.band.data() + (yoff + r) * outStride);
        }
    } else {
        const uint64_t c0 = uint64_t(it.c0) * tilesAcross_;
        Prefetch(c0, c0 + tilesAcross_);
        const uint64_t tileBytes = tileRowBytes_ * th_;
        wb.scratch.resize(static_cast<size_t>(tileBytes));
        for (uint32_t tx = 0; tx < tilesAcross_; ++tx) {
            if (cancelled()) return *err = "cancelled", false;
            uint8_t* raw = wb.scratch.data();
            if (!Decompress(c0 + tx, raw, tileBytes, err)) return false;
            PostProcess(raw, th_, tw_, tileRowBytes_);
            const uint32_t x0 = tx * tw_;
            const uint32_t npix = std::min(tw_, w_ - x0);
            for (uint32_t r = 0; r < it.rows; ++r)
                ConvertRow(raw + r * tileRowBytes_, npix, wb.band.data() + r * outStride + size_t(x0) * 3);
        }
    }
    if (cancelled()) return *err = "cancelled", false;
    sink(it.y0, it.rows, wb.band.data());
    return true;
}

bool TiffImage::DecodeAll(const RowSink& sink, int threads, const std::atomic<bool>* cancel, std::string* err) {
    std::atomic<size_t> next{0};
    std::atomic<bool> stop{false};
    std::mutex mu;
    std::string firstErr;
    auto worker = [&]() {
        WorkerBuffers wb;
        for (;;) {
            if (stop.load(std::memory_order_relaxed)) return;
            if (cancel && cancel->load(std::memory_order_relaxed)) {
                std::lock_guard<std::mutex> lk(mu);
                if (firstErr.empty()) firstErr = "cancelled";
                stop = true;
                return;
            }
            const size_t i = next.fetch_add(1);
            if (i >= items_.size()) return;
            std::string e;
            bool ok;
            try {
                ok = DoItem(items_[i], wb, sink, cancel, stop, &e);
            } catch (const std::bad_alloc&) {
                ok = false;
                e = "out of memory";
            } catch (const std::exception& ex) {
                ok = false;
                e = std::string("exception: ") + ex.what();
            } catch (...) {
                ok = false;
                e = "unknown exception";
            }
            if (!ok) {
                std::lock_guard<std::mutex> lk(mu);
                // Prefer a real error over "cancelled" caused by another worker's stop.
                if (firstErr.empty() || (firstErr == "cancelled" && e != "cancelled")) firstErr = e;
                stop = true;
                return;
            }
        }
    };
    const size_t n = std::max<size_t>(1, std::min<size_t>(threads < 1 ? 1 : threads, items_.size()));
    std::vector<std::thread> pool;
    try {
        for (size_t t = 1; t < n; ++t) pool.emplace_back(worker);
    } catch (...) {
        // could not start all threads; continue with those we have
    }
    worker();
    for (auto& t : pool) t.join();
    if (cancel && cancel->load() && firstErr.empty() && next.load() < items_.size()) firstErr = "cancelled";
    if (!firstErr.empty()) {
        if (err) *err = firstErr;
        return false;
    }
    return true;
}

}  // namespace

std::unique_ptr<SourceImage> OpenTiffImage(const std::wstring& path, std::string* err) {
    std::string e;
    auto img = std::make_unique<TiffImage>();
    bool ok;
    try {
        ok = img->Open(path, &e);
    } catch (const std::bad_alloc&) {
        ok = false;
        e = "out of memory";
    }
    if (!ok) {
        if (err) *err = "TIFF: " + e;
        return nullptr;
    }
    return img;
}
