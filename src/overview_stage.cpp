// Overview worker (see overview_stage.h).
//
// Threading. One worker thread, started by the first Plan, parked on cv_ while idle. Every
// request and result lives in the members guarded by mu_. The worker holds mu_ only to take a
// job, to poll for cancellation (per tile read and every 16 rows) and to publish a result, never during
// I/O or pixel work, so the main thread's calls never wait for the worker's work. image_,
// openPath_, tileBuf_ and runSeq_ belong to the worker thread (Shutdown touches them only after
// joining it). Large buffers are always freed outside the lock.
//
// Cancellation. Plan bumps gen_; Cancel and Stage (for another stop) bump cancelSeq_; Shutdown
// sets quit_. A stage job notes cancelSeq_ when it starts (runSeq_) and gives up at its next
// poll once any of them changed; whoever cancelled it has already reset the stage
// state, so the worker just frees its buffers. The schedule job is short and CPU-only: Cancel
// lets it finish (the schedule survives Cancel), and its result is published only if gen_ has
// not moved on.
//
// Stage job memory, peak (all freed when the job ends, whatever the outcome):
//   outputs        OvLayoutBytes(layout), <= params.maxBytes (512 MiB): 127 MiB at 4x on
//                  2560x1440, 239 MiB at 16x, 352 MiB at 64x; 88 MiB at 64x on 1280x720. A
//                  whole-image stop: <= kOvWholeBudgetFactor * maxBytes (~370 MB on 2560x1440)
//   strip          W0 x min(512, H0) x 3 bytes of R1's RGB pixels, W0 = OvR1Size(Z, viewW)
//                  <= kOvMaxStripWidth, so at most kOvStripBudget (256 MiB): 15 MiB at 4x on a
//                  2560-wide view, 60 MiB at 16x, 81 MiB for any R1 of a 55320-wide image
//   rolling rows   2 linear rows per level, < 32 * W0 bytes (5.3 MiB at the widest strip)
//   hold resample  (Z not a power of two) about 9 rows of viewW doubles (0.2 MB on 2560)
//   tile buffer    TILE_BYTES (768 KB), kept until Shutdown
// The schedule job holds only the path, the open CacheImage (its validity map) and the stops.
#include "overview_stage.h"

#include "common.h"

#include <algorithm>
#include <climits>
#include <cstring>
#include <new>

static_assert(TILE == (uint32_t)kOvStripRows, "the plan's strip budget assumes TILE-row strips");

