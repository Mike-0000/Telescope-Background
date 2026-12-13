// Overview planning and pixel math (see overview_plan.h).
#include "overview_plan.h"

#include <algorithm>
#include <climits>
#include <cmath>

namespace {

int ClampInt(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// Segment lookup identical to PanPath::Segment: index i with dist[i] <= s < dist[i+1]; at a
// jump (equal distances) the later point wins.
size_t SegmentOf(const std::vector<OvPoint>& pts, double s) {
    if (pts.size() < 2) return 0;
    auto it = std::upper_bound(pts.begin(), pts.end(), s, [](double v, const OvPoint& p) { return v < p.dist; });
    size_t i = (it == pts.begin()) ? 0 : (size_t)(it - pts.begin()) - 1;
    return (std::min)(i, pts.size() - 2);
}

// Invalid blocks in the inclusive block range, from (mapW+1)-wide prefix sums.
int BadIn(const std::vector<int>& P, int mapW, int bx0, int by0, int bx1, int by1) {
    const size_t s = (size_t)mapW + 1;
    return P[(size_t)(by1 + 1) * s + bx1 + 1] - P[(size_t)by0 * s + bx1 + 1] - P[(size_t)(by1 + 1) * s + bx0] +
           P[(size_t)by0 * s + bx0];
}

// A run of origins p in [lo, hi] whose rectangle [p, p + len) touches the same blocks b0..b1.
struct Span {
    int lo, hi, b0, b1;
};

// Whether any placement in x runs a0..a1 times y runs c0..c1 is valid. Every one of them
// touches the blocks the runs share (x: xs[a1].b0..xs[a0].b1, as both ends only grow from run
// to run; y alike), so an invalid block there rules the whole range out with one query;
// otherwise the longer side is halved. For a single run pair the shared blocks are all it
// touches, so the answer is exact. A fit that fails because of invalid areas near R1's edges
// (the usual way a large zoom fails) takes a few queries, not one per run pair.
bool AnyFit(const std::vector<int>& bad, int mapW, const std::vector<Span>& xs, const std::vector<Span>& ys, int a0, int a1,
            int c0, int c1) {
    const int bx0 = xs[(size_t)a1].b0, bx1 = xs[(size_t)a0].b1, by0 = ys[(size_t)c1].b0, by1 = ys[(size_t)c0].b1;
    if (bx0 <= bx1 && by0 <= by1 && BadIn(bad, mapW, bx0, by0, bx1, by1) != 0) return false;
    if (a0 == a1 && c0 == c1) return true;
    if (a1 - a0 >= c1 - c0) {
        const int m = a0 + (a1 - a0) / 2;
        return AnyFit(bad, mapW, xs, ys, a0, m, c0, c1) || AnyFit(bad, mapW, xs, ys, m + 1, a1, c0, c1);
    }
    const int m = c0 + (c1 - c0) / 2;
    return AnyFit(bad, mapW, xs, ys, a0, a1, c0, m) || AnyFit(bad, mapW, xs, ys, a0, a1, m + 1, c1);
}

// Splits [lo, hi] (lo >= 0) into runs of constant touched-block range. Block indices are
// clipped to nb - 1 like OvValidity::RectValid. About 2 * (hi - lo) / B + 2 runs.
void Spans(int lo, int hi, int len, int B, int nb, std::vector<Span>* out) {
    out->clear();
    for (int p = lo; p <= hi;) {
        const int b0 = p / B, b1 = (p + len - 1) / B;
        const int n0 = (b0 + 1) * B;            // first origin whose first block is b0 + 1
        const int n1 = (b1 + 1) * B - len + 1;  // first origin whose last block is b1 + 1
        const int e = (std::min)((std::min)(n0, n1), hi + 1) - 1;
        out->push_back({p, e, (std::min)(b0, nb - 1), (std::min)(b1, nb - 1)});
        p = e + 1;
    }
}

int64_t SpanDist(int pref, const Span& s) { return pref < s.lo ? (int64_t)s.lo - pref : pref > s.hi ? (int64_t)pref - s.hi : 0; }

// Index of the span holding v (v inside [spans.front().lo, spans.back().hi]).
int SpanIndex(const std::vector<Span>& spans, int v) {
    auto it = std::lower_bound(spans.begin(), spans.end(), v, [](const Span& s, int x) { return s.hi < x; });
    return (int)(it - spans.begin());
}

// One axis of level k < K of zoom Z, with d = x0 - x1 (R0's offset in R1), h = hx (the
// zoomed-out view's) and the level's extent (OvR1Size >> k texels). Level K - 1 is stored
// whole: it is seen up to scale Z, where the view is V, and the hold still is built from all
// of it. A level k < K - 1 is seen up to scale S = 2^(k+1), where the view spans R1-relative
// pixels [d - (S - 1) * (d - h) / (Z - 1), ... + S * view), i.e. level-k texels
// [L, L + 2 * view) with L = (d * (Z - S) + h * (S - 1)) / ((Z - 1) * 2^k). Stored:
// floor(L) - pad, 2 * view + 2 * pad texels, clipped to the extent. L is floored with 1e-6 to
// spare: where R0 touches V's far edge, L is exactly d - view, which the fractional h can leave
// a rounding error below (the near side has a texel of slack). For Z = 2^K, h = 0 and the
// double quotient floors as the integer one did: its denominator is at most 63 * 32, so a
// non-integer quotient is at least 1/2016 from an integer.)
void LevelAxis(int d, double h, int view, double Z, int K, int k, int64_t extent, int* a, int* n) {
    if (k >= K - 1) {
        *a = 0;
        *n = (int)extent;
        return;
    }
    const double S = (double)(2 << k);
    const int64_t dMax = (std::max)((extent << k) - view, (int64_t)0);
    const double dd = (double)(std::min)((std::max)((int64_t)d, (int64_t)0), dMax);
    const int64_t aL = (int64_t)std::floor((dd * (Z - S) + h * (S - 1)) / ((Z - 1) * (double)(1 << k)) + 1e-6) - kOvLevelPad;
    const int64_t lo = (std::max)(aL, (int64_t)0);
    const int64_t hi = (std::min)(aL + 2 * (int64_t)view + 2 * kOvLevelPad, extent);
    *a = (int)lo;
    *n = (int)(std::max)(hi - lo, (int64_t)0);
}

struct SrgbTables {
    uint16_t dec[256];
    uint8_t enc[65536];
    SrgbTables() {
        for (int c = 0; c < 256; c++) {
            const double x = c / 255.0;
            const double l = x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4);
            dec[c] = (uint16_t)std::floor(65535.0 * l + 0.5);
        }
        // Nearest code in linear light: code c up to the midpoint between dec[c] and dec[c+1]
        // (an exact midpoint goes to c + 1). dec is strictly increasing (steps >= 20), so
        // enc[dec[c]] == c.
        int c = 0;
        for (int v = 0; v < 65536; v++) {
            while (c < 255 && 2 * v >= (int)dec[c] + (int)dec[c + 1]) c++;
            enc[v] = (uint8_t)c;
        }
    }
};

const SrgbTables& Tables() {
    static const SrgbTables t;  // thread-safe lazy init (C++11 function-local static)
    return t;
}

}  // namespace

