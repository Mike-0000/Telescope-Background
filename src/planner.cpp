#include "planner.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

void PanPath::Build(const PlanParams& p) {
    pts_.clear();
    cum_.clear();
    passes_ = 0;
    coverage_ = 0;
    clean_ = true;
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

    // Coverage: usable blocks (inside a valid view position's footprint) seen by the passes.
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

    // Serpentine route with axis-aligned connectors that stay inside the usable area.
    bool leftToRight = true;
    for (size_t k = 0; k < passes.size(); k++) {
        const Pass& ps = passes[k];
        int xs = leftToRight ? ps.xa : ps.xb, xe = leftToRight ? ps.xb : ps.xa;
        if (k == 0) {
            pts_.push_back({xs, ps.y, false});
        } else {
            const Pass& pr = passes[k - 1];
            int xPrevEnd = pts_.back().x;
            // Column for the vertical move: inside both rows' runs, valid all the way.
            int lo = (std::max)(pr.xa, ps.xa), hi = (std::min)(pr.xb, ps.xb);
            int bestX = INT32_MIN;
            long long bestCost = -1;
            int by0 = (std::min)(pr.y, ps.y) / B, by1 = (std::max)(pr.y, ps.y) / B;
            for (int bx = lo / B; lo <= hi && bx <= hi / B; bx++) {
                bool clear = true;
                for (int by = by0; by <= by1 && clear; by++) clear = OK(bx, by);
                if (!clear) continue;
                int x = (std::min)((std::max)(xPrevEnd, (std::max)(bx * B, lo)), (std::min)(xHi(bx), hi));
                long long cost = std::llabs((long long)x - xPrevEnd) + std::llabs((long long)x - xs);
                if (bestCost < 0 || cost < bestCost) { bestCost = cost; bestX = x; }
            }
            if (bestCost >= 0) {
                if (bestX != xPrevEnd) pts_.push_back({bestX, pr.y, false});
                pts_.push_back({bestX, ps.y, false});
                if (xs != bestX) pts_.push_back({xs, ps.y, false});
            } else {
                pts_.push_back({xs, ps.y, true});  // separate area: cut (crossfade) to it
            }
        }
        if (xe != xs) pts_.push_back({xe, ps.y, false});
        leftToRight = !leftToRight;
        passes_++;
    }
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
    const Point &a = pts_[i], &b = pts_[i + 1];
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
