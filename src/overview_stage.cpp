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
//   outputs        OvLayoutBytes(layout), <= params.maxBytes (about 133 MB at 4x on 2560x1440)
//   strip          Z*viewW x min(512, Z*viewH) x 3 bytes of R1's RGB pixels
//                  (15.7 MB at 4x on a 2560-wide view, 31.5 MB at 8x; 100 MB at most, when
//                  level 0 is as wide as a 16384 texture allows)
//   rolling rows   2 linear rows per level, < 32 * Z*viewW bytes (0.66 MB at 8x on 2560)
//   tile buffer    TILE_BYTES (768 KB), kept until Shutdown
// The schedule job holds only the path, the open CacheImage (its validity map) and the stops.
#include "overview_stage.h"

#include "common.h"

#include <algorithm>
#include <cstring>
#include <new>

namespace {

enum class Outcome { Ready, Failed, Cancelled };

// log2 of a zoom of 2, 4 or 8; -1 for anything else.
int ZoomLog2(int zoom) {
    for (int k = 1; k <= kOvMaxK; k++)
        if (zoom == (1 << k)) return k;
    return -1;
}

// True if the stored rect l lies inside a level of fullW x fullH texels.
bool LevelInside(const OvLevel& l, int fullW, int fullH) {
    return l.a >= 0 && l.b >= 0 && l.w > 0 && l.h > 0 && l.a <= fullW - l.w && l.b <= fullH - l.h;
}

// Reads R1 = (stop.x1, stop.y1, W0, H0) from img one strip (one row of tiles) at a time and
// builds every level of out->layout into out->pixels, which must already be sized. Level 0 is
// copied straight from the RGB (a raw crop, exactly the 1:1 pixels); every level-0 row is also
// decoded to linear light and pushed through the cascade, where level k row j waits in
// rows[k][j & 1] for its partner and each pair becomes one row of level k + 1. Every level is
// built over all of R1 (the cascade needs it); only the stored rect is encoded and kept.
// cancelled() is polled before every tile read and every 16 rows.
template <class CancelledFn>
Outcome BuildPyramid(CacheImage& img, uint8_t* tileBuf, int W0, int H0, OvStaged* out, CancelledFn cancelled,
                     std::wstring* why) {
    const OvLayout& L = out->layout;
    const int K = L.K;
    const int x1 = out->stop.x1, y1 = out->stop.y1;
    const int T = (int)TILE;
    const int tx0 = x1 / T, tx1 = (x1 + W0 - 1) / T;
    const int ty0 = y1 / T, ty1 = (y1 + H0 - 1) / T;

    std::vector<uint8_t> strip((size_t)W0 * (std::min)(T, H0) * 3);
    std::vector<uint16_t> rows[kOvMaxLevels][2];
    for (int k = 0; k <= K; k++)
        for (auto& r : rows[k]) r.resize((size_t)(W0 >> k) * 4);

    // Level-0 row r: rgb holds its W0 RGB pixels, rows[0][r & 1] the same pixels in linear light.
    auto feedRow = [&](int r, const uint8_t* rgb) {
        const OvLevel& l0 = L.level[0];
        if (r >= l0.b && r < l0.b + l0.h) {
            const uint8_t* s = rgb + (size_t)l0.a * 3;
            uint32_t* d = out->pixels[0].data() + (size_t)(r - l0.b) * l0.w;
            for (int i = 0; i < l0.w; i++, s += 3)
                d[i] = 0xFF000000u | ((uint32_t)s[0] << 16) | ((uint32_t)s[1] << 8) | s[2];
        }
        int j = r;  // row index at level k
        for (int k = 0; k < K; k++) {
            if ((j & 1) == 0) return;  // an even row waits for its partner
            j >>= 1;                   // the level k + 1 row the pair makes
            uint16_t* dst = rows[k + 1][j & 1].data();
            OvReduceRow(rows[k][0].data(), rows[k][1].data(), dst, W0 >> (k + 1));
            const OvLevel& l = L.level[k + 1];
            if (j >= l.b && j < l.b + l.h)
                OvEncodeRow(dst + (size_t)l.a * 4, out->pixels[k + 1].data() + (size_t)(j - l.b) * l.w, l.w);
        }
    };

    for (int ty = ty0; ty <= ty1; ty++) {
        // Image rows [iy0, iy1) of R1 lie in this tile row.
        const int iy0 = (std::max)(y1, ty * T), iy1 = (std::min)(y1 + H0, (ty + 1) * T);
        for (int tx = tx0; tx <= tx1; tx++) {
            if (cancelled()) return Outcome::Cancelled;
            if (!img.ReadTile((uint32_t)tx, (uint32_t)ty, tileBuf)) {
                const DWORD e = GetLastError();
                wchar_t msg[96];
                swprintf_s(msg, L"tile (%d,%d) read failed, error %lu", tx, ty, e);
                *why = msg;
                return Outcome::Failed;
            }
            const int ix0 = (std::max)(x1, tx * T), ix1 = (std::min)(x1 + W0, (tx + 1) * T);
            const size_t n = (size_t)(ix1 - ix0) * 3;
            for (int iy = iy0; iy < iy1; iy++)
                memcpy(&strip[((size_t)(iy - iy0) * W0 + (ix0 - x1)) * 3],
                       tileBuf + ((size_t)(iy - ty * T) * T + (ix0 - tx * T)) * 3, n);
        }
        for (int iy = iy0; iy < iy1; iy++) {
            // Also poll inside the strip: at background priority on a busy machine its decode and
            // cascade can take a while.
            if (((iy - iy0) & 15) == 15 && cancelled()) return Outcome::Cancelled;
            const int r = iy - y1;
            const uint8_t* rgb = &strip[(size_t)(iy - iy0) * W0 * 3];
            OvDecodeRgbRow(rgb, rows[0][r & 1].data(), W0);
            feedRow(r, rgb);
        }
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
                                          params.maxBytes, params.maxTextureDim, [this, gen] {
                                              std::lock_guard<std::mutex> lock(mu_);
                                              return quit_ || gen != gen_;
                                          });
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
        const int K = ZoomLog2(stop.zoom);
        const int viewW = params.viewW, viewH = params.viewH;
        const OvLayout layout = haveStop && K > 0 ? LayoutFor(stop, viewW, viewH) : OvLayout{};
        bool valid = haveStop && K > 0 && viewW > 0 && viewH > 0 && layout.K == K && image_ != nullptr;
        const int W0 = valid ? stop.zoom * viewW : 0, H0 = valid ? stop.zoom * viewH : 0;
        if (valid)  // R1 inside the image
            valid = stop.x1 >= 0 && stop.y1 >= 0 && (int64_t)stop.x1 + W0 <= (int64_t)image_->Width() &&
                    (int64_t)stop.y1 + H0 <= (int64_t)image_->Height();
        size_t bytes = 0;
        int maxDim = 0;
        for (int k = 0; valid && k <= K; k++) {
            const OvLevel& l = layout.level[k];
            valid = LevelInside(l, W0 >> k, H0 >> k);
            bytes += (size_t)l.w * l.h * sizeof(uint32_t);
            maxDim = (std::max)(maxDim, (std::max)(l.w, l.h));
        }
        if (valid && (bytes > params.maxBytes || maxDim > params.maxTextureDim)) {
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
