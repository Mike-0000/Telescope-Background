// Overview planning and pixel math, shared by the worker thread, the renderer, the state
// machine, --check-overviews and tests/overview_test.cpp. Pure C++: no Windows headers, no
// I/O, no globals except the lazily built sRGB tables.
//
// An overview stops the pan at R0 = (x0, y0, w, h) (the 1:1 view), zooms out by Z (any zoom in
// [kOvMinZoom, kOvMaxZoom]) to the exact rect V = (x1 + hx, y1 + hy, Z*w, Z*h), holds, and
// zooms back in. R1 = (x1, y1, OvR1Size(Z, w), OvR1Size(Z, h)) holds V: it is Z*w rounded up
// by under 2^(K-1) pixels (K = ceil(log2 Z)), and 0 <= hx, hy < 2^(K-1) place V in it
// (OvViewOffset), so R0 inside V inside R1, R1 inside the image and on valid blocks only. For
// Z = 2^K, R1 = V. The wide view is a small pyramid built from R1: level k < K is R1 binned by
// 2^k (2x2 box averages in linear light, cascaded) and level K, the hold still, is V at w x h
// (the 2x2 box of level K - 1 when Z = 2^K, else its area-weighted downscale).
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

// ---------------------------------------------------------------------------------------
// Code constants (not settings).
constexpr int kOvMaxK = 6;                   // zoom 64 = 2^6
constexpr int kOvMaxLevels = kOvMaxK + 1;    // pyramid levels 0..K
constexpr double kOvMinZoom = 1.5;           // overview zooms: Config::overviewZoom's range
constexpr double kOvMaxZoom = 64;            //   (2^kOvMaxK)
constexpr double kOvZoomBackoff = 0.85;      // each fallback zoom is the last one times this
constexpr int kOvMaxZoomTries = 25;          // zooms tried per stop, at most (64 down to 1.5: 24 + 1.5)
constexpr int kOvZoomBisectRounds = 5;       // then up to this many halvings between the first zoom
constexpr double kOvZoomBisectGap = 0.1;     //   that fits and the last that did not, down to this gap
constexpr int kOvLevelPad = 2;               // texels kept around each partial level's footprint
constexpr int kOvMaxNeighbours = 5;          // other spots tried on the stop's row for full depth
constexpr double kOvPhiBase = 0.14;          // stop position on its row: phi = base + range *
constexpr double kOvPhiRange = 0.72;         //   frac(0.5 + step * g) for block g
constexpr double kOvPhiStep = 0.618034;
constexpr size_t kOvStageBudget = (size_t)512 << 20;  // staged pixel bytes per stop, at most
constexpr int kOvWholeBudgetFactor = 2;      // a whole-image stop may stage this many times the budget (1 GiB):
                                             //   ~370 MB on 2560x1440, ~700 MB on 3840x2160
constexpr int kOvStripRows = 512;            // the stage job reads R1 a row of cache tiles (TILE) at a time
constexpr size_t kOvStripBudget = (size_t)256 << 20;  // into an R1-wide RGB strip of this many bytes, at most:
constexpr int kOvMaxStripWidth = (int)(kOvStripBudget / (3 * kOvStripRows));  // R1 at most 174762 px wide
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
    friend bool OvFitR1(const OvValidity& v, int x0, int y0, int viewW, int viewH, double zoom, int prefX,
                        int prefY, int* x1, int* y1);
    std::vector<int> bad_;  // (mapW+1) x (mapH+1) prefix sums of invalid blocks
    int mapW_ = 0, mapH_ = 0, block_ = 32, imageW_ = 0, imageH_ = 0;
    bool useMap_ = false;
};

// ---------------------------------------------------------------------------------------
// Zoom geometry.

