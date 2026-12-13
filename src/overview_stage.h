// Overview worker: one background thread that plans the overviews of the current image (the
// schedule job) and builds the wide view of the next stop from the 1:1 tiles (the stage job).
// The thread starts lazily on the first request, parks on a condition variable when idle,
// runs at background priority (THREAD_MODE_BACKGROUND_BEGIN) and opens its own CacheImage on
// the same .tbc, so the main thread never does overview I/O.
//
// Every Plan call starts a new generation; results of older generations are dropped, so a
// re-plan, image change or cancel never sees stale data.
#pragma once
#include <windows.h>

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "cache.h"
#include "overview_plan.h"

// Inputs of a schedule job, besides the path and the image's validity map.
struct OvScheduleParams {
    int viewW = 0, viewH = 0;       // view (virtual desktop) size, physical pixels
    int everyPasses = 4;            // Config::overviewEveryPasses
    double maxZoom = 4;             // Config::overviewZoom (kOvMinZoom..kOvMaxZoom)
    int wholeEvery = 0;             // Config::overviewWholeEvery: every Nth overview shows the whole image (0 = none)
    size_t maxBytes = kOvStageBudget;
    int maxTextureDim = kOvMaxTextureDim;  // the device's limit (OverviewGfx::MaxTextureDim)
    bool skipEmpty = true;          // Config::skipEmpty
};

// The staged wide view of one stop, ready for OverviewGfx::Upload. Level k holds
// layout.level[k].w * layout.level[k].h BGRA8 pixels (uint32 0xAARRGGBB, sRGB-encoded, A = 255),
// top-down rows with a stride of w pixels; pixel 0 is level texel (a_k, b_k). Levels above
// layout.K are empty.
struct OvStaged {
    uint64_t generation = 0;
    int stopIndex = -1;
    OvStop stop;
    OvLayout layout;
    std::vector<uint32_t> pixels[kOvMaxLevels];
    size_t Bytes() const;
};

enum class OvStageState {
    Idle,     // nothing requested for this stop (or it was taken, cancelled or superseded)
    Queued,   // requested, the worker has not started it yet
    Running,  // reading tiles / running the cascade
    Ready,    // done: TakeStaged returns it
    Failed,   // tile read or allocation failed, or over budget: skip this overview
};

class OverviewWorker {
public:
    OverviewWorker() = default;
    ~OverviewWorker();  // Shutdown()
    OverviewWorker(const OverviewWorker&) = delete;
    OverviewWorker& operator=(const OverviewWorker&) = delete;

    // Main thread. Starts a new generation for cachePath and path: cancels any running job,
    // frees staged data, drops the old schedule and queues a schedule job (the worker reopens
    // its CacheImage on cachePath, so a rebuilt cache is seen too). Starts the thread on first
    // use. Returns the new generation.
    uint64_t Plan(const std::wstring& cachePath, OvPath path, const OvScheduleParams& params);
    // Main thread. True once the schedule job of generation gen has finished; copies its stops
    // (possibly none) into *out. False while pending, or if gen is not the current generation.
    bool Schedule(uint64_t gen, std::vector<OvStop>* out) const;
    // Main thread. Queues the stage job for stop stopIndex of generation gen. A queued or running
    // stage job for another stop is cancelled and any staged result of another stop is freed.
    // Ignored for an old generation or before the schedule is ready, and for the stop already
    // Queued, Running, Ready or Failed (a failed stop is not retried: Cancel first to retry).
    void Stage(uint64_t gen, int stopIndex);
    OvStageState StageState(uint64_t gen, int stopIndex) const;
    // Main thread. Hands over a Ready result (the worker forgets it); null otherwise.
    std::unique_ptr<OvStaged> TakeStaged(uint64_t gen, int stopIndex);
    // Main thread. Cancels queued and running stage jobs and frees staged memory. Keeps the
    // thread, the open CacheImage and the schedule (a pending schedule job still finishes).
    void Cancel();
    // Main thread. Stops and joins the thread, frees everything and closes the CacheImage.
    void Shutdown();
    bool Started() const { return thread_.joinable(); }

private:
    void ThreadMain();
    // Worker thread. Both return false when cancelled or failed; they take mu_ only to read
    // the request, to check for cancellation and to publish the result.
    bool RunSchedule(uint64_t gen);
    bool RunStage(uint64_t gen, int stopIndex);
    bool Cancelled(uint64_t gen) const;  // a newer generation, Cancel, Stage of another stop or Shutdown

    std::thread thread_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool quit_ = false;

    // Request (guarded by mu_).
    uint64_t gen_ = 0;
    uint64_t cancelSeq_ = 0;  // bumped by Cancel: running jobs started before it stop
    std::wstring cachePath_;
    OvPath path_;
    OvScheduleParams params_;
    bool scheduleQueued_ = false;
    int stageQueued_ = -1;    // stop index, -1 = none

    // Results (guarded by mu_).
    bool scheduleDone_ = false;  // for gen_
    std::vector<OvStop> stops_;
    int stageStop_ = -1;         // stop the stage state below refers to
    OvStageState stageState_ = OvStageState::Idle;
    std::unique_ptr<OvStaged> staged_;

    // Worker thread only.
    std::unique_ptr<CacheImage> image_;
    std::wstring openPath_;
    uint8_t* tileBuf_ = nullptr;  // TILE_BYTES from VirtualAlloc (4096-aligned, unbuffered reads)
    uint64_t runSeq_ = 0;         // cancelSeq_ when the running stage job started (read under mu_)
};