// ---------------------------------------------------------------------------------------
// Path.

void OvPath::AtPixel(double s, int* x, int* y) const {
    if (points.empty()) {
        *x = *y = 0;
        return;
    }
    if (points.size() < 2 || s <= 0) {
        if (points.size() >= 2 && s <= 0) {
            const OvPoint& p = points[SegmentOf(points, 0)];
            *x = p.x;
            *y = p.y;
            return;
        }
        *x = points[0].x;
        *y = points[0].y;
        return;
    }
    if (s >= Length()) {
        *x = points.back().x;
        *y = points.back().y;
        return;
    }
    const size_t i = SegmentOf(points, s);
    const OvPoint &a = points[i], &b = points[i + 1];
    int t = (int)std::floor(s - a.dist + 1e-9);
    if (b.jump) t = 0;
    *x = a.x + (b.x > a.x ? t : (b.x < a.x ? -t : 0));
    *y = a.y + (b.y > a.y ? t : (b.y < a.y ? -t : 0));
}

bool OvPath::CrossesJump(double s0, double s1) const {
    for (size_t i = 1; i < points.size(); i++)
        if (points[i].jump && points[i].dist > s0 && points[i].dist <= s1) return true;
    return false;
}

// ---------------------------------------------------------------------------------------
// Validity. Same notion as the planner (PanPath::Build): with skipEmpty and a map, a block is
// bad when its map value is < 128 and block indices past the map clip to its last row/column.
// The planner tests view positions a whole block at a time (its worst case inside the block);
// this tests the exact rectangle, so every planner position is also valid here.

void OvValidity::Build(const OvMap& m) {
    bad_.clear();
    imageW_ = m.imageW;
    imageH_ = m.imageH;
    useMap_ = m.skipEmpty && m.map && m.mapW > 0 && m.mapH > 0 && m.block > 0;
    block_ = m.block > 0 ? m.block : 32;
    mapW_ = useMap_ ? m.mapW : 0;
    mapH_ = useMap_ ? m.mapH : 0;
    if (!useMap_) return;
    const size_t s = (size_t)mapW_ + 1;
    bad_.assign(s * ((size_t)mapH_ + 1), 0);
    for (int by = 0; by < mapH_; by++) {
        int run = 0;
        for (int bx = 0; bx < mapW_; bx++) {
            run += m.map[(size_t)by * mapW_ + bx] < 128 ? 1 : 0;
            bad_[(size_t)(by + 1) * s + bx + 1] = bad_[(size_t)by * s + bx + 1] + run;
        }
    }
}

bool OvValidity::RectValid(int x, int y, int w, int h) const {
    if (w <= 0 || h <= 0 || x < 0 || y < 0) return false;
    if ((int64_t)x + w > imageW_ || (int64_t)y + h > imageH_) return false;
    if (!useMap_) return true;
    const int bx0 = (std::min)(x / block_, mapW_ - 1), bx1 = (std::min)((x + w - 1) / block_, mapW_ - 1);
    const int by0 = (std::min)(y / block_, mapH_ - 1), by1 = (std::min)((y + h - 1) / block_, mapH_ - 1);
    return BadIn(bad_, mapW_, bx0, by0, bx1, by1) == 0;
}

// ---------------------------------------------------------------------------------------
// Zoom geometry.

int OvZoomDepth(double zoom) {
    if (!(zoom >= kOvMinZoom && zoom <= kOvMaxZoom)) return 0;  // also NaN
    int K = 1;
    while (K < kOvMaxK && (double)(1 << K) < zoom) K++;
    return K;
}

double OvLevelScale(double zoom, int i) {
    const int K = OvZoomDepth(zoom);
    if (K < 1 || i <= 0) return 1;
    return i >= K ? zoom : (double)(1 << i);
}

int64_t OvR1Size(double zoom, int view) {
    const int K = OvZoomDepth(zoom);
    if (K < 1 || view <= 0) return 0;
    const int64_t q = (int64_t)1 << (K - 1);
    return (int64_t)std::ceil(zoom * view / (double)q) * q;  // / q is exact: q is a power of two
}

double OvZoomForImage(double zoom, int viewW, int viewH, int imageW, int imageH) {
    if (viewW <= 0 || viewH <= 0 || !(zoom >= kOvMinZoom)) return 0;
    double z = (std::min)((std::min)(zoom, kOvMaxZoom), (std::min)((double)imageW / viewW, (double)imageH / viewH));
    for (int i = 0; i < 64 && z >= kOvMinZoom; i++) {
        const int64_t W1 = OvR1Size(z, viewW), H1 = OvR1Size(z, viewH);
        if (W1 <= imageW && H1 <= imageH) return z;
        // Too big only through the rounding: the zoom whose rounded size is the largest fitting
        // multiple of q (a hair less, against rounding in zoom * view).
        const int64_t q = (int64_t)1 << (OvZoomDepth(z) - 1);
        double c = z;
        if (W1 > imageW) c = (std::min)(c, (double)(imageW / q * q) / viewW);
        if (H1 > imageH) c = (std::min)(c, (double)(imageH / q * q) / viewH);
        z = (std::min)(c, z) * (1 - 1e-12);
    }
    return 0;
}

bool OvViewOffset(OvStop* stop, int viewW, int viewH) {
    stop->hx = stop->hy = 0;
    const int64_t W1 = OvR1Size(stop->zoom, viewW), H1 = OvR1Size(stop->zoom, viewH);
    if (W1 <= 0 || H1 <= 0) return false;
    const int64_t dx = (int64_t)stop->x0 - stop->x1, dy = (int64_t)stop->y0 - stop->y1;
    if (dx < 0 || dy < 0 || dx + viewW > W1 || dy + viewH > H1) return false;
    // (dx + w) - Z*w is exact (both within 2^(K-1) of each other); <= W1 - Z*w as R0 is in R1.
    stop->hx = (std::max)(0.0, (double)(dx + viewW) - stop->zoom * viewW);
    stop->hy = (std::max)(0.0, (double)(dy + viewH) - stop->zoom * viewH);
    return true;
}