// Pyramid depth of zoom Z: K = ceil(log2 Z), 1..kOvMaxK for Z in [kOvMinZoom, kOvMaxZoom];
// 0 for any other zoom (NaN too), which no overview uses.
int OvZoomDepth(double zoom);
// Scale of pyramid level i (0..K) of zoom Z, image pixels per level texel: 2^i for i < K, Z
// for i == K (the hold still).
double OvLevelScale(double zoom, int i);
// R1's size along an axis of `view` pixels: zoom * view (in double, as everywhere) rounded up
// to a multiple of 2^(K-1), so every level below K bins R1 into whole texels and the exact
// zoomed-out view [0, zoom * view) lies inside it. Exactly zoom * view when Z = 2^K; 0 when
// OvZoomDepth(zoom) == 0 or view <= 0.
int64_t OvR1Size(double zoom, int view);
// The largest zoom <= `zoom` (and <= kOvMaxZoom) whose R1 fits an imageW x imageH image; 0
// when that is below kOvMinZoom.
double OvZoomForImage(double zoom, int viewW, int viewH, int imageW, int imageH);

// ---------------------------------------------------------------------------------------
// Schedule.

// One planned overview. R0 = (x0, y0, viewW, viewH) = OvPath::AtPixel(dist); the zoomed-out
// view is (x1 + hx, y1 + hy, zoom*viewW, zoom*viewH) and R1 = (x1, y1, OvR1Size(zoom, viewW), ...).
struct OvStop {
    double dist = 0;       // path distance of the stop (the brake's last pixel), px
    double passStart = 0;  // path distance where the stop's pass begins
    double passEnd = 0;    // path distance where the stop's pass ends (dist strictly inside)
    int block = 0;         // g: index of the block of everyPasses passes this stop closes
    int row = 0;           // index into OvPath::rows of the stop's pass
    int x0 = 0, y0 = 0;    // R0 origin
    double zoom = 0;       // Z, in [kOvMinZoom, kOvMaxZoom]
    int x1 = 0, y1 = 0;    // R1 origin
    double hx = 0, hy = 0; // the zoomed-out view's offset in R1 (OvViewOffset; 0 when Z = 2^K)
    // A whole-image stop (BuildOverviewSchedule's wholeEvery): the zoomed-out view frames the
    // content rect C = (cx, cy, cw, ch), the image's largest clean rectangle (OvWholeRect), and
    // every R1 pixel outside C is staged as black (the bars where C's shape differs from the
    // screen's). R1 then need not lie in the image or on valid blocks; C does, and holds R0.
    bool whole = false;
    int cx = 0, cy = 0, cw = 0, ch = 0;
};

// Sets stop->hx, hy for a stop whose R0 lies in R1: the smallest offsets placing the zoomed-out
// view inside R1 around R0, hx = max(0, x0 + w - Z*w - x1) (< 2^(K-1)), likewise hy. False
// (offsets 0) if R0 is not inside R1 or the zoom is not an overview zoom.
bool OvViewOffset(OvStop* stop, int viewW, int viewH);

// Where on its row block g stops: phi = 0.14 + 0.72 * frac(0.5 + 0.618034 * g), the fraction
// of the row's length measured from the row's left end (xa side, whatever the direction).
double OvStopFraction(int g);

// Places R1 (OvR1Size(zoom, viewW) x OvR1Size(zoom, viewH)) so that it contains
// R0 = (x0, y0, viewW, viewH) (OvViewOffset then fits the zoomed-out view around R0 inside it)
// and v.RectValid(R1) holds, as close as possible to the preferred origin (prefX, prefY): the
// smallest squared Euclidean distance between origins, ties going to the smaller y1, then
// the smaller x1. False if no such placement exists (or the zoom is not an overview zoom).
bool OvFitR1(const OvValidity& v, int x0, int y0, int viewW, int viewH, double zoom, int prefX, int prefY,
             int* x1, int* y1);

// The image's largest clean rectangle: the axis-aligned rect of most area that lies in the
// image and (skipEmpty) on valid blocks only (block-aligned, clipped to the image), so it holds
// none of the ragged black margin. Without a map, the whole image. Only rects at least
// minW x minH count. False if there is none.
bool OvWholeRect(const OvMap& map, int* x, int* y, int* w, int* h, int minW = 1, int minH = 1);

