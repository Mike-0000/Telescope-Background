#include "cache.h"

#include "common.h"
#include "decode.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>

static bool SourceStamp(const std::wstring& path, uint64_t* size, uint64_t* time) {
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return false;
    *size = ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    *time = ((uint64_t)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
    return true;
}

std::wstring CachePathFor(const std::wstring& cacheDir, const std::wstring& sourcePath) {
    return JoinPath(cacheDir, FileNameOf(sourcePath) + L".tbc");
}

static bool ReadHeader(HANDLE f, CacheHeader* h) {
    DWORD got = 0;
    LARGE_INTEGER zero{};
    SetFilePointerEx(f, zero, nullptr, FILE_BEGIN);
    if (!ReadFile(f, h, sizeof(*h), &got, nullptr) || got != sizeof(*h)) return false;
    return memcmp(h->magic, "TBGCACHE", 8) == 0 && h->version == CACHE_VERSION && h->tile == TILE && h->width > 0 &&
           h->height > 0 && h->tilesX == (h->width + TILE - 1) / TILE &&
           h->tilesY == (h->height + TILE - 1) / TILE && h->mapBlock == MAP_BLOCK;
}

bool CacheIsValid(const std::wstring& cachePath, const std::wstring& sourcePath) {
    uint64_t size = 0, time = 0;
    // No source file: valid only for a NASA image we downloaded and deleted after preparing it
    // (marked by <cache>.downloaded); then the complete cache stands on its own.
    const bool haveSource = SourceStamp(sourcePath, &size, &time);
    if (!haveSource && (GetFileAttributesW(sourcePath.c_str()) != INVALID_FILE_ATTRIBUTES ||
                        GetFileAttributesW((cachePath + L".downloaded").c_str()) == INVALID_FILE_ATTRIBUTES))
        return false;
    HANDLE f = CreateFileW(cachePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    CacheHeader h;
    bool ok = ReadHeader(f, &h) && h.complete == 1 && (!haveSource || (h.sourceSize == size && h.sourceTime == time));
    if (ok) {
        LARGE_INTEGER fs;
        GetFileSizeEx(f, &fs);
        ok = (uint64_t)fs.QuadPart == h.mapOffset + (uint64_t)h.mapW * h.mapH;
    }
    CloseHandle(f);
    return ok;
}

namespace {
struct Mapping {
    HANDLE file = INVALID_HANDLE_VALUE, map = nullptr;
    uint8_t* view = nullptr;
    ~Mapping() {
        if (view) UnmapViewOfFile(view);
        if (map) CloseHandle(map);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }
};
}  // namespace

// See the comment in cache.h. tiles: the cache's tile area (TILE x TILE RGB tiles).
static std::vector<uint8_t> ComputeValidityMap(const uint8_t* tiles, uint32_t W, uint32_t H, uint32_t tilesX,
                                               int threads) {
    constexpr uint32_t C = 4;  // cell size in pixels (divides TILE)
    const uint32_t cw = (W + C - 1) / C, ch = (H + C - 1) / C;
    const uint32_t tilesY = (H + TILE - 1) / TILE;
    // cell: 0 = no dark pixel, 1 = some dark pixels, 2 = mostly dark (>= 3/4).
    std::vector<uint8_t> cell((size_t)cw * ch, 0);
    std::vector<uint8_t> full((size_t)cw * ch, 0);  // every pixel of the cell is dark
    {
        std::atomic<uint32_t> nextRow{0};
        auto work = [&] {
            std::vector<uint8_t> cnt((TILE / C) * (TILE / C));
            for (uint32_t ty; (ty = nextRow.fetch_add(1)) < tilesY;) {
                for (uint32_t tx = 0; tx < tilesX; tx++) {
                    std::fill(cnt.begin(), cnt.end(), (uint8_t)0);
                    const uint8_t* t = tiles + ((uint64_t)ty * tilesX + tx) * TILE_BYTES;
                    const uint32_t pw = (std::min)(TILE, W - tx * TILE), ph = (std::min)(TILE, H - ty * TILE);
                    for (uint32_t py = 0; py < ph; py++) {
                        const uint8_t* p = t + (size_t)py * TILE * 3;
                        uint8_t* crow = &cnt[(size_t)(py / C) * (TILE / C)];
                        for (uint32_t px = 0; px < pw; px++, p += 3)
                            if (p[0] <= 2 && p[1] <= 2 && p[2] <= 2) crow[px / C]++;
                    }
                    for (uint32_t cy = 0; cy < (ph + C - 1) / C; cy++) {
                        for (uint32_t cx = 0; cx < (pw + C - 1) / C; cx++) {
                            uint32_t n = cnt[(size_t)cy * (TILE / C) + cx];
                            if (!n) continue;
                            uint32_t px = (std::min)(C, pw - cx * C), py = (std::min)(C, ph - cy * C);
                            uint32_t gx = tx * (TILE / C) + cx, gy = ty * (TILE / C) + cy;
                            cell[(size_t)gy * cw + gx] = (n * 4 >= px * py * 3) ? 2 : 1;
                            full[(size_t)gy * cw + gx] = n == px * py;
                        }
                    }
                }
            }
        };
        std::vector<std::thread> pool;
        for (int i = 0; i < (std::max)(1, threads); i++) pool.emplace_back(work);
        for (auto& th : pool) th.join();
    }
    // Flood fill from the border through mostly-dark cells: that is the empty margin (3).
    std::vector<uint32_t> queue;
    auto seed = [&](uint32_t x, uint32_t y) {
        size_t i = (size_t)y * cw + x;
        if (cell[i] == 2) {
            cell[i] = 3;
            queue.push_back((uint32_t)i);
        }
    };
    for (uint32_t x = 0; x < cw; x++) { seed(x, 0); seed(x, ch - 1); }
    for (uint32_t y = 0; y < ch; y++) { seed(0, y); seed(cw - 1, y); }
    for (size_t qi = 0; qi < queue.size(); qi++) {
        uint32_t i = queue[qi], x = i % cw, y = i / cw;
        if (x > 0) seed(x - 1, y);
        if (x + 1 < cw) seed(x + 1, y);
        if (y > 0) seed(x, y - 1);
        if (y + 1 < ch) seed(x, y + 1);
    }
    // Holes inside the mosaic: a solid square of exactly black pixels (K x K cells, 48 px)
    // is missing data, not sky (stars break up even the darkest real sky). Such squares seed
    // a flood fill through the mostly-dark cells around them.
    {
        const uint32_t K = 12;
        std::vector<uint32_t> ps((size_t)(cw + 1) * (ch + 1), 0);  // prefix sums of full cells
        for (uint32_t y = 0; y < ch; y++)
            for (uint32_t x = 0; x < cw; x++)
                ps[(size_t)(y + 1) * (cw + 1) + x + 1] = full[(size_t)y * cw + x] + ps[(size_t)y * (cw + 1) + x + 1] +
                                                         ps[(size_t)(y + 1) * (cw + 1) + x] - ps[(size_t)y * (cw + 1) + x];
        queue.clear();
        for (uint32_t y = 0; y + K <= ch; y++)
            for (uint32_t x = 0; x + K <= cw; x++) {
                uint32_t sum = ps[(size_t)(y + K) * (cw + 1) + x + K] - ps[(size_t)y * (cw + 1) + x + K] -
                               ps[(size_t)(y + K) * (cw + 1) + x] + ps[(size_t)y * (cw + 1) + x];
                if (sum == K * K) seed(x + K / 2, y + K / 2);
            }
        for (size_t qi = 0; qi < queue.size(); qi++) {
            uint32_t i = queue[qi], x = i % cw, y = i / cw;
            if (x > 0) seed(x - 1, y);
            if (x + 1 < cw) seed(x + 1, y);
            if (y > 0) seed(x, y - 1);
            if (y + 1 < ch) seed(x, y + 1);
        }
    }
    std::vector<uint32_t>().swap(queue);
    // Cells with any dark pixel next to the margin hold the ragged edge itself (4).
    for (uint32_t y = 0; y < ch; y++) {
        for (uint32_t x = 0; x < cw; x++) {
            uint8_t& c = cell[(size_t)y * cw + x];
            if (c != 1 && c != 2) continue;
            bool edge = false;
            for (int dy = -1; dy <= 1 && !edge; dy++)
                for (int dx = -1; dx <= 1 && !edge; dx++) {
                    int nx = (int)x + dx, ny = (int)y + dy;
                    if (nx >= 0 && ny >= 0 && nx < (int)cw && ny < (int)ch && cell[(size_t)ny * cw + nx] == 3) edge = true;
                }
            if (edge) c = 4;
        }
    }
    // Blocks: valid unless a margin/edge cell lies within the block or 2 cells (8 px) around it.
    const uint32_t mw = (W + MAP_BLOCK - 1) / MAP_BLOCK, mh = (H + MAP_BLOCK - 1) / MAP_BLOCK;
    const int per = MAP_BLOCK / C, pad = 2;
    std::vector<uint8_t> map((size_t)mw * mh, 255);
    {
        std::atomic<uint32_t> nextRow{0};
        auto work = [&] {
            for (uint32_t by; (by = nextRow.fetch_add(1)) < mh;) {
                int y0 = (std::max)(0, (int)by * per - pad), y1 = (std::min)((int)ch, ((int)by + 1) * per + pad);
                for (uint32_t bx = 0; bx < mw; bx++) {
                    int x0 = (std::max)(0, (int)bx * per - pad), x1 = (std::min)((int)cw, ((int)bx + 1) * per + pad);
                    bool bad = false;
                    for (int y = y0; y < y1 && !bad; y++) {
                        const uint8_t* row = &cell[(size_t)y * cw];
                        for (int x = x0; x < x1; x++)
                            if (row[x] >= 3) { bad = true; break; }
                    }
                    if (bad) map[(size_t)by * mw + bx] = 0;
                }
            }
        };
        std::vector<std::thread> pool;
        for (int i = 0; i < (std::max)(1, threads); i++) pool.emplace_back(work);
        for (auto& th : pool) th.join();
    }
    return map;
}

bool BuildCache(const std::wstring& sourcePath, const std::wstring& cachePath, int threads,
                const std::atomic<bool>* cancel, std::string* err) {
    uint64_t srcSize, srcTime;
    if (!SourceStamp(sourcePath, &srcSize, &srcTime)) { *err = "cannot read source file"; return false; }
    std::unique_ptr<SourceImage> img = OpenSourceImage(sourcePath, err);
    if (!img) return false;
    const uint32_t W = img->Width(), H = img->Height();
    CacheHeader h{};
    memcpy(h.magic, "TBGCACHE", 8);
    h.version = CACHE_VERSION;
    h.tile = TILE;
    h.width = W;
    h.height = H;
    h.tilesX = (W + TILE - 1) / TILE;
    h.tilesY = (H + TILE - 1) / TILE;
    h.mapBlock = MAP_BLOCK;
    h.mapW = (W + MAP_BLOCK - 1) / MAP_BLOCK;
    h.mapH = (H + MAP_BLOCK - 1) / MAP_BLOCK;
    h.sourceSize = srcSize;
    h.sourceTime = srcTime;
    const uint64_t tilesBytes = (uint64_t)h.tilesX * h.tilesY * TILE_BYTES;
    h.mapOffset = CACHE_HEADER + tilesBytes;
    const uint64_t total = h.mapOffset + (uint64_t)h.mapW * h.mapH;

    printf("%s\n  %u x %u (%.2f gigapixels), %s\n  cache %.2f GB, %d threads\n", WideToUtf8(sourcePath).c_str(), W,
           H, (double)W * H / 1e9, img->Describe().c_str(), total / 1e9, threads);
    fflush(stdout);

    std::wstring tmp = cachePath + L".tmp";
    Mapping m;
    m.file = CreateFileW(tmp.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
    if (m.file == INVALID_HANDLE_VALUE) { *err = "cannot create cache file"; return false; }
    LARGE_INTEGER sz;
    sz.QuadPart = (LONGLONG)total;
    if (!SetFilePointerEx(m.file, sz, nullptr, FILE_BEGIN) || !SetEndOfFile(m.file)) {
        *err = "cannot size cache file (disk full?)";
        return false;
    }
    m.map = CreateFileMappingW(m.file, nullptr, PAGE_READWRITE, 0, 0, nullptr);
    if (!m.map) { *err = "CreateFileMapping failed"; return false; }
    m.view = (uint8_t*)MapViewOfFile(m.map, FILE_MAP_WRITE, 0, 0, 0);
    if (!m.view) { *err = "MapViewOfFile failed"; return false; }
    uint8_t* tiles = m.view + CACHE_HEADER;

    std::atomic<uint64_t> rowsDone{0};
    std::atomic<int> lastPct{-1};
    const double t0 = NowSeconds();

    RowSink sink = [&](uint32_t y0, uint32_t rows, const uint8_t* rgb) {
        for (uint32_t r = 0; r < rows; r++) {
            const uint32_t y = y0 + r;
            if (y >= H) break;
            const uint8_t* src = rgb + (size_t)r * W * 3;
            const uint32_t ty = y / TILE, ry = y % TILE;
            uint8_t* rowBase = tiles + (uint64_t)ty * h.tilesX * TILE_BYTES + (uint64_t)ry * TILE * 3;
            for (uint32_t tx = 0; tx < h.tilesX; tx++) {
                uint32_t n = W - tx * TILE;
                if (n > TILE) n = TILE;
                memcpy(rowBase + (uint64_t)tx * TILE_BYTES, src + (size_t)tx * TILE * 3, (size_t)n * 3);
            }
        }
        uint64_t done = rowsDone.fetch_add(rows) + rows;
        int pct = (int)(done * 100 / H);
        int prev = lastPct.load();
        if (pct / 5 != prev / 5 && lastPct.compare_exchange_strong(prev, pct)) {
            printf("  %3d%%  %.1f s\n", pct, NowSeconds() - t0);
            fflush(stdout);
        }
    };
    if (!img->DecodeAll(sink, threads, cancel, err)) return false;
    if (rowsDone.load() != H) { *err = "decoder delivered the wrong number of rows"; return false; }
    {
        uint64_t size2, time2;  // the source must not have changed while it was decoded
        if (!SourceStamp(sourcePath, &size2, &time2) || size2 != srcSize || time2 != srcTime) {
            *err = "the source file changed while it was being decoded";
            return false;
        }
    }

    printf("  finding the empty margins...\n");
    fflush(stdout);
    std::vector<uint8_t> map = ComputeValidityMap(tiles, W, H, h.tilesX, threads);
    size_t valid = 0;
    for (uint8_t v : map) valid += (v == 255);
    printf("  %.1f%% of the image area is usable (no margin in view)\n", valid * 100.0 / map.size());
    memcpy(m.view + h.mapOffset, map.data(), map.size());
    h.complete = 1;
    memcpy(m.view, &h, sizeof(h));
    if (!FlushViewOfFile(m.view, 0) || !FlushFileBuffers(m.file)) { *err = "flush failed"; return false; }
    UnmapViewOfFile(m.view);
    m.view = nullptr;
    CloseHandle(m.map);
    m.map = nullptr;
    CloseHandle(m.file);
    m.file = INVALID_HANDLE_VALUE;
    if (!MoveFileExW(tmp.c_str(), cachePath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        *err = "cannot rename cache file";
        return false;
    }
    printf("  done in %.1f s\n", NowSeconds() - t0);
    fflush(stdout);
    return true;
}

CacheImage::~CacheImage() {
    if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
}

bool CacheImage::Open(const std::wstring& path, std::string* err) {
    path_ = path;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           0, nullptr);
    if (f == INVALID_HANDLE_VALUE) { *err = "cannot open cache"; return false; }
    if (!ReadHeader(f, &hdr_) || hdr_.complete != 1) {
        CloseHandle(f);
        *err = "bad cache header";
        return false;
    }
    map_.resize((size_t)hdr_.mapW * hdr_.mapH);
    LARGE_INTEGER off;
    off.QuadPart = (LONGLONG)hdr_.mapOffset;
    DWORD got = 0;
    bool ok = SetFilePointerEx(f, off, nullptr, FILE_BEGIN) &&
              ReadFile(f, map_.data(), (DWORD)map_.size(), &got, nullptr) && got == map_.size();
    CloseHandle(f);
    if (!ok) { *err = "cannot read content map"; return false; }
    file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                        FILE_FLAG_NO_BUFFERING | FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (file_ == INVALID_HANDLE_VALUE) { *err = "cannot open cache for tile reads"; return false; }
    return true;
}

bool CacheImage::ReadTile(uint32_t tx, uint32_t ty, uint8_t* dst) {
    if (tx >= hdr_.tilesX || ty >= hdr_.tilesY) return false;
    uint64_t off = CACHE_HEADER + ((uint64_t)ty * hdr_.tilesX + tx) * TILE_BYTES;
    OVERLAPPED ov{};
    ov.Offset = (DWORD)off;
    ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    return ReadFile(file_, dst, TILE_BYTES, &got, &ov) && got == TILE_BYTES;
}

bool CacheImage::ReadRegion(int x, int y, int w, int h, std::vector<uint8_t>* rgb) {
    rgb->assign((size_t)w * h * 3, 0);
    uint8_t* buf = (uint8_t*)VirtualAlloc(nullptr, TILE_BYTES, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!buf) return false;
    bool ok = true;
    int tx0 = (std::max)(0, x) / (int)TILE, ty0 = (std::max)(0, y) / (int)TILE;
    int tx1 = (std::min)((int)Width() - 1, x + w - 1) / (int)TILE;
    int ty1 = (std::min)((int)Height() - 1, y + h - 1) / (int)TILE;
    for (int ty = ty0; ty <= ty1 && ok; ty++) {
        for (int tx = tx0; tx <= tx1 && ok; tx++) {
            if (!ReadTile(tx, ty, buf)) { ok = false; break; }
            for (int py = 0; py < (int)TILE; py++) {
                int iy = ty * (int)TILE + py;
                if (iy < y || iy >= y + h || iy >= (int)Height()) continue;
                for (int px = 0; px < (int)TILE; px++) {
                    int ix = tx * (int)TILE + px;
                    if (ix < x || ix >= x + w || ix >= (int)Width()) continue;
                    memcpy(&(*rgb)[((size_t)(iy - y) * w + (ix - x)) * 3], buf + ((size_t)py * TILE + px) * 3, 3);
                }
            }
        }
    }
    VirtualFree(buf, 0, MEM_RELEASE);
    return ok;
}
