// overview_test: unit tests for the overview plan and pixel math (src/overview_plan.cpp), with
// OvPath checked against PanPath (src/planner.cpp) on real built paths. No framework: failures
// are printed, the exit code is nonzero if any check failed.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../src/overview_plan.h"
#include "../src/planner.h"

namespace {

int g_fail = 0;

#define CHECK(cond, ...)                                     \
    do {                                                     \
        if (!(cond)) {                                       \
            if (g_fail < 40) {                               \
                printf("FAIL line %d: ", __LINE__);          \
                printf(__VA_ARGS__);                         \
                printf("\n");                                \
            }                                                \
            g_fail++;                                        \
        }                                                    \
    } while (0)

// Deterministic generator (xorshift64*).
struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed * 2654435761u + 0x9E3779B97F4A7C15ull) {}
    uint32_t Next() {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        return (uint32_t)((s * 0x2545F4914F6CDD1Dull) >> 32);
    }
    int Int(int lo, int hi) { return lo + (int)(Next() % (uint32_t)(hi - lo + 1)); }  // inclusive
    double Real() { return Next() / 4294967296.0; }
};

double Ms(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

// ---------------------------------------------------------------------------------------
// Synthetic images: a validity map of B-pixel blocks.

struct Synth {
    int W = 0, H = 0, B = 32, mw = 0, mh = 0;
    std::vector<uint8_t> map;
    void Init(int w, int h, int b, uint8_t fill) {
        W = w;
        H = h;
        B = b;
        mw = (W + B - 1) / B;
        mh = (H + B - 1) / B;
        map.assign((size_t)mw * mh, fill);
    }
    uint8_t& At(int bx, int by) { return map[(size_t)by * mw + bx]; }
    OvMap Ov(bool skipEmpty = true) const {
        OvMap m;
        m.map = map.data();
        m.mapW = mw;
        m.mapH = mh;
        m.block = B;
        m.imageW = W;
        m.imageH = H;
        m.skipEmpty = skipEmpty;
        return m;
    }
    PlanParams Plan(int viewW, int viewH, bool skipEmpty = true) const {
        PlanParams p;
        p.imageW = W;
        p.imageH = H;
        p.viewW = viewW;
        p.viewH = viewH;
        p.map = map.data();
        p.mapW = mw;
        p.mapH = mh;
        p.mapBlock = B;
        p.skipEmpty = skipEmpty;
        return p;
    }
    // Blocks whose four corners lie inside the convex polygon (so the whole block does) = 255.
    void FillPolygon(const double* px, const double* py, int n) {
        for (int by = 0; by < mh; by++)
            for (int bx = 0; bx < mw; bx++) {
                bool in = true;
                for (int c = 0; c < 4 && in; c++) {
                    const double x = (bx + (c & 1)) * (double)B, y = (by + (c >> 1)) * (double)B;
                    for (int i = 0; i < n && in; i++) {
                        const int j = (i + 1) % n;
                        const double cr = (px[j] - px[i]) * (y - py[i]) - (py[j] - py[i]) * (x - px[i]);
                        if (cr < 0) in = false;
                    }
                }
                if (in) At(bx, by) = 255;
            }
    }
    // A rectangle rotated by `deg` about its centre (cx, cy), filled valid.
    void FillRotRect(double cx, double cy, double hw, double hh, double deg) {
        const double a = deg * 3.14159265358979 / 180, c = std::cos(a), s = std::sin(a);
        const double ux[4] = {-hw, hw, hw, -hw}, uy[4] = {-hh, -hh, hh, hh};
        double px[4], py[4];
        for (int i = 0; i < 4; i++) {
            px[i] = cx + ux[i] * c - uy[i] * s;
            py[i] = cy + ux[i] * s + uy[i] * c;
        }
        FillPolygon(px, py, 4);
    }
    void FillEllipse(double cx, double cy, double rx, double ry, uint8_t v) {
        for (int by = 0; by < mh; by++)
            for (int bx = 0; bx < mw; bx++) {
                const double x = (bx + 0.5) * B - cx, y = (by + 0.5) * B - cy;
                if ((x * x) / (rx * rx) + (y * y) / (ry * ry) <= 1) At(bx, by) = v;
            }
    }
};

// Independent rectangle check, block by block.
bool NaiveValid(const Synth& s, bool skipEmpty, int x, int y, int w, int h) {
    if (w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > s.W || y + h > s.H) return false;
    if (!skipEmpty) return true;
    for (int by = y / s.B; by <= (y + h - 1) / s.B; by++)
        for (int bx = x / s.B; bx <= (x + w - 1) / s.B; bx++)
            if (s.map[(size_t)(by < s.mh ? by : s.mh - 1) * s.mw + (bx < s.mw ? bx : s.mw - 1)] < 128) return false;
    return true;
}

OvPath FromPan(const PanPath& p) {
    OvPath o;
    for (size_t i = 0; i < p.Points(); i++) {
        OvPoint q;
        p.Point(i, &q.x, &q.y, &q.jump, &q.dist);
        o.points.push_back(q);
    }
    for (const auto& r : p.Rows()) o.rows.push_back({r.y, r.xa, r.xb});
    return o;
}

// ---------------------------------------------------------------------------------------
// sRGB and the cascade.

void TestSrgb() {
    const uint16_t* dec = OvSrgbToLinear();
    const uint8_t* enc = OvLinearToSrgb();
    CHECK(dec[0] == 0 && dec[255] == 65535, "decode endpoints %d %d", dec[0], dec[255]);
    for (int c = 0; c < 256; c++) {
        const double x = c / 255.0;
        const double l = x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4);
        CHECK(dec[c] == (uint16_t)std::floor(65535 * l + 0.5), "decode[%d] = %d", c, dec[c]);
        if (c > 0) CHECK(dec[c] > dec[c - 1], "decode not increasing at %d", c);
        CHECK(enc[dec[c]] == c, "round trip %d -> %d -> %d", c, dec[c], enc[dec[c]]);
    }
    for (int v = 0; v < 65536; v++) {
        if (v > 0) CHECK(enc[v] >= enc[v - 1], "encode not monotonic at %d", v);
        const int c = enc[v], e = std::abs((int)dec[c] - v);
        if (c > 0) CHECK(std::abs((int)dec[c - 1] - v) >= e, "encode %d -> %d not nearest (below)", v, c);
        if (c < 255) CHECK(std::abs((int)dec[c + 1] - v) >= e, "encode %d -> %d not nearest (above)", v, c);
    }
    CHECK(OvSrgbToLinear() == dec && OvLinearToSrgb() == enc, "tables not stable");
}