namespace {

enum class Outcome { Ready, Failed, Cancelled };

// True if the stored rect l lies inside a level of fullW x fullH texels.
bool LevelInside(const OvLevel& l, int fullW, int fullH) {
    return l.a >= 0 && l.b >= 0 && l.w > 0 && l.h > 0 && l.a <= fullW - l.w && l.b <= fullH - l.h;
}

// Reads R1 = (stop.x1, stop.y1, W0, H0) from img one strip (one row of tiles) at a time and
// feeds its rows, top to bottom, to an OvPyramidBuilder writing every level of out->layout into
// out->pixels, which must already be sized (see OvPyramidBuilder for the cascade and the hold
// level). cancelled() is polled before every tile read and every 16 rows.
template <class CancelledFn>
Outcome BuildPyramid(CacheImage& img, uint8_t* tileBuf, int W0, int H0, OvStaged* out, CancelledFn cancelled,
                     std::wstring* why) {
    uint32_t* px[kOvMaxLevels] = {};
    for (int k = 0; k <= out->layout.K && k < kOvMaxLevels; k++) px[k] = out->pixels[k].data();
    OvPyramidBuilder pyr;
    if (!pyr.Init(out->layout, px) || pyr.R1W() != W0 || pyr.R1H() != H0) {
        *why = L"bad layout";
        return Outcome::Failed;
    }
    const int x1 = out->stop.x1, y1 = out->stop.y1;
    const int T = (int)TILE;
    // Image pixels read: all of R1, or for a whole-image stop the part of R1 inside C (the rest
    // of R1, possibly outside the image, is fed as black).
    int64_t rx0 = x1, ry0 = y1, rx1 = (int64_t)x1 + W0, ry1 = (int64_t)y1 + H0;
    if (out->stop.whole) {
        rx0 = (std::max)(rx0, (int64_t)out->stop.cx);
        ry0 = (std::max)(ry0, (int64_t)out->stop.cy);
        rx1 = (std::min)(rx1, (int64_t)out->stop.cx + out->stop.cw);
        ry1 = (std::min)(ry1, (int64_t)out->stop.cy + out->stop.ch);
        if (rx0 < 0 || ry0 < 0 || rx1 <= rx0 || ry1 <= ry0) {
            *why = L"bad content rect";
            return Outcome::Failed;
        }
    }
    const int cx0 = (int)rx0, cy0 = (int)ry0, cx1 = (int)rx1, cy1 = (int)ry1;
    const int tx0 = cx0 / T, tx1 = (cx1 - 1) / T;
    const int ty0 = cy0 / T, ty1 = (cy1 - 1) / T;

    // Columns outside [cx0, cx1) are never written: they stay black.
    std::vector<uint8_t> strip((size_t)W0 * (std::min)(T, H0) * 3, 0);
    std::vector<uint8_t> black;
    auto blackRows = [&](int n) {
        if (n > 0 && black.empty()) black.assign((size_t)W0 * 3, 0);
        for (int i = 0; i < n; i++) {
            if ((i & 15) == 15 && cancelled()) return false;
            pyr.Row(black.data());
        }
        return true;
    };
    if (!blackRows(cy0 - y1)) return Outcome::Cancelled;  // R1 rows above C
    for (int ty = ty0; ty <= ty1; ty++) {
        // Image rows [iy0, iy1) of R1 (and C) lie in this tile row.
        const int iy0 = (std::max)(cy0, ty * T), iy1 = (std::min)(cy1, (ty + 1) * T);
        for (int tx = tx0; tx <= tx1; tx++) {
            if (cancelled()) return Outcome::Cancelled;
            if (!img.ReadTile((uint32_t)tx, (uint32_t)ty, tileBuf)) {
                const DWORD e = GetLastError();
                wchar_t msg[96];
                swprintf_s(msg, L"tile (%d,%d) read failed, error %lu", tx, ty, e);
                *why = msg;
                return Outcome::Failed;
            }
            const int ix0 = (std::max)(cx0, tx * T), ix1 = (std::min)(cx1, (tx + 1) * T);
            const size_t n = (size_t)(ix1 - ix0) * 3;
            for (int iy = iy0; iy < iy1; iy++)
                memcpy(&strip[((size_t)(iy - iy0) * W0 + (ix0 - x1)) * 3],
                       tileBuf + ((size_t)(iy - ty * T) * T + (ix0 - tx * T)) * 3, n);
        }
        for (int iy = iy0; iy < iy1; iy++) {
            // Also poll inside the strip: at background priority on a busy machine its decode and
            // cascade can take a while.
            if (((iy - iy0) & 15) == 15 && cancelled()) return Outcome::Cancelled;
            pyr.Row(&strip[(size_t)(iy - iy0) * W0 * 3]);
        }
    }
    if (!blackRows((int)((int64_t)y1 + H0 - cy1))) return Outcome::Cancelled;  // R1 rows below C
    if (!pyr.Done()) {
        *why = L"pyramid incomplete";
        return Outcome::Failed;
    }
    return Outcome::Ready;
}

}  // namespace

size_t OvStaged::Bytes() const {
    size_t n = 0;
    for (const auto& p : pixels) n += p.size() * sizeof(uint32_t);
    return n;
}

OverviewWorker::~OverviewWorker() { Shutdown(); }

uint64_t OverviewWorker::Plan(const std::wstring& cachePath, OvPath path, const OvScheduleParams& params) {
    std::unique_ptr<OvStaged> drop;  // declared before the lock: freed after it is released
    uint64_t gen;
    {
        std::lock_guard<std::mutex> lock(mu_);
        gen = ++gen_;  // a running job of the old generation stops before its next tile
        cachePath_ = cachePath;
        path_ = std::move(path);
        params_ = params;
        scheduleQueued_ = true;
        scheduleDone_ = false;
        stops_.clear();
        stageQueued_ = -1;
        stageStop_ = -1;
        stageState_ = OvStageState::Idle;
        drop = std::move(staged_);
        if (!thread_.joinable()) {
            quit_ = false;
            try {
                thread_ = std::thread(&OverviewWorker::ThreadMain, this);
            } catch (...) {
                // No worker: report an empty schedule, so the pan simply cruises.
                scheduleQueued_ = false;
                scheduleDone_ = true;
                path_ = OvPath{};
            }
        }
    }
    cv_.notify_one();
    return gen;
}

