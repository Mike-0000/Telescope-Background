// Overview state machine (see overview.h) and --check-overviews.
//
// Positions: the frame loop counts the tour in traveled_ (0..span) and maps it to the path with
// PosAt (tourStart_ + traveled_, wrapping from the path's end to its start). A stop is a path
// distance; TourDistance maps it back to the traveled_ value at which the tour reaches it. A
// stop is a candidate only while its brake start (stop - brake distance) is still ahead of
// traveled_, so a stop at or behind the current position is never played again, also after a
// restart, re-plan or cancel (nothing is remembered: the position decides).
//
// Brake and launch run per display refresh on the overview clock: the refresh index due is
// derived from the clock, and the pixels moved are the telescoping sum of OvBrakeAdvance /
// OvLaunchAdvance over the refreshes passed, so a late or skipped tick never changes where the
// brake ends: it always adds up to exactly the brake distance.
#include "overview.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>

#include "cache.h"
#include "common.h"
#include "planner.h"
#include "renderer.h"
#include "tour.h"

namespace {

// Display refreshes in `seconds` at refresh period `period` (at least 1).
int Refreshes(double seconds, double period) {
    if (!(period > 0)) period = 1.0 / 60;
    const double n = std::floor(seconds / period + 0.5);
    return n < 1 ? 1 : n > 1e6 ? 1000000 : (int)n;
}

// traveled_ value at which a tour starting at path distance tourStart reaches path distance
// dist on a path of length L: the inverse of App::PosAt.
double TourDistance(double dist, double tourStart, double L) {
    const double t = dist - tourStart;
    return t < 0 ? t + L : t;
}

bool SameStop(const OvStop& a, const OvStop& b) {
    return a.dist == b.dist && a.x0 == b.x0 && a.y0 == b.y0 && a.zoom == b.zoom && a.x1 == b.x1 && a.y1 == b.y1 &&
           a.hx == b.hx && a.hy == b.hy && a.whole == b.whole && a.cx == b.cx && a.cy == b.cy && a.cw == b.cw &&
           a.ch == b.ch;
}

}  // namespace

Overview::~Overview() { Shutdown(); }

void Overview::Reset(const Config& cfg, const std::wstring& cachePath, const PanPath& path, int viewW, int viewH,
                     ID3D11Device* device, bool newDevice) {
    Cancel();
    gen_ = 0;
    haveSchedule_ = false;
    stops_.clear();
    stop_ = -1;
    lastTick_ = 0;
    pausedSince_ = -1;
    everyPasses_ = cfg.overviewEveryPasses;
    wholeEvery_ = cfg.overviewWholeEvery;
    zoom_ = cfg.overviewZoom;
    zoomSeconds_ = cfg.overviewZoomSeconds;
    holdSeconds_ = cfg.overviewHoldSeconds;
    viewW_ = viewW;
    viewH_ = viewH;
    cachePath_ = cachePath;
    if (device && (newDevice || device != device_)) {
        if (gpuFailures_) Log(L"Overview: new GPU device; overviews allowed again");
        device_ = device;
        gpuFailures_ = 0;
    }
    maxTextureDim_ = cfg.overview && device ? OverviewGfx::MaxTextureDim(device) : 0;
    enabled_ = maxTextureDim_ > 0 && viewW > 0 && viewH > 0 && !cachePath.empty();
    if (!enabled_) {
        // Switched off, or a software (WARP) device: a worker left from before stops and closes
        // its CacheImage. Only waiting for the renderer's device: the thread is kept (no stop /
        // start churn), the next Reset with a device plans again.
        const bool waitingForDevice = cfg.overview && !device;
        if (worker_.Started() && !waitingForDevice) worker_.Shutdown();
        return;
    }
    OvScheduleParams p;
    p.viewW = viewW;
    p.viewH = viewH;
    p.everyPasses = everyPasses_;
    p.maxZoom = zoom_;
    p.wholeEvery = wholeEvery_;
    p.maxBytes = kOvStageBudget;
    p.maxTextureDim = maxTextureDim_;
    p.skipEmpty = cfg.skipEmpty;
    gen_ = worker_.Plan(cachePath, OvPathFrom(path), p);
}

bool Overview::Poll(double now, bool paused, bool fullscreen) {
    if (!enabled_) return false;
    if (!paused) pausedSince_ = -1;
    else if (pausedSince_ < 0) pausedSince_ = now;
    const bool longPause = paused && now - pausedSince_ > kOvMaxTickGap;
    if (!fullscreen && !longPause) return false;
    if (Active()) {
        Log(L"Overview cancelled: %s", fullscreen ? L"fullscreen app" : L"paused");
        Cancel();
        return true;  // the picture may be zoomed or mid-brake: redraw it at 1:1
    }
    if (stop_ >= 0) {  // a staged (or staging) wide view nobody will see soon
        worker_.Cancel();
        stop_ = -1;
    }
    return false;
}