void TestCascade() {
    const uint16_t* dec = OvSrgbToLinear();
    // Channel order and encoding.
    {
        const uint8_t rgb[6] = {10, 20, 30, 200, 100, 0};
        uint16_t lin[8];
        uint32_t out[2];
        OvDecodeRgbRow(rgb, lin, 2);
        CHECK(lin[0] == dec[30] && lin[1] == dec[20] && lin[2] == dec[10] && lin[3] == 0, "decode order");
        CHECK(lin[4] == dec[0] && lin[5] == dec[100] && lin[6] == dec[200] && lin[7] == 0, "decode order 2");
        OvEncodeRow(lin, out, 2);
        CHECK(out[0] == 0xFF0A141Eu && out[1] == 0xFFC86400u, "encode %08X %08X", out[0], out[1]);
    }
    // Reduce formula on random data.
    {
        Rng rng(7);
        const int n = 37;
        std::vector<uint16_t> a(8 * n), b(8 * n), o(4 * n);
        for (auto& v : a) v = (uint16_t)rng.Int(0, 65535);
        for (auto& v : b) v = (uint16_t)rng.Int(0, 65535);
        OvReduceRow(a.data(), b.data(), o.data(), n);
        bool ok = true;
        for (int i = 0; i < n; i++)
            for (int c = 0; c < 4; c++) {
                const uint32_t e = ((uint32_t)a[8 * i + c] + a[8 * i + 4 + c] + b[8 * i + c] + b[8 * i + 4 + c] + 2) / 4;
                ok = ok && o[4 * i + c] == e;
            }
        CHECK(ok, "reduce formula");
    }
    // Uniform colour survives a 3-step cascade: every grey, plus random colours.
    Rng rng(11);
    for (int t = 0; t < 256 + 300; t++) {
        uint8_t r, g, b;
        if (t < 256) r = g = b = (uint8_t)t;
        else {
            r = (uint8_t)rng.Int(0, 255);
            g = (uint8_t)rng.Int(0, 255);
            b = (uint8_t)rng.Int(0, 255);
        }
        const int n = 8 * 5;
        std::vector<uint8_t> rgb(3 * n);
        for (int i = 0; i < n; i++) {
            rgb[3 * i] = r;
            rgb[3 * i + 1] = g;
            rgb[3 * i + 2] = b;
        }
        std::vector<uint16_t> lin(4 * n), half(4 * n);
        OvDecodeRgbRow(rgb.data(), lin.data(), n);
        int w = n;
        for (int k = 0; k < 3; k++) {
            OvReduceRow(lin.data(), lin.data(), half.data(), w / 2);
            w /= 2;
            lin.swap(half);
        }
        std::vector<uint32_t> out((size_t)w);
        OvEncodeRow(lin.data(), out.data(), w);
        const uint32_t want = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
        bool ok = true;
        for (int i = 0; i < w; i++) ok = ok && out[(size_t)i] == want;
        CHECK(ok, "uniform colour %02X%02X%02X not preserved (%08X)", r, g, b, out[0]);
    }
}

// ---------------------------------------------------------------------------------------
// Motion.

