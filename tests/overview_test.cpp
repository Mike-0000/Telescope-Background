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
    for (double z : {1.5, 2.0, 3.0, 4.0, 5.5, 8.0, 12.0, 16.0, 3.4, 20.0, 32.0, 48.0, 64.0}) {
        CHECK(OvZoomScale(z, 0) == 1 && OvZoomScale(z, 1) == z, "zoom scale ends %g", z);
        double prev = 1;
        for (int i = 1; i <= 1000; i++) {
            const double s = OvZoomScale(z, i / 1000.0);
            CHECK(s >= prev && s <= z, "zoom scale not monotonic");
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

// Every integer origin whose R1 (the rounded-up size) holds R0 and is valid; best by
// distance², then y1, then x1.
FitBest BruteFit(const OvValidity& v, int x0, int y0, int w, int h, double Z, int px, int py) {
    FitBest b;
    long long bd = -1;
    const int W1 = (int)OvR1Size(Z, w), H1 = (int)OvR1Size(Z, h);
    for (int y1 = y0 + h - H1; y1 <= y0; y1++)
        for (int x1 = x0 + w - W1; x1 <= x0; x1++) {
            if (!v.RectValid(x1, y1, W1, H1)) continue;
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
            const double zs[] = {4, 2, 8, 1.5, 3, 5.5, 12, 16, 2.37, 6.8, 20, 32, 48, 64, 40.5};
            for (int t = 0; t < 300; t++) {
                const double Z = zs[t % 15];
                const int wm = (std::max)(2, (int)(170 / Z)), hm = (std::max)(2, (int)(120 / Z));
                const int w = rng.Int((std::max)(2, wm / 2), wm), h = rng.Int((std::max)(2, hm / 2), hm);
                int x0 = 0, y0 = 0;
                for (int k = 0; k < 200; k++) {  // mostly valid R0, sometimes not
                    x0 = rng.Int(0, s.W - w);
                    y0 = rng.Int(0, s.H - h);
                    if (v.RectValid(x0, y0, w, h) || k > 150) break;
                }
                const int px = rng.Int(0, 3) == 0 ? rng.Int(-300, s.W + 100) : x0 - (int)((Z - 1) * w / 2);
                const int py = rng.Int(0, 3) == 0 ? rng.Int(-300, s.H + 100) : y0 - (int)((Z - 1) * h / 2) + rng.Int(-40, 40);
                int x1 = -1, y1 = -1;
                const bool ok = OvFitR1(v, x0, y0, w, h, Z, px, py, &x1, &y1);
                const FitBest b = BruteFit(v, x0, y0, w, h, Z, px, py);
                CHECK(ok == b.ok && (!ok || (x1 == b.x && y1 == b.y)), "fit (%d,%d %dx%d Z%g pref %d,%d): got %d %d,%d want %d %d,%d",
                      x0, y0, w, h, Z, px, py, (int)ok, x1, y1, (int)b.ok, b.x, b.y);
                if (ok) {
                    fits++;
                    CHECK(x1 <= x0 && y1 <= y0 && x1 + OvR1Size(Z, w) >= x0 + w && y1 + OvR1Size(Z, h) >= y0 + h,
                          "fit does not contain R0");
                    OvStop st;
                    st.zoom = Z;
                    st.x0 = x0;
                    st.y0 = y0;
                    st.x1 = x1;
                    st.y1 = y1;
                    CHECK(OvViewOffset(&st, w, h) && st.hx >= 0 && st.hy >= 0 && st.x1 + st.hx <= x0 && st.y1 + st.hy <= y0 &&
                              st.x1 + st.hx + Z * w >= x0 + w - 1e-9 && st.y1 + st.hy + Z * h >= y0 + h - 1e-9 &&
                              st.hx + Z * w <= OvR1Size(Z, w) && st.hy + Z * h <= OvR1Size(Z, h),
                          "view offset (%g, %g) at %gx", st.hx, st.hy, Z);
                    CHECK(NaiveValid(s, skip, x1, y1, (int)OvR1Size(Z, w), (int)OvR1Size(Z, h)), "fit not valid");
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

// Checks every texel the shader fetches for frames of `stop` against the stored levels, the
// nesting R0 <= view <= exact rect <= R1, exactness at s = 1 and s = Z, and that the picture's
// mix of levels changes continuously with s (also across every octave boundary).
void CheckLayout(const OvStop& st, int w, int h, const char* what) {
    const OvLayout L = LayoutFor(st, w, h);
    const double Z = st.zoom;
    const int K = OvZoomDepth(Z);
    const int q = 1 << (K > 0 ? K - 1 : 0);
    const int W1 = (int)OvR1Size(Z, w), H1 = (int)OvR1Size(Z, h);
    CHECK(K >= 1 && L.K == K && L.zoom == Z, "%s: K %d (zoom %g)", what, L.K, Z);
    if (K < 1 || L.K != K) return;
    CHECK(W1 >= Z * w && W1 < Z * w + q && W1 % q == 0 && H1 >= Z * h && H1 < Z * h + q && H1 % q == 0,
          "%s: R1 %dx%d for %gx of %dx%d", what, W1, H1, Z, w, h);
    // The zoomed-out view V = (x1 + hx, y1 + hy, Z*w, Z*h): inside R1, at its origin for Z = 2^K.
    const double viewX = st.x1 + st.hx, viewY = st.y1 + st.hy;
    CHECK(st.hx >= 0 && st.hy >= 0 && st.hx + Z * w <= W1 && st.hy + Z * h <= H1 && L.hx == st.hx && L.hy == st.hy,
          "%s: view offset (%g, %g)", what, st.hx, st.hy);
    CHECK(Z != (double)(1 << K) || (st.hx == 0 && st.hy == 0 && W1 == Z * w && H1 == Z * h), "%s: power of two not exact", what);
    CHECK(L.level[K].a == 0 && L.level[K].b == 0 && L.level[K].w == w && L.level[K].h == h, "%s: level K", what);
    CHECK(L.level[K - 1].a == 0 && L.level[K - 1].b == 0 && L.level[K - 1].w == W1 / q && L.level[K - 1].h == H1 / q,
          "%s: level K-1 not whole", what);
    for (int k = 0; k < K; k++) {
        CHECK(L.level[k].w <= 2 * w + 2 * kOvLevelPad && L.level[k].h <= 2 * h + 2 * kOvLevelPad, "%s: level %d too big", what, k);
        CHECK(L.level[k].a >= 0 && L.level[k].a + L.level[k].w <= (W1 >> k), "%s: level %d outside R1 x", what, k);
        CHECK(L.level[k].b >= 0 && L.level[k].b + L.level[k].h <= (H1 >> k), "%s: level %d outside R1 y", what, k);
    }
    for (int k = K + 1; k < kOvMaxLevels; k++) CHECK(L.level[k].w == 0 && L.level[k].h == 0, "%s: unused level", what);
    size_t bytes = 0;
    for (int k = 0; k <= K; k++) bytes += (size_t)L.level[k].w * L.level[k].h * 4;
    CHECK(OvLayoutBytes(L) == bytes, "%s: bytes", what);
    double sc[kOvMaxLevels], minRatio = 2;
    for (int i = 0; i <= K; i++) {
        sc[i] = OvLevelScale(Z, i);
        CHECK(sc[i] == (i < K ? std::ldexp(1.0, i) : Z), "%s: level scale %d", what, i);
        if (i > 0) minRatio = (std::min)(minRatio, sc[i] / sc[i - 1]);
    }
    CHECK(sc[K] / sc[K - 1] > 1 && sc[K] / sc[K - 1] <= 2, "%s: last octave ratio", what);

    // One axis: fetched indices for screen coordinate c on level i, stored [a, a + n) of extent E.
    auto axisOk = [&](double u, int a, int n, int E, int lo, int hi) {
        // Texel indices lo..hi relative to the stored start; below 0 / at or past n allowed only
        // where the stored part reaches R1's edge (the clamp sampler repeats R1's edge pixel).
        if (lo < 0 && a != 0) return false;
        if (hi >= n && a + n != E) return false;
        return u + a >= 0 && u + a <= E;  // the sample point itself lies inside the level
    };
    // Weight of each level in the picture: (1 - f) on level k, f on level k + 1.
    auto weights = [&](const OvFrame& f, double* wt) {
        for (int i = 0; i < kOvMaxLevels; i++) wt[i] = 0;
        wt[f.k] += 1 - f.f;
        wt[f.k + 1] += f.f;
    };
    const int nS = 600;
    const double dlog = std::log(Z) / nS;
    double prevW[kOvMaxLevels] = {};
    double prevS = 0;
    for (int t = 0; t <= nS + 2 * (K + 1); t++) {
        double s;
        if (t <= nS) s = std::pow(Z, t / (double)nS);
        else {
            const int j = (t - nS - 1) / 2;
            s = sc[j] * ((t - nS - 1) % 2 ? 1 - 1e-12 : 1 + 1e-12);
        }
        const OvFrame f = FrameAt(st, L, w, h, s);
        CHECK(f.k >= 0 && f.k < K && f.f >= 0 && f.f <= 1 && f.m >= 1 - 1e-9 && f.m <= 2 + 1e-9, "%s: octave", what);
        CHECK(f.K == K && sc[f.k] <= f.s * (1 + 1e-12) && f.s <= sc[f.k + 1] * (1 + 1e-12), "%s: octave range at s=%f", what, f.s);
        // Nesting: R0 inside the view inside V (inside R1).
        const double eps = 1e-7;
        CHECK(f.ox >= viewX - eps && f.oy >= viewY - eps && f.ox + f.s * w <= viewX + Z * w + eps &&
                  f.oy + f.s * h <= viewY + Z * h + eps,
              "%s: view outside V at s=%f", what, f.s);
        CHECK(f.ox <= st.x0 + eps && f.oy <= st.y0 + eps && f.ox + f.s * w >= st.x0 + w - eps && f.oy + f.s * h >= st.y0 + h - eps,
              "%s: view does not contain R0 at s=%f", what, f.s);
        // Continuity along the zoom (dense samples only): the mix of levels moves by at most
        // 2 * dlog / log(ratio) per step, which a jump at an octave boundary would break.
        double wt[kOvMaxLevels];
        weights(f, wt);
        if (t >= 1 && t <= nS) {
            double d = 0;
            for (int i = 0; i <= K; i++) d += std::fabs(wt[i] - prevW[i]);
            CHECK(d <= 2 * dlog / std::log(minRatio) + 1e-9, "%s: level mix jumps by %f between s=%f and %f", what, d, prevS, f.s);
        }
        if (t <= nS) {
            for (int i = 0; i <= K; i++) prevW[i] = wt[i];
            prevS = f.s;
        }
        for (int lev = f.k; lev <= f.k + 1; lev++) {
            const OvLevel& lv = L.level[lev];
            const int Ex = lev < K ? W1 >> lev : w, Ey = lev < K ? H1 >> lev : h;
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
    // Every octave boundary sc_i (0 < i < K): just below, the picture is (almost) all coarse
    // level i, bilinear; just above, all fine level i with box spread (almost) 0, which the
    // shader also samples bilinearly. The per-level transforms agree on both sides.
    for (int i = 1; i < K; i++) {
        const OvFrame a = FrameAt(st, L, w, h, sc[i] * (1 - 1e-10)), b = FrameAt(st, L, w, h, sc[i] * (1 + 1e-10)),
                      e = FrameAt(st, L, w, h, sc[i]);
        double wa[kOvMaxLevels], wb[kOvMaxLevels], we[kOvMaxLevels];
        weights(a, wa);
        weights(b, wb);
        weights(e, we);
        CHECK(a.k == i - 1 && b.k == i && e.k == i && e.f == 0 && e.m == 1, "%s: boundary %d octaves", what, i);
        CHECK(wa[i] > 1 - 1e-6 && wb[i] > 1 - 1e-6 && we[i] == 1, "%s: boundary %d weights %f %f", what, i, wa[i], wb[i]);
        CHECK(0.5 * (b.m - 1) < 1e-6, "%s: boundary %d box spread", what, i);
        CHECK(std::fabs(a.scale[i] - b.scale[i]) < 1e-6 && std::fabs(a.offX[i] - b.offX[i]) < 1e-4 &&
                  std::fabs(a.offY[i] - b.offY[i]) < 1e-4,
              "%s: boundary %d transform jumps", what, i);
    }
    // Exact ends.
    const OvFrame f1 = FrameAt(st, L, w, h, 1);
    CHECK(f1.atRest && !f1.hold && f1.s == 1 && f1.k == 0 && f1.f == 0 && f1.ox == st.x0 && f1.oy == st.y0, "%s: s=1 flags", what);
    const OvFrame fz = FrameAt(st, L, w, h, Z);
    CHECK(fz.hold && !fz.atRest && fz.s == Z && fz.k == K - 1 && fz.f == 1 && fz.m == Z / sc[K - 1] && fz.ox == viewX &&
              fz.oy == viewY,
          "%s: s=Z flags", what);
    CHECK(FrameAt(st, L, w, h, 0.5).atRest && FrameAt(st, L, w, h, 99).hold, "%s: clamping", what);
    {  // just short of Z: almost all hold level
        const OvFrame fn = FrameAt(st, L, w, h, Z * (1 - 1e-10));
        double wn[kOvMaxLevels];
        weights(fn, wn);
        CHECK(!fn.hold && fn.k == K - 1 && wn[K] > 1 - 1e-6, "%s: approaching the hold", what);
    }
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

// A stop at zoom Z with R0 at offset (dx, dy) in R1, R1 at (x1, y1), the view offset set.
OvStop StopAt(double Z, int dx, int dy, int w, int h, int x1 = 1000, int y1 = 1000) {
    OvStop st;
    st.zoom = Z;
    st.x1 = x1;
    st.y1 = y1;
    st.x0 = st.x1 + dx;
    st.y0 = st.y1 + dy;
    CHECK(OvViewOffset(&st, w, h), "StopAt %gx (%d, %d) in R1 of %dx%d", Z, dx, dy, w, h);
    return st;
}

void TestLayout() {
    Rng rng(5);
    const double zs[] = {2, 4, 8, 16, 1.5, 3, 5.5, 12, 1.9, 2.01, 4.4, 7.77, 15.2, 20, 32, 48, 64, 40.5, 63.9, 16.5};
    const int nz = (int)(sizeof zs / sizeof zs[0]);
    for (int t = 0; t < 800; t++) {
        const double Z = t < 2 * nz ? zs[t % nz] : 1.5 + rng.Int(0, 62500) / 1000.0;
        const int w = rng.Int(5, 60), h = rng.Int(4, 40);
        const int mx = (int)OvR1Size(Z, w) - w, my = (int)OvR1Size(Z, h) - h;  // R0 offsets allowed
        const int dx = t % 7 == 0 ? 0 : t % 7 == 1 ? mx : rng.Int(0, mx);
        const int dy = t % 5 == 0 ? my : t % 5 == 1 ? 0 : rng.Int(0, my);
        const OvStop st = StopAt(Z, dx, dy, w, h, rng.Int(0, 5000), rng.Int(0, 5000));
        char what[64];
        snprintf(what, sizeof what, "layout#%d (%gx)", t, st.zoom);
        CheckLayout(st, w, h, what);
    }
    // Real screen: sizes and bytes. Power-of-two zooms keep the layouts they always had.
    OvStop st = StopAt(4, 3 * 2560 / 2, 3 * 1440 / 2, 2560, 1440);
    const OvLayout L4 = LayoutFor(st, 2560, 1440);
    CHECK(OvLayoutMaxDim(L4) == 5124, "4x max dim %d", OvLayoutMaxDim(L4));
    // Level 0: 5124 x 2884; level 1: all of R1 at 1/2 (5120 x 2880); level 2: 2560 x 1440.
    CHECK(OvLayoutBytes(L4) == (size_t)4 * (5124 * 2884 + 5120 * 2880 + 2560 * 1440), "4x bytes %zu", OvLayoutBytes(L4));
    CheckLayout(st, 2560, 1440, "4x 2560x1440");
    st = StopAt(8, 7 * 2560 / 3, 7 * 1440 / 3, 2560, 1440);
    CheckLayout(st, 2560, 1440, "8x 2560x1440");
    // 64x (K = 6): five partial levels of the 4x shape, all of R1 at 1/32, then the hold.
    st = StopAt(64, 63 * 2560 / 2, 63 * 1440 / 2, 2560, 1440);
    const OvLayout L64 = LayoutFor(st, 2560, 1440);
    CHECK(L64.K == 6 && OvLayoutMaxDim(L64) == 5124 && L64.level[5].w == 5120 && L64.level[5].h == 2880 &&
              OvLayoutBytes(L64) == (size_t)4 * (5 * 5124 * 2884 + 5120 * 2880 + 2560 * 1440) && OvLayoutBytes(L64) <= kOvStageBudget,
          "64x layout: K %d, bytes %zu, max dim %d", L64.K, OvLayoutBytes(L64), OvLayoutMaxDim(L64));
    CheckLayout(st, 2560, 1440, "64x 2560x1440");
    st = StopAt(2, 2560, 0, 2560, 1440);
    const OvLayout L2 = LayoutFor(st, 2560, 1440);
    CHECK(L2.level[0].a == 0 && L2.level[0].w == 5120 && L2.level[0].h == 2880, "2x level 0 is all of R1");
    CheckLayout(st, 2560, 1440, "2x 2560x1440");
    // Decimal zooms on real screens, and the budget at 16x: fits on 2560x1440, not on three
    // 2560x1440 monitors (7680x1440), where the plan falls back to smaller zooms.
    struct Real {
        double Z;
        int w, h;
        bool fits;
    };
    const Real reals[] = {{16, 2560, 1440, true},  {12, 2560, 1440, true},  {5.5, 2560, 1440, true}, {3, 2560, 1440, true},
                          {1.5, 2560, 1440, true}, {16, 3840, 2160, false}, {13.6, 3840, 2160, true}, {16, 7680, 1440, false},
                          {8, 7680, 1440, false},
                          {7.2, 7680, 1440, false}, {6.12, 7680, 1440, true}, {4, 7680, 1440, true},  {1.5, 7680, 1440, true},
                          {64, 2560, 1440, true},  {21.6, 2560, 1440, true}, {64, 1280, 720, true},  {48, 1920, 1080, true},
                          {64, 3840, 2160, false}, {32, 3840, 2160, false},  {20, 2560, 1440, true}};
    for (const Real& r : reals) {
        const int mx = (int)OvR1Size(r.Z, r.w) - r.w, my = (int)OvR1Size(r.Z, r.h) - r.h;
        st = StopAt(r.Z, mx / 3, my, r.w, r.h);  // R0 at R1's bottom: the view offset is used
        const OvLayout L = LayoutFor(st, r.w, r.h);
        const size_t b = OvLayoutBytes(L);
        const int dim = OvLayoutMaxDim(L);
        char what[64];
        snprintf(what, sizeof what, "%gx %dx%d", r.Z, r.w, r.h);
        const double strip = (double)OvR1Size(r.Z, r.w) * (std::min)((int64_t)kOvStripRows, OvR1Size(r.Z, r.h)) * 3;
        printf("  layout %-16s R1 %6lldx%-6lld levels %d  stage %4.0f MB  max dim %5d  strip %4.0f MB%s\n", what,
               (long long)OvR1Size(r.Z, r.w), (long long)OvR1Size(r.Z, r.h), L.K + 1, b / 1048576.0, dim, strip / 1048576.0,
               OvR1Size(r.Z, r.w) > kOvMaxStripWidth ? " (over the strip limit)" : "");
        CHECK((b <= kOvStageBudget && dim <= kOvMaxTextureDim) == r.fits, "%s: fits %d (bytes %zu, dim %d)", what,
              (int)r.fits, b, dim);
        CheckLayout(st, r.w, r.h, what);
    }
}

// ---------------------------------------------------------------------------------------
// Zoom geometry.

std::vector<double> ZoomList(double maxZoom, int vw, int vh, int W, int H);

void TestZoomGeometry() {
    const struct {
        double z;
        int K;
    } depths[] = {{1.5, 1}, {1.99, 1}, {2, 1}, {2.0001, 2}, {3, 2}, {4, 2}, {4.5, 3}, {5.5, 3}, {8, 3},
                  {8.01, 4}, {12, 4}, {16, 4}, {16.01, 5}, {20, 5}, {32, 5}, {32.01, 6}, {48, 6}, {64, 6},
                  {1.49, 0}, {64.01, 0}, {0, 0}, {-4, 0}, {1e9, 0}};
    for (const auto& d : depths) CHECK(OvZoomDepth(d.z) == d.K, "depth(%g) = %d, want %d", d.z, OvZoomDepth(d.z), d.K);
    CHECK(OvZoomDepth(std::nan("")) == 0 && OvR1Size(std::nan(""), 100) == 0, "NaN zoom");
    CHECK(OvR1Size(5.5, 7) == 40 && OvR1Size(4, 7) == 28 && OvR1Size(1.5, 7) == 11 && OvR1Size(3, 2561) == 7684 &&
              OvR1Size(16, 2560) == 40960 && OvR1Size(12, 1440) == 17280 && OvR1Size(5.5, 2561) == 14088 &&
              OvR1Size(1.4, 10) == 0 && OvR1Size(4, 0) == 0 && OvR1Size(64, 2560) == 163840 && OvR1Size(48, 7) == 352 &&
              OvR1Size(20, 3) == 64 && OvR1Size(21.6, 2560) == 55296 && OvR1Size(64.5, 10) == 0,
          "R1 sizes");
    CHECK(OvR1Size(64, 2560) <= kOvMaxStripWidth && OvR1Size(64, 3840) > kOvMaxStripWidth, "strip width at 64x");
    CHECK(OvLevelScale(5.5, 0) == 1 && OvLevelScale(5.5, 2) == 4 && OvLevelScale(5.5, 3) == 5.5 && OvLevelScale(8, 3) == 8 &&
              OvLevelScale(1.5, 1) == 1.5 && OvLevelScale(48, 5) == 32 && OvLevelScale(48, 6) == 48 && OvLevelScale(64, 6) == 64,
          "level scales");
    // The largest zoom whose R1 fits: exact cases, then random sizes.
    CHECK(OvZoomForImage(16, 2560, 1440, 55320, 57844) == 16, "16x fits a big image");
    CHECK(OvZoomForImage(16, 7680, 1440, 55320, 57844) == 55320.0 / 7680, "7680-wide view: %.9f",
          OvZoomForImage(16, 7680, 1440, 55320, 57844));
    CHECK(OvZoomForImage(4, 320, 180, 600, 2000) == 1.875 && OvZoomForImage(4, 320, 180, 470, 2000) == 0 &&
              OvZoomForImage(1.2, 320, 180, 6000, 6000) == 0 && OvZoomForImage(99, 320, 180, 60000, 60000) == 64,
          "zoom for image");
    {  // the most a 55320-wide image allows on 2560x1440: 21.6x (R1 rounded to a multiple of 16 px)
        const double z = OvZoomForImage(64, 2560, 1440, 55320, 57844);
        CHECK(z > 21.6 && z < 21.61 && OvR1Size(z, 2560) == 55312, "55320-wide image: %.6f (R1 %lld)", z,
              (long long)OvR1Size(z, 2560));
    }
    Rng rng(41);
    for (int t = 0; t < 20000; t++) {
        const int w = rng.Int(1, 3000), h = rng.Int(1, 2000);
        const int W = rng.Int(w, 70 * w), H = rng.Int(h, 70 * h);
        const double want = t % 3 ? 1.5 + rng.Int(0, 62500) / 1000.0 : 64;
        const double z = OvZoomForImage(want, w, h, W, H);
        const double cap = (std::min)(want, (std::min)((double)W / w, (double)H / h));
        if (z == 0) {
            CHECK(cap < kOvMinZoom + 32.0 / (std::min)(w, h), "no zoom although %g fits (%dx%d in %dx%d)", cap, w, h, W, H);
            continue;
        }
        CHECK(z >= kOvMinZoom && z <= cap && OvR1Size(z, w) <= W && OvR1Size(z, h) <= H, "zoom %g for %dx%d in %dx%d", z, w, h, W, H);
        // Lost at most the rounding to a multiple of 2^(K-1) <= 32 pixels per axis.
        CHECK(z >= cap - 32.0 / (std::min)(w, h) - 1e-9, "zoom %g well below %g (%dx%d in %dx%d)", z, cap, w, h, W, H);
    }
    // The fallback steps: from 64 they reach kOvMinZoom within kOvMaxZoomTries, each 0.85 of
    // the last; from an image's own maximum they start right there.
    {
        const std::vector<double> zl = ZoomList(64, 10, 10, 100000, 100000);
        bool steps = zl.size() == (size_t)kOvMaxZoomTries && zl.front() == 64 && zl.back() == kOvMinZoom;
        for (size_t i = 1; i + 1 < zl.size(); i++) steps = steps && zl[i] == zl[i - 1] * kOvZoomBackoff && zl[i] > kOvMinZoom;
        CHECK(steps && zl[zl.size() - 2] * kOvZoomBackoff <= kOvMinZoom, "fallback from 64x: %zu steps", zl.size());
        const std::vector<double> zi = ZoomList(64, 2560, 1440, 55320, 57844);
        CHECK(!zi.empty() && zi.front() == OvZoomForImage(64, 2560, 1440, 55320, 57844) && zi.size() == 18 && zi.back() == 1.5,
              "fallback from a 55320-wide image: %zu steps from %g", zi.size(), zi.empty() ? 0 : zi.front());
        for (double z : {1.5, 1.6, 1.76, 2.0, 4.0, 16.0, 63.0})
            CHECK(ZoomList(z, 10, 10, 100000, 100000).size() <= (size_t)kOvMaxZoomTries &&
                      ZoomList(z, 10, 10, 100000, 100000).back() == kOvMinZoom,
                  "fallback from %g", z);
    }
}

// ---------------------------------------------------------------------------------------
// The hold level's area-weighted downscale and the pyramid build.

// Brute force: the coverage-weighted mean of every input texel each output texel overlaps.
std::vector<double> BruteArea(const std::vector<uint16_t>& in, int inW, int inH, double offX, double spanW, int outW, double offY,
                              double spanH, int outH) {
    std::vector<double> out((size_t)outW * outH * 3, 0);
    for (int j = 0; j < outH; j++) {
        const double y0 = offY + j * spanH / outH, y1 = offY + (j + 1) * spanH / outH;
        for (int i = 0; i < outW; i++) {
            const double x0 = offX + i * spanW / outW, x1 = offX + (i + 1) * spanW / outW;
            double acc[3] = {}, area = 0;
            for (int y = (int)std::floor(y0); y < (std::min)((int)std::ceil(y1), inH); y++) {
                const double wy = (std::min)(y1, y + 1.0) - (std::max)(y0, (double)y);
                if (wy <= 0) continue;
                for (int x = (int)std::floor(x0); x < (std::min)((int)std::ceil(x1), inW); x++) {
                    const double wx = (std::min)(x1, x + 1.0) - (std::max)(x0, (double)x);
                    if (wx <= 0) continue;
                    for (int c = 0; c < 3; c++) acc[c] += wx * wy * in[((size_t)y * inW + x) * 4 + c];
                    area += wx * wy;
                }
            }
            for (int c = 0; c < 3; c++) out[((size_t)j * outW + i) * 3 + c] = acc[c] / area;
        }
    }
    return out;
}

// Runs an OvAreaReducer over a whole image; checks rows arrive once each, in order.
std::vector<uint16_t> RunReducer(const std::vector<uint16_t>& in, int inW, int inH, double offX, double spanW, int outW,
                                 double offY, double spanH, int outH, const char* what) {
    std::vector<uint16_t> out((size_t)outW * outH * 4, 0xFFFF);
    OvAreaReducer r;
    CHECK(r.Init(inW, offX, spanW, outW, offY, spanH, outH), "%s: reducer init", what);
    int expect = 0;
    bool order = true;
    for (int y = 0; y < inH; y++)
        r.Push(&in[(size_t)y * inW * 4], [&](int j, const uint16_t* row) {
            order = order && j == expect++;
            if (j >= 0 && j < outH) memcpy(&out[(size_t)j * outW * 4], row, (size_t)outW * 8);
        });
    CHECK(order && expect == outH && r.RowsDone() == outH, "%s: rows out of order or missing (%d of %d)", what, expect, outH);
    return out;
}

void TestHoldResample() {
    Rng rng(19);
    // Ratio exactly 2: identical to the 2x2 cascade step.
    for (int t = 0; t < 40; t++) {
        const int ow = rng.Int(1, 70), oh = rng.Int(1, 30), iw = 2 * ow + rng.Int(0, 3), ih = 2 * oh + rng.Int(0, 2);
        std::vector<uint16_t> in((size_t)iw * ih * 4);
        for (auto& v : in) v = (uint16_t)rng.Int(0, 65535);
        for (size_t i = 3; i < in.size(); i += 4) in[i] = 0;
        const std::vector<uint16_t> got = RunReducer(in, iw, ih, 0, 2.0 * ow, ow, 0, 2.0 * oh, oh, "ratio 2");
        bool same = true;
        std::vector<uint16_t> row((size_t)ow * 4);
        for (int j = 0; j < oh; j++) {
            OvReduceRow(&in[(size_t)(2 * j) * iw * 4], &in[(size_t)(2 * j + 1) * iw * 4], row.data(), ow);
            same = same && memcmp(row.data(), &got[(size_t)j * ow * 4], row.size() * 2) == 0;
        }
        CHECK(same, "ratio 2 differs from OvReduceRow (%dx%d)", ow, oh);
    }
    // Any ratio >= 1 against the brute-force area average (rounded to nearest: within half a step).
    const double ratios[] = {1, 1.0001, 1.25, 1.375, 1.5, 1.7, 1.999, 2, 2.75, 3.3};
    int checked = 0;
    for (int t = 0; t < 120; t++) {
        const double rx = ratios[t % 10], ry = ratios[(t * 7 + 3) % 10];
        const int ow = rng.Int(1, 50), oh = rng.Int(1, 25);
        const double sw = rx * ow, sh = ry * oh;
        const double ox = t % 4 ? rng.Int(0, 700) / 100.0 : 0, oy = t % 5 ? rng.Int(0, 700) / 100.0 : 0;  // view offsets
        const int iw = (int)std::ceil(ox + sw) + rng.Int(0, 2), ih = (int)std::ceil(oy + sh) + rng.Int(0, 2);
        std::vector<uint16_t> in((size_t)iw * ih * 4);
        const bool smooth = t % 3 == 0;
        for (int y = 0; y < ih; y++)
            for (int x = 0; x < iw; x++)
                for (int c = 0; c < 4; c++)
                    in[((size_t)y * iw + x) * 4 + c] =
                        c == 3 ? 0 : smooth ? (uint16_t)(30000 + 300 * x - 200 * y + 1000 * c) : (uint16_t)rng.Int(0, 65535);
        char what[64];
        snprintf(what, sizeof what, "area %gx%g %dx%d at %g,%g", rx, ry, ow, oh, ox, oy);
        const std::vector<uint16_t> got = RunReducer(in, iw, ih, ox, sw, ow, oy, sh, oh, what);
        const std::vector<double> want = BruteArea(in, iw, ih, ox, sw, ow, oy, sh, oh);
        double worst = 0;
        bool xZero = true;
        for (int j = 0; j < oh; j++)
            for (int i = 0; i < ow; i++) {
                for (int c = 0; c < 3; c++)
                    worst = (std::max)(worst, std::fabs(got[((size_t)j * ow + i) * 4 + c] - want[((size_t)j * ow + i) * 3 + c]));
                xZero = xZero && got[((size_t)j * ow + i) * 4 + 3] == 0;
                checked++;
            }
        CHECK(worst <= 0.5 + 1e-6 && xZero, "%s: off by %f from the area average", what, worst);
    }
    CHECK(checked > 10000, "area test coverage %d", checked);
    // Bad shapes are refused.
    OvAreaReducer r;
    CHECK(!r.Init(10, 0, 9.5, 10, 0, 20, 10) && !r.Init(10, 0, 12, 10, 0, 20, 10) && !r.Init(10, 0, 10, 0, 0, 20, 10) &&
              !r.Init(10, 0, 10, 5, 0, 4, 5) && !r.Init(10, 0.5, 10, 5, 0, 10, 5) && !r.Init(10, -0.5, 9, 5, 0, 10, 5) &&
              !r.Init(10, 0, 10, 5, -1, 10, 5),
          "reducer accepts bad shapes");
    // A uniform colour survives every hold ratio exactly (linear value and sRGB code).
    for (int t = 0; t < 256 + 200; t++) {
        uint8_t rgb3[3];
        if (t < 256) rgb3[0] = rgb3[1] = rgb3[2] = (uint8_t)t;
        else
            for (auto& v : rgb3) v = (uint8_t)rng.Int(0, 255);
        const double Z = t % 5 == 0 ? 1.5 : t % 5 == 1 ? 3 : t % 5 == 2 ? 5.5 : t % 5 == 3 ? 48 : 1.5 + rng.Int(0, 62500) / 1000.0;
        const int K = OvZoomDepth(Z), q = 1 << (K - 1);
        const int w = rng.Int(1, 40), h = rng.Int(1, 20);
        const int iw = (int)(OvR1Size(Z, w) / q), ih = (int)(OvR1Size(Z, h) / q);
        std::vector<uint8_t> src((size_t)iw * 3);
        for (int i = 0; i < iw; i++) memcpy(&src[(size_t)i * 3], rgb3, 3);
        std::vector<uint16_t> line((size_t)iw * 4);
        OvDecodeRgbRow(src.data(), line.data(), iw);
        std::vector<uint16_t> in;
        for (int y = 0; y < ih; y++) in.insert(in.end(), line.begin(), line.end());
        const double ox = (iw - Z * w / q) / 2, oy = ih - Z * h / q;  // somewhere inside R1
        const std::vector<uint16_t> got = RunReducer(in, iw, ih, ox, Z * w / q, w, oy, Z * h / q, h, "uniform");
        std::vector<uint32_t> enc((size_t)w * h);
        OvEncodeRow(got.data(), enc.data(), w * h);
        const uint32_t want = 0xFF000000u | ((uint32_t)rgb3[0] << 16) | ((uint32_t)rgb3[1] << 8) | rgb3[2];
        bool ok = true;
        for (int i = 0; i < w * h; i++)
            ok = ok && enc[(size_t)i] == want && got[(size_t)i * 4] == line[0] && got[(size_t)i * 4 + 1] == line[1] &&
                 got[(size_t)i * 4 + 2] == line[2];
        CHECK(ok, "uniform %02X%02X%02X not preserved at %gx", rgb3[0], rgb3[1], rgb3[2], Z);
    }
}

// The power-of-two design written out plainly (whole images, no streaming): R1 decoded to
// linear, halved with the 2x2 box level by level, each level's stored rect encoded (level 0:
// the raw crop). withK: levels 0..K (Z = 2^K), else 0..K-1. linKm1 receives level K-1 in
// linear light.
void ReferencePyramid(const std::vector<uint8_t>& rgb, int W0, int H0, const OvLayout& L, bool withK,
                      std::vector<std::vector<uint32_t>>* levels, std::vector<uint16_t>* linKm1) {
    const int K = L.K;
    std::vector<uint16_t> cur((size_t)W0 * H0 * 4);
    for (int y = 0; y < H0; y++) OvDecodeRgbRow(&rgb[(size_t)y * W0 * 3], &cur[(size_t)y * W0 * 4], W0);
    levels->assign((size_t)K + 1, {});
    int w = W0, h = H0;
    const int last = withK ? K : K - 1;
    for (int k = 0; k <= last; k++) {
        if (k > 0) {
            std::vector<uint16_t> nxt((size_t)(w / 2) * (h / 2) * 4);
            for (int y = 0; y < h / 2; y++)
                OvReduceRow(&cur[(size_t)(2 * y) * w * 4], &cur[(size_t)(2 * y + 1) * w * 4], &nxt[(size_t)y * (w / 2) * 4], w / 2);
            cur.swap(nxt);
            w /= 2;
            h /= 2;
        }
        if (k == K - 1) *linKm1 = cur;
        const OvLevel& l = L.level[k];
        std::vector<uint32_t>& out = (*levels)[(size_t)k];
        out.assign((size_t)l.w * l.h, 0);
        if (k == 0) {
            for (int y = 0; y < l.h; y++)
                for (int x = 0; x < l.w; x++) {
                    const uint8_t* p = &rgb[((size_t)(l.b + y) * W0 + l.a + x) * 3];
                    out[(size_t)y * l.w + x] = 0xFF000000u | ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
                }
        } else {
            for (int y = 0; y < l.h; y++) OvEncodeRow(&cur[((size_t)(l.b + y) * w + l.a) * 4], &out[(size_t)y * l.w], l.w);
        }
    }
}

void TestPyramid() {
    Rng rng(23);
    const double zs[] = {2, 4, 8, 16, 1.5, 3, 5.5, 12, 1.75, 2.5, 6.25, 9.9, 15.5, 32, 64, 20, 48, 40.5};
    const int nz = (int)(sizeof zs / sizeof zs[0]);
    const uint8_t* enc = OvLinearToSrgb();
    int runs = 0;
    for (int t = 0; t < 6 * nz; t++) {
        const double Z = zs[t % nz];
        const int K = OvZoomDepth(Z);
        const bool pow2 = Z == (double)(1 << K);
        const int w = rng.Int(3, Z > 24 ? 5 : Z > 8 ? 9 : 17), h = rng.Int(2, Z > 24 ? 3 : Z > 8 ? 7 : 11);
        const int W0 = (int)OvR1Size(Z, w), H0 = (int)OvR1Size(Z, h);
        // R0 anywhere in R1, also against its right and bottom edges (view offsets > 0).
        const int dx = t % 3 == 0 ? W0 - w : rng.Int(0, W0 - w), dy = t % 4 == 0 ? H0 - h : rng.Int(0, H0 - h);
        const OvStop st = StopAt(Z, dx, dy, w, h);
        const OvLayout L = LayoutFor(st, w, h);
        // Random image with some structure (bright "stars" on a ramp).
        std::vector<uint8_t> rgb((size_t)W0 * H0 * 3);
        for (int y = 0; y < H0; y++)
            for (int x = 0; x < W0; x++)
                for (int c = 0; c < 3; c++)
                    rgb[((size_t)y * W0 + x) * 3 + c] =
                        rng.Int(0, 40) == 0 ? (uint8_t)rng.Int(200, 255) : (uint8_t)((x * 3 + y * 2 + c * 40 + rng.Int(0, 9)) & 255);
        std::vector<std::vector<uint32_t>> got((size_t)K + 1);
        uint32_t* px[kOvMaxLevels] = {};
        for (int k = 0; k <= K; k++) {
            got[(size_t)k].assign((size_t)L.level[k].w * L.level[k].h, 0);
            px[k] = got[(size_t)k].data();
        }
        OvPyramidBuilder b;
        CHECK(b.Init(L, px) && b.R1W() == W0 && b.R1H() == H0, "pyramid %gx: init", Z);
        bool early = false;
        for (int y = 0; y < H0; y++) {
            early = early || b.Done();
            b.Row(&rgb[(size_t)y * W0 * 3]);
        }
        CHECK(!early && b.Done(), "pyramid %gx: done early or not at all", Z);
        std::vector<std::vector<uint32_t>> ref;
        std::vector<uint16_t> linKm1;
        ReferencePyramid(rgb, W0, H0, L, pow2, &ref, &linKm1);
        const int lastRef = pow2 ? K : K - 1;  // power of two: every level, the hold included, byte for byte
        for (int k = 0; k <= lastRef; k++)
            CHECK(got[(size_t)k] == ref[(size_t)k], "pyramid %gx %dx%d: level %d differs from the power-of-two design", Z, w, h, k);
        // The hold, for every zoom: the area average of level K-1 over the exact rect, encoded
        // (rounded to nearest; across an exact .5 either neighbour).
        const int q = 1 << (K - 1);
        const std::vector<double> want = BruteArea(linKm1, W0 / q, H0 / q, st.hx / q, Z * w / q, w, st.hy / q, Z * h / q, h);
        bool ok = true;
        for (int i = 0; i < w * h; i++) {
            const uint32_t g = got[(size_t)K][(size_t)i];
            for (int c = 0; c < 3; c++) {
                const int code = (int)((g >> (8 * c)) & 255);  // B, G, R
                const double v = want[(size_t)i * 3 + c];
                const int e0 = enc[(int)std::floor(v + 0.5 - 1e-6)], e1 = enc[(int)std::floor(v + 0.5 + 1e-6)];
                ok = ok && (code == e0 || code == e1);
            }
        }
        CHECK(ok, "pyramid %gx %dx%d: hold differs from the area average", Z, w, h);
        runs++;
    }
    CHECK(runs == 6 * nz, "pyramid runs");
    // Unusable layouts are refused.
    OvLayout bad;
    uint32_t* none[kOvMaxLevels] = {};
    OvPyramidBuilder b;
    CHECK(!b.Init(bad, none), "pyramid accepts an empty layout");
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

// The zooms the plan may give a stop: the largest the image allows, then kOvZoomBackoff times
// smaller each time, then kOvMinZoom.
int bisected = 0;  // stops CheckSchedule saw above the x0.85 fallback's zoom

std::vector<double> ZoomList(double maxZoom, int vw, int vh, int W, int H) {
    std::vector<double> zl;
    const double z0 = OvZoomForImage(maxZoom, vw, vh, (std::min)(W, kOvMaxStripWidth), H);
    for (double z = z0; z0 >= kOvMinZoom && (int)zl.size() < kOvMaxZoomTries; z *= kOvZoomBackoff) {
        if (z <= kOvMinZoom) {
            zl.push_back(kOvMinZoom);
            break;
        }
        zl.push_back(z);
    }
    return zl;
}

// The spots BuildOverviewSchedule tries for a stop's block (its pass, OvStopFraction, then
// neighbours len / 8 apart), and whether any of them takes zoom Z within the limits, framed as
// the plan frames it (the band of rows after prevRow, the previous stop's row).
struct BlockSpots {
    int spots[1 + kOvMaxNeighbours];
    int n = 0, top = 0, bottom = 0;
};

BlockSpots SpotsOf(const OvPath& op, const OvStop& st, int prevRow, int vw, int vh) {
    BlockSpots b;
    const OvRow& row = op.rows[(size_t)st.row];
    const int len = row.xb - row.xa, margin = (std::min)(vw, len / 4);
    const int lo = row.xa + margin, hi = row.xb - margin;
    const int pref = (std::min)(hi, (std::max)(lo, row.xa + (int)std::floor(OvStopFraction(st.block) * len + 0.5)));
    b.spots[b.n++] = pref;
    const int step = (std::max)(1, len / 8);
    for (int j = 1; j <= 8 && b.n < 1 + kOvMaxNeighbours; j++)
        for (int sgn = 1; sgn >= -1 && b.n < 1 + kOvMaxNeighbours; sgn -= 2)
            if (pref + sgn * j * step >= lo && pref + sgn * j * step <= hi) b.spots[b.n++] = pref + sgn * j * step;
    b.top = INT_MAX;
    b.bottom = INT_MIN;
    for (int i = prevRow + 1; i <= st.row; i++) {
        b.top = (std::min)(b.top, op.rows[(size_t)i].y);
        b.bottom = (std::max)(b.bottom, op.rows[(size_t)i].y);
    }
    b.bottom += vh;
    return b;
}

bool BlockTakes(const OvValidity& v, const BlockSpots& b, int y0, int vw, int vh, double Z, size_t maxBytes, int maxDim) {
    if (!(Z >= kOvMinZoom && Z <= kOvMaxZoom)) return false;
    const int prefY = (int)std::floor(((double)b.top + b.bottom - Z * vh) / 2);
    for (int i = 0; i < b.n; i++) {
        OvStop st;
        st.x0 = b.spots[i];
        st.y0 = y0;
        st.zoom = Z;
        if (!OvFitR1(v, st.x0, y0, vw, vh, Z, st.x0 - (int)std::floor((Z * vw - vw) / 2), prefY, &st.x1, &st.y1)) continue;
        if (!OvViewOffset(&st, vw, vh)) continue;
        const OvLayout L = LayoutFor(st, vw, vh);
        if (OvLayoutBytes(L) <= maxBytes && OvLayoutMaxDim(L) <= maxDim) return true;
    }
    return false;
}

std::vector<OvStop> CheckSchedule(const OvPath& op, const Synth* s, bool skip, int W, int H, int vw, int vh, int every,
                                  double maxZoom, size_t maxBytes, int maxDim, const char* name) {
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
    const std::vector<double> zl = ZoomList(maxZoom, vw, vh, W, H);
    CHECK(zl.empty() || (zl.back() == kOvMinZoom && (int)zl.size() <= kOvMaxZoomTries), "%s: zoom list", name);
    const int nRows = (int)op.rows.size();
    const int ev = every < 1 ? 1 : every > nRows ? nRows : every;
    double prevDist = -1;
    int prevBlock = -1, prevRow = -1;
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
        // The zoom: at least what the x0.85 fallback alone gives this block (the first zoom on
        // the list that one of its spots takes), below the list zoom before that (which none
        // takes), and within the bisection's final gap of the largest the block takes.
        {
            const BlockSpots b = SpotsOf(op, st, prevRow, vw, vh);
            bool mine = false;
            for (int i = 0; i < b.n; i++) mine = mine || b.spots[i] == st.x0;
            CHECK(mine, "%s: stop at x %d, not one of its block's spots", name, st.x0);
            size_t zi = 0;
            while (zi < zl.size() && !BlockTakes(v, b, st.y0, vw, vh, zl[zi], maxBytes, maxDim)) zi++;
            CHECK(zi < zl.size(), "%s: the fallback finds no zoom for a placed stop", name);
            if (zi < zl.size()) {
                const double zx = zl[zi], zFail = zi > 0 ? zl[zi - 1] : zx;
                double gap = zFail - zx;
                for (int k = 0; k < kOvZoomBisectRounds && gap >= kOvZoomBisectGap; k++) gap /= 2;
                CHECK(st.zoom >= zx && (st.zoom == zx || st.zoom < zFail), "%s: zoom %g, fallback %g (before it %g)", name,
                      st.zoom, zx, zFail);
                CHECK(zi == 0 || !BlockTakes(v, b, st.y0, vw, vh, st.zoom + gap * 1.001, maxBytes, maxDim),
                      "%s: zoom %g, but %g also fits (fallback %g, before it %g)", name, st.zoom, st.zoom + gap * 1.001, zx, zFail);
                bisected += st.zoom > zx;
            }
        }
        CHECK(st.zoom <= maxZoom && st.zoom >= kOvMinZoom && st.zoom <= kOvMaxZoom, "%s: zoom %g out of range", name, st.zoom);
        const double Z = st.zoom;
        const int W1 = (int)OvR1Size(Z, vw), H1 = (int)OvR1Size(Z, vh);
        const double vx = st.x1 + st.hx, vy = st.y1 + st.hy;
        CHECK(st.hx >= 0 && st.hy >= 0 && st.hx + Z * vw <= W1 && st.hy + Z * vh <= H1, "%s: view not in R1", name);
        CHECK(vx <= st.x0 && vy <= st.y0 && vx + Z * vw >= st.x0 + vw - 1e-9 && vy + Z * vh >= st.y0 + vh - 1e-9,
              "%s: R0 not in the zoomed-out view", name);
        CHECK(v.RectValid(st.x1, st.y1, W1, H1), "%s: R1 not valid", name);
        if (s) CHECK(NaiveValid(*s, skip, st.x1, st.y1, W1, H1), "%s: R1 not valid (naive)", name);
        const OvLayout L = LayoutFor(st, vw, vh);
        CHECK(OvLayoutBytes(L) <= maxBytes && OvLayoutMaxDim(L) <= maxDim, "%s: layout over limits", name);
        CHECK(st.dist > prevDist && st.block > prevBlock, "%s: stops out of order", name);
        prevDist = st.dist;
        prevBlock = st.block;
        prevRow = st.row;
    }
    return stops;
}

double MaxZoomOf(const std::vector<OvStop>& stops) {
    double z = 0;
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
        Case c{"tiny view", {}, true, 64, 36};  // room for 64x at the middle only (R1 4096x2304)
        c.s.Init(4400, 2600, 32, 0);
        c.s.FillRotRect(2200, 1300, 2150, 1270, 2);
        cases.push_back(c);
    }
    {
        Case c{"slim", {}, false, 320, 180};  // 1.75 views wide: stops at 1.75x at most
        c.s.Init(560, 2000, 32, 255);
        cases.push_back(c);
    }
    {
        Case c{"narrow", {}, false, 320, 180};  // narrower than 1.5 views: path but no stops
        c.s.Init(470, 2000, 32, 255);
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
            for (double mz : {1.5, 2.0, 3.0, 4.0, 5.5, 8.0, 12.0, 16.0, 20.0, 32.0, 64.0}) {
                char name[96];
                snprintf(name, sizeof name, "%s every=%d zoom=%g", c.name, every, mz);
                const auto stops = CheckSchedule(op, sp, c.useMap, c.s.W, c.s.H, c.vw, c.vh, every, mz, kOvStageBudget,
                                                 kOvMaxTextureDim, name);
                total += (int)stops.size();
                for (const auto& st : stops) CheckLayout(st, c.vw, c.vh, name);
                if (std::strcmp(c.name, "all valid") == 0) {
                    const int nb = every > (int)op.rows.size() ? 1 : (int)op.rows.size() / every;
                    CHECK((int)stops.size() == nb, "%s: %zu stops for %d blocks", name, stops.size(), nb);
                    CHECK(MaxZoomOf(stops) == OvZoomForImage(mz, c.vw, c.vh, c.s.W, c.s.H), "%s: zoom not reached", name);
                }
                if (std::strcmp(c.name, "tiny view") == 0 && every <= 4)
                    CHECK(MaxZoomOf(stops) == mz, "%s: zoom %g not reached (%g)", name, mz, MaxZoomOf(stops));
                if (std::strcmp(c.name, "slim") == 0)
                    CHECK(MaxZoomOf(stops) <= 1.75 && (mz < 1.75 || stops.empty() || MaxZoomOf(stops) == 1.75), "%s: zoom %g",
                          name, MaxZoomOf(stops));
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
        // A budget that only 7.3x meets: the x0.85 steps from the image's limit pass it (on
        // "all valid", 9.37x, 7.96x, then 6.77x fits) and the bisection climbs back to it.
        if (std::strcmp(c.name, "all valid") == 0) {
            const size_t budget = OvLayoutBytes(LayoutFor(StopAt(7.3, 900, 500, c.vw, c.vh), c.vw, c.vh));
            const auto near = CheckSchedule(op, sp, false, c.s.W, c.s.H, c.vw, c.vh, 1, 16, budget, kOvMaxTextureDim, c.name);
            CHECK(!near.empty() && MaxZoomOf(near) < 7.96, "%s: budget 7.3x: %zu stops", c.name, near.size());
            for (const auto& st : near) CHECK(st.zoom >= 7.22 && st.zoom < 7.96, "%s: budget 7.3x: zoom %g", c.name, st.zoom);
        }
    }
    CHECK(bisected > 0, "no stop got a zoom above the x0.85 fallback's");
    printf("  stops above the x0.85 fallback's zoom: %d\n", bisected);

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

// Real sizes: planning time and the zooms reached, on one 2560x1440 monitor and on three
// (7680x1440), where 16x does not fit the stage budget and the plan falls back.
void TestRealSize() {
    struct R {
        int W, H;
        double deg;
        int vw, vh;
    };
    const R rs[] = {{30237, 19976, 3.5, 2560, 1440}, {55320, 57844, -2.0, 2560, 1440}, {55320, 57844, -2.0, 7680, 1440},
                    {55320, 57844, -2.0, 1280, 720}};
    for (const R& r : rs) {
        Synth s;
        s.Init(r.W, r.H, 32, 0);
        s.FillRotRect(r.W / 2.0, r.H / 2.0, r.W * 0.47, r.H * 0.46, r.deg);
        Rng rng(5);
        for (int e = 0; e < 8; e++) s.FillEllipse(rng.Int(0, r.W), rng.Int(0, r.H), rng.Int(100, 700), rng.Int(100, 700), 0);
        PanPath pp;
        auto t0 = std::chrono::steady_clock::now();
        pp.Build(s.Plan(r.vw, r.vh));
        const double tPlan = Ms(t0);
        const OvPath op = FromPan(pp);
        double zMaxBefore = 0;
        for (double mz : {4.0, 5.5, 8.0, 16.0, 64.0}) {
            char name[64];
            snprintf(name, sizeof name, "%dx%d %dx%d zoom %g", r.W, r.H, r.vw, r.vh, mz);
            t0 = std::chrono::steady_clock::now();
            BuildOverviewSchedule(op, s.Ov(true), r.vw, r.vh, 4, mz, kOvStageBudget, kOvMaxTextureDim);
            const double tPlanOnly = Ms(t0);
            t0 = std::chrono::steady_clock::now();
            const auto stops = CheckSchedule(op, &s, true, r.W, r.H, r.vw, r.vh, 4, mz, kOvStageBudget, kOvMaxTextureDim, name);
            const double tSched = Ms(t0);
            const double z0 = OvZoomForImage(mz, r.vw, r.vh, (std::min)(r.W, kOvMaxStripWidth), r.H);
            int full = 0;
            double zMin = 99, zMax = 0, strip = 0, read = 0;
            size_t bytes = 0;
            for (const auto& st : stops) {
                full += st.zoom == z0;
                zMin = (std::min)(zMin, st.zoom);
                zMax = (std::max)(zMax, st.zoom);
                bytes = (std::max)(bytes, OvLayoutBytes(LayoutFor(st, r.vw, r.vh)));
                const int64_t W1 = OvR1Size(st.zoom, r.vw), H1 = OvR1Size(st.zoom, r.vh);
                strip = (std::max)(strip, (double)W1 * (std::min)((int64_t)kOvStripRows, H1) * 3);
                // Cache tiles R1 touches (as overview.cpp's OvStageReadBytes), 768 KiB each.
                const int64_t tx = (st.x1 + W1 - 1) / 512 - st.x1 / 512 + 1, ty = (st.y1 + H1 - 1) / 512 - st.y1 / 512 + 1;
                read = (std::max)(read, (double)(tx * ty) * 786432);
                CHECK(W1 <= kOvMaxStripWidth, "%s: R1 %lld wide, over the strip limit", name, (long long)W1);
            }
            printf("  %-34s passes %2zu  stops %2zu (%d at %.3gx; %.3g-%.3gx)  stage <= %3.0f MB, strip <= %3.0f MB, read <= %4.2f GB  "
                   "path %.0f ms, schedule %.0f ms (+checks %.0f ms)\n",
                   name, op.rows.size(), stops.size(), full, z0, zMin, zMax, bytes / 1048576.0, strip / 1048576.0,
                   read / 1073741824.0, tPlan, tPlanOnly, tSched);
            CHECK(bytes <= kOvStageBudget && strip <= kOvStripBudget, "%s: over budget", name);
            CHECK(!stops.empty(), "%s: no stops", name);
            for (const auto& st : stops) CheckLayout(st, r.vw, r.vh, name);
            if (r.vw == 7680 && mz >= 16) {  // 7.2x (the image's width) is over budget: 0.85 of it, and up
                CHECK(z0 == 55320.0 / 7680 && zMax < z0 && zMax > z0 * kOvZoomBackoff, "%s: %gx on three monitors: %g", name, mz,
                      zMax);
            }
            // The plan starts from the image's own limit (21.6x on 2560x1440, 43.2x on 1280x720),
            // which no stop reaches here (the tilted image's corners are blank), and a larger
            // setting never ends up below a smaller one.
            if (r.vw == 2560 && r.W == 55320 && mz == 64)
                CHECK(z0 > 21.6 && z0 < 21.61 && zMax < z0, "%s: 64x on a 55320-wide image: %g of %g", name, zMax, z0);
            if (r.vw == 1280 && mz == 64)
                CHECK(std::fabs(z0 - 43.2) < 1e-9 && OvR1Size(z0, 1280) == 55296 && zMax < z0, "%s: 64x on 1280x720: %g of %g", name, zMax, z0);
            CHECK(zMax >= zMaxBefore, "%s: largest zoom %g below the smaller setting's %g", name, zMax, zMaxBefore);
            zMaxBefore = zMax;
        }
        // Worst case for the fit: nothing valid anywhere near (map all invalid but R0's own blocks).
        Synth e;
        e.Init(r.W, r.H, 32, 0);
        for (int by = 300; by < 300 + r.vh / 32 + 1; by++)
            for (int bx = 400; bx < 400 + r.vw / 32 + 1; bx++) e.At(bx, by) = 255;
        OvValidity ve;
        ve.Build(e.Ov());
        int x1 = 0, y1 = 0;
        const double zf = OvZoomForImage(64, r.vw, r.vh, r.W, r.H);
        t0 = std::chrono::steady_clock::now();
        const bool ok = OvFitR1(ve, 400 * 32, 300 * 32, r.vw, r.vh, zf, 0, 0, &x1, &y1);
        printf("  %dx%d %dx%d failing %.3gx fit: %.2f ms\n", r.W, r.H, r.vw, r.vh, zf, Ms(t0));
        CHECK(!ok, "failing fit found something");
    }
}

// ---------------------------------------------------------------------------------------
// Whole-image stops.

// Largest valid block-aligned rect by brute force (pixel area, edges clipped as RectValid sees them).
int64_t NaiveWholeArea(const Synth& s) {
    int64_t best = 0;
    for (int by0 = 0; by0 < s.mh; by0++)
        for (int bx0 = 0; bx0 < s.mw; bx0++)
            for (int by1 = by0; by1 < s.mh; by1++)
                for (int bx1 = bx0; bx1 < s.mw; bx1++) {
                    const int x = bx0 * s.B, y = by0 * s.B;
                    const int w = (bx1 == s.mw - 1 ? s.W : (bx1 + 1) * s.B) - x;
                    const int h = (by1 == s.mh - 1 ? s.H : (by1 + 1) * s.B) - y;
                    if ((int64_t)w * h > best && NaiveValid(s, true, x, y, w, h)) best = (int64_t)w * h;
                }
    return best;
}

// Checks a schedule with whole-image stops every `whole` overviews.
void CheckWholeSchedule(const OvPath& op, const Synth& s, int vw, int vh, int every, double maxZoom, int whole,
                        size_t maxBytes, const char* name, int* nWhole) {
    const OvMap m = s.Ov(true);
    const std::vector<OvStop> stops =
        BuildOverviewSchedule(op, m, vw, vh, every, maxZoom, maxBytes, kOvMaxTextureDim, {}, whole);
    double Z = 0;
    int cx = 0, cy = 0, cw = 0, ch = 0;
    const bool have = OvWholeView(m, vw, vh, kOvMaxZoom, kOvWholeBudgetFactor * maxBytes, kOvMaxTextureDim, &Z, &cx, &cy, &cw, &ch);
    // Without whole stops the schedule is the plain one.
    const std::vector<OvStop> plain = BuildOverviewSchedule(op, m, vw, vh, every, maxZoom, maxBytes, kOvMaxTextureDim);
    if (whole == 0) CHECK(stops.size() == plain.size(), "%s: whole=0 changed the schedule", name);
    int since = 0;
    double prevDist = -1;
    for (const OvStop& st : stops) {
        CHECK(st.dist > prevDist, "%s: stops out of order", name);
        prevDist = st.dist;
        int x = 0, y = 0;
        op.AtPixel(st.dist, &x, &y);
        CHECK(x == st.x0 && y == st.y0, "%s: AtPixel(dist) %d,%d != %d,%d", name, x, y, st.x0, st.y0);
        CHECK(st.passStart < st.dist && st.dist < st.passEnd, "%s: stop not inside its pass", name);
        CHECK(OvLayoutBytes(LayoutFor(st, vw, vh)) <= (st.whole ? kOvWholeBudgetFactor : 1) * maxBytes,
              "%s: layout over budget", name);
        if (!st.whole) {
            since++;
            // A normal stop where a whole one was due: its pass does not run through C (with a
            // pixel to spare) between its stop margins, or the whole view is over the budget.
            if (whole > 0 && have && since >= whole) {
                const OvRow& row = op.rows[(size_t)st.row];
                const int len = row.xb - row.xa, margin = (std::min)(vw, len / 4);
                const bool rowIn = row.y > cy && row.y + vh < cy + ch;
                const bool xIn = (std::max)(row.xa + margin, cx + 1) <= (std::min)(row.xb - margin, cx + cw - vw - 1);
                OvStop t;
                t.whole = true;
                t.zoom = Z;
                t.x0 = st.x0;
                t.y0 = st.y0;
                t.cx = cx;
                t.cy = cy;
                t.cw = cw;
                t.ch = ch;
                const bool overBudget = !OvPlaceWhole(&t, vw, vh) ||
                                        OvLayoutBytes(LayoutFor(t, vw, vh)) > kOvWholeBudgetFactor * maxBytes;
                CHECK(!(rowIn && xIn) || overBudget, "%s: normal stop at row %d where a whole one was due and fits", name,
                      st.row);
            }
            continue;
        }
        ++*nWhole;
        CHECK(whole > 0 && have, "%s: whole stop without the setting", name);
        CHECK(since + 1 >= whole, "%s: whole stop after %d normal ones (every %d)", name, since, whole);
        since = 0;
        CHECK(st.zoom == Z && st.cx == cx && st.cy == cy && st.cw == cw && st.ch == ch, "%s: whole view differs", name);
        CHECK(NaiveValid(s, true, st.cx, st.cy, st.cw, st.ch), "%s: C not valid", name);
        CHECK(st.x0 >= st.cx && st.y0 >= st.cy && st.x0 + vw <= st.cx + st.cw && st.y0 + vh <= st.cy + st.ch,
              "%s: R0 not in C", name);
        const int64_t W1 = OvR1Size(Z, vw), H1 = OvR1Size(Z, vh);
        const double vx = st.x1 + st.hx, vy = st.y1 + st.hy;
        CHECK(st.hx >= 0 && st.hy >= 0 && st.hx + Z * vw <= W1 && st.hy + Z * vh <= H1, "%s: view not in R1", name);
        CHECK(vx <= st.x0 && vy <= st.y0 && vx + Z * vw >= st.x0 + vw && vy + Z * vh >= st.y0 + vh,
              "%s: R0 not in the zoomed-out view", name);
        // V centred on C to within half a pixel, C filling it along one axis (unless cropped).
        CHECK(std::fabs(vx + Z * vw / 2 - (cx + cw / 2.0)) <= 0.5 + 1e-9 &&
                  std::fabs(vy + Z * vh / 2 - (cy + ch / 2.0)) <= 0.5 + 1e-9,
              "%s: view not centred on C", name);
        CHECK(Z * vw >= cw - 1e-6 && Z * vh >= ch - 1e-6 &&
                  (std::fabs(Z * vw - cw) < 1 || std::fabs(Z * vh - ch) < 1),
              "%s: C (%dx%d) not fitted at %gx", name, cw, ch, Z);
        CheckLayout(st, vw, vh, name);
    }
}

void TestWhole() {
    // The largest clean rect against brute force, on small random maps.
    for (int seed = 1; seed <= 40; seed++) {
        Rng rng(seed);
        Synth s;
        s.Init(rng.Int(200, 700), rng.Int(150, 500), 32, 0);
        for (int e = 0; e < 4; e++)
            s.FillEllipse(rng.Int(0, s.W), rng.Int(0, s.H), rng.Int(60, 300), rng.Int(60, 250), 255);
        for (int e = 0; e < 6; e++) s.At(rng.Int(0, s.mw - 1), rng.Int(0, s.mh - 1)) = (uint8_t)(rng.Int(0, 1) * 255);
        int x, y, w, h;
        const bool ok = OvWholeRect(s.Ov(true), &x, &y, &w, &h);
        const int64_t best = NaiveWholeArea(s);
        CHECK(ok == (best > 0) && (int64_t)w * h == best, "seed %d: whole rect %dx%d, brute force area %lld", seed, w, h,
              (long long)best);
        CHECK(!ok || NaiveValid(s, true, x, y, w, h), "seed %d: whole rect not valid", seed);
        CHECK(OvWholeRect(s.Ov(false), &x, &y, &w, &h) && x == 0 && y == 0 && w == s.W && h == s.H,
              "seed %d: without the map, not the whole image", seed);
    }
    // The view: fitted to the screen, cropped where the zoom is capped, none below 1.5x.
    {
        Synth s;
        s.Init(6400, 2000, 32, 255);
        double Z;
        int cx, cy, cw, ch;
        CHECK(OvWholeView(s.Ov(), 320, 180, 64, kOvStageBudget, kOvMaxTextureDim, &Z, &cx, &cy, &cw, &ch) && Z == 20 && cw == 6400 && ch == 2000,
              "wide image: %gx, %dx%d", Z, cw, ch);
        CHECK(OvWholeView(s.Ov(), 320, 180, 8, kOvStageBudget, kOvMaxTextureDim, &Z, &cx, &cy, &cw, &ch) && Z == 8 && cw == 2560 && ch == 1440 &&
                  cx == 1920 && cy == 280,
              "capped: %gx, %dx%d at %d,%d", Z, cw, ch, cx, cy);
        CHECK(!OvWholeView(s.Ov(), 6400, 2000, 64, kOvStageBudget, kOvMaxTextureDim, &Z, &cx, &cy, &cw, &ch), "1x: a whole view");
        // Over the staging budget at the fitted zoom (K = 5 on 7680x2160): lowered until it fits.
        Synth t;
        t.Init(30000, 40000, 32, 255);
        const size_t budget = kOvWholeBudgetFactor * kOvStageBudget;
        CHECK(OvWholeView(t.Ov(), 7680, 2160, 64, budget, kOvMaxTextureDim, &Z, &cx, &cy, &cw, &ch) && Z < 40000.0 / 2160 &&
                  Z > 10 && ch == (int)std::floor(Z * 2160) && cw == 30000,
              "budget: %gx, %dx%d", Z, cw, ch);
        OvStop st;
        st.whole = true;
        st.zoom = Z;
        st.cx = cx;
        st.cy = cy;
        st.cw = cw;
        st.ch = ch;
        st.x0 = cx + (cw - 7680) / 2;
        st.y0 = cy + (ch - 2160) / 2;
        CHECK(OvPlaceWhole(&st, 7680, 2160) && OvLayoutBytes(LayoutFor(st, 7680, 2160)) <= budget, "budget: layout");
        // A long thin band has more area than the square, but cannot hold the view.
        Synth b;
        b.Init(12000, 4000, 32, 0);
        for (int bx = 0; bx < b.mw; bx++)
            for (int by = 0; by < 1000 / 32; by++) b.At(bx, by) = 255;
        for (int bx = 0; bx < 3008 / 32; bx++)
            for (int by = 1024 / 32; by < 4000 / 32; by++) b.At(bx, by) = 255;
        CHECK(OvWholeView(b.Ov(), 1600, 1100, 64, budget, kOvMaxTextureDim, &Z, &cx, &cy, &cw, &ch) && ch > 1100 &&
                  cw >= 1602,
              "band: %dx%d at %d,%d", cw, ch, cx, cy);
    }
    // Schedules on mosaics.
    struct Case {
        const char* name;
        Synth s;
        int vw, vh;
    };
    std::vector<Case> cases;
    {
        Case c{"tilted", {}, 320, 180};
        c.s.Init(4100, 3050, 32, 0);
        c.s.FillRotRect(2050, 1525, 1850, 1300, 4);
        cases.push_back(c);
    }
    {
        Case c{"tall ellipse", {}, 256, 144};
        c.s.Init(3000, 4200, 32, 0);
        c.s.FillEllipse(1500, 2100, 1450, 2050, 255);
        cases.push_back(c);
    }
    {
        Case c{"ellipses", {}, 333, 187};
        c.s.Init(3900, 2900, 32, 0);
        Rng rng(77);
        for (int e = 0; e < 7; e++)
            c.s.FillEllipse(rng.Int(400, 3500), rng.Int(300, 2600), rng.Int(500, 1300), rng.Int(400, 1000), 255);
        cases.push_back(c);
    }
    {
        Case c{"capped", {}, 32, 18};  // the whole image needs ~125x: 64x and a crop
        c.s.Init(4000, 2000, 32, 0);
        c.s.FillRotRect(2000, 1000, 1950, 950, 1);
        cases.push_back(c);
    }
    for (auto& c : cases) {
        PanPath pp;
        pp.Build(c.s.Plan(c.vw, c.vh));
        const OvPath op = FromPan(pp);
        int n = 0;
        for (int every : {1, 3})
            for (int whole : {0, 1, 2, 5})
                for (double mz : {2.0, 8.0}) {
                    char name[96];
                    snprintf(name, sizeof name, "%s every=%d whole=%d zoom=%g", c.name, every, whole, mz);
                    CheckWholeSchedule(op, c.s, c.vw, c.vh, every, mz, whole, kOvStageBudget, name, &n);
                }
        CHECK(n > 0, "%s: no whole-image stops", c.name);
        double Z;
        int cx, cy, cw, ch;
        OvWholeView(c.s.Ov(), c.vw, c.vh, kOvMaxZoom, kOvWholeBudgetFactor * kOvStageBudget, kOvMaxTextureDim, &Z, &cx, &cy, &cw, &ch);
        printf("  %-14s whole %dx%d at (%d,%d), %.3gx: %d whole-image stops (all settings)\n", c.name, cw, ch, cx, cy, Z, n);
    }
    // Real size: the tilted 55320x57844 mosaic on 2560x1440 and on 7680x1440 (strip-limited).
    for (int vw : {2560, 7680}) {
        Synth s;
        s.Init(55320, 57844, 32, 0);
        s.FillRotRect(55320 / 2.0, 57844 / 2.0, 55320 * 0.47, 57844 * 0.46, -2.0);
        PanPath pp;
        pp.Build(s.Plan(vw, 1440));
        const OvPath op = FromPan(pp);
        char name[64];
        snprintf(name, sizeof name, "55320x57844 %dx1440 whole", vw);
        int n = 0;
        const auto t0 = std::chrono::steady_clock::now();
        CheckWholeSchedule(op, s, vw, 1440, 4, 16, 1, kOvStageBudget, name, &n);
        double Z;
        int cx, cy, cw, ch;
        OvWholeView(s.Ov(), vw, 1440, kOvMaxZoom, kOvWholeBudgetFactor * kOvStageBudget, kOvMaxTextureDim, &Z, &cx, &cy, &cw, &ch);
        OvStop t;
        t.whole = true;
        t.zoom = Z;
        t.cx = cx;
        t.cy = cy;
        t.cw = cw;
        t.ch = ch;
        t.x0 = cx + cw / 2;
        t.y0 = cy + ch / 2;
        OvPlaceWhole(&t, vw, 1440);
        printf("  %-34s %dx%d at %.3gx, R1 %lldx%lld, stage %.0f MB: %d whole-image stops (%.0f ms with checks)\n", name,
               cw, ch, Z, (long long)OvR1Size(Z, vw), (long long)OvR1Size(Z, 1440),
               OvLayoutBytes(LayoutFor(t, vw, 1440)) / 1048576.0, n, Ms(t0));
        CHECK(n > 0 && OvR1Size(Z, vw) <= kOvMaxStripWidth, "%s: %d stops", name, n);
    }
}

}  // namespace

int main() {
    TestSrgb();
    TestCascade();
    TestMotion();
    TestValidityAndFit();
    TestZoomGeometry();
    TestLayout();
    TestHoldResample();
    TestPyramid();
    TestPathsAndSchedules();
    TestRealSize();
    TestWhole();
    if (g_fail) {
        printf("overview_test: %d FAILED\n", g_fail);
        return 1;
    }
    printf("overview_test: OK\n");
    return 0;
}