OverviewStep Overview::Tick(const OverviewHost& host, double now) {
    if (!enabled_) return OverviewStep{};
    const double gap = lastTick_ > 0 ? now - lastTick_ : 0;
    lastTick_ = now;
    if (gap > kOvMaxTickGap) {
        // Asleep, locked or paused for a long time: back to 1:1 and free the memory.
        if (Active()) Log(L"Overview cancelled: no frame for %.0f s", gap);
        Cancel();
    }
    hostN_ = (std::max)(1, host.frameN);
    hostPeriod_ = host.period > 0 ? host.period : 1.0 / 60;
    // Ticks come every refresh while EveryRefresh(), else every frameN-th: a whole beat counts.
    const double dt = (std::min)((std::max)(gap, 0.0), (std::max)(kOvMaxDt, (hostN_ + 1) * hostPeriod_));

    if (host.fullscreen || host.occluded || !host.visible || !host.renderer || host.fading) {
        if (Active()) {
            Log(L"Overview cancelled: %s", host.fullscreen ? L"fullscreen app"
                                           : host.occluded ? L"desktop covered"
                                           : host.fading   ? L"crossfade"
                                                           : L"wallpaper not visible");
            Cancel();
        } else if (stop_ >= 0) {
            worker_.Cancel();  // free a staged wide view nobody would see
            stop_ = -1;
        }
        return OverviewStep{};
    }

    switch (phase_) {
    case OvPhase::Idle: return TickIdle(host);

    case OvPhase::Brake: {
        clock_ += dt;
        const int adv = ProfileAdvance(false);
        if (profileI_ >= profileN_) {  // this advance lands exactly on the stop
            phase_ = OvPhase::Settle;
            clock_ = 0;
            uploaded_ = -1;
        }
        return OverviewStep{true, adv};
    }

    case OvPhase::Settle: {
        // Still at exact 1:1. One GPU step per tick: create the objects, then one level each.
        clock_ += dt;
        Renderer& r = *host.renderer;
        HRESULT hr = S_OK;
        if (!r.Device() || r.Width() != viewW_ || r.Height() != viewH_) {
            hr = E_UNEXPECTED;
        } else if (uploaded_ < 0) {
            hr = gfx_.Init(r.Device(), viewW_, viewH_);
            if (SUCCEEDED(hr)) uploaded_ = 0;
        } else if (uploaded_ <= layout_.K) {
            hr = staged_ && gfx_.SameDevice(r.Device()) ? gfx_.Upload(*staged_, uploaded_) : E_UNEXPECTED;
            if (SUCCEEDED(hr) && ++uploaded_ > layout_.K) staged_.reset();  // on the GPU now
        }
        if (SUCCEEDED(hr) && uploaded_ > layout_.K && !gfx_.Ready()) hr = E_UNEXPECTED;
        if (FAILED(hr)) {
            LeaveZoom(L"GPU setup failed", hr);
            return OverviewStep{true, 0};
        }
        if (uploaded_ > layout_.K && clock_ >= kOvSettleSeconds) {
            // Carry what this tick overshot (at most its dt, also when the uploads ran late).
            clock_ = (std::min)(clock_ - kOvSettleSeconds, dt);
            phase_ = OvPhase::ZoomOut;
        }
        return OverviewStep{true, 0};
    }

    case OvPhase::ZoomOut: {
        clock_ += dt;
        const double zs = zoomSeconds_ > 0 ? zoomSeconds_ : 1;
        if (clock_ >= zs) {
            clock_ -= zs;
            phase_ = OvPhase::Hold;
            SetScale(play_.zoom);  // the hold still: one frame, then nothing until the zoom in
        } else {
            SetScale(OvZoomScale(play_.zoom, clock_ / zs));
        }
        return OverviewStep{true, 0};
    }

    case OvPhase::Hold:
        clock_ += dt;
        SetScale(play_.zoom);
        if (clock_ >= holdSeconds_) {
            clock_ = (std::max)(0.0, clock_ - holdSeconds_);
            phase_ = OvPhase::ZoomIn;
        }
        return OverviewStep{true, 0};

    case OvPhase::ZoomIn: {
        clock_ += dt;
        const double zs = zoomSeconds_ > 0 ? zoomSeconds_ : 1;
        if (clock_ >= zs) {
            // Land: the normal Compose path draws the exact 1:1 view at the stop from this
            // frame on (Zoomed() is false; App::Render redraws in full after a zoomed frame).
            phase_ = OvPhase::Land;
            clock_ -= zs;
            scale_ = 1;
            wantFrame_ = false;
            gfx_.Release();
            staged_.reset();
        } else {
            SetScale(OvZoomScale(play_.zoom, 1 - clock_ / zs));
        }
        return OverviewStep{true, 0};
    }

    case OvPhase::Land: {
        clock_ += dt;
        if (clock_ < kOvLandSeconds) return OverviewStep{true, 0};
        const double carry = clock_ - kOvLandSeconds;
        StartLaunch();
        clock_ = carry;  // the launch's refresh count starts where the landing ended
        return LaunchStep();
    }

    case OvPhase::Launch:
        clock_ += dt;
        return LaunchStep();
    }
    return OverviewStep{};
}