void TestMotion() {
    CHECK(Smootherstep(0) == 0 && Smootherstep(1) == 1 && Smootherstep(-1) == 0 && Smootherstep(2) == 1, "smootherstep ends");
    CHECK(std::fabs(Smootherstep(0.5) - 0.5) < 1e-15, "smootherstep mid");
    for (int z = 2; z <= 8; z *= 2) {
        CHECK(OvZoomScale(z, 0) == 1 && OvZoomScale(z, 1) == z, "zoom scale ends %d", z);
        double prev = 1;
        for (int i = 1; i <= 1000; i++) {
            const double s = OvZoomScale(z, i / 1000.0);
            CHECK(s >= prev, "zoom scale not monotonic");
            prev = s;
        }
    }
    for (int g = 0; g < 1000; g++) {
        const double phi = OvStopFraction(g);
        CHECK(phi >= kOvPhiBase - 1e-12 && phi <= kOvPhiBase + kOvPhiRange + 1e-12, "phi %d = %f", g, phi);
    }
    CHECK(std::fabs(OvStopFraction(0) - 0.5) < 1e-12, "phi(0)");
    CHECK(OvBrakeDistance(0.5, 248) == 62 && OvBrakeDistance(0, 100) == 0 && OvBrakeDistance(2, 0) == 0, "brake distance");

    // Advances sum exactly to r and are never negative. Exact monotonicity is impossible below
    // 1 px per refresh (whole pixels come every few refreshes), so check the strongest property
    // the floors allow: no later brake advance exceeds an earlier one by more than 1 (launch:
    // no later one is smaller by more than 1), and the advances are monotone when the speed
    // stays above 1 px per refresh.
    const int rs[] = {0, 1, 2, 3, 7, 61, 62, 100, 375, 1000, 4096, 123457, 2000000000};
    const int ns[] = {1, 2, 3, 5, 60, 99, 144, 248, 360, 1000};
    const int cads[][2] = {{0, 0}, {1, 1}, {1, 2}, {1, 7}, {3, 1}, {2, 5}, {40, 1}};  // {step, frameN}; {0,0} = no bias
    for (const auto& cad : cads)
        for (int r : rs)
            for (int n : ns) {
                const int st = cad[0], fn = cad[1];
                long long sb = 0, sl = 0;
                long long minB = 1ll << 40, maxL = -1, prevB = 1ll << 40, prevL = -1;
                bool okB = true, okL = true, monoB = true, monoL = true;
                for (int i = 1; i <= n; i++) {
                    const int b = OvBrakeAdvance(r, i, n, st, fn), l = OvLaunchAdvance(r, i, n, st, fn);
                    okB = okB && b >= 0 && b <= minB + 1;
                    okL = okL && l >= 0 && l >= maxL - 1;
                    if (b > prevB) monoB = false;
                    if (l < prevL) monoL = false;
                    prevB = b;
                    prevL = l;
                    if (b < minB) minB = b;
                    if (l > maxL) maxL = l;
                    sb += b;
                    sl += l;
                }
                CHECK(sb == r && sl == r, "advance sums r=%d n=%d cad %d/%d: %lld %lld", r, n, st, fn, sb, sl);
                CHECK(okB && okL, "advances out of shape r=%d n=%d cad %d/%d", r, n, st, fn);
                // Slowest brake speed (last refresh) r/n^2 ... above 1 px/refresh: exactly monotone.
                if ((double)r / ((double)n * n) >= 1.0)
                    CHECK(monoB && monoL, "advances not monotone r=%d n=%d cad %d/%d", r, n, st, fn);
                CHECK(OvBrakeAdvance(r, 0, n, st, fn) == 0 && OvBrakeAdvance(r, n + 1, n, st, fn) == 0,
                      "brake outside range");
                CHECK(OvLaunchAdvance(r, 0, n, st, fn) == 0 && OvLaunchAdvance(r, n + 1, n, st, fn) == 0,
                      "launch outside range");
            }
    // Shape: half way through, the brake has covered min(r, floor(3r/4 + bias)) and the launch
    // (its mirror) r minus the brake's target at n - n/2. Bias = min(step, frameN) / (2 frameN).
    for (const auto& cad : cads)
        for (int r : {61, 375, 1000, 4097})
            for (int n : {100, 248, 360}) {
                const int st = cad[0], fn = cad[1];
                long long b = 0, l = 0;
                for (int i = 1; i <= n / 2; i++) {
                    b += OvBrakeAdvance(r, i, n, st, fn);
                    l += OvLaunchAdvance(r, i, n, st, fn);
                }
                const long long N = n, F = fn > 0 ? fn : 1, bn = st > 0 && fn > 0 ? (std::min)(st, fn) : 0;
                auto target = [&](long long I) {  // independent: one exact integer division
                    return (std::min)((long long)r, ((long long)r * (2 * I * N - I * I) * 2 * F + bn * N * N) /
                                                        (2 * F * N * N));
                };
                CHECK(b == target(n / 2) && l == r - target(n - n / 2), "half-way brake %lld launch %lld (r=%d n=%d)",
                      b, l, r, n);
            }

    // Phase with the cruise (step px every frameN refreshes, v = step / frameN): the brake that
    // takes over right after a cruise step must keep moving on the cruise refreshes, i.e. its
    // target at refresh k * frameN is k * step, for as long as the deceleration (plus the
    // rounding of r) stays below the bias; with step 1 there must be no move in between. The
    // launch, its mirror, must end the same way: r - k * step at refresh n - k * frameN.
    const int phase[][2] = {{1, 1}, {1, 2}, {1, 3}, {1, 5}, {2, 1}, {3, 1}, {2, 2}, {3, 2}};
    for (const auto& cad : phase)
        for (double hz : {60.0, 144.0, 165.0, 240.0}) {
            const int st = cad[0], fn = cad[1];
            const int n = (int)std::lround(1.5 * hz);
            const double v = (double)st / fn, bias = (std::min)(0.5, v / 2);
            const int r = OvBrakeDistance(v, n);
            std::vector<long long> B((size_t)n + 1, 0), L((size_t)n + 1, 0);
            for (int i = 1; i <= n; i++) {
                B[(size_t)i] = B[(size_t)i - 1] + OvBrakeAdvance(r, i, n, st, fn);
                L[(size_t)i] = L[(size_t)i - 1] + OvLaunchAdvance(r, i, n, st, fn);
            }
            // Cruise steps covered: deceleration v (kF)^2 / 2n plus the rounding of r (<= 1/2,
            // weighted by 2kF/n) must not exceed the bias.
            int K = 0;
            while (K < 8 && v * std::pow((K + 1.0) * fn, 2) / (2.0 * n) + (K + 1.0) * fn / n <= bias) K++;
            CHECK(K >= 1, "no cruise step in phase: step %d frameN %d at %.0f Hz", st, fn, hz);
            for (int k = 1; k <= K; k++) {
                CHECK(B[(size_t)k * fn] == (long long)k * st, "brake out of phase: step %d frameN %d %.0f Hz k %d: %lld",
                      st, fn, hz, k, B[(size_t)k * fn]);
                CHECK(L[(size_t)(n - k * fn)] == r - (long long)k * st,
                      "launch out of phase: step %d frameN %d %.0f Hz k %d: %lld of %d", st, fn, hz, k,
                      L[(size_t)(n - k * fn)], r);
            }
            if (st == 1)  // no move off the cruise refreshes in that stretch
                for (int i = 0; i <= K * fn; i++) {
                    CHECK(B[(size_t)i] == i / fn, "brake moves off phase: frameN %d %.0f Hz refresh %d", fn, hz, i);
                    CHECK(L[(size_t)(n - i)] == r - i / fn, "launch moves off phase: frameN %d %.0f Hz refresh %d", fn,
                          hz, n - i);
                }
        }
}

// ---------------------------------------------------------------------------------------
// Validity and the fit.

struct FitBest {
    bool ok = false;
    int x = 0, y = 0;
};

FitBest BruteFit(const OvValidity& v, int x0, int y0, int w, int h, int Z, int px, int py) {
    FitBest b;
    long long bd = -1;
    for (int y1 = y0 + h - Z * h; y1 <= y0; y1++)
        for (int x1 = x0 + w - Z * w; x1 <= x0; x1++) {
            if (!v.RectValid(x1, y1, Z * w, Z * h)) continue;
            const long long d = (long long)(x1 - px) * (x1 - px) + (long long)(y1 - py) * (y1 - py);
            if (bd < 0 || d < bd || (d == bd && (y1 < b.y || (y1 == b.y && x1 < b.x)))) {
                bd = d;
                b.ok = true;
                b.x = x1;
                b.y = y1;
            }
        }
    return b;
}