// ---------------------------------------------------------------------------------------
// Whole-image view.

// Largest rectangle in the histogram of valid-block runs, row by row (O(mapW * mapH)). Block
// ranges become pixel ranges like OvValidity::RectValid sees them: the last block row and
// column reach the image's edge.
bool OvWholeRect(const OvMap& m, int* x, int* y, int* w, int* h, int minW, int minH) {
    *x = *y = *w = *h = 0;
    if (m.imageW <= 0 || m.imageH <= 0 || m.imageW < minW || m.imageH < minH) return false;
    const bool useMap = m.skipEmpty && m.map && m.mapW > 0 && m.mapH > 0 && m.block > 0;
    if (!useMap) {
        *w = m.imageW;
        *h = m.imageH;
        return true;
    }
    const int B = m.block, mw = m.mapW, mh = m.mapH;
    auto edgeX = [&](int b) { return b >= mw ? m.imageW : (std::min)(b * B, m.imageW); };  // pixel x of block b's left edge
    auto edgeY = [&](int b) { return b >= mh ? m.imageH : (std::min)(b * B, m.imageH); };
    std::vector<int> run((size_t)mw, 0), stack;
    stack.reserve((size_t)mw + 1);
    int64_t best = 0;
    for (int by = 0; by < mh; by++) {
        for (int bx = 0; bx < mw; bx++) run[(size_t)bx] = m.map[(size_t)by * mw + bx] >= 128 ? run[(size_t)bx] + 1 : 0;
        stack.clear();
        for (int bx = 0; bx <= mw; bx++) {
            const int cur = bx < mw ? run[(size_t)bx] : 0;
            while (!stack.empty() && run[(size_t)stack.back()] >= cur) {
                const int top = stack.back();
                stack.pop_back();
                const int hb = run[(size_t)top];
                if (hb == 0) continue;
                const int b0 = stack.empty() ? 0 : stack.back() + 1;  // blocks b0 .. bx - 1, rows by - hb + 1 .. by
                const int px0 = edgeX(b0), px1 = edgeX(bx), py0 = edgeY(by - hb + 1), py1 = edgeY(by + 1);
                const int64_t area = (int64_t)(px1 - px0) * (py1 - py0);
                if (area > best && px1 - px0 >= minW && py1 - py0 >= minH) {
                    best = area;
                    *x = px0;
                    *y = py0;
                    *w = px1 - px0;
                    *h = py1 - py0;
                }
            }
            stack.push_back(bx);
        }
    }
    return best > 0;
}

bool OvWholeView(const OvMap& map, int viewW, int viewH, double maxZoom, size_t maxBytes, int maxTextureDim,
                 double* zoom, int* cx, int* cy, int* cw, int* ch) {
    *zoom = 0;
    if (viewW <= 0 || viewH <= 0 || !OvWholeRect(map, cx, cy, cw, ch, viewW + 2, viewH + 2)) return false;
    double Z = (std::max)((double)*cw / viewW, (double)*ch / viewH);
    Z = (std::min)(Z, (std::min)(maxZoom, kOvMaxZoom));
    // R1 no wider than the stage job's strip allows (as OvZoomForImage rounds).
    for (int i = 0; i < 64 && Z >= kOvMinZoom && OvR1Size(Z, viewW) > kOvMaxStripWidth; i++) {
        const int64_t q = (int64_t)1 << (OvZoomDepth(Z) - 1);
        Z = (std::min)(Z, (double)(kOvMaxStripWidth / q * q) / viewW) * (1 - 1e-12);
    }
    if (!(Z >= kOvMinZoom) || OvR1Size(Z, viewW) > kOvMaxStripWidth) return false;
    // The staging limits: the layout of a stop with R0 at C's centre (the largest; nearer R1's
    // edges levels are clipped smaller), at Z, then Z * kOvZoomBackoff^n down to kOvMinZoom.
    for (int i = 0;; i++) {
        OvStop t;
        t.whole = true;
        t.zoom = Z;
        t.cw = (int)(std::min)((int64_t)*cw, (int64_t)std::floor(Z * viewW));  // C cropped as below
        t.ch = (int)(std::min)((int64_t)*ch, (int64_t)std::floor(Z * viewH));
        t.cx = *cx + (*cw - t.cw) / 2;
        t.cy = *cy + (*ch - t.ch) / 2;
        t.x0 = t.cx + (t.cw - viewW) / 2;
        t.y0 = t.cy + (t.ch - viewH) / 2;
        OvPlaceWhole(&t, viewW, viewH);  // (sets x1, hx for the layout)
        const OvLayout lay = LayoutFor(t, viewW, viewH);
        if (lay.K > 0 && OvLayoutBytes(lay) <= maxBytes && OvLayoutMaxDim(lay) <= maxTextureDim) break;
        if (Z <= kOvMinZoom || i >= kOvMaxZoomTries) return false;
        Z = (std::max)(kOvMinZoom, Z * kOvZoomBackoff);
    }
    // Crop C about its centre where the zoom was lowered.
    const int64_t maxW = (int64_t)std::floor(Z * viewW), maxH = (int64_t)std::floor(Z * viewH);
    if (*cw > maxW) {
        *cx += (int)((*cw - maxW) / 2);
        *cw = (int)maxW;
    }
    if (*ch > maxH) {
        *cy += (int)((*ch - maxH) / 2);
        *ch = (int)maxH;
    }
    *zoom = Z;
    return true;
}

