// Overview state machine. Every overview_every_passes passes the pan brakes to rest mid-row,
// the camera zooms out to overview_zoom (framing the passes just toured), holds, zooms back in
// to the identical pixel, and the pan launches back to speed:
//   Brake 1.5 s > Settle 0.8 s > ZoomOut > Hold > ZoomIn > Land 0.6 s > Launch 1.5 s
// The tour position (traveled_, distance_) stands still from the brake's last pixel to the
// launch's first, so the planner never notices. Stops are stateless (positions on the path):
// nothing is added to state.ini.
//
// With overview = 0 nothing changes: Reset starts no thread, Tick returns {owns = false} on its
// first line, Active/EveryRefresh/Zoomed/WantsFrame are false and no D3D object is created.
#pragma once
#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "config.h"
#include "overview_plan.h"
#include "overview_render.h"
#include "overview_stage.h"

class PanPath;
class Renderer;

// Phase timing and staging (code constants; the zoom and hold times are settings).
constexpr double kOvBrakeSeconds = 1.5;
constexpr double kOvSettleSeconds = 0.8;
constexpr double kOvLandSeconds = 0.6;
constexpr double kOvLaunchSeconds = 1.5;
constexpr double kOvStageLeadSeconds = 20;    // stage job starts this long before the brake,
constexpr double kOvStageReadRate = 60.0 * (1 << 20);  // plus its R1 tile bytes at 60 MB/s (OvStageLeadSeconds)
constexpr double kOvStageMinLeadShare = 0.5;  // a stop not yet staging is skipped when its brake is nearer than
                                              // this share of its lead (60 MB/s is pessimistic on SSDs)
constexpr double kOvTailSeconds = 30;         // no overview whose launch ends this close to the tour's end
constexpr double kOvMaxTickGap = 30;          // a longer gap between ticks (or pause) cancels and frees memory
constexpr double kOvMaxDt = 0.1;              // overview clock step per tick, at most (or frameN + 1 refreshes)
constexpr int kOvMaxGpuFailures = 2;          // GPU setup / draw failures before overviews stop on this device

enum class OvPhase { Idle, Brake, Settle, ZoomOut, Hold, ZoomIn, Land, Launch };

// What the frame loop tells the overview each tick (filled from App members; nothing kept).
struct OverviewHost {
    double traveled = 0;         // App::traveled_: distance travelled on this tour, px
    double span = 0;             // cur_.span: the tour's length, px
    double tourStart = 0;        // App::tourStart_: path distance where the tour starts
    double distance = 0;         // App::distance_: current path distance (= PosAt(traveled)), px
    double pathLength = 0;       // cur_.path.Length()
    int step = 1;                // App::step_: cruise pixels per pan frame
    int frameN = 1;              // App::frameN_: display refreshes per pan frame
    double period = 1.0 / 60;    // App::period_: display refresh period, s
    bool visible = false;        // wallpaper attached and renderer ready
    bool paused = false;         // App::Paused()
    bool fullscreen = false;     // a fullscreen app runs (drawing paused): cancel at once
    bool occluded = false;       // the last Present was DXGI_STATUS_OCCLUDED: cancel at once
    bool fading = false;         // a crossfade is running: no overview starts
    Renderer* renderer = nullptr;  // used during the call only (device check, uploads)
};

// Result of Overview::Tick.
struct OverviewStep {
    bool owns = false;  // true: the overview moves the pan this frame; use advance, not step_
    int advance = 0;    // whole pixels to add to traveled_ (0 while standing still)
};

class Overview {
public:
    Overview() = default;
    ~Overview();  // Shutdown()
    Overview(const Overview&) = delete;
    Overview& operator=(const Overview&) = delete;

    // Re-arms for a newly loaded or re-planned image (App::OverviewRearm: after Load,
    // ReplanCurrent, ReloadConfig, StartTransition, a new renderer device). Cancels any
    // overview in progress (the picture is back at 1:1 at once), copies the five settings,
    // converts path (OvPathFrom) and asks the worker for the schedule of cachePath, with the
    // texture limit of device (OverviewGfx::MaxTextureDim, asked only when cfg.overview is on).
    // cfg.overview false or a WARP device: off, no thread (a worker from before is stopped), no
    // memory, no GPU objects. device null (the renderer is not ready yet): off until the next
    // Reset with a device, but a worker thread is kept. newDevice (or a device other than the
    // last one) clears the GPU-failure count (kOvMaxGpuFailures).
    void Reset(const Config& cfg, const std::wstring& cachePath, const PanPath& path, int viewW, int viewH,
               ID3D11Device* device, bool newDevice = false);
    // Call in place of the pan advance on every frame the loop would pan (every refresh while
    // EveryRefresh()). owns = false: advance by step_ as usual. Requests staging ahead of the
    // next stop, starts the brake only when the stage is ready, runs the phases on its own
    // clock (dt clamped to max(kOvMaxDt, frameN + 1 refreshes); a gap over kOvMaxTickGap
    // cancels) and cancels when the host reports fullscreen or occluded.
    OverviewStep Tick(const OverviewHost& host, double now);
    // Call on every App::Tick, animating or not (cheap). Cancels at once while a fullscreen app
    // runs, and once the pan has been paused for kOvMaxTickGap: frees staged memory (also a
    // staged wide view not played yet) and VRAM. True if an overview in progress was
    // cancelled: the picture must be redrawn at 1:1. With overview off: false, nothing done.
    bool Poll(double now, bool paused, bool fullscreen);