void TestValidityAndFit() {
    Rng rng(3);
    int fits = 0, misses = 0;
    for (int img = 0; img < 24; img++) {
        Synth s;
        const int B = img % 3 == 0 ? 8 : img % 3 == 1 ? 7 : 16;
        s.Init(rng.Int(300, 460), rng.Int(220, 330), B, 0);
        for (int e = 0; e < 4; e++)
            s.FillEllipse(rng.Int(0, s.W), rng.Int(0, s.H), rng.Int(60, 260), rng.Int(50, 200), 255);
        for (int e = 0; e < 3; e++) s.FillEllipse(rng.Int(0, s.W), rng.Int(0, s.H), rng.Int(5, 40), rng.Int(5, 40), 0);
        for (int e = 0; e < 20; e++) s.At(rng.Int(0, s.mw - 1), rng.Int(0, s.mh - 1)) = (uint8_t)rng.Int(110, 150);
        for (int pass = 0; pass < 2; pass++) {
            const bool skip = pass == 0;
            OvValidity v;
            v.Build(s.Ov(skip));
            CHECK(v.ImageW() == s.W && v.ImageH() == s.H, "validity size");
            for (int t = 0; t < 3000; t++) {
                const int x = rng.Int(-20, s.W), y = rng.Int(-20, s.H), w = rng.Int(1, 200), h = rng.Int(1, 150);
                CHECK(v.RectValid(x, y, w, h) == NaiveValid(s, skip, x, y, w, h), "RectValid(%d,%d,%d,%d) skip=%d", x,
                      y, w, h, (int)skip);
            }
            for (int t = 0; t < 70; t++) {
                const int Z = t % 3 == 0 ? 4 : t % 3 == 1 ? 2 : 8;
                const int w = Z == 8 ? rng.Int(9, 17) : rng.Int(20, 41), h = Z == 8 ? rng.Int(7, 13) : rng.Int(14, 27);
                int x0 = 0, y0 = 0;
                for (int k = 0; k < 200; k++) {  // mostly valid R0, sometimes not
                    x0 = rng.Int(0, s.W - w);
                    y0 = rng.Int(0, s.H - h);
                    if (v.RectValid(x0, y0, w, h) || k > 150) break;
                }
                const int px = rng.Int(0, 3) == 0 ? rng.Int(-300, s.W + 100) : x0 - (Z - 1) * w / 2;
                const int py = rng.Int(0, 3) == 0 ? rng.Int(-300, s.H + 100) : y0 - (Z - 1) * h / 2 + rng.Int(-40, 40);
                int x1 = -1, y1 = -1;
                const bool ok = OvFitR1(v, x0, y0, w, h, Z, px, py, &x1, &y1);
                const FitBest b = BruteFit(v, x0, y0, w, h, Z, px, py);
                CHECK(ok == b.ok && (!ok || (x1 == b.x && y1 == b.y)), "fit (%d,%d %dx%d Z%d pref %d,%d): got %d %d,%d want %d %d,%d",
                      x0, y0, w, h, Z, px, py, (int)ok, x1, y1, (int)b.ok, b.x, b.y);
                if (ok) {
                    fits++;
                    CHECK(x1 <= x0 && y1 <= y0 && x1 + Z * w >= x0 + w && y1 + Z * h >= y0 + h, "fit does not contain R0");
                    CHECK(NaiveValid(s, skip, x1, y1, Z * w, Z * h), "fit not valid");
                } else {
                    misses++;
                }
            }
        }
    }
    CHECK(fits > 100 && misses > 10, "fit test coverage: %d fits, %d misses", fits, misses);

    // Tie on distance: the smaller y1 wins. Block 1 (every pixel a block). R0 = [20,24)^2, zoom 4
    // (R1 16x16); valid = [8,24)x[20,36) u [20,36)x[8,24), so only (8,20) and (20,8) fit, both at
    // distance^2 72 from (14,14).
    {
        Synth s;
        s.Init(60, 60, 1, 0);
        for (int y = 20; y < 36; y++)
            for (int x = 8; x < 24; x++) s.At(x, y) = 255;
        for (int y = 8; y < 24; y++)
            for (int x = 20; x < 36; x++) s.At(x, y) = 255;
        OvValidity v;
        v.Build(s.Ov());
        int x1 = 0, y1 = 0;
        CHECK(OvFitR1(v, 20, 20, 4, 4, 4, 14, 14, &x1, &y1) && x1 == 20 && y1 == 8, "y tie: got %d,%d", x1, y1);
        CHECK(OvFitR1(v, 20, 20, 4, 4, 4, 14, 13, &x1, &y1) && x1 == 20 && y1 == 8, "near tie: got %d,%d", x1, y1);
        CHECK(OvFitR1(v, 20, 20, 4, 4, 4, 13, 14, &x1, &y1) && x1 == 8 && y1 == 20, "near tie 2: got %d,%d", x1, y1);
        CHECK(!OvFitR1(v, 20, 20, 4, 4, 8, 14, 14, &x1, &y1), "zoom 8 should not fit");
    }
    // Null map / skipEmpty off: bounds only.
    {
        OvMap m;
        m.imageW = 1000;
        m.imageH = 800;
        OvValidity v;
        v.Build(m);
        int x1 = 0, y1 = 0;
        CHECK(OvFitR1(v, 10, 700, 100, 50, 4, -500, 9999, &x1, &y1) && x1 == 0 && y1 == 600, "null map fit %d,%d", x1, y1);
        CHECK(!OvFitR1(v, 10, 700, 300, 250, 4, 0, 0, &x1, &y1), "too big for image");
    }
}

// ---------------------------------------------------------------------------------------
// Layout and frames.