bool OvPlaceWhole(OvStop* stop, int viewW, int viewH) {
    stop->x1 = stop->y1 = 0;
    stop->hx = stop->hy = 0;
    const double Z = stop->zoom;
    const int64_t W1 = OvR1Size(Z, viewW), H1 = OvR1Size(Z, viewH);
    if (W1 <= 0 || H1 <= 0 || W1 > INT_MAX || H1 > INT_MAX || stop->cw <= 0 || stop->ch <= 0) return false;
    // Per axis: the view's origin v centred on C, as an integer R1 origin and an offset within
    // R1's slack (R1 - Z*view, under 2^(K-1); 0 for Z = 2^K), moved by at most half a pixel
    // where the slack is under one pixel.
    auto axis = [](int c0, int cn, double span, int64_t R, int* o, double* off) {
        const double v = c0 + cn / 2.0 - span / 2;
        const double slack = (double)R - span;
        double f = std::floor(v), h = v - f;
        if (h > slack) {
            if (h - slack <= 1 - h) {
                h = slack;
            } else {
                f += 1;
                h = 0;
            }
        }
        if (!(f >= INT_MIN && f <= (double)INT_MAX - (double)R)) return false;
        *o = (int)f;
        *off = h;
        return true;
    };
    if (!axis(stop->cx, stop->cw, Z * viewW, W1, &stop->x1, &stop->hx) ||
        !axis(stop->cy, stop->ch, Z * viewH, H1, &stop->y1, &stop->hy))
        return false;
    // R0 in C, and in the zoomed-out view.
    if (stop->x0 < stop->cx || stop->y0 < stop->cy || (int64_t)stop->x0 + viewW > (int64_t)stop->cx + stop->cw ||
        (int64_t)stop->y0 + viewH > (int64_t)stop->cy + stop->ch)
        return false;
    const double vx = stop->x1 + stop->hx, vy = stop->y1 + stop->hy;
    return stop->x0 >= vx && stop->y0 >= vy && stop->x0 + viewW <= vx + Z * viewW &&
           stop->y0 + viewH <= vy + Z * viewH;
}

// ---------------------------------------------------------------------------------------
// Schedule.

double OvStopFraction(int g) {
    double t = 0.5 + kOvPhiStep * g;
    t -= std::floor(t);
    return kOvPhiBase + kOvPhiRange * t;
}

// The candidate origins are x1 in [x0 + w - W1, x0] ∩ [0, imageW - W1] (W1 = OvR1Size: R1
// holds R0 and lies in the image), y1 likewise. Along
// each axis the blocks a placement touches change only at block boundaries, so the ranges are
// split into runs of constant block range (about 2 * range / block each) and validity is
// constant on every run x run rectangle (one O(1) prefix-sum query). The closest origin of a
// rectangle is the clamp of (prefX, prefY), unique, so the answer is the best of those under
// (distance², y1, x1). Runs are visited outward from the preferred origin, stopping once the
// distance bound exceeds the best found: typically a handful of queries, worst case (nothing
// fits) O(runsX * runsY), e.g. ~1120 x 630 at 8x on 2560x1440, ~3300 x 3500 at 21.6x on a
// 55320x57844 image. So first AnyFit, by halving the runs, says whether anything fits; a
// failing fit usually takes it a few queries. Without a map the answer is the clamped
// preferred origin, O(1).
bool OvFitR1(const OvValidity& v, int x0, int y0, int viewW, int viewH, double zoom, int prefX, int prefY,
             int* x1, int* y1) {
    *x1 = *y1 = 0;
    if (viewW <= 0 || viewH <= 0) return false;
    const int64_t W1 = OvR1Size(zoom, viewW), H1 = OvR1Size(zoom, viewH);
    if (W1 <= 0 || H1 <= 0 || W1 > INT_MAX || H1 > INT_MAX) return false;
    const int64_t xlo64 = (std::max)((int64_t)x0 + viewW - W1, (int64_t)0);
    const int64_t xhi64 = (std::min)((int64_t)x0, (int64_t)v.imageW_ - W1);
    const int64_t ylo64 = (std::max)((int64_t)y0 + viewH - H1, (int64_t)0);
    const int64_t yhi64 = (std::min)((int64_t)y0, (int64_t)v.imageH_ - H1);
    if (xlo64 > xhi64 || ylo64 > yhi64) return false;
    const int xlo = (int)xlo64, xhi = (int)xhi64, ylo = (int)ylo64, yhi = (int)yhi64;
    if (!v.useMap_) {
        *x1 = ClampInt(prefX, xlo, xhi);
        *y1 = ClampInt(prefY, ylo, yhi);
        return true;
    }
    std::vector<Span> xs, ys;
    Spans(xlo, xhi, (int)W1, v.block_, v.mapW_, &xs);
    Spans(ylo, yhi, (int)H1, v.block_, v.mapH_, &ys);
    const int nx = (int)xs.size(), ny = (int)ys.size();
    if (nx == 0 || ny == 0 || !AnyFit(v.bad_, v.mapW_, xs, ys, 0, nx - 1, 0, ny - 1)) return false;
    const int ix0 = SpanIndex(xs, ClampInt(prefX, xlo, xhi)), iy0 = SpanIndex(ys, ClampInt(prefY, ylo, yhi));
    int64_t best = -1;
    int bestX = 0, bestY = 0;
    int up = iy0, dn = iy0 - 1;  // y runs in order of increasing distance (merge of both directions)
    while (up < ny || dn >= 0) {
        int iy;
        if (dn < 0 || (up < ny && SpanDist(prefY, ys[up]) <= SpanDist(prefY, ys[dn]))) iy = up++;
        else iy = dn--;
        const Span& sy = ys[iy];
        const int64_t dy = SpanDist(prefY, sy), dy2 = dy * dy;
        if (best >= 0 && dy2 > best) break;
        const int cy = ClampInt(prefY, sy.lo, sy.hi);
        for (int dir = 1; dir >= -1; dir -= 2) {
            for (int ix = dir > 0 ? ix0 : ix0 - 1; ix >= 0 && ix < nx; ix += dir) {
                const Span& sx = xs[ix];
                const int64_t dx = SpanDist(prefX, sx), d2 = dx * dx + dy2;
                if (best >= 0 && d2 > best) break;
                if (BadIn(v.bad_, v.mapW_, sx.b0, sy.b0, sx.b1, sy.b1) != 0) continue;
                const int cx = ClampInt(prefX, sx.lo, sx.hi);
                if (best < 0 || d2 < best || (d2 == best && (cy < bestY || (cy == bestY && cx < bestX)))) {
                    best = d2;
                    bestX = cx;
                    bestY = cy;
                }
            }
        }
    }
    if (best < 0) return false;
    *x1 = bestX;
    *y1 = bestY;
    return true;
}

