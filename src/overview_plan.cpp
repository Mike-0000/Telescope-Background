// Overview planning and pixel math (see overview_plan.h).
#include "overview_plan.h"

#include <algorithm>
#include <climits>
#include <cmath>

namespace {

int64_t FloorDiv(int64_t a, int64_t b) {  // b > 0
    int64_t q = a / b;
    if (a % b != 0 && a < 0) q--;
    return q;
}

int ClampInt(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// K = log2 of the largest power of two <= zoom, at most kOvMaxK (0 when zoom < 2).
int ZoomLog2(int zoom) {
    int K = 0;
    while (K < kOvMaxK && (2 << K) <= zoom) K++;
    return K;
}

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

// One axis of a partial level k < K: the view at scale S = 2^(k+1) spans R1-relative pixels
// [d * (Z - S) / (Z - 1), ... + S * view), i.e. level-k texels [L, L + 2 * view) with
// L = d * (Z - S) / ((Z - 1) * 2^k). Stored: floor(L) - pad, 2 * view + 2 * pad texels, clipped
// to the level's extent (Z / 2^k) * view.
void PartialAxis(int d, int view, int Z, int k, int* a, int* n) {
    const int S = 2 << k;
    d = ClampInt(d, 0, (Z - 1) * view);
    const int64_t aL = FloorDiv((int64_t)d * (Z - S), (int64_t)(Z - 1) << k) - kOvLevelPad;
    const int64_t extent = (int64_t)(Z >> k) * view;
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
// Schedule.

double OvStopFraction(int g) {
    double t = 0.5 + kOvPhiStep * g;
    t -= std::floor(t);
    return kOvPhiBase + kOvPhiRange * t;
}

// The candidate origins are x1 in [x0 + w - Z*w, x0] ∩ [0, imageW - Z*w], y1 likewise. Along
// each axis the blocks a placement touches change only at block boundaries, so the ranges are
// split into runs of constant block range (about 2 * range / block each) and validity is
// constant on every run x run rectangle (one O(1) prefix-sum query). The closest origin of a
// rectangle is the clamp of (prefX, prefY), unique, so the answer is the best of those under
// (distance², y1, x1). Runs are visited outward from the preferred origin, stopping once the
// distance bound exceeds the best found: typically a handful of queries, worst case (nothing
// fits) O(runsX * runsY), e.g. ~1120 x 630 at 8x on 2560x1440. Without a map the answer is the
// clamped preferred origin, O(1).
bool OvFitR1(const OvValidity& v, int x0, int y0, int viewW, int viewH, int zoom, int prefX, int prefY,
             int* x1, int* y1) {
    *x1 = *y1 = 0;
    if (viewW <= 0 || viewH <= 0 || zoom < 1) return false;
    const int64_t W1 = (int64_t)zoom * viewW, H1 = (int64_t)zoom * viewH;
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
                                          int everyPasses, int maxZoom, size_t maxBytes, int maxTextureDim,
                                          const std::function<bool()>& cancelled) {
    std::vector<OvStop> stops;
    auto giveUp = [&cancelled] { return cancelled && cancelled(); };
    const auto& P = path.points;
    const int nRows = (int)path.rows.size();
    if (viewW <= 0 || viewH <= 0 || nRows == 0 || P.size() < 2) return stops;
    if ((int64_t)map.imageW < 2 * (int64_t)viewW || (int64_t)map.imageH < 2 * (int64_t)viewH) return stops;
    const int Kmax = ZoomLog2(maxZoom);
    if (Kmax < 1) return stops;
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

        bool placed = false;
        for (int K = Kmax; K >= 1 && !placed; K--) {
            const int Z = 1 << K;
            if ((int64_t)Z * viewW > map.imageW || (int64_t)Z * viewH > map.imageH) continue;
            const int prefY = (int)FloorDiv((int64_t)top + bottom - (int64_t)Z * viewH, 2);
            for (int si = 0; si < nSpots && !placed; si++) {
                if (giveUp()) return {};
                const int x0 = spots[si];
                const int prefX = x0 - (int)FloorDiv((int64_t)(Z - 1) * viewW, 2);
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
                const OvLayout lay = LayoutFor(st, viewW, viewH);
                if (OvLayoutBytes(lay) > maxBytes || OvLayoutMaxDim(lay) > maxTextureDim) continue;
                stops.push_back(st);
                placed = true;
            }
        }
        if (placed) prevStopRow = r;
    }
    return stops;
}

// ---------------------------------------------------------------------------------------
// Layout.

OvLayout LayoutFor(const OvStop& stop, int viewW, int viewH) {
    OvLayout L;
    const int K = ZoomLog2(stop.zoom);
    if (K < 1 || viewW <= 0 || viewH <= 0) return L;
    const int Z = 1 << K;
    L.K = K;
    L.level[K] = {0, 0, viewW, viewH};
    for (int k = 0; k < K; k++) {
        OvLevel& lv = L.level[k];
        PartialAxis(stop.x0 - stop.x1, viewW, Z, k, &lv.a, &lv.w);
        PartialAxis(stop.y0 - stop.y1, viewH, Z, k, &lv.b, &lv.h);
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
    const int K = ZoomLog2(stop.zoom);
    f.ox = stop.x0;
    f.oy = stop.y0;
    if (K < 1) {
        f.scale[0] = 1;
        f.offX[0] = (double)stop.x0 - stop.x1 - layout.level[0].a;
        f.offY[0] = (double)stop.y0 - stop.y1 - layout.level[0].b;
        return f;
    }
    const int Z = 1 << K;
    double s = scale;
    if (!(s > 1)) s = 1;  // also NaN
    if (s > Z) s = Z;
    f.s = s;
    f.K = K;
    // (s - 1) * d / (Z - 1): exact at s = 1 (ox = x0) and s = Z (ox = x1).
    f.ox = stop.x0 - ((s - 1) * (double)(stop.x0 - stop.x1)) / (Z - 1);
    f.oy = stop.y0 - ((s - 1) * (double)(stop.y0 - stop.y1)) / (Z - 1);
    if (s >= Z) {
        f.k = K - 1;
        f.f = 1;
        f.m = 2;
    } else {
        int k = 0;
        while (k < K - 1 && (double)(2 << k) <= s) k++;
        f.k = k;
        f.m = s / (double)(1 << k);
        f.f = (std::min)(1.0, (std::max)(0.0, std::log2(f.m)));
    }
    for (int i = 0; i <= K; i++) {
        const double p = (double)(1 << i);
        f.scale[i] = s / p;
        f.offX[i] = (f.ox - stop.x1) / p - layout.level[i].a;
        f.offY[i] = (f.oy - stop.y1) / p - layout.level[i].b;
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

double OvZoomScale(int zoom, double p) {
    if (zoom <= 1) return 1;
    return std::pow((double)zoom, Smootherstep(p));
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