// Checks every texel the shader fetches for frames of `stop` against the stored levels.
void CheckLayout(const OvStop& st, int w, int h, const char* what) {
    const OvLayout L = LayoutFor(st, w, h);
    int K = 0;
    while ((1 << K) < st.zoom) K++;
    const int Z = 1 << K;
    CHECK(L.K == K, "%s: K %d", what, L.K);
    CHECK(L.level[K].a == 0 && L.level[K].b == 0 && L.level[K].w == w && L.level[K].h == h, "%s: level K", what);
    for (int k = 0; k < K; k++) {
        CHECK(L.level[k].w <= 2 * w + 2 * kOvLevelPad && L.level[k].h <= 2 * h + 2 * kOvLevelPad, "%s: level %d too big", what, k);
        CHECK(L.level[k].a >= 0 && L.level[k].a + L.level[k].w <= (Z >> k) * w, "%s: level %d outside R1 x", what, k);
        CHECK(L.level[k].b >= 0 && L.level[k].b + L.level[k].h <= (Z >> k) * h, "%s: level %d outside R1 y", what, k);
    }
    for (int k = K + 1; k < kOvMaxLevels; k++) CHECK(L.level[k].w == 0 && L.level[k].h == 0, "%s: unused level", what);
    size_t bytes = 0;
    for (int k = 0; k <= K; k++) bytes += (size_t)L.level[k].w * L.level[k].h * 4;
    CHECK(OvLayoutBytes(L) == bytes, "%s: bytes", what);

    // One axis: fetched indices for screen coordinate c on level i, stored [a, a + n) of extent E.
    auto axisOk = [&](double u, int a, int n, int E, int lo, int hi) {
        // Texel indices lo..hi relative to the stored start; below 0 / at or past n allowed only
        // where the stored part reaches R1's edge (the clamp sampler repeats R1's edge pixel).
        if (lo < 0 && a != 0) return false;
        if (hi >= n && a + n != E) return false;
        return u + a >= 0 && u + a <= E;  // the sample point itself lies inside R1
    };
    const int nS = 400;
    for (int t = 0; t <= nS + 2 * (K + 1); t++) {
        double s;
        if (t <= nS) s = std::pow((double)Z, t / (double)nS);
        else {
            const int j = (t - nS - 1) / 2;
            s = std::ldexp(1.0, j) * ((t - nS - 1) % 2 ? 1 - 1e-12 : 1 + 1e-12);
        }
        const OvFrame f = FrameAt(st, L, w, h, s);
        CHECK(f.k >= 0 && f.k < K && f.f >= 0 && f.f <= 1 && f.m >= 1 - 1e-9 && f.m <= 2 + 1e-9, "%s: octave", what);
        // Nesting: R0 inside the view inside R1.
        const double eps = 1e-7;
        CHECK(f.ox >= st.x1 - eps && f.oy >= st.y1 - eps && f.ox + f.s * w <= st.x1 + (double)Z * w + eps &&
                  f.oy + f.s * h <= st.y1 + (double)Z * h + eps,
              "%s: view outside R1 at s=%f", what, f.s);
        CHECK(f.ox <= st.x0 + eps && f.oy <= st.y0 + eps && f.ox + f.s * w >= st.x0 + w - eps && f.oy + f.s * h >= st.y0 + h - eps,
              "%s: view does not contain R0 at s=%f", what, f.s);
        for (int lev = f.k; lev <= f.k + 1; lev++) {
            const OvLevel& lv = L.level[lev];
            const int Ex = (Z >> lev) * w, Ey = (Z >> lev) * h;
            for (int corner = 0; corner < 4; corner++) {
                const double cx = (corner & 1 ? w - 1 : 0) + 0.5, cy = (corner & 2 ? h - 1 : 0) + 0.5;
                const double u = cx * f.scale[lev] + f.offX[lev], v = cy * f.scale[lev] + f.offY[lev];
                bool ok;
                if (lev == f.k && lev == 0) {  // Catmull-Rom 4x4 (texels floor(u-0.5)-1 .. +2)
                    const int ux = (int)std::floor(u - 0.5), vy = (int)std::floor(v - 0.5);
                    ok = axisOk(u, lv.a, lv.w, Ex, ux - 1, ux + 2) && axisOk(v, lv.b, lv.h, Ey, vy - 1, vy + 2);
                } else if (lev == f.k) {  // 4 bilinear taps at +-0.5 (m - 1)
                    const double d = 0.5 * (f.m - 1);
                    ok = axisOk(u, lv.a, lv.w, Ex, (int)std::floor(u - d - 0.5), (int)std::floor(u + d - 0.5) + 1) &&
                         axisOk(v, lv.b, lv.h, Ey, (int)std::floor(v - d - 0.5), (int)std::floor(v + d - 0.5) + 1);
                } else {  // bilinear
                    ok = axisOk(u, lv.a, lv.w, Ex, (int)std::floor(u - 0.5), (int)std::floor(u - 0.5) + 1) &&
                         axisOk(v, lv.b, lv.h, Ey, (int)std::floor(v - 0.5), (int)std::floor(v - 0.5) + 1);
                }
                CHECK(ok, "%s: level %d footprint outside stored texels at s=%.9f corner %d (u %.3f v %.3f, a %d w %d b %d h %d)",
                      what, lev, f.s, corner, u, v, lv.a, lv.w, lv.b, lv.h);
            }
        }
    }
    // Exact ends.
    const OvFrame f1 = FrameAt(st, L, w, h, 1);
    CHECK(f1.atRest && !f1.hold && f1.s == 1 && f1.k == 0 && f1.f == 0 && f1.ox == st.x0 && f1.oy == st.y0, "%s: s=1 flags", what);
    const OvFrame fz = FrameAt(st, L, w, h, Z);
    CHECK(fz.hold && !fz.atRest && fz.s == Z && fz.k == K - 1 && fz.f == 1 && fz.ox == st.x1 && fz.oy == st.y1, "%s: s=Z flags", what);
    CHECK(FrameAt(st, L, w, h, 0.5).atRest && FrameAt(st, L, w, h, 99).hold, "%s: clamping", what);
    bool exact1 = true, exactZ = true;
    for (int p = 0; p < w; p += (w > 64 ? 7 : 1)) {
        const double c = p + 0.5;
        exact1 = exact1 && c * f1.scale[0] + f1.offX[0] == (double)(st.x0 - st.x1 - L.level[0].a + p) + 0.5;
        exactZ = exactZ && c * fz.scale[K] + fz.offX[K] == c;
    }
    for (int p = 0; p < h; p += (h > 64 ? 7 : 1)) {
        const double c = p + 0.5;
        exact1 = exact1 && c * f1.scale[0] + f1.offY[0] == (double)(st.y0 - st.y1 - L.level[0].b + p) + 0.5;
        exactZ = exactZ && c * fz.scale[K] + fz.offY[K] == c;
    }
    CHECK(exact1, "%s: s=1 not on level-0 texel centres", what);
    CHECK(exactZ, "%s: s=Z not on level-K texel centres", what);
}

