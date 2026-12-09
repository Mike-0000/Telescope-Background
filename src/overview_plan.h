// Overview planning and pixel math, shared by the worker thread, the renderer, the state
// machine, --check-overviews and tests/overview_test.cpp. Pure C++: no Windows headers, no
// I/O, no globals except the lazily built sRGB tables.
//
// An overview stops the pan at R0 = (x0, y0, w, h) (the 1:1 view), zooms out to
// R1 = (x1, y1, Z*w, Z*h) (Z = zoom = 2^K, R0 inside R1, R1 inside the image and on valid
// blocks only), holds, and zooms back in. The wide view is a small pyramid built from R1:
// level k is R1 binned by 2^k (2x2 box averages in linear light, cascaded).
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

// ---------------------------------------------------------------------------------------
// Code constants (not settings).
constexpr int kOvMaxK = 3;                   // zoom 8 = 2^3
constexpr int kOvMaxLevels = kOvMaxK + 1;    // pyramid levels 0..K
constexpr int kOvLevelPad = 2;               // texels kept around each partial level's footprint
constexpr int kOvMaxNeighbours = 5;          // other spots tried on the stop's row for full depth
constexpr double kOvPhiBase = 0.14;          // stop position on its row: phi = base + range *
constexpr double kOvPhiRange = 0.72;         //   frac(0.5 + step * g) for block g
constexpr double kOvPhiStep = 0.618034;
constexpr size_t kOvStageBudget = (size_t)512 << 20;  // staged pixel bytes per stop, at most
constexpr int kOvMaxTextureDim = 16384;      // D3D11 FL11 texture limit (FL10: 8192)

// ---------------------------------------------------------------------------------------
// Inputs.

// The image's validity map, as stored in the .tbc (see cache.h). Not owned.
struct OvMap {
    const uint8_t* map = nullptr;  // mapW x mapH bytes, >= 128 = real image data; null = all valid
    int mapW = 0, mapH = 0;
    int block = 32;                // MAP_BLOCK
    int imageW = 0, imageH = 0;
    bool skipEmpty = true;         // false: only the image bounds apply (the map is ignored)
};

// One waypoint of the pan path, as PanPath::Point returns it.
struct OvPoint {
    int x = 0, y = 0;   // view origin (image pixel at the screen's top-left)
    bool jump = false;  // arrived at by a cut, not by panning
    double dist = 0;    // distance along the path, px
};
// One pass (row) of the pan path, as PanPath::Rows returns it: the view origin moves along
// y from x = xa to x = xb (either direction; the waypoints give the direction).
struct OvRow {
    int y = 0, xa = 0, xb = 0;
};

// The pan path as plain data, so the plan does not depend on PanPath. overview.cpp fills it
// from a PanPath (OvPathFrom in overview.h); tests build it by hand.
struct OvPath {
    std::vector<OvPoint> points;  // waypoints in path order, dist non-decreasing
    std::vector<OvRow> rows;      // passes in path order; empty when the image is no bigger than
                                  // the view (then there are no stops)
    double Length() const { return points.empty() ? 0 : points.back().dist; }
    // Integer view origin after distance s: identical to PanPath::AtPixel for the same path.
    void AtPixel(double s, int* x, int* y) const;
    // True if a jump lies in (s0, s1]: identical to PanPath::CrossesJump.
    bool CrossesJump(double s0, double s1) const;
};

// Validity of view-sized rectangles, from prefix sums over the map (O(1) per query).
class OvValidity {
public:
    void Build(const OvMap& m);
    // True if the rectangle lies inside the image and (skipEmpty) touches only blocks whose
    // map value is >= 128. w, h > 0.
    bool RectValid(int x, int y, int w, int h) const;
    int ImageW() const { return imageW_; }
    int ImageH() const { return imageH_; }

private:
    // Searches block-sized runs of placements with the prefix sums directly.
    friend bool OvFitR1(const OvValidity& v, int x0, int y0, int viewW, int viewH, int zoom, int prefX,
                        int prefY, int* x1, int* y1);
    std::vector<int> bad_;  // (mapW+1) x (mapH+1) prefix sums of invalid blocks
    int mapW_ = 0, mapH_ = 0, block_ = 32, imageW_ = 0, imageH_ = 0;
    bool useMap_ = false;
};