// Pass of each row: the non-jump horizontal segment at the row's y running exactly from xa to
// xb (PanPath's passes end exactly at the row's ends, also after shortening), searched in path
// order after the previous row's pass. If a row is shown back and forth (a connector running
// the whole row), the segment going the way PanPath's serpentine runs (even rows left to
// right) is preferred. Stops: x0 = xa + round(phi * len) clamped so that the stop is at least
// margin = min(viewW, len / 4) from both ends of its pass (len < 4: no stop); neighbour spots
// are x0 +- j * max(1, len / 8) for j = 1, 2, 3, ... (+ first), the first kOvMaxNeighbours
// inside that range.
std::vector<OvStop> BuildOverviewSchedule(const OvPath& path, const OvMap& map, int viewW, int viewH,
                                          int everyPasses, double maxZoom, size_t maxBytes, int maxTextureDim,
                                          const std::function<bool()>& cancelled, int wholeEvery) {
    std::vector<OvStop> stops;
    auto giveUp = [&cancelled] { return cancelled && cancelled(); };
    const auto& P = path.points;
    const int nRows = (int)path.rows.size();
    if (viewW <= 0 || viewH <= 0 || nRows == 0 || P.size() < 2) return stops;
    // Zooms to try, the same for every block: the largest the image allows (R1 never fits a
    // larger one anywhere), then smaller by kOvZoomBackoff each time, ending at kOvMinZoom.
    double zooms[kOvMaxZoomTries];
    int nZooms = 0;
    // (An R1 wider than kOvMaxStripWidth would need a strip over kOvStripBudget to stage.)
    const double z0 = OvZoomForImage(maxZoom, viewW, viewH, (std::min)(map.imageW, kOvMaxStripWidth), map.imageH);
    // The whole-image view, the same for every stop that shows it.
    OvStop whole;
    whole.whole = wholeEvery > 0 &&
                  OvWholeView(map, viewW, viewH, kOvMaxZoom, kOvWholeBudgetFactor * maxBytes, maxTextureDim, &whole.zoom,
                              &whole.cx, &whole.cy, &whole.cw, &whole.ch);
    if (!(z0 >= kOvMinZoom) && !whole.whole) return stops;
    for (double z = z0; z0 >= kOvMinZoom && nZooms < kOvMaxZoomTries; z *= kOvZoomBackoff) {
        if (z <= kOvMinZoom) {
            zooms[nZooms++] = kOvMinZoom;
            break;
        }
        zooms[nZooms++] = z;
    }
    OvValidity v;
    v.Build(map);

    std::vector<int> seg((size_t)nRows, -1);
    size_t cursor = 0;
    for (int r = 0; r < nRows; r++) {
        const OvRow& row = path.rows[(size_t)r];
        if (row.xb <= row.xa) continue;
        auto match = [&](size_t i) {
            const OvPoint &a = P[i], &b = P[i + 1];
            return a.y == row.y && b.y == row.y && !b.jump && (std::min)(a.x, b.x) == row.xa &&
                   (std::max)(a.x, b.x) == row.xb;
        };
        size_t i = cursor;
        while (i + 1 < P.size() && !match(i)) i++;
        if (i + 1 >= P.size()) continue;
        size_t pick = i;
        const bool wantRight = r % 2 == 0;
        for (size_t j = i; j + 1 < P.size() && match(j); j++)
            if ((P[j + 1].x > P[j].x) == wantRight) {
                pick = j;
                break;
            }
        seg[(size_t)r] = (int)pick;
        cursor = pick + 1;
    }

    int every = everyPasses < 1 ? 1 : everyPasses;
    if (every > nRows) every = nRows;
    const int nBlocks = nRows / every;
    int prevStopRow = -1;
    int sinceWhole = 0;  // overviews planned since the last whole-image one
    for (int g = 0; g < nBlocks; g++) {
        if (giveUp()) return {};
        const int r = (g + 1) * every - 1;
        if (seg[(size_t)r] < 0) continue;
        const OvRow& row = path.rows[(size_t)r];
        const OvPoint &pa = P[(size_t)seg[(size_t)r]], &pb = P[(size_t)seg[(size_t)r] + 1];
        const int len = row.xb - row.xa;
        const int margin = (std::min)(viewW, len / 4);
        if (margin < 1) continue;
        const int lo = row.xa + margin, hi = row.xb - margin;
        const int pref = ClampInt(row.xa + (int)std::floor(OvStopFraction(g) * len + 0.5), lo, hi);

        // Whole-image turn: R0 inside C, kept a pixel off C's edges (the view is centred on C
        // only to within half a pixel), as near the preferred spot as the pass allows.
        if (whole.whole && sinceWhole + 1 >= wholeEvery && row.y > whole.cy &&
            (int64_t)row.y + viewH < (int64_t)whole.cy + whole.ch) {
            const int xlo = (std::max)(lo, whole.cx + 1), xhi = (std::min)(hi, whole.cx + whole.cw - viewW - 1);
            if (xlo <= xhi) {
                OvStop st = whole;
                st.x0 = ClampInt(pref, xlo, xhi);
                st.y0 = row.y;
                st.dist = pa.dist + std::abs(st.x0 - pa.x);
                st.passStart = pa.dist;
                st.passEnd = pb.dist;
                st.block = g;
                st.row = r;
                if (OvPlaceWhole(&st, viewW, viewH)) {
                    const OvLayout lay = LayoutFor(st, viewW, viewH);
                    if (lay.K > 0 && OvLayoutBytes(lay) <= kOvWholeBudgetFactor * maxBytes &&
                        OvLayoutMaxDim(lay) <= maxTextureDim) {
                        stops.push_back(st);
                        prevStopRow = r;
                        sinceWhole = 0;
                        continue;
                    }
                }
            }
        }
        if (nZooms == 0) continue;  // (only whole-image stops fit this image)

        // Band of rows toured since the previous stop (this one's row included).
        int top = INT_MAX, bottom = INT_MIN;
        for (int i = prevStopRow + 1; i <= r; i++) {
            top = (std::min)(top, path.rows[(size_t)i].y);
            bottom = (std::max)(bottom, path.rows[(size_t)i].y);
        }
        bottom += viewH;

        int spots[1 + kOvMaxNeighbours];
        int nSpots = 0;
        spots[nSpots++] = pref;
        const int step = (std::max)(1, len / 8);
        for (int j = 1; j <= 8 && nSpots < 1 + kOvMaxNeighbours; j++)
            for (int sgn = 1; sgn >= -1 && nSpots < 1 + kOvMaxNeighbours; sgn -= 2) {
                const int x = pref + sgn * j * step;
                if (x >= lo && x <= hi) spots[nSpots++] = x;
            }

        // This block's stop at zoom Z: the first spot whose R1 fits, within the limits.
        // 1 = placed in *out, 0 = no spot fits, -1 = cancelled.
        auto place = [&](double Z, OvStop* out) {
            // The exact rect centred on the band vertically and on R0 horizontally (for Z = 2^K
            // the halves are exact, so these are the origins the integer form gave).
            const int prefY = (int)std::floor(((double)top + bottom - Z * viewH) / 2);
            for (int si = 0; si < nSpots; si++) {
                if (giveUp()) return -1;
                const int x0 = spots[si];
                const int prefX = x0 - (int)std::floor((Z * viewW - viewW) / 2);
                int x1 = 0, y1 = 0;
                if (!OvFitR1(v, x0, row.y, viewW, viewH, Z, prefX, prefY, &x1, &y1)) continue;
                OvStop st;
                st.dist = pa.dist + std::abs(x0 - pa.x);
                st.passStart = pa.dist;
                st.passEnd = pb.dist;
                st.block = g;
                st.row = r;
                st.x0 = x0;
                st.y0 = row.y;
                st.zoom = Z;
                st.x1 = x1;
                st.y1 = y1;
                if (!OvViewOffset(&st, viewW, viewH)) continue;  // (cannot fail: R1 holds R0)
                const OvLayout lay = LayoutFor(st, viewW, viewH);
                if (OvLayoutBytes(lay) > maxBytes || OvLayoutMaxDim(lay) > maxTextureDim) continue;
                *out = st;
                return 1;
            }
            return 0;
        };
        OvStop best;
        int zi = 0, got = 0;
        for (; zi < nZooms; zi++)
            if ((got = place(zooms[zi], &best)) != 0) break;
        if (got < 0) return {};
        if (!got) continue;
        // Closer to the largest zoom that fits: halve the gap up to the last zoom that did not.
        double zFits = zooms[zi], zFails = zi > 0 ? zooms[zi - 1] : zFits;
        for (int round = 0; round < kOvZoomBisectRounds && zFails - zFits >= kOvZoomBisectGap; round++) {
            const double mid = (zFits + zFails) / 2;
            OvStop st;
            const int fit = place(mid, &st);
            if (fit < 0) return {};
            if (fit) {
                zFits = mid;
                best = st;
            } else {
                zFails = mid;
            }
        }
        stops.push_back(best);
        prevStopRow = r;
        sinceWhole++;
    }
    return stops;
}