void TestLayout() {
    Rng rng(5);
    for (int t = 0; t < 300; t++) {
        OvStop st;
        st.zoom = 2 << (t % 3);
        const int w = rng.Int(5, 60), h = rng.Int(4, 40), Z = st.zoom;
        st.x1 = rng.Int(0, 5000);
        st.y1 = rng.Int(0, 5000);
        const int dx = t % 7 == 0 ? 0 : t % 7 == 1 ? (Z - 1) * w : rng.Int(0, (Z - 1) * w);
        const int dy = t % 5 == 0 ? (Z - 1) * h : t % 5 == 1 ? 0 : rng.Int(0, (Z - 1) * h);
        st.x0 = st.x1 + dx;
        st.y0 = st.y1 + dy;
        char what[64];
        snprintf(what, sizeof what, "layout#%d", t);
        CheckLayout(st, w, h, what);
    }
    // Real screen: sizes and bytes.
    OvStop st;
    st.zoom = 4;
    st.x1 = 1000;
    st.y1 = 1000;
    st.x0 = st.x1 + 3 * 2560 / 2;
    st.y0 = st.y1 + 3 * 1440 / 2;
    const OvLayout L4 = LayoutFor(st, 2560, 1440);
    CHECK(OvLayoutMaxDim(L4) == 5124, "4x max dim %d", OvLayoutMaxDim(L4));
    // Level 0: 5124 x 2884; level 1: all of R1 at 1/2 (5120 x 2880); level 2: 2560 x 1440.
    CHECK(OvLayoutBytes(L4) == (size_t)4 * (5124 * 2884 + 5120 * 2880 + 2560 * 1440), "4x bytes %zu", OvLayoutBytes(L4));
    CheckLayout(st, 2560, 1440, "4x 2560x1440");
    st.zoom = 8;
    st.x0 = st.x1 + 7 * 2560 / 3;
    st.y0 = st.y1 + 7 * 1440 / 3;
    CheckLayout(st, 2560, 1440, "8x 2560x1440");
    st.zoom = 2;
    st.x0 = st.x1 + 2560;
    st.y0 = st.y1;
    const OvLayout L2 = LayoutFor(st, 2560, 1440);
    CHECK(L2.level[0].a == 0 && L2.level[0].w == 5120 && L2.level[0].h == 2880, "2x level 0 is all of R1");
}

// ---------------------------------------------------------------------------------------
// Paths and schedules.

void ComparePaths(const PanPath& pp, const OvPath& op, const char* name) {
    CHECK(op.Length() == pp.Length(), "%s: length", name);
    const double len = pp.Length();
    int bad = 0;
    auto cmp = [&](double s) {
        int ax, ay, bx, by;
        pp.AtPixel(s, &ax, &ay);
        op.AtPixel(s, &bx, &by);
        if (ax != bx || ay != by) {
            if (bad++ < 3) printf("  %s: AtPixel(%.12f) pan %d,%d ov %d,%d\n", name, s, ax, ay, bx, by);
        }
    };
    const double step = len > 300000 ? 7 : 1;
    for (double s = -3; s <= len + 3; s += step) {
        cmp(s);
        cmp(s + 0.5);
        cmp(s + 0.999999999);
        cmp(s - 1e-10);
    }
    for (const auto& p : op.points) {
        cmp(p.dist);
        cmp(p.dist - 1e-12);
        cmp(p.dist + 1e-12);
        cmp(p.dist - 1);
        cmp(p.dist + 1);
    }
    cmp(0);
    cmp(-1e300);
    cmp(1e300);
    CHECK(bad == 0, "%s: %d AtPixel mismatches", name, bad);
    Rng rng(9);
    int badJ = 0;
    for (int t = 0; t < 20000; t++) {
        double a = rng.Real() * (len + 20) - 10, b = a + rng.Real() * (len / 4 + 1);
        if (t % 4 == 0 && !op.points.empty()) {
            const double d = op.points[(size_t)rng.Int(0, (int)op.points.size() - 1)].dist;
            a = d - rng.Int(0, 2);
            b = d + rng.Int(-1, 1);
        }
        if (pp.CrossesJump(a, b) != op.CrossesJump(a, b)) badJ++;
    }
    CHECK(badJ == 0, "%s: %d CrossesJump mismatches", name, badJ);
}

// Every row of a real path has a pass segment that runs exactly from xa to xb.
void CheckRowsHavePasses(const OvPath& op, const char* name) {
    size_t cursor = 0;
    for (size_t r = 0; r < op.rows.size(); r++) {
        const OvRow& row = op.rows[r];
        if (row.xb <= row.xa) continue;
        size_t i = cursor;
        for (; i + 1 < op.points.size(); i++) {
            const OvPoint &a = op.points[i], &b = op.points[i + 1];
            if (a.y == row.y && b.y == row.y && !b.jump && (a.x < b.x ? a.x : b.x) == row.xa && (a.x < b.x ? b.x : a.x) == row.xb)
                break;
        }
        CHECK(i + 1 < op.points.size(), "%s: row %zu (y %d, %d..%d) has no pass segment", name, r, row.y, row.xa, row.xb);
        if (i + 1 < op.points.size()) cursor = i + 1;
    }
}