// ---------------------------------------------------------------------------------------
// Schedule.

// One planned overview. R0 = (x0, y0, viewW, viewH) = OvPath::AtPixel(dist);
// R1 = (x1, y1, zoom*viewW, zoom*viewH).
struct OvStop {
    double dist = 0;       // path distance of the stop (the brake's last pixel), px
    double passStart = 0;  // path distance where the stop's pass begins
    double passEnd = 0;    // path distance where the stop's pass ends (dist strictly inside)
    int block = 0;         // g: index of the block of everyPasses passes this stop closes
    int row = 0;           // index into OvPath::rows of the stop's pass
    int x0 = 0, y0 = 0;    // R0 origin
    int zoom = 0;          // Z: 2, 4 or 8
    int x1 = 0, y1 = 0;    // R1 origin
};

// Where on its row block g stops: phi = 0.14 + 0.72 * frac(0.5 + 0.618034 * g), the fraction
// of the row's length measured from the row's left end (xa side, whatever the direction).
double OvStopFraction(int g);

// Places R1 (zoom*viewW x zoom*viewH) so that it contains R0 = (x0, y0, viewW, viewH) and
// v.RectValid(R1) holds, as close as possible to the preferred origin (prefX, prefY): the
// smallest squared Euclidean distance between origins, ties going to the smaller y1, then
// the smaller x1. False if no such placement exists.
bool OvFitR1(const OvValidity& v, int x0, int y0, int viewW, int viewH, int zoom, int prefX, int prefY,
             int* x1, int* y1);

// Plans every overview of a path. Passes are grouped in path order into blocks of
// everyPasses (an image with fewer passes uses its own pass count as one block); every
// complete block gets one stop on its last pass at OvStopFraction(g), framed as the design
// says (vertically centred on the band of rows since the previous stop, horizontally on the
// stop), at the largest power-of-two zoom <= maxZoom whose R1 fits (trying up to
// kOvMaxNeighbours other spots on the row before reducing the zoom), whose LayoutFor bytes
// are <= maxBytes and whose largest level fits maxTextureDim. Blocks where not even 2x fits
// get no stop; images narrower than 2*viewW or shorter than 2*viewH get none at all.
// Stops are returned in path order. cancelled (optional) is polled before every block and
// every fit attempt; once it returns true the plan gives up and returns no stops.
std::vector<OvStop> BuildOverviewSchedule(const OvPath& path, const OvMap& map, int viewW, int viewH,
                                          int everyPasses, int maxZoom, size_t maxBytes, int maxTextureDim,
                                          const std::function<bool()>& cancelled = {});

// ---------------------------------------------------------------------------------------
// Pyramid layout.

// Stored texels of one level, in that level's units relative to R1's origin: texel (i, j) of
// the level's buffer is level texel (a + i, b + j), which averages image pixels
// [x1 + (a+i)*2^k, x1 + (a+i+1)*2^k) x [y1 + (b+j)*2^k, ...).
struct OvLevel {
    int a = 0, b = 0;  // first stored texel
    int w = 0, h = 0;  // stored size, texels
};
// Levels 0..K. Level K is the whole of R1 binned by Z: exactly viewW x viewH (the hold still,
// a = b = 0). Each level k < K keeps only the part visible up to scale 2^(k+1), padded by
// kOvLevelPad texels and clipped to R1: at most (2*viewW + 4) x (2*viewH + 4). Level 0 is a raw
// crop of 1:1 pixels.
struct OvLayout {
    int K = 0;                          // log2(zoom)
    OvLevel level[kOvMaxLevels] = {};   // entries above K unused (zero)
};

OvLayout LayoutFor(const OvStop& stop, int viewW, int viewH);
// Bytes of all levels at 4 bytes per texel (BGRA8).
size_t OvLayoutBytes(const OvLayout& layout);
// Largest stored width or height of any level.
int OvLayoutMaxDim(const OvLayout& layout);

// ---------------------------------------------------------------------------------------
// Frame transform.