// ---------------------------------------------------------------------------------------
// Layout.

OvLayout LayoutFor(const OvStop& stop, int viewW, int viewH) {
    OvLayout L;
    const int K = OvZoomDepth(stop.zoom);
    if (K < 1 || viewW <= 0 || viewH <= 0) return L;
    const int64_t W1 = OvR1Size(stop.zoom, viewW), H1 = OvR1Size(stop.zoom, viewH);
    if (W1 > INT_MAX || H1 > INT_MAX) return L;
    L.K = K;
    L.zoom = stop.zoom;
    L.hx = stop.hx;
    L.hy = stop.hy;
    L.level[K] = {0, 0, viewW, viewH};
    for (int k = 0; k < K; k++) {
        OvLevel& lv = L.level[k];
        LevelAxis(stop.x0 - stop.x1, stop.hx, viewW, stop.zoom, K, k, W1 >> k, &lv.a, &lv.w);
        LevelAxis(stop.y0 - stop.y1, stop.hy, viewH, stop.zoom, K, k, H1 >> k, &lv.b, &lv.h);
    }
    return L;
}

size_t OvLayoutBytes(const OvLayout& layout) {
    size_t n = 0;
    for (int k = 0; k <= layout.K && k < kOvMaxLevels; k++)
        n += (size_t)layout.level[k].w * (size_t)layout.level[k].h * 4;
    return n;
}

int OvLayoutMaxDim(const OvLayout& layout) {
    int m = 0;
    for (int k = 0; k <= layout.K && k < kOvMaxLevels; k++)
        m = (std::max)(m, (std::max)(layout.level[k].w, layout.level[k].h));
    return m;
}

// ---------------------------------------------------------------------------------------
// Frame transform.

OvFrame FrameAt(const OvStop& stop, const OvLayout& layout, int, int, double scale) {
    OvFrame f;
    const int K = OvZoomDepth(stop.zoom);
    f.ox = stop.x0;
    f.oy = stop.y0;
    if (K < 1) {
        f.scale[0] = 1;
        f.offX[0] = (double)stop.x0 - stop.x1 - layout.level[0].a;
        f.offY[0] = (double)stop.y0 - stop.y1 - layout.level[0].b;
        return f;
    }
    const double Z = stop.zoom;
    double sc[kOvMaxLevels];
    for (int i = 0; i <= K; i++) sc[i] = OvLevelScale(Z, i);
    double s = scale;
    if (!(s > 1)) s = 1;  // also NaN
    if (s > Z) s = Z;
    f.s = s;
    f.K = K;
    // R1-relative origin rx = d - (s - 1) * (d - hx) / (Z - 1): exactly d at s = 1 (ox = x0)
    // and set to exactly hx at s = Z (the general form need not round to it for every Z).
    const double dx = (double)(stop.x0 - stop.x1), dy = (double)(stop.y0 - stop.y1);
    const double rx = s >= Z ? stop.hx : dx - ((s - 1) * (dx - stop.hx)) / (Z - 1);
    const double ry = s >= Z ? stop.hy : dy - ((s - 1) * (dy - stop.hy)) / (Z - 1);
    f.ox = stop.x1 + rx;
    f.oy = stop.y1 + ry;
    int k = 0;
    while (k < K - 1 && sc[k + 1] <= s) k++;
    f.k = k;
    f.m = s / sc[k];  // ratio sc_(k+1) / sc_k at the octave's end: 2, or Z / 2^(K-1) in (1, 2]
    if (s >= sc[k + 1]) {
        f.f = 1;
    } else {  // log2(ratio) is exactly 1 for the 2x octaves, so these match log2(m) there
        f.f = (std::min)(1.0, (std::max)(0.0, std::log2(f.m) / std::log2(sc[k + 1] / sc[k])));
    }
    for (int i = 0; i <= K; i++) {
        f.scale[i] = s / sc[i];
        f.offX[i] = (i < K ? rx : rx - stop.hx) / sc[i] - layout.level[i].a;  // the hold's grid starts at V
        f.offY[i] = (i < K ? ry : ry - stop.hy) / sc[i] - layout.level[i].b;
    }
    f.atRest = s == 1;
    f.hold = s >= Z;
    return f;
}

// ---------------------------------------------------------------------------------------
// Motion.

double Smootherstep(double p) {
    if (!(p > 0)) return 0;
    if (p >= 1) return 1;
    return p * p * p * (p * (p * 6 - 15) + 10);
}

double OvZoomScale(double zoom, double p) {
    if (!(zoom > 1)) return 1;
    return std::pow(zoom, Smootherstep(p));
}