std::vector<OvStop> CheckSchedule(const OvPath& op, const Synth* s, bool skip, int W, int H, int vw, int vh, int every, int maxZoom,
                                  size_t maxBytes, int maxDim, const char* name) {
    OvMap m;
    if (s) m = s->Ov(skip);
    m.imageW = W;
    m.imageH = H;
    m.skipEmpty = skip;
    OvValidity v;
    v.Build(m);
    const std::vector<OvStop> stops = BuildOverviewSchedule(op, m, vw, vh, every, maxZoom, maxBytes, maxDim);
    // Cancellation: polled during the plan; once it says stop, no stops come back. Not
    // cancelled, the callback changes nothing.
    {
        int polls = 0;
        const std::vector<OvStop> same =
            BuildOverviewSchedule(op, m, vw, vh, every, maxZoom, maxBytes, maxDim, [&polls] { return ++polls < 0; });
        CHECK(same.size() == stops.size(), "%s: schedule with a callback differs", name);
        CHECK(stops.empty() || polls > 0, "%s: cancellation never polled", name);
        int left = polls / 2;
        CHECK(BuildOverviewSchedule(op, m, vw, vh, every, maxZoom, maxBytes, maxDim, [&left] { return left-- <= 0; })
                  .empty(),
              "%s: cancelled schedule returned stops", name);
    }
    const int nRows = (int)op.rows.size();
    const int ev = every < 1 ? 1 : every > nRows ? nRows : every;
    double prevDist = -1;
    int prevBlock = -1;
    for (const OvStop& st : stops) {
        int x = 0, y = 0;
        op.AtPixel(st.dist, &x, &y);
        CHECK(x == st.x0 && y == st.y0, "%s: AtPixel(dist) %d,%d != %d,%d", name, x, y, st.x0, st.y0);
        CHECK(st.passStart < st.dist && st.dist < st.passEnd, "%s: stop not inside its pass", name);
        CHECK(st.dist == std::floor(st.dist), "%s: dist not whole", name);
        const double len = st.passEnd - st.passStart;
        const double margin = std::fmin((double)vw, std::floor(len / 4));
        CHECK(st.dist - st.passStart >= margin && st.passEnd - st.dist >= margin, "%s: stop too close to a corner", name);
        CHECK(!op.CrossesJump(st.passStart, st.passEnd - 0.5), "%s: jump inside pass", name);
        // The pass is one straight horizontal run through the stop.
        int xa, ya, xb, yb, xm, ym;
        op.AtPixel(st.passStart, &xa, &ya);
        op.AtPixel(st.passEnd - 1, &xb, &yb);
        op.AtPixel(st.dist - 1, &xm, &ym);
        CHECK(ya == st.y0 && yb == st.y0 && ym == st.y0 && std::abs(xb - xa) == (int)len - 1 && std::abs(x - xm) == 1,
              "%s: pass not a straight row", name);
        CHECK(st.row >= 0 && st.row < nRows && op.rows[(size_t)st.row].y == st.y0, "%s: row index", name);
        CHECK(st.row == (st.block + 1) * ev - 1, "%s: stop not on its block's last pass", name);
        CHECK(st.zoom == 2 || st.zoom == 4 || st.zoom == 8, "%s: zoom %d", name, st.zoom);
        CHECK(st.zoom <= maxZoom, "%s: zoom above max", name);
        const int Z = st.zoom;
        CHECK(st.x1 <= st.x0 && st.y1 <= st.y0 && st.x1 + Z * vw >= st.x0 + vw && st.y1 + Z * vh >= st.y0 + vh, "%s: R0 not in R1", name);
        CHECK(v.RectValid(st.x1, st.y1, Z * vw, Z * vh), "%s: R1 not valid", name);
        if (s) CHECK(NaiveValid(*s, skip, st.x1, st.y1, Z * vw, Z * vh), "%s: R1 not valid (naive)", name);
        const OvLayout L = LayoutFor(st, vw, vh);
        CHECK(OvLayoutBytes(L) <= maxBytes && OvLayoutMaxDim(L) <= maxDim, "%s: layout over limits", name);
        CHECK(st.dist > prevDist && st.block > prevBlock, "%s: stops out of order", name);
        prevDist = st.dist;
        prevBlock = st.block;
    }
    return stops;
}

int MaxZoomOf(const std::vector<OvStop>& stops) {
    int z = 0;
    for (const auto& s : stops) z = s.zoom > z ? s.zoom : z;
    return z;
}

void TestPathsAndSchedules() {
    struct Case {
        const char* name;
        Synth s;
        bool useMap;
        int vw, vh;
    };
    std::vector<Case> cases;
    {
        Case c{"all valid", {}, false, 320, 180};
        c.s.Init(3000, 2000, 32, 255);
        cases.push_back(c);
    }
    {
        Case c{"tilted mosaic", {}, true, 320, 180};
        c.s.Init(4100, 3050, 32, 0);
        c.s.FillRotRect(2050, 1525, 1850, 1300, 4);
        Rng rng(21);
        for (int e = 0; e < 60; e++) {  // jagged edges and dead spots
            const int bx = rng.Int(0, c.s.mw - 1), by = rng.Int(0, c.s.mh - 1);
            c.s.At(bx, by) = 0;
        }
        cases.push_back(c);
    }
    {
        Case c{"two islands", {}, true, 300, 170};
        c.s.Init(4000, 2400, 32, 0);
        c.s.FillRotRect(1000, 1200, 850, 1000, -6);
        c.s.FillRotRect(3000, 1100, 800, 900, 9);
        cases.push_back(c);
    }
    {
        Case c{"concave", {}, true, 256, 160};
        c.s.Init(3600, 2800, 32, 0);
        c.s.FillRotRect(1800, 500, 1650, 420, 0);    // top bar
        c.s.FillRotRect(500, 1600, 380, 1150, 0);    // left leg
        c.s.FillRotRect(3000, 1700, 450, 1000, 0);   // right leg
        c.s.FillEllipse(1800, 2300, 700, 350, 255);  // separate blob
        cases.push_back(c);
    }
    {
        Case c{"ellipses", {}, true, 333, 187};
        c.s.Init(3900, 2900, 32, 0);
        Rng rng(77);
        for (int e = 0; e < 7; e++) c.s.FillEllipse(rng.Int(400, 3500), rng.Int(300, 2600), rng.Int(500, 1300), rng.Int(400, 1000), 255);
        for (int e = 0; e < 5; e++) c.s.FillEllipse(rng.Int(400, 3500), rng.Int(300, 2600), rng.Int(40, 160), rng.Int(40, 160), 0);
        cases.push_back(c);
    }
    {
        Case c{"narrow", {}, false, 320, 180};  // narrower than 2 views: path but no stops
        c.s.Init(600, 2000, 32, 255);
        cases.push_back(c);
    }
    {
        Case c{"small", {}, false, 320, 180};  // smaller than the view: no rows
        c.s.Init(300, 2000, 32, 255);
        cases.push_back(c);
    }

    for (auto& c : cases) {
        PanPath pp;
        pp.Build(c.s.Plan(c.vw, c.vh, c.useMap));
        const OvPath op = FromPan(pp);
        ComparePaths(pp, op, c.name);
        CheckRowsHavePasses(op, c.name);
        const Synth* sp = c.useMap ? &c.s : nullptr;
        int total = 0;
        for (int every : {1, 2, 4, 64})
            for (int mz : {2, 4, 8}) {
                char name[96];
                snprintf(name, sizeof name, "%s every=%d zoom=%d", c.name, every, mz);
                const auto stops = CheckSchedule(op, sp, c.useMap, c.s.W, c.s.H, c.vw, c.vh, every, mz, kOvStageBudget,
                                                 kOvMaxTextureDim, name);
                total += (int)stops.size();
                for (const auto& st : stops) CheckLayout(st, c.vw, c.vh, name);
                if (std::strcmp(c.name, "all valid") == 0) {
                    const int nb = every > (int)op.rows.size() ? 1 : (int)op.rows.size() / every;
                    CHECK((int)stops.size() == nb, "%s: %zu stops for %d blocks", name, stops.size(), nb);
                    CHECK(MaxZoomOf(stops) == mz || mz == 8, "%s: zoom not reached", name);
                }
            }
        if (std::strcmp(c.name, "narrow") == 0 || std::strcmp(c.name, "small") == 0)
            CHECK(total == 0, "%s: %d stops on a small image", c.name, total);
        else
            CHECK(total > 0, "%s: no stops at all", c.name);
        int jumps = 0;
        for (const auto& p : op.points) jumps += p.jump ? 1 : 0;
        printf("  %-14s rows %3zu  points %4zu  jumps %d  length %8.0f  stops (all settings) %d\n", c.name, op.rows.size(),
               op.points.size(), jumps, op.Length(), total);

        // Limits: no budget -> no stops; a texture limit below 2w+4 forces small zooms.
        if (c.useMap || std::strcmp(c.name, "all valid") == 0) {
            const auto none = CheckSchedule(op, sp, c.useMap, c.s.W, c.s.H, c.vw, c.vh, 2, 8, 1000, kOvMaxTextureDim, c.name);
            CHECK(none.empty(), "%s: stops despite tiny budget", c.name);
            const auto lim = CheckSchedule(op, sp, c.useMap, c.s.W, c.s.H, c.vw, c.vh, 1, 8, kOvStageBudget, 2 * c.vw + 3, c.name);
            for (const auto& st : lim) CHECK(OvLayoutMaxDim(LayoutFor(st, c.vw, c.vh)) <= 2 * c.vw + 3, "%s: dim", c.name);
        }
    }

    // A hand-built path: a row shown back and forth (a connector along the whole row next to
    // its pass) and a row running against the serpentine's usual direction still get one valid
    // stop each.
    {
        OvPath op;
        auto add = [&](int x, int y, bool jump) {
            OvPoint p;
            p.x = x;
            p.y = y;
            p.jump = jump;
            p.dist = op.points.empty() ? 0 : op.points.back().dist + (jump ? 0 : std::abs(x - op.points.back().x) + std::abs(y - op.points.back().y));
            op.points.push_back(p);
        };
        add(0, 0, false);
        add(2000, 0, false);  // row 0: left to right
        add(2000, 500, false);
        add(0, 500, false);     // row 1 right to left...
        add(2000, 500, false);  // ...and back again
        add(2000, 1000, false);
        add(0, 1000, false);  // row 2: right to left (PanPath runs even rows left to right)
        op.rows = {{0, 0, 2000}, {500, 0, 2000}, {1000, 0, 2000}};
        const auto stops = CheckSchedule(op, nullptr, false, 2400, 1300, 200, 120, 1, 2, kOvStageBudget, kOvMaxTextureDim, "hand path");
        CHECK(stops.size() == 3, "hand path: %zu stops", stops.size());
    }
}

