// Tile cache (.tbc): a source image decoded once into raw 8-bit RGB tiles, so the
// wallpaper can read any part of a gigapixel image with one aligned read per tile.
//
// Layout: [4096-byte header][tilesX*tilesY tiles, each TILE*TILE*3 bytes, row-major
// tiles, row-major pixels inside a tile, edge tiles padded with black][validity map].
// The validity map has one byte per MAP_BLOCK x MAP_BLOCK block: 255 if the block holds
// only real image data, 0 if it touches the empty (black) area around a mosaic. The empty
// area is found by flood-filling from the image border through mostly-black 4x4 cells,
// so dark sky inside the image (which has scattered pure-black pixels) is not mistaken
// for it. The camera only goes where every block on screen is 255.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

constexpr uint32_t TILE = 512;
constexpr uint32_t TILE_BYTES = TILE * TILE * 3;  // 786432, a multiple of 4096
constexpr uint32_t MAP_BLOCK = 32;
constexpr uint32_t CACHE_VERSION = 4;
constexpr uint32_t CACHE_HEADER = 4096;

struct CacheHeader {
    char magic[8];         // "TBGCACHE"
    uint32_t version;      // CACHE_VERSION
    uint32_t tile;         // TILE
    uint32_t width, height;
    uint32_t tilesX, tilesY;
    uint32_t mapBlock, mapW, mapH;
    uint64_t sourceSize;   // size and last-write time of the source, to notice changes
    uint64_t sourceTime;
    uint64_t mapOffset;
    uint32_t complete;     // 1 once fully written
};

// Path of the cache file for a source image.
std::wstring CachePathFor(const std::wstring& cacheDir, const std::wstring& sourcePath);
// True if cachePath holds a complete cache made from the current version of sourcePath.
bool CacheIsValid(const std::wstring& cachePath, const std::wstring& sourcePath);

// Decodes sourcePath into cachePath (written to cachePath + ".tmp", then renamed).
// Prints progress to stdout when a console is attached.
bool BuildCache(const std::wstring& sourcePath, const std::wstring& cachePath, int threads,
                const std::atomic<bool>* cancel, std::string* err);

// Read access to a finished cache. Tile reads bypass the file cache (unbuffered I/O)
// so streaming through tens of gigabytes does not crowd out other programs' memory.
class CacheImage {
public:
    ~CacheImage();
    bool Open(const std::wstring& path, std::string* err);
    uint32_t Width() const { return hdr_.width; }
    uint32_t Height() const { return hdr_.height; }
    uint32_t TilesX() const { return hdr_.tilesX; }
    uint32_t TilesY() const { return hdr_.tilesY; }
    // Validity map, mapW x mapH bytes (255 = real image data, 0 = touches the empty margin).
    const std::vector<uint8_t>& Map() const { return map_; }
    uint32_t MapW() const { return hdr_.mapW; }
    uint32_t MapH() const { return hdr_.mapH; }
    // Reads tile (tx,ty) as TILE*TILE*3 RGB bytes into dst (must be 4096-byte aligned).
    bool ReadTile(uint32_t tx, uint32_t ty, uint8_t* dst);
    // Reads one image pixel region as RGB (for tests). Slow; not for rendering.
    bool ReadRegion(int x, int y, int w, int h, std::vector<uint8_t>* rgb);
    const std::wstring& Path() const { return path_; }

private:
    HANDLE file_ = INVALID_HANDLE_VALUE;
    CacheHeader hdr_{};
    std::vector<uint8_t> map_;
    std::wstring path_;
};