int OvBrakeDistance(double pxPerRefresh, int refreshes) {
    if (!(pxPerRefresh > 0) || refreshes <= 0) return 0;
    const double d = std::floor(pxPerRefresh * refreshes * 0.5 + 0.5);
    return d >= (double)INT_MAX ? INT_MAX : (int)d;
}

namespace {
// floor(r * num / den + bn / (2 * f)) for r >= 0, 0 <= num <= den, 0 <= bn <= f, f >= 1. Exact
// in integers while den <= 2^24 and f <= 2^12 (n <= 4096 refreshes, frameN <= 4096).
int64_t MulDivFloorBias(int64_t r, int64_t num, int64_t den, int64_t bn, int64_t f) {
    if (den > ((int64_t)1 << 24) || f > ((int64_t)1 << 12))
        return (int64_t)std::floor((double)r * ((double)num / (double)den) + (double)bn / (2.0 * (double)f));
    const int64_t whole = (r / den) * num, part = (r % den) * num;  // r * num / den = whole + part / den
    return whole + (part * 2 * f + bn * den) / (2 * f * den);
}
// target(i) of OvBrakeAdvance: the bias is min(1/2, v/2) = min(step, frameN) / (2 * frameN).
int64_t BrakeTarget(int r, int i, int n, int step, int frameN) {
    if (i <= 0) return 0;
    if (i >= n) return r;
    const int64_t I = i, N = n;
    const int64_t f = frameN > 0 ? frameN : 1;
    const int64_t bn = step > 0 && frameN > 0 ? (std::min)((int64_t)step, f) : 0;
    return (std::min)((int64_t)r, MulDivFloorBias(r, 2 * I * N - I * I, N * N, bn, f));
}
int64_t LaunchTarget(int r, int i, int n, int step, int frameN) {
    if (i <= 0) return 0;
    if (i >= n) return r;
    return r - BrakeTarget(r, n - i, n, step, frameN);
}
}  // namespace

int OvBrakeAdvance(int r, int i, int n, int step, int frameN) {
    if (r <= 0) return 0;
    return (int)(BrakeTarget(r, i, n, step, frameN) - BrakeTarget(r, i - 1, n, step, frameN));
}

int OvLaunchAdvance(int r, int i, int n, int step, int frameN) {
    if (r <= 0) return 0;
    return (int)(LaunchTarget(r, i, n, step, frameN) - LaunchTarget(r, i - 1, n, step, frameN));
}

// ---------------------------------------------------------------------------------------
// Colour and the cascade.

const uint16_t* OvSrgbToLinear() { return Tables().dec; }

const uint8_t* OvLinearToSrgb() { return Tables().enc; }

void OvDecodeRgbRow(const uint8_t* rgb, uint16_t* lin, int n) {
    const uint16_t* dec = Tables().dec;
    for (int i = 0; i < n; i++) {
        lin[4 * i + 0] = dec[rgb[3 * i + 2]];
        lin[4 * i + 1] = dec[rgb[3 * i + 1]];
        lin[4 * i + 2] = dec[rgb[3 * i + 0]];
        lin[4 * i + 3] = 0;
    }
}

void OvEncodeRow(const uint16_t* lin, uint32_t* bgra, int n) {
    const uint8_t* enc = Tables().enc;
    for (int i = 0; i < n; i++) {
        const uint32_t b = enc[lin[4 * i + 0]], g = enc[lin[4 * i + 1]], r = enc[lin[4 * i + 2]];
        bgra[i] = 0xFF000000u | (r << 16) | (g << 8) | b;
    }
}

void OvReduceRow(const uint16_t* in0, const uint16_t* in1, uint16_t* out, int outW) {
    for (int i = 0; i < outW; i++) {
        const uint16_t* a = in0 + 8 * i;
        const uint16_t* b = in1 + 8 * i;
        uint16_t* o = out + 4 * i;
        for (int c = 0; c < 4; c++)
            o[c] = (uint16_t)(((uint32_t)a[c] + a[c + 4] + b[c] + b[c + 4] + 2) >> 2);
    }
}

// ---------------------------------------------------------------------------------------
// Area-weighted downscale.

double OvAreaReducer::EdgeX(int i) const { return offX_ + (i >= outW_ ? spanW_ : (double)i * spanW_ / outW_); }

double OvAreaReducer::EdgeY(int j) const { return offY_ + (j >= outH_ ? spanH_ : (double)j * spanH_ / outH_); }

bool OvAreaReducer::Init(int inW, double offX, double spanW, int outW, double offY, double spanH, int outH) {
    *this = OvAreaReducer{};
    if (!(outW > 0 && outH > 0 && spanW >= outW && spanH >= outH && offX >= 0 && offY >= 0 && offX + spanW <= inW))
        return false;
    inW_ = inW;
    outW_ = outW;
    outH_ = outH;
    offX_ = offX;
    offY_ = offY;
    spanW_ = spanW;
    spanH_ = spanH;
    x0_.resize((size_t)outW);
    xn_.resize((size_t)outW);
    wi_.resize((size_t)outW);
    wsumX_.resize((size_t)outW);
    for (int i = 0; i < outW; i++) {
        // Input texel x covers [x, x + 1); every one from floor(e0) to ceil(e1) - 1 overlaps
        // [e0, e1) by a positive amount (e1 - e0 >= 1 up to rounding).
        const double e0 = EdgeX(i), e1 = EdgeX(i + 1);
        const int xa = (int)std::floor(e0), xb = (std::min)((int)std::ceil(e1), inW);
        x0_[(size_t)i] = xa;
        wi_[(size_t)i] = wx_.size();
        double sum = 0;
        for (int x = xa; x < xb; x++) {
            const double w = (std::min)(e1, x + 1.0) - (std::max)(e0, (double)x);
            wx_.push_back(w);
            sum += w;
        }
        xn_[(size_t)i] = xb - xa;
        wsumX_[(size_t)i] = sum;
    }
    rowH_.assign((size_t)outW * 3, 0);
    for (auto& a : acc_) a.assign((size_t)outW * 3, 0);
    out_.assign((size_t)outW * 4, 0);
    return true;
}