// Real sizes: planning time and the zooms reached.
void TestRealSize() {
    struct R {
        int W, H;
        double deg;
    };
    const R rs[] = {{30237, 19976, 3.5}, {55320, 57844, -2.0}};
    for (const R& r : rs) {
        Synth s;
        s.Init(r.W, r.H, 32, 0);
        s.FillRotRect(r.W / 2.0, r.H / 2.0, r.W * 0.47, r.H * 0.46, r.deg);
        Rng rng(5);
        for (int e = 0; e < 8; e++) s.FillEllipse(rng.Int(0, r.W), rng.Int(0, r.H), rng.Int(100, 700), rng.Int(100, 700), 0);
        PanPath pp;
        auto t0 = std::chrono::steady_clock::now();
        pp.Build(s.Plan(2560, 1440));
        const double tPlan = Ms(t0);
        const OvPath op = FromPan(pp);
        for (int mz : {4, 8}) {
            char name[64];
            snprintf(name, sizeof name, "%dx%d zoom %d", r.W, r.H, mz);
            t0 = std::chrono::steady_clock::now();
            const auto stops = CheckSchedule(op, &s, true, r.W, r.H, 2560, 1440, 4, mz, kOvStageBudget, kOvMaxTextureDim, name);
            const double tSched = Ms(t0);
            int byZoom[9] = {};
            for (const auto& st : stops) byZoom[st.zoom]++;
            printf("  %-22s passes %2zu  stops %2zu (2x %d, 4x %d, 8x %d)  path %.0f ms, schedule+checks %.0f ms\n", name,
                   op.rows.size(), stops.size(), byZoom[2], byZoom[4], byZoom[8], tPlan, tSched);
            CHECK(!stops.empty(), "%s: no stops", name);
            for (const auto& st : stops) CheckLayout(st, 2560, 1440, name);
        }
        // Worst case for the fit: nothing valid anywhere near (map all invalid but R0's own blocks).
        OvValidity v;
        v.Build(s.Ov());
        Synth e;
        e.Init(r.W, r.H, 32, 0);
        for (int by = 300; by < 300 + 1440 / 32 + 1; by++)
            for (int bx = 400; bx < 400 + 2560 / 32 + 1; bx++) e.At(bx, by) = 255;
        OvValidity ve;
        ve.Build(e.Ov());
        int x1 = 0, y1 = 0;
        t0 = std::chrono::steady_clock::now();
        const bool ok = OvFitR1(ve, 400 * 32, 300 * 32, 2560, 1440, 8, 0, 0, &x1, &y1);
        printf("  %dx%d failing 8x fit: %.2f ms\n", r.W, r.H, Ms(t0));
        CHECK(!ok, "failing fit found something");
    }
}

}  // namespace

int main() {
    TestSrgb();
    TestCascade();
    TestMotion();
    TestValidityAndFit();
    TestLayout();
    TestPathsAndSchedules();
    TestRealSize();
    if (g_fail) {
        printf("overview_test: %d FAILED\n", g_fail);
        return 1;
    }
    printf("overview_test: OK\n");
    return 0;
}