// The zoom and content rect of a whole-image view for a viewW x viewH screen: C = the clean
// rect, Z = max(cw / viewW, ch / viewH) so that C fills the screen along one axis (black bars
// along the other). C must hold the view with a pixel to spare on each side. Where Z would
// exceed maxZoom (and kOvMaxZoom), R1 would be wider than kOvMaxStripWidth, or the layout (of a
// stop at C's centre, the largest) would exceed maxBytes or maxTextureDim, Z is lowered (by
// kOvZoomBackoff steps for the layout) and C cropped about its centre to Z*viewW x Z*viewH.
// False if there is no such rect or Z < kOvMinZoom (an image under 1.5 screens: no whole view).
bool OvWholeView(const OvMap& map, int viewW, int viewH, double maxZoom, size_t maxBytes, int maxTextureDim,
                 double* zoom, int* cx, int* cy, int* cw, int* ch);

// Fills a whole-image stop's R1 origin and view offset for R0 = (x0, y0) given zoom and C
// (stop->zoom, cx, cy, cw, ch set): the zoomed-out view is centred on C (to within half an
// image pixel). False unless R0 lies in C and in the zoomed-out view, which lies in R1.
bool OvPlaceWhole(OvStop* stop, int viewW, int viewH);

// Plans every overview of a path. Passes are grouped in path order into blocks of
// everyPasses (an image with fewer passes uses its own pass count as one block); every
// complete block gets one stop on its last pass at OvStopFraction(g), framed as the design
// says (vertically centred on the band of rows since the previous stop, horizontally on the
// stop). Zooms tried, in order: Z0 = OvZoomForImage(maxZoom) (maxZoom clamped to kOvMaxZoom;
// the image's width taken as at most kOvMaxStripWidth), then Z0 * kOvZoomBackoff^n while above
// kOvMinZoom, then kOvMinZoom (at most kOvMaxZoomTries); at each, the stop's spot and up to
// kOvMaxNeighbours other spots on the row, taking the first whose R1 fits, whose LayoutFor
// bytes are <= maxBytes and whose largest level fits maxTextureDim. When the first zoom that
// fits is not Z0, the gap up to the zoom before it (which did not fit) is then halved up to
// kOvZoomBisectRounds times, while it is at least kOvZoomBisectGap, trying each midpoint the
// same way and keeping the largest that fits: the stop gets at least the first zoom that fit,
// within the final gap of the largest that fits (fitting only grows easier as the zoom
// shrinks). Blocks where not even kOvMinZoom fits get no stop; images too small for
// kOvMinZoom (or maxZoom below it) get none at all.
// wholeEvery N >= 1 makes every Nth overview a whole-image stop (OvStop::whole, OvWholeView
// with kOvMaxZoom, not maxZoom): the block whose turn it is places R0 inside C, as near its
// preferred spot as the pass allows, within kOvWholeBudgetFactor * maxBytes and the texture limit; a block whose
// pass does not run through C gets a normal stop and the next block tries again. 0: none.
// Stops are returned in path order. cancelled (optional) is polled before every block and
// every fit attempt; once it returns true the plan gives up and returns no stops.
std::vector<OvStop> BuildOverviewSchedule(const OvPath& path, const OvMap& map, int viewW, int viewH,
                                          int everyPasses, double maxZoom, size_t maxBytes, int maxTextureDim,
                                          const std::function<bool()>& cancelled = {}, int wholeEvery = 0);

// ---------------------------------------------------------------------------------------
// Pyramid layout.