// One frame of the zoom at view scale s (1 = 1:1, zoom = whole R1). With
// fx = (x0 - x1) / (Z - 1), fy likewise, the view's image origin is ox = x0 - (s - 1) * fx,
// oy = y0 - (s - 1) * fy and its size s*w x s*h, so every frame is a pure zoom about one
// fixed screen point and R0 stays nested in R1.
//
// Per level i (0..K), the level-i texel coordinate of screen point (cx, cy) is
// (cx * scale[i] + offX[i], cy * scale[i] + offY[i]), where cx = px + 0.5 for screen pixel
// px, texel j covers [j, j + 1), and coordinates are relative to the level's first stored
// texel (a_i, b_i): scale[i] = s / 2^i, offX[i] = (ox - x1) / 2^i - a_i. Computed in double.
struct OvFrame {
    double s = 1;          // view scale, image pixels per screen pixel, in [1, Z]
    double ox = 0, oy = 0; // image coordinate of the screen's top-left corner
    int K = 0;             // log2(zoom)
    int k = 0;             // fine octave: min(floor(log2 s), K - 1)
    double f = 0;          // blend toward level k + 1: log2(s) - k, in [0, 1]
    double m = 1;          // minification of level k: 2^f level-k texels per screen pixel
    double scale[kOvMaxLevels] = {};
    double offX[kOvMaxLevels] = {};
    double offY[kOvMaxLevels] = {};
    bool atRest = true;    // s == 1: the exact 1:1 picture (drawn by the normal Compose path)
    bool hold = false;     // s == Z: exactly level K (OverviewGfx::CopyHold)
};

OvFrame FrameAt(const OvStop& stop, const OvLayout& layout, int viewW, int viewH, double scale);

// ---------------------------------------------------------------------------------------
// Motion.

// 6p^5 - 15p^4 + 10p^3 for p clamped to [0, 1]: zero velocity and acceleration at both ends.
double Smootherstep(double p);
// View scale at zoom progress p in [0, 1]: zoom^Smootherstep(p).
double OvZoomScale(int zoom, double p);

// Brake: pixels covered while the pan decelerates linearly from `pxPerRefresh` to rest over
// `refreshes` display refreshes (half the cruise distance), rounded to whole pixels, >= 0.
int OvBrakeDistance(double pxPerRefresh, int refreshes);
// Whole-pixel advance on refresh i (1-based) of n of a brake covering r pixels from a cruise of
// `step` pixels every `frameN` refreshes (v = step / frameN px per refresh): with u = i / n and
// target(i) = min(r, floor(r * (2u - u^2) + min(1/2, v/2))) (target = r for i >= n, 0 for
// i <= 0), returns target(i) - target(i - 1). The advances of i = 1..n sum to exactly r. The
// bias of half a refresh's cruise motion keeps the first moves on the cruise refreshes
// (target(k * frameN) = k * step while the deceleration is below the bias) instead of one
// pixel late; step <= 0 or frameN <= 0 means no bias.
int OvBrakeAdvance(int r, int i, int n, int step, int frameN);
// Launch, the brake mirrored in time: target(i) = r - brakeTarget(n - i), so its last moves
// fall on the refreshes where cruise steps continue. Sums to exactly r.
int OvLaunchAdvance(int r, int i, int n, int step, int frameN);

// ---------------------------------------------------------------------------------------
// Colour and the downscale cascade.
//
// Linear pixels are 4 x uint16 in B, G, R, X order (X unused, written as 0), 0..65535.
// BGRA8 pixels are uint32 0xAARRGGBB (bytes B, G, R, A in memory), sRGB-encoded, A = 255.

// 256 entries: sRGB code -> linear light, 0..65535.
const uint16_t* OvSrgbToLinear();
// 65536 entries: linear light -> nearest sRGB code. OvLinearToSrgb()[OvSrgbToLinear()[c]] == c
// for every c.
const uint8_t* OvLinearToSrgb();

// n source pixels of 3-byte RGB (as stored in the .tbc) -> linear BGRX.
void OvDecodeRgbRow(const uint8_t* rgb, uint16_t* lin, int n);
// n linear BGRX pixels -> sRGB BGRA8 (A = 255).
void OvEncodeRow(const uint16_t* lin, uint32_t* bgra, int n);
// One output row of the 2x2 box cascade, in linear light: out pixel i, per channel, is
// (in0[2i] + in0[2i+1] + in1[2i] + in1[2i+1] + 2) / 4. in0 and in1 (the two source rows) hold
// 2 * outW pixels each.
void OvReduceRow(const uint16_t* in0, const uint16_t* in1, uint16_t* out, int outW);