bool OverviewWorker::Schedule(uint64_t gen, std::vector<OvStop>* out) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (gen != gen_ || !scheduleDone_) {
        out->clear();
        return false;
    }
    *out = stops_;
    return true;
}

void OverviewWorker::Stage(uint64_t gen, int stopIndex) {
    std::unique_ptr<OvStaged> drop;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (quit_ || gen != gen_ || !scheduleDone_ || stopIndex < 0 || stopIndex >= (int)stops_.size()) return;
        // Already queued, running, ready or failed for this stop: nothing to do (a failed stop is
        // not retried on its own; Cancel first to try again).
        if (stopIndex == stageStop_ && stageState_ != OvStageState::Idle) return;
        ++cancelSeq_;  // a job still running for another stop stops before its next tile
        drop = std::move(staged_);
        stageStop_ = stopIndex;
        stageState_ = OvStageState::Queued;
        stageQueued_ = stopIndex;
    }
    cv_.notify_one();
}

OvStageState OverviewWorker::StageState(uint64_t gen, int stopIndex) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (gen != gen_ || stopIndex < 0 || stopIndex != stageStop_) return OvStageState::Idle;
    return stageState_;
}

std::unique_ptr<OvStaged> OverviewWorker::TakeStaged(uint64_t gen, int stopIndex) {
    std::lock_guard<std::mutex> lock(mu_);
    if (gen != gen_ || stopIndex < 0 || stopIndex != stageStop_ || stageState_ != OvStageState::Ready)
        return nullptr;
    stageStop_ = -1;
    stageState_ = OvStageState::Idle;
    return std::move(staged_);
}

void OverviewWorker::Cancel() {
    std::unique_ptr<OvStaged> drop;
    {
        std::lock_guard<std::mutex> lock(mu_);
        ++cancelSeq_;
        stageQueued_ = -1;
        stageStop_ = -1;
        stageState_ = OvStageState::Idle;
        drop = std::move(staged_);
    }
}

void OverviewWorker::Shutdown() {
    std::unique_ptr<OvStaged> drop;
    {
        std::lock_guard<std::mutex> lock(mu_);
        quit_ = true;
        ++cancelSeq_;
        scheduleQueued_ = false;
        scheduleDone_ = false;
        std::vector<OvStop>().swap(stops_);
        path_ = OvPath{};
        cachePath_.clear();
        stageQueued_ = -1;
        stageStop_ = -1;
        stageState_ = OvStageState::Idle;
        drop = std::move(staged_);
    }
    cv_.notify_all();
    if (thread_.joinable()) {
        // Abandon a tile read in flight (background I/O can queue behind the pan's reads), so
        // exit does not wait for it. The job sees quit_ and gives up.
        CancelSynchronousIo((HANDLE)thread_.native_handle());
        thread_.join();
    }
    // The thread is gone: its resources can be released from here.
    if (tileBuf_) {
        VirtualFree(tileBuf_, 0, MEM_RELEASE);
        tileBuf_ = nullptr;
    }
    image_.reset();
    openPath_.clear();
}