void OvAreaReducer::Push(const uint16_t* in, const std::function<void(int, const uint16_t*)>& emit) {
    const int y = nextIn_++;
    if (outW_ <= 0 || nextOut_ >= outH_ || y + 1.0 <= offY_ || y >= offY_ + spanH_) return;
    // Horizontal: the row's contribution to every output column (weights summing to wsumX_).
    for (int i = 0; i < outW_; i++) {
        const uint16_t* p = in + (size_t)x0_[(size_t)i] * 4;
        const double* w = &wx_[wi_[(size_t)i]];
        double b = 0, g = 0, r = 0;
        for (int t = 0; t < xn_[(size_t)i]; t++, p += 4) {
            b += w[t] * p[0];
            g += w[t] * p[1];
            r += w[t] * p[2];
        }
        rowH_[(size_t)i * 3 + 0] = b;
        rowH_[(size_t)i * 3 + 1] = g;
        rowH_[(size_t)i * 3 + 2] = r;
    }
    // Vertical: [y, y + 1) meets at most the two open output rows (output rows are >= 1 tall).
    const double y0 = y, y1 = y + 1.0;
    for (int t = 0; t < 2; t++) {
        const int j = nextOut_ + t;
        if (j >= outH_) break;
        const double wy = (std::min)(y1, EdgeY(j + 1)) - (std::max)(y0, EdgeY(j));
        if (wy <= 0) continue;
        double* a = acc_[t].data();
        for (size_t c = 0; c < rowH_.size(); c++) a[c] += wy * rowH_[c];
        wsumY_[t] += wy;
    }
    // Emit the rows this one completes (their bottom edge is at or above y + 1).
    while (nextOut_ < outH_ && EdgeY(nextOut_ + 1) <= y1) {
        const double* a = acc_[0].data();
        for (int i = 0; i < outW_; i++) {
            const double inv = 1.0 / (wsumX_[(size_t)i] * wsumY_[0]);
            for (int c = 0; c < 3; c++) {
                const double v = a[(size_t)i * 3 + c] * inv;
                out_[(size_t)i * 4 + c] = v >= 65535 ? (uint16_t)65535 : v > 0 ? (uint16_t)std::floor(v + 0.5) : (uint16_t)0;
            }
            out_[(size_t)i * 4 + 3] = 0;
        }
        emit(nextOut_, out_.data());
        std::swap(acc_[0], acc_[1]);
        std::fill(acc_[1].begin(), acc_[1].end(), 0.0);
        wsumY_[0] = wsumY_[1];
        wsumY_[1] = 0;
        nextOut_++;
    }
}

// ---------------------------------------------------------------------------------------
// Pyramid build.

bool OvPyramidBuilder::Init(const OvLayout& layout, uint32_t* const pixels[kOvMaxLevels]) {
    *this = OvPyramidBuilder{};
    const int K = layout.K;
    if (K < 1 || K > kOvMaxK || OvZoomDepth(layout.zoom) != K) return false;
    const OvLevel& hl = layout.level[K];
    if (hl.a != 0 || hl.b != 0 || hl.w <= 0 || hl.h <= 0) return false;
    const int64_t W0 = OvR1Size(layout.zoom, hl.w), H0 = OvR1Size(layout.zoom, hl.h);
    if (W0 <= 0 || H0 <= 0 || W0 > INT_MAX || H0 > INT_MAX) return false;
    for (int k = 0; k <= K; k++) {
        const OvLevel& l = layout.level[k];
        const int64_t fullW = k < K ? W0 >> k : hl.w, fullH = k < K ? H0 >> k : hl.h;
        if (!pixels[k] || l.a < 0 || l.b < 0 || l.w <= 0 || l.h <= 0 || l.a + l.w > fullW || l.b + l.h > fullH)
            return false;
    }
    pow2_ = layout.zoom == (double)(1 << K);
    // The zoomed-out view lies in R1 (at R1's origin when Z = 2^K: the cascade's level K).
    if (!(layout.hx >= 0 && layout.hy >= 0 && layout.hx + layout.zoom * hl.w <= (double)W0 &&
          layout.hy + layout.zoom * hl.h <= (double)H0) ||
        (pow2_ && (layout.hx != 0 || layout.hy != 0))) {
        pow2_ = false;
        return false;
    }
    L_ = layout;
    W0_ = (int)W0;
    H0_ = (int)H0;
    top_ = pow2_ ? K : K - 1;
    for (int k = 0; k <= K; k++) px_[k] = pixels[k];
    for (int k = 0; k <= top_; k++)
        for (auto& r : rows_[k]) r.assign((size_t)(W0_ >> k) * 4, 0);
    if (!pow2_) {
        const double q = (double)(1 << (K - 1));
        if (!hold_.Init(W0_ >> (K - 1), layout.hx / q, layout.zoom * hl.w / q, hl.w, layout.hy / q, layout.zoom * hl.h / q,
                        hl.h)) {
            *this = OvPyramidBuilder{};
            return false;
        }
    }
    return true;
}

void OvPyramidBuilder::Row(const uint8_t* rgb) {
    if (L_.K < 1 || next_ >= H0_) return;
    const int r = next_++;
    const int K = L_.K;
    const OvLevel& l0 = L_.level[0];
    if (r >= l0.b && r < l0.b + l0.h) {
        const uint8_t* s = rgb + (size_t)l0.a * 3;
        uint32_t* d = px_[0] + (size_t)(r - l0.b) * l0.w;
        for (int i = 0; i < l0.w; i++, s += 3)
            d[i] = 0xFF000000u | ((uint32_t)s[0] << 16) | ((uint32_t)s[1] << 8) | s[2];
    }
    OvDecodeRgbRow(rgb, rows_[0][r & 1].data(), W0_);
    int j = r;  // row index at level k
    for (int k = 0; k < top_; k++) {
        if ((j & 1) == 0) return;  // an even row waits for its partner
        j >>= 1;                   // the level k + 1 row the pair makes
        uint16_t* dst = rows_[k + 1][j & 1].data();
        OvReduceRow(rows_[k][0].data(), rows_[k][1].data(), dst, W0_ >> (k + 1));
        const OvLevel& l = L_.level[k + 1];
        if (j >= l.b && j < l.b + l.h) OvEncodeRow(dst + (size_t)l.a * 4, px_[k + 1] + (size_t)(j - l.b) * l.w, l.w);
    }
    if (!pow2_) {  // here k == top_ == K - 1: level K - 1 row j is complete
        uint32_t* hold = px_[K];
        const int w = L_.level[K].w;
        hold_.Push(rows_[K - 1][j & 1].data(),
                   [hold, w](int jj, const uint16_t* lin) { OvEncodeRow(lin, hold + (size_t)jj * w, w); });
    }
}

bool OvPyramidBuilder::Done() const {
    return L_.K >= 1 && next_ == H0_ && (pow2_ || hold_.RowsDone() == L_.level[L_.K].h);
}