// Stored texels of one level, in that level's units relative to R1's origin: texel (i, j) of
// the level's buffer is level texel (a + i, b + j), which averages image pixels
// [x1 + (a+i)*2^k, x1 + (a+i+1)*2^k) x [y1 + (b+j)*2^k, ...).
struct OvLevel {
    int a = 0, b = 0;  // first stored texel
    int w = 0, h = 0;  // stored size, texels
};
// Levels 0..K, K = OvZoomDepth(zoom). Level k < K bins R1 by 2^k (extent OvR1Size >> k).
// Level K, the hold still, is exactly viewW x viewH (a = b = 0); its texel (i, j) covers
// [x1 + hx + i*Z, x1 + hx + (i+1)*Z) x [y1 + hy + j*Z, ...) (scale Z: OvLevelScale). Level K - 1 is stored
// whole (at most 2*viewW x 2*viewH: it is seen up to scale Z, and the hold is built from it).
// Each level k < K - 1 keeps only the part visible up to scale 2^(k+1), padded by kOvLevelPad
// texels and clipped to R1: at most (2*viewW + 4) x (2*viewH + 4). Level 0 is a raw crop of
// 1:1 pixels.
struct OvLayout {
    int K = 0;                          // OvZoomDepth(zoom)
    double zoom = 0;                    // the stop's Z
    double hx = 0, hy = 0;              // the stop's view offset in R1
    OvLevel level[kOvMaxLevels] = {};   // entries above K unused (zero)
};

OvLayout LayoutFor(const OvStop& stop, int viewW, int viewH);
// Bytes of all levels at 4 bytes per texel (BGRA8).
size_t OvLayoutBytes(const OvLayout& layout);
// Largest stored width or height of any level.
int OvLayoutMaxDim(const OvLayout& layout);

// ---------------------------------------------------------------------------------------
// Frame transform.