void OverviewWorker::ThreadMain() {
    // Lowest CPU and I/O priority, so the pan's own tile reads and frames always win. Memory
    // priority goes back to normal, so the staged result (made to be uploaded within seconds)
    // is not the first thing trimmed from the working set.
    SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
    MEMORY_PRIORITY_INFORMATION mp{};
    mp.MemoryPriority = MEMORY_PRIORITY_NORMAL;
    SetThreadInformation(GetCurrentThread(), ThreadMemoryPriority, &mp, sizeof(mp));

    std::unique_lock<std::mutex> lock(mu_);
    for (;;) {
        cv_.wait(lock, [this] { return quit_ || scheduleQueued_ || stageQueued_ >= 0; });
        if (quit_) break;
        const uint64_t gen = gen_;
        if (scheduleQueued_) {  // first: a stage request always belongs to a finished schedule
            scheduleQueued_ = false;
            lock.unlock();
            RunSchedule(gen);
            lock.lock();
        } else {
            const int stop = stageQueued_;  // == stageStop_, whose state is Queued
            stageQueued_ = -1;
            stageState_ = OvStageState::Running;
            runSeq_ = cancelSeq_;
            lock.unlock();
            RunStage(gen, stop);
            lock.lock();
        }
    }
}

bool OverviewWorker::RunSchedule(uint64_t gen) {
    std::wstring cachePath;
    OvPath path;  // declared before the lock below: freed after it is released
    OvScheduleParams params;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (quit_ || gen != gen_) return false;
        cachePath = cachePath_;
        path = std::move(path_);  // only the schedule job needs it
        path_ = OvPath{};
        params = params_;
    }

    // Reopen for every plan, not only when the path changes: a cache rebuilt from a changed
    // source keeps its path, and the old handle would still read the old file.
    image_.reset();
    openPath_.clear();
    std::vector<OvStop> stops;
    try {
        auto img = std::make_unique<CacheImage>();
        std::string err;
        if (img->Open(cachePath, &err)) {
            image_ = std::move(img);
            openPath_ = cachePath;
        } else {
            Log(L"Overview: cannot open %s: %s", cachePath.c_str(), Utf8ToWide(err).c_str());
        }
        if (image_) {
            OvMap m;
            const std::vector<uint8_t>& map = image_->Map();
            m.map = map.empty() ? nullptr : map.data();
            m.mapW = (int)image_->MapW();
            m.mapH = (int)image_->MapH();
            m.block = (int)MAP_BLOCK;
            m.imageW = (int)image_->Width();
            m.imageH = (int)image_->Height();
            m.skipEmpty = params.skipEmpty;
            // A newer plan or shutdown stops the job between blocks and fit attempts (Cancel
            // does not: the schedule survives it).
            stops = BuildOverviewSchedule(path, m, params.viewW, params.viewH, params.everyPasses, params.maxZoom,
                                          params.maxBytes, params.maxTextureDim,
                                          [this, gen] {
                                              std::lock_guard<std::mutex> lock(mu_);
                                              return quit_ || gen != gen_;
                                          },
                                          params.wholeEvery);
        }
    } catch (...) {  // out of memory: no overviews for this plan
        Log(L"Overview: planning failed (out of memory)");
        stops.clear();
    }

    std::lock_guard<std::mutex> lock(mu_);
    if (quit_ || gen != gen_) return false;
    stops_ = std::move(stops);
    scheduleDone_ = true;
    return true;
}