OverviewStep Overview::TickIdle(const OverviewHost& host) {
    if (!haveSchedule_) {
        if (!worker_.Schedule(gen_, &stops_)) return OverviewStep{};
        haveSchedule_ = true;
        Log(L"Overview: %zu stop%s planned", stops_.size(), stops_.size() == 1 ? L"" : L"s");
    }
    if (stops_.empty() || host.paused || host.pathLength <= 0) return OverviewStep{};
    if (Broken()) {  // GPU setup failed twice on this device: no staging, no stops
        if (stop_ >= 0) {
            worker_.Cancel();
            stop_ = -1;
        }
        return OverviewStep{};
    }

    const int frameN = (std::max)(1, host.frameN);
    const int step = (std::max)(1, host.step);
    const double period = host.period > 0 ? host.period : 1.0 / 60;
    const double v = (double)step / frameN;  // cruise pixels per refresh
    const double pxPerSec = v / period;
    const int nB = Refreshes(kOvBrakeSeconds, period), nL = Refreshes(kOvLaunchSeconds, period);
    const int rB = OvBrakeDistance(v, nB);  // decelerating linearly from v to rest
    const int rL = OvBrakeDistance(v, nL);  // the launch mirrors it
    const int rMax = rB + step - 1;         // the brake actually covers rB .. rB + step - 1 px
    const double T = host.traveled;

    // The stop being staged keeps its place while its stage job is queued, running or ready.
    const OvStageState cur = stop_ >= 0 ? worker_.StageState(gen_, stop_) : OvStageState::Idle;
    const int keep =
        cur == OvStageState::Queued || cur == OvStageState::Running || cur == OvStageState::Ready ? stop_ : -1;

    // The next stop whose brake start lies ahead (in tour order, so a wrap is handled).
    int next = -1;
    double tNext = 0;
    for (size_t i = 0; i < stops_.size(); i++) {
        const OvStop& s = stops_[i];
        const double t = TourDistance(s.dist, host.tourStart, host.pathLength);
        if (t - rB < T) continue;                                   // at or behind us: never replayed
        if (t + rL + kOvTailSeconds * pxPerSec > host.span) continue;  // the tour ends too soon after
        // Brake and launch stay on the stop's pass (a cut can sit exactly at passEnd), for any
        // brake length the decision below can pick: otherwise it would be staged in vain.
        if (s.dist - rMax < s.passStart || s.dist + rL >= s.passEnd) continue;
        // Too near to stage in time (closely spaced stops, a slow disk, large zooms): rather than
        // start a read that would be thrown away at the brake (and again at every stop after),
        // leave this one out and let the following stop stage from far enough ahead. Never a stop
        // whose stage is under way or ready. The time only shrinks, so a skipped stop stays skipped.
        if ((int)i != keep && t - rB - T < kOvStageMinLeadShare * OvStageLeadSeconds(s, viewW_, viewH_) * pxPerSec)
            continue;
        if (next < 0 || t < tNext) {
            next = (int)i;
            tNext = t;
        }
    }
    if (stop_ >= 0 && next != stop_) {  // the stop being staged is not the next any more
        worker_.Cancel();
        stop_ = -1;
    }
    if (next < 0) return OverviewStep{};

    const OvStop st = stops_[(size_t)next];
    const double tb = tNext - rB;  // where the brake must begin (>= T)
    const double lead = OvStageLeadSeconds(st, viewW_, viewH_);
    if (tb - T <= lead * pxPerSec) {
        worker_.Stage(gen_, next);  // no-op while queued / running / ready / failed
        stop_ = next;
    }
    if (T + step <= tb) return OverviewStep{};  // the next cruise step does not pass the brake start yet

    // Braking must begin now: from T, covering r = stop - T (rB <= r < rB + step) pixels.
    const double rd = tNext - T, r = std::floor(rd + 0.5);
    const OvStageState state = worker_.StageState(gen_, next);
    std::unique_ptr<OvStaged> staged;
    const wchar_t* why = nullptr;
    if (std::fabs(rd - r) > 1e-6 || std::fabs(host.distance + r - st.dist) > 1e-6 || st.dist - r < st.passStart)
        why = L"the brake does not fit";
    else if (!(staged = worker_.TakeStaged(gen_, next)))
        why = state == OvStageState::Failed ? L"its wide view could not be built" : L"its wide view was not ready";
    else if (!SameStop(staged->stop, st) || staged->layout.K < 1)
        why = L"stale wide view";
    if (why) {
        Log(L"Overview: cruising through stop %d (%s)", next + 1, why);
        worker_.Cancel();
        stop_ = -1;
        return OverviewStep{};
    }

    staged_ = std::move(staged);
    layout_ = staged_->layout;
    play_ = st;
    phase_ = OvPhase::Brake;
    clock_ = 0;
    scale_ = 1;
    wantFrame_ = false;
    uploaded_ = -1;
    profileR_ = (int)r;
    profileN_ = nB;
    profileI_ = 0;
    // The brake takes over from the last cruise step, frameN refreshes ago: this tick is its
    // frameN-th refresh, and with the cruise bias its first advance is exactly one step.
    profileI0_ = (std::min)(frameN, nB);
    profilePeriod_ = period;
    launchR_ = rL;
    launchN_ = nL;
    cruiseStep_ = step;
    cruiseN_ = frameN;
    Log(L"Overview: stop %d of %zu, %.3gx, braking %d px to (%d, %d)", next + 1, stops_.size(), st.zoom, profileR_,
        st.x0, st.y0);
    const int adv = ProfileAdvance(false);
    if (profileI_ >= profileN_) {
        phase_ = OvPhase::Settle;
        clock_ = 0;
    }
    return OverviewStep{true, adv};
}

