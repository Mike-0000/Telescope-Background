#include "planner.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

void PanPath::Build(const PlanParams& p) {
    pts_.clear();
    cum_.clear();
    rows_.clear();
    passes_ = 0;
    coverage_ = 0;
    clean_ = true;
    sideways_ = turns_ = 0;
    trimmed_ = 0;
    const int W = p.imageW, H = p.imageH, w = p.viewW, h = p.viewH;
    if (W <= 0 || H <= 0 || w <= 0 || h <= 0) {
        pts_ = {{0, 0, false}};
        cum_ = {0};
        return;
    }
    // Image smaller than the screen in a direction: centre it (the bars are unavoidable).
    if (W <= w || H <= h) {
        int cx = W <= w ? -((w - W) / 2) : 0, cy = H <= h ? -((h - H) / 2) : 0;
        pts_.push_back({cx, cy, false});
        if (W > w) pts_.push_back({W - w, cy, false});
        if (H > h) pts_.push_back({cx, H - h, false});
        cum_.push_back(0);
        for (size_t i = 1; i < pts_.size(); i++)
            cum_.push_back(cum_.back() + std::abs(pts_[i].x - pts_[i - 1].x) + std::abs(pts_[i].y - pts_[i - 1].y));
        passes_ = 1;
        coverage_ = 1;
        clean_ = !(W < w || H < h);
        return;
    }

    const bool useMap = p.skipEmpty && p.map && p.mapW > 0 && p.mapH > 0 && p.mapBlock > 0;
    const int B = useMap ? p.mapBlock : 32;
    const int mw = useMap ? p.mapW : (W + B - 1) / B, mh = useMap ? p.mapH : (H + B - 1) / B;
    auto bad = [&](int bx, int by) { return useMap && p.map[(size_t)by * mw + bx] < 128; };
    // Prefix sums of bad blocks.
    std::vector<int> P((size_t)(mw + 1) * (mh + 1), 0);
    for (int by = 0; by < mh; by++)
        for (int bx = 0; bx < mw; bx++)
            P[(size_t)(by + 1) * (mw + 1) + bx + 1] = P[(size_t)by * (mw + 1) + bx + 1] +
                                                      P[(size_t)(by + 1) * (mw + 1) + bx] -
                                                      P[(size_t)by * (mw + 1) + bx] + (bad(bx, by) ? 1 : 0);
    auto badIn = [&](int x0, int y0, int x1, int y1) {  // inclusive block range
        return P[(size_t)(y1 + 1) * (mw + 1) + x1 + 1] - P[(size_t)y0 * (mw + 1) + x1 + 1] -
               P[(size_t)(y1 + 1) * (mw + 1) + x0] + P[(size_t)y0 * (mw + 1) + x0];
    };
    // A view whose top-left lies anywhere in block (bx0,by0) touches at most blocks
    // bx0..bx0+kx and by0..by0+ky. ok() is true when none of them is bad.
    const int kx = (B - 1 + w - 1) / B, ky = (B - 1 + h - 1) / B;
    const int nX = (W - w) / B + 1, nY = (H - h) / B + 1;
    std::vector<uint8_t> ok((size_t)nX * nY);
    for (int by = 0; by < nY; by++)
        for (int bx = 0; bx < nX; bx++)
            ok[(size_t)by * nX + bx] =
                badIn(bx, by, (std::min)(mw - 1, bx + kx), (std::min)(mh - 1, by + ky)) == 0;
    auto OK = [&](int bx, int by) { return ok[(size_t)by * nX + bx] != 0; };
    auto xHi = [&](int bx) { return (std::min)(bx * B + B - 1, W - w); };
    auto yHi = [&](int by) { return (std::min)(by * B + B - 1, H - h); };

    std::vector<uint8_t> rowHas(nY, 0);
    int top = -1, bottom = -1;
    for (int by = 0; by < nY; by++) {
        for (int bx = 0; bx < nX && !rowHas[by]; bx++) rowHas[by] = OK(bx, by);
        if (rowHas[by]) {
            if (top < 0) top = by;
            bottom = by;
        }
    }
    if (top < 0) {
        // Nothing avoids the margin completely (tiny image or odd shape): plan as if the
        // whole image were valid.
        PlanParams q = p;
        q.skipEmpty = false;
        Build(q);
        clean_ = false;
        return;
    }

    // Pass rows.
    struct Pass { int y, xa, xb; };
    std::vector<Pass> passes;
    const int yTop = top * B, yBot = yHi(bottom);
    const int span = yBot - yTop;
    int n = p.rows > 0 ? (std::min)(p.rows, 100000) : (int)std::ceil(span / (h * (1.0 - p.overlap)) - 1e-9) + 1;
    if (span <= 0) n = 1;
    for (int i = 0; i < n; i++) {
        int y = n == 1 ? yTop + span / 2 : (int)std::lround(yTop + (double)span * i / (n - 1));
        int by = y / B;
        if (!rowHas[by]) {  // concave outline: move to the nearest row that has a position
            int best = -1;
            for (int d = 1; d < nY && best < 0; d++) {
                if (by - d >= 0 && rowHas[by - d]) best = by - d;
                else if (by + d < nY && rowHas[by + d]) best = by + d;
            }
            by = best;
            y = (std::min)((std::max)(y, by * B), yHi(by));
        }
        // Longest run of usable positions in this row.
        int bestA = -1, bestLen = 0;
        for (int bx = 0; bx < nX;) {
            if (!OK(bx, by)) { bx++; continue; }
            int a = bx;
            while (bx < nX && OK(bx, by)) bx++;
            if (bx - a > bestLen) { bestLen = bx - a; bestA = a; }
        }
        Pass ps{y, bestA * B, xHi(bestA + bestLen - 1)};
        if (!passes.empty() && passes.back().y == ps.y) continue;
        passes.push_back(ps);
    }

    // Serpentine route with axis-aligned connectors that stay inside the usable area.
    // Prefix counts of unusable positions along each block column and block row.
    std::vector<int> colBad((size_t)nX * (nY + 1), 0), rowBad((size_t)nY * (nX + 1), 0);
    for (int by = 0; by < nY; by++)
        for (int bx = 0; bx < nX; bx++) {
            const int b = OK(bx, by) ? 0 : 1;
            colBad[(size_t)bx * (nY + 1) + by + 1] = colBad[(size_t)bx * (nY + 1) + by] + b;
            rowBad[(size_t)by * (nX + 1) + bx + 1] = rowBad[(size_t)by * (nX + 1) + bx] + b;
        }
    auto colClear = [&](int bx, int ya, int yb) {  // positions in blocks ya..yb (either order)
        if (ya > yb) std::swap(ya, yb);
        return colBad[(size_t)bx * (nY + 1) + yb + 1] == colBad[(size_t)bx * (nY + 1) + ya];
    };
    auto rowClear = [&](int by, int xa, int xb) {
        if (xa > xb) std::swap(xa, xb);
        return rowBad[(size_t)by * (nX + 1) + xb + 1] == rowBad[(size_t)by * (nX + 1) + xa];
    };
    bool leftToRight = true;
    for (size_t k = 0; k < passes.size(); k++) {
        const Pass& ps = passes[k];
        int xs = leftToRight ? ps.xa : ps.xb, xe = leftToRight ? ps.xb : ps.xa;
        if (k == 0) {
            pts_.push_back({xs, ps.y, false});
        } else {
            const Pass& pr = passes[k - 1];
            // Connector: go down at the end of the row as far as the usable area allows
            // (first, so the view never runs back along the row it just showed), then across
            // at that height to a column that is clear down to the next row, then down. The
            // deepest such stop wins. A stop at the old row's height means going across first.
            const int sy = ps.y >= pr.y ? 1 : -1;
            const int b0 = pr.y / B, b1 = ps.y / B;
            const int lo = ps.xa, hi = ps.xb;  // the next row's run: reached by going across
            auto connect = [&](int xEnd, int* yM, int* bestX) {
                const int cA = xEnd / B;
                for (int bm = b1;; bm -= sy) {
                    if (colClear(cA, b0, bm)) {
                        long long bestCost = -1;
                        for (int bx = lo / B; bx <= hi / B; bx++) {
                            if (!colClear(bx, bm, b1) || !rowClear(bm, cA, bx)) continue;
                            const int x = (std::min)((std::max)(xEnd, (std::max)(bx * B, lo)), (std::min)(xHi(bx), hi));
                            const long long cost = std::llabs((long long)x - xEnd) + std::llabs((long long)x - xs);
                            if (bestCost < 0 || cost < bestCost) { bestCost = cost; *bestX = x; }
                        }
                        if (bestCost >= 0) {
                            *yM = bm == b1 ? ps.y : bm == b0 ? pr.y : sy > 0 ? (std::min)(yHi(bm), ps.y) : bm * B;
                            return true;
                        }
                    }
                    if (bm == b0) return false;
                }
            };
            int xEnd = pts_.back().x, yM = pr.y, bestX = xEnd;
            bool found = connect(xEnd, &yM, &bestX);
            // Margin right below where the row ended: end the row early instead, at the
            // nearest column from which the view can go down at least one block.
            const size_t np = pts_.size();
            if (found && yM == pr.y && bestX != xEnd && b0 != b1 && np >= 2 && !pts_[np - 1].jump &&
                pts_[np - 2].y == pr.y) {
                const int xStart = pts_[np - 2].x, dir = xStart < xEnd ? -1 : 1;  // toward the row start
                for (int c = xEnd / B;; c += dir) {
                    const int x = (std::min)((std::max)(xEnd, c * B), xHi(c));
                    const int xc = dir < 0 ? (std::max)(x, xStart) : (std::min)(x, xStart);
                    int y2 = pr.y, x2 = xc;
                    if (colClear(c, b0, b0 + sy) && connect(xc, &y2, &x2) && y2 != pr.y) {
                        trimmed_ += std::abs(xEnd - xc);
                        if (xc >= pr.xa && xc <= pr.xb) (dir < 0 ? passes[k - 1].xb : passes[k - 1].xa) = xc;
                        if (xc == xStart) pts_.pop_back();
                        else pts_.back().x = xc;
                        xEnd = xc;
                        yM = y2;
                        bestX = x2;
                        break;
                    }
                    if (c == xStart / B) break;
                }
            }
            if (found) {
                turns_++;
                if (yM == pr.y && bestX != xEnd) sideways_++;
                if (yM != pr.y) pts_.push_back({xEnd, yM, false});
                if (bestX != xEnd) pts_.push_back({bestX, yM, false});
                if (ps.y != yM) pts_.push_back({bestX, ps.y, false});
                if (xs != bestX) pts_.push_back({xs, ps.y, false});
            } else {
                pts_.push_back({xs, ps.y, true});  // separate area: cut (crossfade) to it
            }
        }
        if (xe != xs) pts_.push_back({xe, ps.y, false});
        leftToRight = !leftToRight;
        passes_++;
    }
    // Coverage: usable blocks (inside a valid view position's footprint) seen by the passes
    // (as shortened by the route).
    {
        // Usable blocks: the union of every valid position's footprint, summed with a 2D
        // difference array (one pass over the positions instead of one per footprint block).
        std::vector<uint8_t> usable((size_t)mw * mh, 0), seen((size_t)mw * mh, 0);
        {
            std::vector<int> D((size_t)(mw + 1) * (mh + 1), 0);
            auto at = [&](int x, int y) -> int& { return D[(size_t)y * (mw + 1) + x]; };
            for (int by = 0; by < nY; by++)
                for (int bx = 0; bx < nX; bx++)
                    if (OK(bx, by)) {
                        const int x1 = (std::min)(mw - 1, bx + kx) + 1, y1 = (std::min)(mh - 1, by + ky) + 1;
                        at(bx, by)++;
                        at(x1, by)--;
                        at(bx, y1)--;
                        at(x1, y1)++;
                    }
            for (int y = 0; y < mh; y++)
                for (int x = 0; x < mw; x++) {
                    int v = at(x, y) + (x > 0 ? at(x - 1, y) : 0) + (y > 0 ? at(x, y - 1) : 0) -
                            (x > 0 && y > 0 ? at(x - 1, y - 1) : 0);
                    at(x, y) = v;  // now the prefix sum: footprints covering block (x, y)
                    usable[(size_t)y * mw + x] = v > 0;
                }
        }
        for (auto& ps : passes)
            for (int yy = ps.y / B; yy <= (std::min)(mh - 1, (ps.y + h - 1) / B); yy++)
                for (int xx = ps.xa / B; xx <= (std::min)(mw - 1, (ps.xb + w - 1) / B); xx++)
                    seen[(size_t)yy * mw + xx] = 1;
        size_t u = 0, s = 0;
        for (size_t i = 0; i < usable.size(); i++) {
            u += usable[i];
            s += usable[i] & seen[i];
        }
        coverage_ = u ? (double)s / u : 1.0;
    }
    for (const auto& ps : passes) rows_.push_back({ps.y, ps.xa, ps.xb});

    cum_.resize(pts_.size());
    cum_[0] = 0;
    for (size_t i = 1; i < pts_.size(); i++)
        cum_[i] = cum_[i - 1] +
                  (pts_[i].jump ? 0 : std::abs(pts_[i].x - pts_[i - 1].x) + std::abs(pts_[i].y - pts_[i - 1].y));
}