bool OverviewWorker::RunStage(uint64_t gen, int stopIndex) {
    OvStop stop;
    OvScheduleParams params;
    bool haveStop = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (quit_ || gen != gen_ || cancelSeq_ != runSeq_) return false;
        if (stopIndex >= 0 && stopIndex < (int)stops_.size()) {
            stop = stops_[stopIndex];
            haveStop = true;
        }
        params = params_;
    }

    std::unique_ptr<OvStaged> staged;  // declared before the publishing lock: freed after it
    Outcome outcome = Outcome::Failed;
    std::wstring why = L"bad stop";
    try {
        const int K = haveStop ? OvZoomDepth(stop.zoom) : 0;
        const int viewW = params.viewW, viewH = params.viewH;
        const OvLayout layout = haveStop && K > 0 ? LayoutFor(stop, viewW, viewH) : OvLayout{};
        bool valid = haveStop && K > 0 && viewW > 0 && viewH > 0 && layout.K == K && image_ != nullptr;
        const int64_t W0l = valid ? OvR1Size(stop.zoom, viewW) : 0, H0l = valid ? OvR1Size(stop.zoom, viewH) : 0;
        valid = valid && W0l > 0 && H0l > 0 && W0l <= INT_MAX && H0l <= INT_MAX;
        const int W0 = valid ? (int)W0l : 0, H0 = valid ? (int)H0l : 0;
        if (valid && !stop.whole)  // R1 inside the image
            valid = stop.x1 >= 0 && stop.y1 >= 0 && (int64_t)stop.x1 + W0 <= (int64_t)image_->Width() &&
                    (int64_t)stop.y1 + H0 <= (int64_t)image_->Height();
        if (valid && stop.whole)  // C inside the image, R0 inside C (C may reach past R1: only C ∩ R1 is read)
            valid = stop.cx >= 0 && stop.cy >= 0 && stop.cw > 0 && stop.ch > 0 &&
                    (int64_t)stop.cx + stop.cw <= (int64_t)image_->Width() &&
                    (int64_t)stop.cy + stop.ch <= (int64_t)image_->Height() && stop.x0 >= stop.cx &&
                    stop.y0 >= stop.cy && (int64_t)stop.x0 + viewW <= (int64_t)stop.cx + stop.cw &&
                    (int64_t)stop.y0 + viewH <= (int64_t)stop.cy + stop.ch;
        size_t bytes = 0;
        int maxDim = 0;
        for (int k = 0; valid && k <= K; k++) {
            const OvLevel& l = layout.level[k];
            // Levels below K bin R1 by 2^k; level K (the hold) is the view's size.
            valid = k < K ? LevelInside(l, W0 >> k, H0 >> k) : l.a == 0 && l.b == 0 && l.w == viewW && l.h == viewH;
            bytes += (size_t)l.w * l.h * sizeof(uint32_t);
            maxDim = (std::max)(maxDim, (std::max)(l.w, l.h));
        }
        const size_t budget = stop.whole ? kOvWholeBudgetFactor * params.maxBytes : params.maxBytes;
        if (valid && (bytes > budget || maxDim > params.maxTextureDim || W0 > kOvMaxStripWidth)) {
            valid = false;
            why = L"over budget";
        }
        if (valid && !tileBuf_) {
            // Unbuffered reads need a sector-aligned buffer: VirtualAlloc gives page alignment,
            // as for the renderer's buffer.
            tileBuf_ = (uint8_t*)VirtualAlloc(nullptr, TILE_BYTES, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (!tileBuf_) {
                valid = false;
                why = L"out of memory";
            }
        }
        if (valid) {
            staged = std::make_unique<OvStaged>();
            staged->generation = gen;
            staged->stopIndex = stopIndex;
            staged->stop = stop;
            staged->layout = layout;
            for (int k = 0; k <= K; k++) staged->pixels[k].resize((size_t)layout.level[k].w * layout.level[k].h);
            outcome = BuildPyramid(*image_, tileBuf_, W0, H0, staged.get(), [this, gen] { return Cancelled(gen); },
                                   &why);
        }
    } catch (const std::bad_alloc&) {
        outcome = Outcome::Failed;
        why = L"out of memory";
    } catch (...) {
        outcome = Outcome::Failed;
        why = L"unexpected error";
    }
    if (outcome != Outcome::Ready) staged.reset();  // free promptly, outside the lock

    bool current;
    {
        std::lock_guard<std::mutex> lock(mu_);
        // Still the request in force? (Only the worker sets Running, so a cancel followed by a
        // fresh request for the same stop cannot pass for this job.) If not, whoever cancelled
        // it has already set the state; a read aborted by Shutdown is not a failure.
        current = !quit_ && gen == gen_ && cancelSeq_ == runSeq_ && stageStop_ == stopIndex &&
                  stageState_ == OvStageState::Running;
        if (current && outcome == Outcome::Ready) {
            staged_ = std::move(staged);
            stageState_ = OvStageState::Ready;
        } else if (current) {
            stageState_ = OvStageState::Failed;
        }
    }
    if (current && outcome != Outcome::Ready)
        Log(L"Overview: staging stop %d failed: %s", stopIndex, why.c_str());
    return current && outcome == Outcome::Ready;
}

bool OverviewWorker::Cancelled(uint64_t gen) const {
    std::lock_guard<std::mutex> lock(mu_);
    return quit_ || gen != gen_ || cancelSeq_ != runSeq_;
}