// One frame of the zoom at view scale s (1 = 1:1, Z = the exact zoomed-out view V). With
// fx = (x0 - x1 - hx) / (Z - 1), fy likewise, the view's image origin is ox = x0 - (s - 1) * fx,
// oy = y0 - (s - 1) * fy (exactly x1 + hx, y1 + hy at s = Z) and its size s*w x s*h, so every
// frame is a pure zoom about one fixed screen point and R0 <= view <= V <= R1 stay nested.
//
// Level scales sc_i = OvLevelScale(Z, i): 1, 2, 4, ..., 2^(K-1), Z. Octave k is the largest
// k <= K - 1 with sc_k <= s; it blends level k toward level k + 1 by
// f = log(s / sc_k) / log(sc_(k+1) / sc_k) (0 at sc_k, 1 at sc_(k+1)), and m = s / sc_k
// (1..2: the last octave's ratio Z / 2^(K-1) is in (1, 2]).
//
// Per level i (0..K), the level-i texel coordinate of screen point (cx, cy) is
// (cx * scale[i] + offX[i], cy * scale[i] + offY[i]), where cx = px + 0.5 for screen pixel
// px, texel j covers [j, j + 1), and coordinates are relative to the level's first stored
// texel (a_i, b_i): scale[i] = s / sc_i, offX[i] = (ox - x1) / sc_i - a_i for i < K, and
// (ox - x1 - hx) / Z for the hold level K (0 at s = Z: texel centres). Computed in double.
struct OvFrame {
    double s = 1;          // view scale, image pixels per screen pixel, in [1, Z]
    double ox = 0, oy = 0; // image coordinate of the screen's top-left corner
    int K = 0;             // OvZoomDepth(zoom)
    int k = 0;             // fine octave, 0..K - 1
    double f = 0;          // blend toward level k + 1, in [0, 1]
    double m = 1;          // minification of level k: s / sc_k level-k texels per screen pixel, 1..2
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
// View scale at zoom progress p in [0, 1]: zoom^Smootherstep(p) (exactly 1 and zoom at the ends).
double OvZoomScale(double zoom, double p);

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

// Area-weighted (fractional box) downscale in linear light, streamed one input row at a time:
// the hold still of a zoom that is not a power of two, from level K - 1. Input texel (x, y)
// covers [x, x + 1) x [y, y + 1); output texel (i, j) covers
// [offX + i * spanW / outW, offX + (i + 1) * spanW / outW) x [offY + j * spanH / outH, ...) and
// is, per channel, the coverage-weighted mean of the input texels it overlaps, rounded to
// nearest. With offsets 0, spanW = 2 * outW and spanH = 2 * outH it equals OvReduceRow
// exactly. Memory: a few rows of outW doubles, whatever the input height.
class OvAreaReducer {
public:
    // False (and unusable) unless 0 < outW <= spanW, 0 <= offX, offX + spanW <= inW,
    // 0 < outH <= spanH and 0 <= offY: any ratio >= 1 per axis (so each input row meets at
    // most two output rows).
    bool Init(int inW, double offX, double spanW, int outW, double offY, double spanH, int outH);
    // Adds the next input row (rows 0, 1, 2, ... in order; inW linear BGRX texels). For each
    // output row this row completes, calls emit(j, row) with outW linear BGRX texels (valid
    // during the call only). Rows wholly outside [offY, offY + spanH) add nothing.
    void Push(const uint16_t* in, const std::function<void(int, const uint16_t*)>& emit);
    int RowsDone() const { return nextOut_; }

private:
    double EdgeX(int i) const;
    double EdgeY(int j) const;
    int inW_ = 0, outW_ = 0, outH_ = 0;
    double offX_ = 0, offY_ = 0, spanW_ = 0, spanH_ = 0;
    int nextIn_ = 0, nextOut_ = 0;          // next input row; first output row not yet emitted
    std::vector<int> x0_, xn_;              // per output column: first input texel, count
    std::vector<double> wx_;                // their weights, xn_ per column, concatenated
    std::vector<size_t> wi_;                // index into wx_ per column
    std::vector<double> wsumX_;             // sum of each column's weights
    std::vector<double> rowH_;              // one input row resampled horizontally, 3 per texel
    std::vector<double> acc_[2];            // output rows nextOut_ and nextOut_ + 1, 3 per texel
    double wsumY_[2] = {};
    std::vector<uint16_t> out_;
};

// The stage job's pixel work for one stop: builds every level of a layout from R1's RGB rows,
// fed top to bottom. Level 0 is a raw crop of the RGB (exactly the 1:1 pixels); every row is
// also decoded to linear light and run through the 2x2 cascade (level k row j waits for its
// partner; each pair becomes one row of level k + 1), built over all of R1, with only each
// level's stored rect encoded and kept. The hold level K is the cascade's next step when
// Z = 2^K (so exactly the bytes of the power-of-two design), otherwise an OvAreaReducer over
// level K - 1's rows over the zoomed-out view (Z*w / 2^(K-1) texels wide, at hx / 2^(K-1)). Memory besides the
// outputs: 2 linear rows per level (< 32 * W0 bytes) and the reducer's few rows.
class OvPyramidBuilder {
public:
    // pixels[k] (k <= layout.K) must hold layout.level[k].w * layout.level[k].h texels (BGRA8,
    // stride w). R1 is OvR1Size(layout.zoom, viewW) x ...(viewH), the view being level K's
    // size. False (and unusable) if the layout is not one LayoutFor makes.
    bool Init(const OvLayout& layout, uint32_t* const pixels[kOvMaxLevels]);
    int R1W() const { return W0_; }
    int R1H() const { return H0_; }
    // The next row of R1 (0, 1, ..., R1H() - 1): R1W() pixels of 3-byte RGB, as in the .tbc.
    void Row(const uint8_t* rgb);
    // True once every row is in and every level complete.
    bool Done() const;

private:
    OvLayout L_{};
    int W0_ = 0, H0_ = 0, top_ = 0, next_ = 0;
    bool pow2_ = false;
    uint32_t* px_[kOvMaxLevels] = {};
    std::vector<uint16_t> rows_[kOvMaxLevels][2];
    OvAreaReducer hold_;
};
