#include "tour.h"

#include <windows.h>
#include <dwmapi.h>

#include <algorithm>
#include <cmath>

Cadence ChooseCadence(double hz, double speed, bool atLeast) {
    if (!(hz > 1)) hz = 60;
    speed = (std::min)(kMaxSpeed, (std::max)(kMinSpeed, speed));
    if (atLeast) {
        // Not slower than asked (beyond 2%): the highest frame rate within 15% above it.
        Cadence c = ChooseCadence(hz, speed, false);
        if (c.speed >= speed * 0.98) return c;
        for (int n = 1; n <= 2000; n++) {
            const int step = (std::max)(1, (int)std::ceil(speed * n / hz - 1e-9));
            const double s = hz * step / n;
            if (s <= speed * 1.15) return Cadence{step, n, s, hz / n};
        }
        return c;
    }
    // Smoothness first: the highest frame rate (smallest refresh divisor n) whose nearest
    // whole-pixel step gives a speed within 15% of the request; otherwise the closest overall.
    Cadence best;
    double bestErr = 1e9;
    for (int n = 1; n <= 2000; n++) {
        const int step = (std::max)(1, (int)std::lround(speed * n / hz));
        const double s = hz * step / n, err = std::fabs(s - speed) / speed;
        const Cadence c{step, n, s, hz / n};
        if (err <= 0.15) return c;
        if (err < bestErr) {
            bestErr = err;
            best = c;
        }
    }
    return best;
}

double DisplayRefreshHz() {
    DWM_TIMING_INFO ti{};
    ti.cbSize = sizeof(ti);
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    double period = 0;
    if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti)) && ti.qpcRefreshPeriod > 0)
        period = (double)ti.qpcRefreshPeriod / (double)freq.QuadPart;
    if (period < 1.0 / 1000 || period > 1.0 / 10) {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        return EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1
                   ? (double)dm.dmDisplayFrequency
                   : 60.0;
    }
    return 1.0 / period;
}

void PlanTour(const Config& cfg, const PlanParams& base, double hz, Tour* out, TourMemo* memo) {
    if (memo && (memo->viewW != base.viewW || memo->viewH != base.viewH || memo->overlap != cfg.overlap ||
                 memo->skipEmpty != cfg.skipEmpty)) {
        memo->paths.clear();
        memo->viewW = base.viewW;
        memo->viewH = base.viewH;
        memo->overlap = cfg.overlap;
        memo->skipEmpty = cfg.skipEmpty;
    }
    auto build = [&](int rows) -> PanPath {
        if (memo) {
            auto it = memo->paths.find(rows);
            if (it != memo->paths.end()) return it->second;
        }
        PlanParams p = base;
        p.rows = rows;
        p.overlap = cfg.overlap;
        p.skipEmpty = cfg.skipEmpty;
        PanPath path;
        path.Build(p);
        if (memo) memo->paths[rows] = path;
        return path;
    };

    double speed = cfg.speed;
    out->atLeast = false;
    const double budget = cfg.minutesPerImage * 60.0;  // seconds, time mode only
    if (cfg.tour == TourMode::Passes) {
        out->path = build((std::max)(1, cfg.rows));
    } else {
        out->path = build(0);
    }
    double L = out->path.Length();
    double span = L;

    if (cfg.tour == TourMode::Time && budget > 0 && L > 0) {
        const double eff = ChooseCadence(hz, speed).speed;
        if (L / eff > budget) {
            switch (cfg.timeFit) {
            case TimeFit::Passes: {
                // The most passes whose path still fits the time; fewer passes leave wider
                // bands between them unseen. One pass that is still too long is cut short.
                int lo = 1, hi = (std::max)(1, out->path.Passes() - 1);
                PanPath bestPath = build(1);
                if (bestPath.Length() / eff <= budget) {
                    while (lo < hi) {
                        int mid = (lo + hi + 1) / 2;
                        if (build(mid).Length() / eff <= budget) lo = mid;
                        else hi = mid - 1;
                    }
                    bestPath = build(lo);
                }
                out->path = std::move(bestPath);
                L = out->path.Length();
                span = (std::min)(L, std::floor(eff * budget));
                break;
            }
            case TimeFit::Speed: {
                // Fast enough for the whole path to fit (up to the speed limit). The cadence can
                // come out a little slower than asked; the last few pixels are then cut.
                speed = (std::min)(kMaxSpeed, (std::max)(speed, L / budget));
                out->atLeast = true;
                span = (std::min)(L, std::floor(ChooseCadence(hz, speed, true).speed * budget));
                break;
            }
            case TimeFit::Cut:
                span = std::floor(eff * budget);
                break;
            }
        }
    }
    out->speed = speed;
    out->span = (std::max)(0.0, (std::min)(L, span));
    const double eff = ChooseCadence(hz, speed, out->atLeast).speed;
    out->seconds = (std::max)(out->span / eff, cfg.minSecondsPerImage);
}