    bool Active() const;        // an overview is in progress (Brake..Launch)
    // The loop must tick on every display refresh (not every frameN_-th): during Brake, ZoomOut,
    // ZoomIn and Launch, during Settle while uploading, and in the last two frameN beats of
    // Settle, Hold and Land, so that the next phase starts on the next refresh.
    bool EveryRefresh() const;
    bool Zoomed() const;        // the picture is not the 1:1 view: Render must call Draw, not Renderer::Draw
    bool WantsFrame() const;    // a new zoomed frame must be presented this tick

    // Draws the current zoomed frame (Render through OverviewGfx, or CopyHold) and presents it
    // via the renderer's external-draw hook. Fails if the renderer's device is not the one the
    // stage was uploaded to, or drawing fails: the overview then leaves the zoom at once (GPU
    // objects released, Zoomed() false) and launches the pan back to speed from the stop, and
    // the caller draws the normal way (the exact 1:1 view).
    HRESULT Draw(Renderer& renderer);
    // Hard cancel (image change, fullscreen app, device loss): back to 1:1 at the current
    // position at once, frees staged memory and VRAM. Keeps the schedule and the worker thread.
    void Cancel();
    // Cancel, stop the worker thread, release everything. Call before Renderer::Shutdown.
    void Shutdown();

    OvPhase Phase() const { return phase_; }
    // For status.ini's `overview` key: "off" (also: no device yet, or stopped after GPU
    // failures), "idle", "brake", "settle", "zoom_out", "hold", "zoom_in", "land" or "launch".
    const wchar_t* StatusName() const;

private:
    OverviewStep TickIdle(const OverviewHost& host);  // stop selection, staging, brake start
    int ProfileAdvance(bool launch);  // brake / launch pixels due by the current refresh
    OverviewStep LaunchStep();        // ProfileAdvance(true), back to Idle at the launch's end
    void StartLaunch();               // from rest at the stop
    void LeaveZoom(const wchar_t* why, HRESULT hr);  // GPU failure: release, 1:1 at once, launch
    void SetScale(double s);

    bool Broken() const { return gpuFailures_ >= kOvMaxGpuFailures; }

    // Settings (from Reset).
    bool enabled_ = false;
    int everyPasses_ = 4;
    int wholeEvery_ = 0;
    double zoom_ = 4;
    double zoomSeconds_ = 6, holdSeconds_ = 8;
    int viewW_ = 0, viewH_ = 0, maxTextureDim_ = 0;
    std::wstring cachePath_;
    ID3D11Device* device_ = nullptr;  // identity only (no reference): the device of the last Reset
    int gpuFailures_ = 0;             // LeaveZoom calls on device_; kOvMaxGpuFailures = off
    double pausedSince_ = -1;         // Poll: when the current pause began; -1 = not paused

    OverviewWorker worker_;
    OverviewGfx gfx_;
    uint64_t gen_ = 0;             // worker generation of the current schedule
    bool haveSchedule_ = false;
    std::vector<OvStop> stops_;
    int stop_ = -1;                // stop being staged or played, index into stops_; -1 = none
    std::unique_ptr<OvStaged> staged_;  // taken from the worker at the brake's start, freed once uploaded
    OvLayout layout_;
    OvStop play_;                  // the stop being played (copy of stops_[stop_])

    OvPhase phase_ = OvPhase::Idle;
    double clock_ = 0;             // seconds into the current phase (animation ticks only)
    double lastTick_ = 0;
    int profileR_ = 0, profileN_ = 0, profileI_ = 0;  // brake / launch: pixels, refreshes, done
    int profileI0_ = 0;            // refresh index due on the phase's first tick
    double profilePeriod_ = 1.0 / 60;  // refresh period at the brake's start
    int launchR_ = 0, launchN_ = 0;    // launch pixels and refreshes (from the brake's start)
    int cruiseStep_ = 1, cruiseN_ = 1; // cruise cadence at the brake's start: step px every cruiseN_ refreshes
    int hostN_ = 1;                    // the loop's frameN and refresh period at the last Tick
    double hostPeriod_ = 1.0 / 60;
    int uploaded_ = -1;            // Settle: -1 = GPU objects not created yet, else levels uploaded
    double scale_ = 1;             // current view scale
    bool wantFrame_ = false;
};

// The pan path as plain data for the plan (PanPath::Points/Point and PanPath::Rows).
OvPath OvPathFrom(const PanPath& path);

// Bytes of the cache tiles a stop's stage job reads (R1 rounded out to whole tiles), and the
// lead it gets: the stage job starts kOvStageLeadSeconds + bytes / kOvStageReadRate before the
// brake (about 23 s at 4x, 67 s at 16x and 104 s at 21.6x, the most a 55320-wide image allows,
// on 2560x1440). If staging is still not ready at the brake, the pan cruises through that stop;
// a stop too near to stage in time is skipped (kOvStageMinLeadShare).
double OvStageReadBytes(const OvStop& stop, int viewW, int viewH);
double OvStageLeadSeconds(const OvStop& stop, int viewW, int viewH);

// --check-overviews [W H] [--zoom Z]: plans the overviews of every prepared image for a W x H view
// (default: the virtual screen) with the settings in config.ini (--zoom Z in place of
// overview_zoom) and independently re-checks each R1 against the validity map (inside the
// image, valid blocks only, contains R0, stop mid-row with AtPixel(dist) == (x0, y0)), like
// --check-paths. Per image it prints the size, the largest zoom the image allows, the zooms
// the stops got and, for the largest, the disk read and staging lead, and for each block
// without an overview, why (where the smallest zoom fits along its pass, and how far the valid
// area reaches around the view at its stop). Reads caches and config.ini, writes nothing.
// argv as in wWinMain (argv[1] = "--check-overviews"); sources = the image list
// (main.cpp's ListSources(cfg.imagesDir, cfg.cacheDir)). Returns 0 if every check passed.
int CheckOverviews(int argc, wchar_t** argv, const std::vector<std::wstring>& sources);