int Overview::ProfileAdvance(bool launch) {
    const double due = profileI0_ + std::floor(clock_ / profilePeriod_ + 0.5);
    const int i = due >= profileN_ ? profileN_ : (int)due;
    int adv = 0;
    // Telescoping: the refreshes profileI_+1 .. i each counted once, so the advances of the
    // whole phase sum to target(N) - target(0) = profileR_ exactly.
    for (int j = profileI_ + 1; j <= i; j++)
        adv += launch ? OvLaunchAdvance(profileR_, j, profileN_, cruiseStep_, cruiseN_)
                      : OvBrakeAdvance(profileR_, j, profileN_, cruiseStep_, cruiseN_);
    if (i > profileI_) profileI_ = i;
    return adv;
}

void Overview::StartLaunch() {
    phase_ = OvPhase::Launch;
    clock_ = 0;
    profileR_ = launchR_;
    profileN_ = (std::max)(1, launchN_);
    profileI_ = 0;
    profileI0_ = 1;
}

OverviewStep Overview::LaunchStep() {
    const int adv = ProfileAdvance(true);
    if (profileI_ >= profileN_) {
        // Back at cruise speed. The launch (the biased brake mirrored) moves its pixels on the
        // refreshes N + 1 - k * cruiseN_, so the first cruise step belongs on refresh N + 1:
        // the next tick, one refresh on, pans by step_ again.
        phase_ = OvPhase::Idle;
        clock_ = 0;
        stop_ = -1;
        play_ = OvStop{};
        layout_ = OvLayout{};
        profileR_ = profileN_ = profileI_ = profileI0_ = 0;
    }
    return OverviewStep{true, adv};
}

void Overview::LeaveZoom(const wchar_t* why, HRESULT hr) {
    Log(L"Overview: %s (%08lx); back to 1:1", why, (unsigned long)hr);
    if (++gpuFailures_ == kOvMaxGpuFailures)
        Log(L"Overview: off on this GPU device after %d failures (until the device changes)", gpuFailures_);
    gfx_.Release();
    staged_.reset();
    scale_ = 1;
    wantFrame_ = false;
    uploaded_ = -1;
    StartLaunch();  // the view is at rest on the stop: accelerate back, as after a landing
}

void Overview::SetScale(double s) {
    if (s != scale_) {
        scale_ = s;
        wantFrame_ = true;
    }
}

bool Overview::Active() const { return phase_ != OvPhase::Idle; }

bool Overview::EveryRefresh() const {
    // Still phases tick at the loop's frameN cadence (Tick counts a whole beat of dt). Two
    // beats before such a phase ends, ticks go back to every refresh: App::ScheduleNextFrame
    // asks before the tick that ends the phase, so that tick is then followed one refresh
    // later and the next phase (zoom, launch) starts on the next vblank.
    const double ahead = 2.0 * hostN_ * hostPeriod_;
    switch (phase_) {
    case OvPhase::Idle: return false;
    case OvPhase::Settle: return uploaded_ <= layout_.K || clock_ + ahead >= kOvSettleSeconds;  // uploads: 1 per tick
    case OvPhase::Hold: return clock_ + ahead >= holdSeconds_;  // its one frame came with the zoom out's last tick
    case OvPhase::Land: return clock_ + ahead >= kOvLandSeconds;  // its frame came with the zoom in's last tick
    case OvPhase::Brake:
    case OvPhase::ZoomOut:
    case OvPhase::ZoomIn:
    case OvPhase::Launch: return true;
    }
    return true;
}

bool Overview::Zoomed() const {
    return phase_ == OvPhase::ZoomOut || phase_ == OvPhase::Hold || phase_ == OvPhase::ZoomIn;
}

bool Overview::WantsFrame() const { return wantFrame_ && Zoomed(); }