size_t PanPath::Segment(double s) const {
    // Index i with cum_[i] <= s < cum_[i+1]; at a jump (equal cums) the later point wins.
    if (cum_.size() < 2) return 0;
    auto it = std::upper_bound(cum_.begin(), cum_.end(), s);
    size_t i = (it == cum_.begin()) ? 0 : (size_t)(it - cum_.begin()) - 1;
    return (std::min)(i, cum_.size() - 2);
}

void PanPath::AtPixel(double s, int* x, int* y) const {
    if (pts_.empty()) { *x = *y = 0; return; }
    if (cum_.size() < 2 || s <= 0) {
        if (cum_.size() >= 2 && s <= 0) {
            size_t i = Segment(0);
            *x = pts_[i].x;
            *y = pts_[i].y;
            return;
        }
        *x = pts_[0].x;
        *y = pts_[0].y;
        return;
    }
    if (s >= Length()) {
        *x = pts_.back().x;
        *y = pts_.back().y;
        return;
    }
    size_t i = Segment(s);
    const Waypoint &a = pts_[i], &b = pts_[i + 1];
    int t = (int)std::floor(s - cum_[i] + 1e-9);
    if (b.jump) t = 0;
    *x = a.x + (b.x > a.x ? t : (b.x < a.x ? -t : 0));
    *y = a.y + (b.y > a.y ? t : (b.y < a.y ? -t : 0));
}

bool PanPath::CrossesJump(double s0, double s1) const {
    for (size_t i = 1; i < pts_.size(); i++)
        if (pts_[i].jump && cum_[i] > s0 && cum_[i] <= s1) return true;
    return false;
}

void PanPath::Point(size_t i, int* x, int* y, bool* jump, double* dist) const {
    if (i >= pts_.size()) i = pts_.empty() ? 0 : pts_.size() - 1;
    if (pts_.empty()) { *x = *y = 0; *jump = false; *dist = 0; return; }
    *x = pts_[i].x;
    *y = pts_[i].y;
    *jump = pts_[i].jump;
    *dist = i < cum_.size() ? cum_[i] : 0;
}