HRESULT Overview::Draw(Renderer& renderer) {
    if (!Zoomed()) return E_UNEXPECTED;
    if (!gfx_.SameDevice(renderer.Device()) || !gfx_.Ready() || renderer.Width() != viewW_ ||
        renderer.Height() != viewH_) {
        LeaveZoom(L"renderer changed", DXGI_ERROR_DEVICE_REMOVED);
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    const OvFrame f = FrameAt(play_, layout_, viewW_, viewH_, scale_);
    const HRESULT hr = renderer.DrawExternal([this, &f](ID3D11DeviceContext* ctx, ID3D11Texture2D* back) {
        return f.hold ? gfx_.CopyHold(ctx, back) : gfx_.Render(ctx, back, f);
    });
    if (FAILED(hr)) {
        LeaveZoom(L"drawing failed", hr);
        return hr;
    }
    wantFrame_ = false;
    return hr;
}

void Overview::Cancel() {
    phase_ = OvPhase::Idle;
    clock_ = 0;
    profileR_ = profileN_ = profileI_ = profileI0_ = 0;
    uploaded_ = -1;
    scale_ = 1;
    wantFrame_ = false;
    staged_.reset();
    layout_ = OvLayout{};
    play_ = OvStop{};
    stop_ = -1;
    gfx_.Release();
    worker_.Cancel();
}

void Overview::Shutdown() {
    Cancel();
    worker_.Shutdown();
    enabled_ = false;
    haveSchedule_ = false;
    stops_.clear();
}

const wchar_t* Overview::StatusName() const {
    if (!enabled_ || (phase_ == OvPhase::Idle && Broken())) return L"off";
    switch (phase_) {
    case OvPhase::Idle: return L"idle";
    case OvPhase::Brake: return L"brake";
    case OvPhase::Settle: return L"settle";
    case OvPhase::ZoomOut: return L"zoom_out";
    case OvPhase::Hold: return L"hold";
    case OvPhase::ZoomIn: return L"zoom_in";
    case OvPhase::Land: return L"land";
    case OvPhase::Launch: return L"launch";
    }
    return L"idle";
}

double OvStageReadBytes(const OvStop& stop, int viewW, int viewH) {
    const int64_t W1 = OvR1Size(stop.zoom, viewW), H1 = OvR1Size(stop.zoom, viewH);
    int64_t x0 = stop.x1, y0 = stop.y1, x1 = x0 + W1, y1 = y0 + H1;  // the image pixels read
    if (stop.whole) {  // only R1 ∩ C
        x0 = (std::max)(x0, (int64_t)stop.cx);
        y0 = (std::max)(y0, (int64_t)stop.cy);
        x1 = (std::min)(x1, (int64_t)stop.cx + stop.cw);
        y1 = (std::min)(y1, (int64_t)stop.cy + stop.ch);
    }
    if (W1 <= 0 || H1 <= 0 || x0 < 0 || y0 < 0 || x1 <= x0 || y1 <= y0) return 0;
    const int64_t T = TILE;
    const int64_t nx = (x1 - 1) / T - x0 / T + 1, ny = (y1 - 1) / T - y0 / T + 1;
    return (double)nx * (double)ny * (double)TILE_BYTES;
}

double OvStageLeadSeconds(const OvStop& stop, int viewW, int viewH) {
    return kOvStageLeadSeconds + OvStageReadBytes(stop, viewW, viewH) / kOvStageReadRate;
}

OvPath OvPathFrom(const PanPath& path) {
    OvPath out;
    out.points.resize(path.Points());
    for (size_t i = 0; i < out.points.size(); i++) {
        OvPoint& p = out.points[i];
        path.Point(i, &p.x, &p.y, &p.jump, &p.dist);
    }
    out.rows.reserve(path.Rows().size());
    for (const auto& r : path.Rows()) out.rows.push_back(OvRow{r.y, r.xa, r.xb});
    return out;
}

// ---------------------------------------------------------------------------------------
// --check-overviews [W H]

int CheckOverviews(int argc, wchar_t** argv, const std::vector<std::wstring>& sources) {
    Config cfg = LoadConfig();
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    // [W H] [--zoom Z]: --zoom stands in for config.ini's overview_zoom (nothing is written).
    int sizes = 0;
    bool zoomGiven = false, wholeGiven = false;
    for (int i = 2; i < argc; i++) {
        const std::wstring a = argv[i];
        if (a == L"--zoom") {
            std::wstring z = i + 1 < argc ? argv[++i] : L"";
            for (wchar_t& ch : z)
                if (ch == L',') {  // a decimal comma, as config.ini accepts
                    ch = L'.';
                    break;
                }
            wchar_t* end = nullptr;
            const double v = z.empty() ? 0 : wcstod(z.c_str(), &end);
            if (z.empty() || *end != 0 || !(v >= kOvMinZoom && v <= kOvMaxZoom)) {
                printf("--zoom needs a zoom from %g to %g, not \"%ls\"\n", kOvMinZoom, kOvMaxZoom, z.c_str());
                return 1;
            }
            cfg.overviewZoom = v;
            zoomGiven = true;
        } else if (a == L"--whole") {
            const std::wstring n = i + 1 < argc ? argv[++i] : L"";
            wchar_t* end = nullptr;
            const long v = n.empty() ? -1 : wcstol(n.c_str(), &end, 10);
            if (n.empty() || *end != 0 || v < 0 || v > 64) {
                printf("--whole needs a number from 0 to 64, not \"%ls\"\n", n.c_str());
                return 1;
            }
            cfg.overviewWholeEvery = (int)v;
            wholeGiven = true;
        } else if (sizes < 2) {
            (sizes++ == 0 ? vw : vh) = _wtoi(a.c_str());
        } else {
            printf("Unexpected argument \"%ls\" (usage: --check-overviews [W H] [--zoom Z] [--whole N])\n", a.c_str());
            return 1;
        }
    }
    if (sizes == 1) {
        printf("Give both the view's width and height (usage: --check-overviews [W H] [--zoom Z] [--whole N])\n");
        return 1;
    }
    if (vw <= 0 || vh <= 0) {
        printf("Bad view size %dx%d\n", vw, vh);
        return 1;
    }
    const double hz = DisplayRefreshHz();
    printf("View %dx%d at %.2f Hz; overview=%d, every %d passes, zoom %gx%s, whole image every %d%s, zoom %.1f s, "
           "hold %.1f s%s\n",
           vw, vh, hz, cfg.overview ? 1 : 0, cfg.overviewEveryPasses, cfg.overviewZoom, zoomGiven ? " (--zoom)" : "",
           cfg.overviewWholeEvery, wholeGiven ? " (--whole)" : "", cfg.overviewZoomSeconds, cfg.overviewHoldSeconds,
           cfg.overview ? "" : " (off in config.ini: checking the plan anyway)");
    int failures = 0;
    for (const auto& src : sources) {
        const std::string name = WideToUtf8(FileNameOf(src));
        const std::wstring cp = CachePathFor(cfg.cacheDir, src);
        CacheImage c;
        std::string err;
        if (!CacheIsValid(cp, src) || !c.Open(cp, &err)) {
            printf("%s: not prepared\n", name.c_str());
            continue;
        }
        // The path exactly as the wallpaper plans it (App::PlanFor + PlanTour).
        PlanParams pp;
        pp.imageW = (int)c.Width();
        pp.imageH = (int)c.Height();
        pp.viewW = vw;
        pp.viewH = vh;
        pp.map = c.Map().data();
        pp.mapW = (int)c.MapW();
        pp.mapH = (int)c.MapH();
        pp.mapBlock = MAP_BLOCK;
        pp.overlap = cfg.overlap;
        pp.skipEmpty = cfg.skipEmpty;
        Tour t;
        PlanTour(cfg, pp, hz, &t);
        const PanPath& path = t.path;

        OvMap m;
        m.map = c.Map().empty() ? nullptr : c.Map().data();
        m.mapW = (int)c.MapW();
        m.mapH = (int)c.MapH();
        m.block = (int)MAP_BLOCK;
        m.imageW = (int)c.Width();
        m.imageH = (int)c.Height();
        m.skipEmpty = cfg.skipEmpty;
        const OvPath op = OvPathFrom(path);
        const std::vector<OvStop> stops =
            BuildOverviewSchedule(op, m, vw, vh, cfg.overviewEveryPasses, cfg.overviewZoom, kOvStageBudget, kOvMaxTextureDim,
                                  {}, cfg.overviewWholeEvery);

        // Brake / launch at this image's cruise speed (as Overview::TickIdle computes them).
        const Cadence cad = ChooseCadence(hz, t.speed, t.atLeast);
        const double period = 1.0 / hz, v = (double)cad.step / (std::max)(1, cad.n);
        const int rB = OvBrakeDistance(v, Refreshes(kOvBrakeSeconds, period));
        const int rL = OvBrakeDistance(v, Refreshes(kOvLaunchSeconds, period));

        // Independent checks: the raw validity map (not OvValidity) and PanPath itself.
        const int W = (int)c.Width(), H = (int)c.Height(), B = (int)MAP_BLOCK;
        const int mw = (int)c.MapW(), mh = (int)c.MapH();
        const bool useMap = cfg.skipEmpty && !c.Map().empty() && mw > 0 && mh > 0;
        int bad = 0, atSetting = 0, playable = 0, prevBlock = -1, largest = -1, nWhole = 0, firstWhole = -1;
        double prevDist = -1, zMin = 0, zMax = 0, leadMax = 0;
        size_t maxBytes = 0;
        for (size_t i = 0; i < stops.size(); i++) {
            const OvStop& s = stops[i];
            std::string why;
            const double Z = s.zoom;
            if (!(Z >= kOvMinZoom && Z <= kOvMaxZoom)) why += " zoom";
            if (Z > cfg.overviewZoom && !s.whole) why += " zoom>setting";
            const long long W1 = OvR1Size(Z, vw), H1 = OvR1Size(Z, vh);
            if (W1 < Z * vw || H1 < Z * vh) why += " R1-smaller-than-zoom";
            // A whole-image stop: C (not R1) lies in the image and on valid blocks, and holds R0.
            const long long ax = s.whole ? s.cx : s.x1, ay = s.whole ? s.cy : s.y1;
            const long long aw = s.whole ? s.cw : W1, ah = s.whole ? s.ch : H1;
            if (ax < 0 || ay < 0 || aw <= 0 || ah <= 0 || ax + aw > W || ay + ah > H)
                why += s.whole ? " C-outside-image" : " R1-outside-image";
            if (s.whole && (s.x0 < s.cx || s.y0 < s.cy || s.x0 + vw > s.cx + s.cw || s.y0 + vh > s.cy + s.ch))
                why += " R0-not-in-C";
            if (W1 > kOvMaxStripWidth) why += " strip-too-big";
            // R0 inside the zoomed-out view (x1 + hx, y1 + hy, Z*vw, Z*vh), which lies inside R1.
            const double vx = s.x1 + s.hx, vy = s.y1 + s.hy;
            if (!(s.hx >= 0 && s.hy >= 0 && s.hx + Z * vw <= W1 && s.hy + Z * vh <= H1)) why += " view-not-in-R1";
            const double e = 1e-6;  // vx + Z*vw is a sum of doubles
            if (s.x0 < vx - e || s.y0 < vy - e || s.x0 + vw > vx + Z * vw + e || s.y0 + vh > vy + Z * vh + e)
                why += " R0-not-in-view";
            if (useMap && why.empty()) {
                const int bx0 = (int)(ax / B), by0 = (int)(ay / B);
                const int bx1 = (std::min)((int)((ax + aw - 1) / B), mw - 1);
                const int by1 = (std::min)((int)((ay + ah - 1) / B), mh - 1);
                long long invalid = 0;
                for (int by = by0; by <= by1; by++)
                    for (int bx = bx0; bx <= bx1; bx++) invalid += c.Map()[(size_t)by * mw + bx] < 128;
                if (invalid) why += " " + std::to_string(invalid) + "-invalid-blocks";
            }
            if (!(s.passStart < s.dist && s.dist < s.passEnd)) why += " not-mid-pass";
            int x = 0, y = 0;
            path.AtPixel(s.dist, &x, &y);
            if (x != s.x0 || y != s.y0) why += " AtPixel(" + std::to_string(x) + "," + std::to_string(y) + ")";
            if (s.passEnd - s.passStart >= 2) {
                int xa, ya, xb, yb;
                path.AtPixel(s.passStart + 1, &xa, &ya);
                path.AtPixel(s.passEnd - 1, &xb, &yb);
                if (ya != s.y0 || yb != s.y0) why += " pass-not-horizontal";
            }
            if (path.CrossesJump(s.passStart, s.passEnd - 0.5)) why += " jump-in-pass";
            if (s.dist <= prevDist || s.block <= prevBlock) why += " order";
            const OvLayout lay = LayoutFor(s, vw, vh);
            const size_t bytes = OvLayoutBytes(lay);
            if (bytes > (s.whole ? kOvWholeBudgetFactor : 1) * kOvStageBudget || OvLayoutMaxDim(lay) > kOvMaxTextureDim)
                why += " stage-too-big";
            maxBytes = (std::max)(maxBytes, bytes);
            prevDist = s.dist;
            prevBlock = s.block;
            if (s.whole) {
                if (nWhole++ == 0) firstWhole = (int)i;
            } else {
                if (Z == (std::min)(cfg.overviewZoom, kOvMaxZoom)) atSetting++;
                zMin = largest < 0 ? Z : (std::min)(zMin, Z);
                if (largest < 0 || Z > zMax) largest = (int)i;
                zMax = (std::max)(zMax, Z);
            }
            leadMax = (std::max)(leadMax, OvStageLeadSeconds(s, vw, vh));
            if (s.dist - (rB + cad.step - 1) >= s.passStart && s.dist + rL < s.passEnd) playable++;  // as TickIdle
            if (!why.empty()) {
                bad++;
                printf("  %s stop %zu (block %d, row %d, %.3gx) at %.0f px:%s\n", name.c_str(), i + 1, s.block, s.row, Z,
                       s.dist, why.c_str());
            }
        }
        const int passes = (int)path.Rows().size();
        const int every = (std::max)(1, (std::min)(cfg.overviewEveryPasses, passes));
        const int blocks = passes > 0 ? passes / every : 0;
        // The largest zoom this image allows on this view (as the plan starts from it).
        const double zImage = OvZoomForImage(kOvMaxZoom, vw, vh, (std::min)(W, kOvMaxStripWidth), H);
        printf("%-34s %dx%d, allows up to %.3gx; %d passes, %d blocks: %zu overviews", name.c_str(), W, H, zImage, passes,
               blocks, stops.size());
        if (largest >= 0)
            printf(", %d at %.3g-%.3gx (%d at the setting %gx)", (int)stops.size() - nWhole, zMin, zMax, atSetting,
                   (std::min)(cfg.overviewZoom, kOvMaxZoom));
        if (nWhole)
            printf(", %d of the whole image", nWhole);
        printf(", %d blocks without\n", blocks - (int)stops.size());
        if (firstWhole >= 0) {
            const OvStop& s = stops[(size_t)firstWhole];
            printf("  whole image (%.3gx): %dx%d at (%d,%d), %.0f%% of the image, on screen %.0fx%.0f; reads %.2f GB, "
                   "staging starts %.0f s ahead\n",
                   s.zoom, s.cw, s.ch, s.cx, s.cy, 100.0 * s.cw * s.ch / ((double)W * H), s.cw / s.zoom, s.ch / s.zoom,
                   OvStageReadBytes(s, vw, vh) / 1073741824.0, OvStageLeadSeconds(s, vw, vh));
        } else if (cfg.overviewWholeEvery > 0) {
            double z = 0;
            int cx = 0, cy = 0, cw = 0, ch = 0;
            if (!OvWholeView(m, vw, vh, kOvMaxZoom, kOvWholeBudgetFactor * kOvStageBudget, kOvMaxTextureDim, &z, &cx, &cy,
                             &cw, &ch))
                printf("  no whole-image view: no clean rectangle holds the screen, or it is under %gx the screen\n",
                       kOvMinZoom);
            else
                printf("  no whole-image view: no stop's pass runs through its %dx%d rectangle at (%d,%d) at %.3gx\n",
                       cw, ch, cx, cy, z);
        }
        if (largest >= 0) {
            const OvStop& s = stops[(size_t)largest];
            printf("  largest stop (%.3gx): reads %.2f GB before the overview, staging starts %.0f s ahead "
                   "(up to %.0f s for any stop); largest stage %.0f MB; brake/launch fit %d of %zu at %.1f px/s; "
                   "%d failed checks\n",
                   s.zoom, OvStageReadBytes(s, vw, vh) / 1073741824.0, OvStageLeadSeconds(s, vw, vh), leadMax,
                   maxBytes / 1048576.0, playable, stops.size(), cad.speed, bad);
        }
        // Why a block has no overview: its pass, whether the smallest zoom fits anywhere along
        // it, and how far the valid area reaches around R0 at the block's preferred spot.
        OvValidity val;
        val.Build(m);
        for (int g = 0, si = 0; g < blocks; g++) {
            while (si < (int)stops.size() && stops[(size_t)si].block < g) si++;
            if (si < (int)stops.size() && stops[(size_t)si].block == g) continue;
            const int r = (g + 1) * every - 1;
            if (r >= (int)op.rows.size()) continue;
            const OvRow& row = op.rows[(size_t)r];
            const int len = row.xb - row.xa, margin = (std::min)(vw, len / 4);
            printf("  block %d without an overview: pass %d at y %d, x %d-%d", g + 1, r + 1, row.y, row.xa, row.xb);
            if (margin < 1) {
                printf(", too short for a stop\n");
                continue;
            }
            const int x0 = (std::max)(row.xa + margin,
                                      (std::min)(row.xb - margin, row.xa + (int)std::floor(OvStopFraction(g) * len + 0.5)));
            int fitsFrom = -1, fitsTo = -1, fx = 0, fy = 0;
            const int step = (std::max)(1, len / 512);
            for (int x = row.xa; x <= row.xb; x += step)
                if (OvFitR1(val, x, row.y, vw, vh, kOvMinZoom, x, row.y, &fx, &fy)) {
                    if (fitsFrom < 0) fitsFrom = x;
                    fitsTo = x;
                }
            if (fitsFrom < 0)
                printf("; %gx fits nowhere along it", kOvMinZoom);
            else
                printf("; %gx fits only at x %d-%d, away from its stop spots (x %d-%d)", kOvMinZoom, fitsFrom, fitsTo,
                       row.xa + margin, row.xb - margin);
            // Valid reach around R0 at the preferred spot (each found by halving: validity
            // only shrinks as a rect grows).
            auto reach = [&](int most, const std::function<bool(int)>& ok) {
                int lo = 0, hi = (std::max)(0, most);
                if (!ok(0)) return -1;
                while (lo < hi) {
                    const int mid = lo + (hi - lo + 1) / 2;
                    if (ok(mid)) lo = mid;
                    else hi = mid - 1;
                }
                return lo;
            };
            const int up = reach(row.y, [&](int a) { return val.RectValid(x0, row.y - a, vw, vh + a); });
            const int down = reach(H - row.y - vh, [&](int a) { return val.RectValid(x0, row.y, vw, vh + a); });
            const int left = reach(x0, [&](int a) { return val.RectValid(x0 - a, row.y, vw + a, vh); });
            const int right = reach(W - x0 - vw, [&](int a) { return val.RectValid(x0, row.y, vw + a, vh); });
            printf("; at x %d the image's valid area reaches %d px above the view, %d below, %d left, %d right (%gx needs "
                   "%lld more in height and %lld in width)\n",
                   x0, up, down, left, right, kOvMinZoom, (long long)OvR1Size(kOvMinZoom, vh) - vh,
                   (long long)OvR1Size(kOvMinZoom, vw) - vw);
        }
        if (bad) failures++;
    }
    printf(failures ? "FAIL\n" : "PASS\n");
    return failures ? 1 : 0;
}
