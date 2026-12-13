// Telescope Background: a live Windows wallpaper that slowly pans across gigapixel
// telescope images at exactly one image pixel per screen pixel, then moves on to the next
// image, forever.
#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wtsapi32.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "cache.h"
#include "common.h"
#include "config.h"
#include "desktop.h"
#include "download.h"
#include "install.h"
#include "overview.h"
#include "planner.h"
#include "renderer.h"
#include "settings_ui.h"
#include "tour.h"
#include "tray.h"

int RunVerifyScreen(int argc, wchar_t** argv);  // verify.cpp
int RunSetup();                                 // setup.cpp
int AskUninstall(const std::wstring& dirs);     // setup.cpp

namespace {

const wchar_t* kImageExts[] = {L".tif", L".tiff", L".png", L".jpg", L".jpeg", L".bmp", L".webp", L".jxr", L".wdp"};
constexpr int kExitBusy = 3;  // --build-cache: cache file in use, try again later

bool HasImageExt(const std::wstring& name) {
    size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = name.substr(dot);
    for (auto& c : ext) c = (wchar_t)towlower(c);
    for (auto* e : kImageExts)
        if (ext == e) return true;
    return false;
}

// Image files in dir, plus prepared copies in cacheDir of NASA images we downloaded and then
// deleted (they have a .downloaded marker): those are listed as dir\<name> too.
std::vector<std::wstring> ListSources(const std::wstring& dir, const std::wstring& cacheDir) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(JoinPath(dir, L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && HasImageExt(fd.cFileName))
                out.push_back(JoinPath(dir, fd.cFileName));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    h = FindFirstFileW(JoinPath(cacheDir, L"*.tbc").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring name = fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY || name.size() <= 4) continue;
            name.resize(name.size() - 4);
            std::wstring src = JoinPath(dir, name);
            if (HasImageExt(name) && !FileExists(src) && FileExists(JoinPath(cacheDir, fd.cFileName) + L".downloaded"))
                out.push_back(src);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::sort(out.begin(), out.end(), [](const std::wstring& a, const std::wstring& b) {
        return _wcsicmp(FileNameOf(a).c_str(), FileNameOf(b).c_str()) < 0;
    });
    return out;
}

uint64_t FileSize(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return 0;
    return ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
}

std::wstring FileStamp(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return L"";
    wchar_t b[64];
    _snwprintf_s(b, _TRUNCATE, L"%lu.%lu.%lu.%lu", fa.nFileSizeHigh, fa.nFileSizeLow, fa.ftLastWriteTime.dwHighDateTime,
                 fa.ftLastWriteTime.dwLowDateTime);
    return b;
}

// <cache>.downloaded marks a NASA image we downloaded. It holds the downloaded file's stamp,
// so a file of the same name that the user puts there later is never mistaken for it.
void WriteMarker(const std::wstring& cache, const std::wstring& src) {
    std::string stamp = WideToUtf8(FileStamp(src));
    HANDLE m = CreateFileW((cache + L".downloaded").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (m == INVALID_HANDLE_VALUE) return;
    DWORD w;
    WriteFile(m, stamp.data(), (DWORD)stamp.size(), &w, nullptr);
    CloseHandle(m);
}

bool MarkerMatches(const std::wstring& cache, const std::wstring& src) {
    HANDLE m = CreateFileW((cache + L".downloaded").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0,
                           nullptr);
    if (m == INVALID_HANDLE_VALUE) return false;
    char buf[128];
    DWORD got = 0;
    ReadFile(m, buf, sizeof(buf), &got, nullptr);
    CloseHandle(m);
    std::string stamp = WideToUtf8(FileStamp(src));
    return !stamp.empty() && std::string(buf, got) == stamp;
}

// "Roman_LargeMagellanicCloud.tif" -> "Roman LargeMagellanicCloud"
std::wstring DisplayName(const std::wstring& path) {
    std::wstring n = FileNameOf(path);
    size_t dot = n.find_last_of(L'.');
    if (dot != std::wstring::npos) n.resize(dot);
    for (auto& c : n)
        if (c == L'_') c = L' ';
    return n;
}

std::wstring FormatDuration(double seconds) {
    wchar_t b[64];
    if (seconds < 90) _snwprintf_s(b, _TRUNCATE, L"%.0f s", seconds);
    else if (seconds < 5400) _snwprintf_s(b, _TRUNCATE, L"%.0f min", seconds / 60);
    else _snwprintf_s(b, _TRUNCATE, L"%.0f h %02.0f min", std::floor(seconds / 3600), std::fmod(seconds / 60, 60));
    return b;
}

int DefaultThreads(const Config& c) {
    if (c.ingestThreads > 0) return c.ingestThreads;
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (std::max)(1, (int)si.dwNumberOfProcessors / 2);
}

// ---------------------------------------------------------------------------------------

struct LoadedImage {
    std::unique_ptr<CacheImage> cache;
    std::wstring source;
    int id = 0;
    PanPath path;
    double speed = 0;  // requested pan speed for this image, px/s (see PlanTour)
    bool atLeast = false;
    double span = 0;   // distance its tour travels along path
};

class App {
public:
    int Run();
    LRESULT ControlProc(HWND h, UINT m, WPARAM w, LPARAM l);
    LRESULT WallpaperProc(HWND h, UINT m, WPARAM w, LPARAM l);
    void OnShellWindowEvent() { attachDirty_ = true; }

private:
    // Setup and Explorer integration.
    bool CreateControlWindow();
    bool EnsureWallpaper();  // creates/attaches the wallpaper window and renderer as needed
    void DestroyWallpaper();
    void HookShell();
    // Images.
    void Rescan();
    void IngestThread();
    bool Load(size_t index, LoadedImage* out);
    PlanParams PlanFor(const CacheImage& c) const;
    void StartTransition(int direction);  // +1 next, -1 previous
    int ReadyIndex(int from, int direction) const;
    int PickNext(int from, int direction);  // honours shuffle and the image history
    bool Enabled(size_t i) const { return IsImageEnabled(cfg_, FileNameOf(sources_[i])); }
    void FinishFade();
    // Tour position: the tour starts at tourStart_ on the path and has travelled traveled_
    // (up to cur_.span), wrapping round from the path's end to its start.
    double PosAt(double traveled) const;
    void ReplanCurrent();  // after a desktop size or settings change, keeping the progress
    void ReloadConfig();
    // overview: plans the overviews of the current image (after a load, re-plan or new device).
    void OverviewRearm(bool newDevice = false);
    OverviewHost OverviewHostNow();
    void SaveNow() { SaveState(PlayState{FileNameOf(cur_.source), distance_, traveled_}); }
    // Frame loop.
    void UpdateTiming();
    void ScheduleNextFrame(double now);
    void Tick();
    void Render(bool force);
    void UpdateTip();
    std::wstring StatusText() const;
    void WriteStatusFile();
    void Command(WPARAM cmd);
    bool Paused() const {
        return userPaused_ || (cfg_.pauseWhenLocked && (locked_ || displayOff_)) || (cfg_.pauseOnBattery && onBattery_);
    }

    Config cfg_;
    HINSTANCE inst_ = GetModuleHandleW(nullptr);
    HWND control_ = nullptr, wall_ = nullptr;
    HICON icon_ = nullptr, iconSmall_ = nullptr;
    UINT taskbarCreated_ = 0;
    DesktopHost host_;
    Renderer renderer_;
    bool rendererReady_ = false;
    Tray tray_;
    HANDLE timer_ = nullptr;
    bool running_ = true;
    // Explorer window events (create/destroy/show/hide/reorder) trigger an immediate
    // attachment check, so a slideshow change or Explorer restart is fixed within a frame.
    HWINEVENTHOOK shellHook_ = nullptr;
    DWORD shellHookPid_ = 0;
    bool attachDirty_ = false;

    // Image list: only touched on the main thread.
    std::vector<std::wstring> sources_;
    std::vector<bool> ready_;
    // Ingest thread.
    std::thread ingest_;
    std::atomic<bool> cancelIngest_{false};
    std::atomic<bool> rescanRequested_{false};
    HANDLE ingestWake_ = nullptr;
    HANDLE ingestJob_ = nullptr;  // kills a running cache builder if we exit or crash
    // What the ingest thread is doing ("Downloading ...", "Preparing ..."), for the tray tip.
    mutable std::mutex activityMu_;
    std::wstring activity_;
    void SetActivity(const std::wstring& a) {
        std::lock_guard<std::mutex> lock(activityMu_);
        activity_ = a;
    }
    std::wstring Activity() const {
        std::lock_guard<std::mutex> lock(activityMu_);
        return activity_;
    }
    bool DownloadNext();  // ingest thread: downloads one missing NASA image; false if none/failed
    std::map<std::wstring, int> badDownloads_;  // ingest thread: downloads that did not prepare
    bool AnyReady() const { return std::find(ready_.begin(), ready_.end(), true) != ready_.end(); }

    // Playback. The view moves step_ whole pixels per frame; frames are aligned to the
    // display refresh (every frameN_-th refresh), giving effFps_ pixels per second.
    LoadedImage cur_;
    size_t curIndex_ = 0;
    bool haveCur_ = false;
    double distance_ = 0;  // whole pixels along cur_.path
    double tourStart_ = 0, traveled_ = 0;
    double holdUntil_ = 0; // short tours stay at least cfg_.minSecondsPerImage
    std::vector<std::wstring> history_;  // images shown before (shuffle: "previous image")
    // Crossfade: from fadeFrom_ (a view of fadeOld_, of cur_ for a cut within an image, or
    // black at start) to the current view.
    bool fading_ = false;
    LoadedImage fadeOld_;
    DrawView fadeFrom_;
    double fadeStart_ = 0, fadeDur_ = 0;
    // Timing.
    double period_ = 1.0 / 60;   // display refresh period, seconds
    double vblank_ = 0;          // time of a recent vertical blank, seconds (NowSeconds clock)
    int frameN_ = 2;
    int step_ = 1;
    double effFps_ = 30;  // pixels per second actually panned
    double nextFrameAt_ = 0;
    double lastTiming_ = 0;
    // Drawing state.
    int nextImageId_ = 1;
    int drawnX_ = INT_MIN, drawnY_ = INT_MIN;
    bool needRedraw_ = true;
    bool occluded_ = false;
    double lastDraw_ = 0;
    // Cadence measurement (pan frames only): refreshes between displayed frames per DXGI,
    // and CPU-side present intervals in refresh periods. Index 9 = 9 or more.
    long long dxgiHist_[10] = {}, cpuHist_[10] = {};
    UINT lastPresentCount_ = 0, lastSyncRefresh_ = 0;
    double lastPresentAt_ = 0;
    void MeasureCadence(double now);
    bool userPaused_ = false, locked_ = false, displayOff_ = false, fullscreen_ = false, onBattery_ = false;
    double lastSave_ = 0, lastHealth_ = 0, lastTip_ = 0;
    // overview: every few passes the pan eases to rest, zooms out, holds, zooms back in and
    // carries on (overview.h). With overview = 0 it never owns a frame and draws nothing.
    Overview overview_;
};

App* g_app = nullptr;

LRESULT CALLBACK ControlProcThunk(HWND h, UINT m, WPARAM w, LPARAM l) {
    return g_app ? g_app->ControlProc(h, m, w, l) : DefWindowProcW(h, m, w, l);
}
LRESULT CALLBACK WallpaperProcThunk(HWND h, UINT m, WPARAM w, LPARAM l) {
    return g_app ? g_app->WallpaperProc(h, m, w, l) : DefWindowProcW(h, m, w, l);
}
void CALLBACK ShellEventThunk(HWINEVENTHOOK, DWORD, HWND hwnd, LONG idObject, LONG idChild, DWORD, DWORD) {
    if (g_app && hwnd && idObject == OBJID_WINDOW && idChild == CHILDID_SELF) g_app->OnShellWindowEvent();
}

void App::HookShell() {
    DWORD pid = 0;
    if (host_.parent) GetWindowThreadProcessId(host_.parent, &pid);
    if (!pid || pid == shellHookPid_) return;
    if (shellHook_) UnhookWinEvent(shellHook_);
    shellHook_ = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_REORDER, nullptr, ShellEventThunk, pid, 0,
                                 WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    shellHookPid_ = shellHook_ ? pid : 0;
}

bool App::CreateControlWindow() {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = ControlProcThunk;
    wc.hInstance = inst_;
    wc.lpszClassName = CONTROL_CLASS;
    wc.hIcon = icon_;
    RegisterClassExW(&wc);
    // A hidden top-level window (not message-only) so it receives the TaskbarCreated broadcast.
    control_ = CreateWindowExW(WS_EX_TOOLWINDOW, CONTROL_CLASS, APP_TITLE, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr,
                               inst_, nullptr);
    return control_ != nullptr;
}

PlanParams App::PlanFor(const CacheImage& c) const {
    PlanParams pp;
    pp.imageW = (int)c.Width();
    pp.imageH = (int)c.Height();
    pp.viewW = host_.rect.right - host_.rect.left;
    pp.viewH = host_.rect.bottom - host_.rect.top;
    if (pp.viewW <= 0) pp.viewW = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    if (pp.viewH <= 0) pp.viewH = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    pp.map = c.Map().data();
    pp.mapW = (int)c.MapW();
    pp.mapH = (int)c.MapH();
    pp.mapBlock = MAP_BLOCK;
    pp.overlap = cfg_.overlap;
    pp.skipEmpty = cfg_.skipEmpty;
    return pp;  // rows: set by PlanTour from the tour mode
}

double App::PosAt(double traveled) const {
    const double L = cur_.path.Length();
    double d = tourStart_ + traveled;
    if (d > L) d -= L;
    return (std::max)(0.0, (std::min)(L, d));
}

void App::ReplanCurrent() {
    if (!haveCur_) return;
    const double oldLen = cur_.path.Length();
    const double frac = cur_.span > 0 ? traveled_ / cur_.span : 0;
    const double startFrac = oldLen > 0 ? tourStart_ / oldLen : 0;
    Tour t;
    PlanTour(cfg_, PlanFor(*cur_.cache), 1.0 / period_, &t);
    cur_.path = std::move(t.path);
    cur_.speed = t.speed;
    cur_.atLeast = t.atLeast;
    cur_.span = t.span;
    tourStart_ = std::floor(startFrac * cur_.path.Length());
    traveled_ = std::floor(frac * cur_.span);
    distance_ = PosAt(traveled_);
    if (traveled_ < cur_.span) holdUntil_ = 0;  // a hold already running at the end keeps its time
    needRedraw_ = true;
    UpdateTiming();
    OverviewRearm();  // overview: cancels one in progress; the stop at this position is not replayed
}

// overview: Reset with the path and view size the current tour was planned with, and the
// renderer's device (null while it is not ready: then off until EnsureWallpaper's re-arm).
// While overview = 0, Reset does nothing (it does not even ask the device for its limit).
void App::OverviewRearm(bool newDevice) {
    if (!haveCur_ || !cur_.cache) return;
    const PlanParams pp = PlanFor(*cur_.cache);
    overview_.Reset(cfg_, cur_.cache->Path(), cur_.path, pp.viewW, pp.viewH,
                    rendererReady_ ? renderer_.Device() : nullptr, newDevice);
}

OverviewHost App::OverviewHostNow() {
    OverviewHost h;
    h.traveled = traveled_;
    h.span = cur_.span;
    h.tourStart = tourStart_;
    h.distance = distance_;
    h.pathLength = cur_.path.Length();
    h.step = step_;
    h.frameN = frameN_;
    h.period = period_;
    h.visible = rendererReady_ && wall_ != nullptr;
    h.paused = Paused();
    h.fullscreen = fullscreen_;
    h.occluded = occluded_;
    h.fading = fading_;
    h.renderer = &renderer_;
    return h;
}

void App::ReloadConfig() {
    const Config n = LoadConfig();
    // Playback settings only. The folders and download settings are read by the ingest
    // thread; the settings window restarts the wallpaper when those change.
    cfg_.speed = n.speed;
    cfg_.tour = n.tour;
    cfg_.rows = n.rows;
    cfg_.minutesPerImage = n.minutesPerImage;
    cfg_.timeFit = n.timeFit;
    cfg_.overlap = n.overlap;
    cfg_.skipEmpty = n.skipEmpty;
    cfg_.shuffle = n.shuffle;
    cfg_.randomStart = n.randomStart;
    cfg_.minSecondsPerImage = n.minSecondsPerImage;
    cfg_.disabledImages = n.disabledImages;
    cfg_.fadeSeconds = n.fadeSeconds;
    // overview: settings (applied by the re-plan or transition below, via OverviewRearm).
    cfg_.overview = n.overview;
    cfg_.overviewEveryPasses = n.overviewEveryPasses;
    cfg_.overviewZoom = n.overviewZoom;
    cfg_.overviewWholeEvery = n.overviewWholeEvery;
    cfg_.overviewZoomSeconds = n.overviewZoomSeconds;
    cfg_.overviewHoldSeconds = n.overviewHoldSeconds;
    cfg_.pauseWhenLocked = n.pauseWhenLocked;
    cfg_.pauseWhenFullscreen = n.pauseWhenFullscreen;
    cfg_.pauseOnBattery = n.pauseOnBattery;
    if (!cfg_.pauseWhenFullscreen && fullscreen_) {
        fullscreen_ = false;
        needRedraw_ = true;
    }
    Log(L"Settings reloaded: speed %.0f px/s, tour %s", cfg_.speed,
        cfg_.tour == TourMode::Full ? L"full" : cfg_.tour == TourMode::Passes ? L"passes" : L"time");
    if (!haveCur_) return;
    // The current image was taken out of the rotation: move on, if another one can play.
    if (!IsImageEnabled(cfg_, FileNameOf(cur_.source))) {
        int next = ReadyIndex((int)curIndex_, +1);
        if (next >= 0 && next != (int)curIndex_) {
            StartTransition(+1);
            return;
        }
    }
    ReplanCurrent();
    SaveNow();
}

bool App::EnsureWallpaper() {
    if (wall_ && !IsWindow(wall_)) {  // destroyed with its parent (Explorer restart)
        Log(L"Wallpaper window was destroyed; recreating");
        wall_ = nullptr;
        if (rendererReady_) renderer_.Shutdown();
        rendererReady_ = false;
    }
    if (!wall_) {
        static bool registered = false;
        if (!registered) {
            WNDCLASSEXW wc{sizeof(wc)};
            wc.lpfnWndProc = WallpaperProcThunk;
            wc.hInstance = inst_;
            wc.lpszClassName = WALLPAPER_CLASS;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            RegisterClassExW(&wc);
            registered = true;
        }
        wall_ = CreateWindowExW(WS_EX_NOACTIVATE, WALLPAPER_CLASS, L"Telescope Background wallpaper", WS_POPUP, 0, 0,
                                1, 1, nullptr, nullptr, inst_, nullptr);
        if (!wall_) return false;
        host_ = DesktopHost{};
    }
    const wchar_t* why = L"";
    // A z-order slip (Explorer's slideshow reordering its window) is fixed in place; anything
    // else needs a full re-attach.
    if (!StillAttached(wall_, host_, &why) && !RestoreZOrder(wall_, host_)) {
        if (host_.parent) Log(L"Re-attaching: %s", why);
        DesktopHost h;
        if (!FindDesktopHost(&h)) return false;
        const int oldW = host_.rect.right - host_.rect.left, oldH = host_.rect.bottom - host_.rect.top;
        const int newW = h.rect.right - h.rect.left, newH = h.rect.bottom - h.rect.top;
        if (!AttachToDesktop(wall_, h)) return false;
        host_ = h;
        HookShell();
        if (rendererReady_ && (newW != renderer_.Width() || newH != renderer_.Height())) {
            if (!renderer_.Resize(newW, newH)) {
                renderer_.Shutdown();
                rendererReady_ = false;
            }
        }
        if (haveCur_ && (oldW != newW || oldH != newH)) {
            // New desktop size: plan the current image again, keeping the relative progress.
            ReplanCurrent();
            Log(L"Desktop is now %dx%d; re-planned %s", newW, newH, FileNameOf(cur_.source).c_str());
        }
        needRedraw_ = true;
        UpdateTiming();
    }
    if (renderer_.DeviceLost()) {
        Log(L"Recreating the renderer after device loss");
        renderer_.Shutdown();
        rendererReady_ = false;
    }
    if (!rendererReady_) {
        rendererReady_ = renderer_.Init(wall_, host_.rect.right - host_.rect.left, host_.rect.bottom - host_.rect.top);
        if (!rendererReady_) {
            renderer_.Shutdown();
            return false;
        }
        needRedraw_ = true;
        // overview: a new device (first start, device loss, Explorer restart): its texture
        // limit, objects on the old device are released, GPU failures are forgotten.
        if (haveCur_) OverviewRearm(true);
    }
    return true;
}

void App::DestroyWallpaper() {
    StopSlideshowGuard();  // before the window goes away
    if (rendererReady_) renderer_.Shutdown();
    rendererReady_ = false;
    if (wall_ && IsWindow(wall_)) DestroyWindow(wall_);
    wall_ = nullptr;
    RefreshStaticWallpaper();
}

void App::Rescan() {
    std::vector<std::wstring> list = ListSources(cfg_.imagesDir, cfg_.cacheDir);
    std::vector<bool> ready(list.size());
    for (size_t i = 0; i < list.size(); i++) ready[i] = CacheIsValid(CachePathFor(cfg_.cacheDir, list[i]), list[i]);
    sources_ = list;
    ready_ = ready;
    if (haveCur_) {  // keep the index pointing at the same file
        for (size_t i = 0; i < sources_.size(); i++)
            if (sources_[i] == cur_.source) curIndex_ = i;
    }
}

// Prepares caches for new images, one at a time, in a child process at below-normal
// priority (keeps the desktop responsive and isolates the decoder from the wallpaper).
void App::IngestThread() {
    std::map<std::wstring, std::wstring> failed;  // source path -> stamp of the failed attempt
    while (!cancelIngest_) {
        rescanRequested_ = false;
        std::vector<std::wstring> todo;
        for (auto& s : ListSources(cfg_.imagesDir, cfg_.cacheDir)) {
            if (!FileExists(s) || CacheIsValid(CachePathFor(cfg_.cacheDir, s), s)) continue;
            auto f = failed.find(s);
            if (f != failed.end() && f->second == FileStamp(s)) continue;  // retried when the file changes
            todo.push_back(s);
        }
        // Smallest first, so something shows up quickly on a fresh install.
        std::sort(todo.begin(), todo.end(),
                  [](const std::wstring& a, const std::wstring& b) { return FileSize(a) < FileSize(b); });
        for (auto& src : todo) {
            if (cancelIngest_) break;
            std::wstring dst = CachePathFor(cfg_.cacheDir, src), stamp = FileStamp(src);
            Log(L"Preparing %s", src.c_str());
            SetActivity(L"Preparing " + DisplayName(src) + L" (decoding it once)");
            std::wstring logPath = JoinPath(AppDataDir(), L"ingest.log");
            SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
            HANDLE logFile = CreateFileW(logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            std::wstring cmd = L"\"" + ExePath() + L"\" --build-cache \"" + src + L"\" \"" + dst + L"\" " +
                               std::to_wstring(DefaultThreads(cfg_));
            STARTUPINFOW si{sizeof(si)};
            si.dwFlags = STARTF_USESTDHANDLES;
            si.hStdOutput = logFile;
            si.hStdError = logFile;
            PROCESS_INFORMATION pi{};
            BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                     BELOW_NORMAL_PRIORITY_CLASS | CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                                     nullptr, &si, &pi);
            if (logFile != INVALID_HANDLE_VALUE) CloseHandle(logFile);
            if (!ok) {
                Log(L"Could not start the cache builder (%lu)", GetLastError());
                failed[src] = stamp;
                continue;
            }
            if (ingestJob_) AssignProcessToJobObject(ingestJob_, pi.hProcess);
            ResumeThread(pi.hThread);
            CloseHandle(pi.hThread);
            HANDLE waits[2] = {pi.hProcess, ingestWake_};
            bool killed = false;
            for (;;) {
                DWORD r = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (r == WAIT_OBJECT_0) break;
                if (cancelIngest_) {
                    TerminateProcess(pi.hProcess, 1);
                    WaitForSingleObject(pi.hProcess, 5000);
                    killed = true;
                    break;
                }
            }
            DWORD code = 1;
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hProcess);
            if (killed) {
                DeleteFileW((dst + L".tmp").c_str());
                break;
            }
            Log(L"Cache builder for %s finished with code %lu", FileNameOf(src).c_str(), code);
            const bool ourDownload = MarkerMatches(dst, src);
            if (code == 0) {
                failed.erase(src);
                // A NASA image we downloaded ourselves: the prepared copy is all we need. The
                // marker stays: it lets the prepared copy play without its source.
                if (!cfg_.keepDownloads && ourDownload && DeleteFileW(src.c_str()))
                    Log(L"Deleted the downloaded %s (the prepared copy plays)", FileNameOf(src).c_str());
                PostMessageW(control_, WM_APP_CACHE_READY, 0, 0);
            } else {
                DeleteFileW((dst + L".tmp").c_str());
                if (code != kExitBusy) failed[src] = stamp;  // a busy cache is retried at the next scan
                if (code != kExitBusy && ourDownload && ++badDownloads_[FileNameOf(src)] <= 2) {
                    // Probably a damaged download: fetch it again (at most twice).
                    Log(L"Deleting the downloaded %s, which could not be prepared; downloading it again",
                        FileNameOf(src).c_str());
                    DeleteFileW(src.c_str());
                    DeleteFileW((dst + L".downloaded").c_str());
                    failed.erase(src);
                }
            }
        }
        SetActivity(L"");
        // Then fetch the next missing NASA image; it is prepared on the next round.
        if (!cancelIngest_ && cfg_.downloadImages && DownloadNext()) continue;
        // Sleep until asked to rescan (or every 10 minutes, to pick up newly added images and
        // to retry a failed download). A download problem stays in the tray tip meanwhile.
        if (!rescanRequested_ && !cancelIngest_) WaitForSingleObject(ingestWake_, 10 * 60 * 1000);
    }
}

// Downloads the first missing NASA image that can be fetched now. True if one was downloaded.
bool App::DownloadNext() {
    const uint64_t gb = 1ull << 30;
    std::wstring problem;
    for (int i = 0; i < kBuiltinImageCount && !cancelIngest_; i++) {
        const BuiltinImage& b = kBuiltinImages[i];
        const std::wstring src = JoinPath(cfg_.imagesDir, b.name);
        const std::wstring cache = CachePathFor(cfg_.cacheDir, src);
        if (FileExists(src) || CacheIsValid(cache, src)) continue;
        auto bad = badDownloads_.find(b.name);
        if (bad != badDownloads_.end() && bad->second > 2) continue;  // NASA's file does not decode
        const std::wstring display = DisplayName(src);
        // Room for the rest of the download and its prepared copy, plus 1 GB.
        EnsureDir(cfg_.imagesDir);
        EnsureDir(cfg_.cacheDir);
        ULARGE_INTEGER freeImages{}, freeCache{};
        wchar_t volImages[MAX_PATH] = {}, volCache[MAX_PATH] = {};
        const bool known = GetDiskFreeSpaceExW(cfg_.imagesDir.c_str(), &freeImages, nullptr, nullptr) &&
                           GetDiskFreeSpaceExW(cfg_.cacheDir.c_str(), &freeCache, nullptr, nullptr);
        GetVolumePathNameW(cfg_.imagesDir.c_str(), volImages, MAX_PATH);
        GetVolumePathNameW(cfg_.cacheDir.c_str(), volCache, MAX_PATH);
        const bool sameVolume = _wcsicmp(volImages, volCache) == 0;
        const uint64_t needImages = b.bytes - (std::min)(FileSize(src + L".part"), b.bytes) + gb;
        const uint64_t needCache = b.cacheBytes + gb;
        uint64_t short1 = 0;  // how much is needed on the drive that is short
        if (known) {
            if (sameVolume) {
                if (freeImages.QuadPart < needImages + needCache) short1 = needImages + needCache;
            } else if (freeImages.QuadPart < needImages) {
                short1 = needImages;
            } else if (freeCache.QuadPart < needCache) {
                short1 = needCache;
            }
        }
        if (short1) {
            wchar_t msg[256];
            _snwprintf_s(msg, _TRUNCATE, L"Not enough free disk space to download %s (needs about %.0f GB free)",
                         display.c_str(), (double)short1 / gb);
            Log(L"%s", msg);
            problem = msg;
            continue;
        }
        Log(L"Downloading %s from NASA", b.name);
        std::string err;
        bool ok = DownloadFile(b.url, src, b.bytes, cancelIngest_,
                               [&](uint64_t done, uint64_t total) {
                                   wchar_t a[200];
                                   _snwprintf_s(a, _TRUNCATE, L"Downloading %s from NASA: %.0f%% of %.1f GB",
                                                display.c_str(), total ? done * 100.0 / total : 0.0,
                                                (double)(total ? total : b.bytes) / gb);
                                   SetActivity(a);
                               },
                               &err);
        if (!ok) {
            if (cancelIngest_) return false;
            Log(L"Download of %s failed: %S (retried later; it resumes)", b.name, err.c_str());
            problem = L"Download of " + display + L" failed; retrying later";
            continue;  // try the next image; this one is retried in 10 minutes
        }
        WriteMarker(cache, src);
        Log(L"Downloaded %s", b.name);
        return true;
    }
    SetActivity(problem);
    return false;
}

bool App::Load(size_t index, LoadedImage* out) {
    if (index >= sources_.size()) return false;
    const std::wstring src = sources_[index];
    auto cache = std::make_unique<CacheImage>();
    std::string err;
    if (!cache->Open(CachePathFor(cfg_.cacheDir, src), &err)) {
        Log(L"Cannot open cache for %s: %S", src.c_str(), err.c_str());
        ready_[index] = false;  // skipped until the next rescan finds it valid again
        return false;
    }
    Tour t;
    PlanTour(cfg_, PlanFor(*cache), 1.0 / period_, &t);
    out->path = std::move(t.path);
    out->speed = t.speed;
    out->atLeast = t.atLeast;
    out->span = t.span;
    out->cache = std::move(cache);
    out->source = src;
    out->id = nextImageId_++;
    const double eff = ChooseCadence(1.0 / period_, t.speed, t.atLeast).speed;
    Log(L"Loaded %s: %ux%u, %d passes, %.1f%% of the usable area%s, path %.0f px, tour %.0f px (%s at %.1f px/s)",
        FileNameOf(src).c_str(), out->cache->Width(), out->cache->Height(), out->path.Passes(),
        out->path.Coverage() * 100, out->path.Clean() ? L"" : L" (could not avoid the margin)",
        out->path.Length(), t.span, FormatDuration(t.span / eff).c_str(), eff);
    return true;
}

// Next ready image in the rotation; images taken out of it are skipped unless no other
// image is ready.
int App::ReadyIndex(int from, int direction) const {
    int n = (int)sources_.size();
    if (n == 0) return -1;
    for (int pass = 0; pass < 2; pass++) {
        for (int k = 1; k <= n; k++) {
            int i = ((from + direction * k) % n + n) % n;
            if (ready_[i] && (pass == 1 || Enabled((size_t)i))) return i;
        }
    }
    return -1;
}

int App::PickNext(int from, int direction) {
    const int n = (int)sources_.size();
    if (!cfg_.shuffle || n == 0) return ReadyIndex(from, direction);
    if (direction < 0) {
        // Back through the images shown before.
        while (!history_.empty()) {
            std::wstring name = history_.back();
            history_.pop_back();
            for (int i = 0; i < n; i++)
                if (i != from && ready_[i] && Enabled((size_t)i) && _wcsicmp(FileNameOf(sources_[i]).c_str(), name.c_str()) == 0)
                    return i;
        }
        return ReadyIndex(from, direction);
    }
    // A random ready image other than the current one, avoiding the most recent ones.
    std::vector<int> pool, fresh;
    for (int i = 0; i < n; i++) {
        if (i == from || !ready_[i] || !Enabled((size_t)i)) continue;
        pool.push_back(i);
        bool recent = false;
        const size_t keep = (size_t)(std::max)(0, (int)n / 2);
        for (size_t k = history_.size() > keep ? history_.size() - keep : 0; k < history_.size(); k++)
            recent |= _wcsicmp(FileNameOf(sources_[i]).c_str(), history_[k].c_str()) == 0;
        if (!recent) fresh.push_back(i);
    }
    const std::vector<int>& from_ = fresh.empty() ? pool : fresh;
    if (from_.empty()) return ReadyIndex(from, direction);
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return from_[(size_t)((q.QuadPart * 2654435761ull) >> 7) % from_.size()];
}

void App::FinishFade() {
    if (!fading_) return;
    if (fadeOld_.cache) renderer_.DropImage(fadeOld_.id);
    fadeOld_ = LoadedImage{};
    fadeFrom_ = DrawView{};
    fading_ = false;
    needRedraw_ = true;
}

void App::StartTransition(int direction) {
    overview_.Cancel();  // overview: back to 1:1 at once; the crossfade starts from the exact view
    FinishFade();
    const int n = (int)sources_.size();
    LoadedImage li;
    int idx = haveCur_ ? (int)curIndex_ : -1;
    bool loaded = false;
    const int from = idx;
    for (int attempt = 0; attempt < n && !loaded; attempt++) {
        idx = attempt == 0 ? PickNext(from, haveCur_ ? direction : 1) : ReadyIndex(idx, haveCur_ ? direction : 1);
        if (idx < 0) break;
        loaded = Load((size_t)idx, &li);  // a failure marks it not ready; try the next one
    }
    if (!loaded) return;
    const double now = NowSeconds();
    if (haveCur_) {
        int x, y;
        cur_.path.AtPixel(distance_, &x, &y);
        if (direction > 0) {
            history_.push_back(FileNameOf(cur_.source));
            if (history_.size() > 100) history_.erase(history_.begin());
        }
        fadeOld_ = std::move(cur_);
        fadeFrom_ = DrawView{fadeOld_.cache.get(), fadeOld_.id, x, y};
    } else {
        fadeFrom_ = DrawView{};  // fade in from black
    }
    cur_ = std::move(li);
    curIndex_ = (size_t)idx;
    haveCur_ = true;
    tourStart_ = 0;
    if (cfg_.randomStart && cur_.path.Length() >= 1) {
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        tourStart_ = (double)((uint64_t)(q.QuadPart * 2654435761ull >> 5) % (uint64_t)cur_.path.Length());
    }
    traveled_ = 0;
    distance_ = PosAt(0);
    holdUntil_ = 0;
    UpdateTiming();  // the speed can differ per image (time mode "faster")
    fading_ = cfg_.fadeSeconds > 0;
    fadeStart_ = now;
    fadeDur_ = cfg_.fadeSeconds;
    if (!fading_ && fadeOld_.cache) {
        renderer_.DropImage(fadeOld_.id);
        fadeOld_ = LoadedImage{};
    }
    needRedraw_ = true;
    nextFrameAt_ = 0;
    SaveNow();
    OverviewRearm();  // overview: the new image's stops
}

void App::UpdateTiming() {
    lastTiming_ = NowSeconds();
    DWM_TIMING_INFO ti{};
    ti.cbSize = sizeof(ti);
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    double period = 0, vblank = 0;
    if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti)) && ti.qpcRefreshPeriod > 0) {
        period = (double)ti.qpcRefreshPeriod / (double)freq.QuadPart;
        vblank = (double)ti.qpcVBlank / (double)freq.QuadPart;
    } else {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        double hz = EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1
                        ? dm.dmDisplayFrequency
                        : 60.0;
        period = 1.0 / hz;
        vblank = NowSeconds();
    }
    if (period < 1.0 / 1000 || period > 1.0 / 10) period = 1.0 / 60;
    double hz = 1.0 / period;
    const bool own = haveCur_ && cur_.speed > 0;
    const Cadence c = ChooseCadence(hz, own ? cur_.speed : cfg_.speed, own && cur_.atLeast);
    if (c.n != frameN_ || c.step != step_ || std::fabs(period - period_) > 1e-5) {
        Log(L"Display refresh %.2f Hz: %d px every %d refresh%s = %.2f px/s", hz, c.step, c.n, c.n == 1 ? L"" : L"es",
            c.speed);
    }
    period_ = period;
    vblank_ = vblank;
    frameN_ = c.n;
    step_ = c.step;
    effFps_ = c.speed;
}

// Next frame: frameN_ refreshes after the previous one, on the vblank grid. We wake half
// a refresh early so the frame is presented in time for that vblank.
void App::ScheduleNextFrame(double now) {
    // overview: every refresh while one plays (brake, zoom and launch run per refresh).
    const int n = (fading_ || overview_.EveryRefresh()) ? 1 : frameN_;
    double target = nextFrameAt_ > 0 ? nextFrameAt_ + period_ * 0.5 + n * period_ : now + n * period_;
    if (target < now + period_ * 0.5) target = now + period_ * 0.5 + n * period_;  // fell behind: skip ahead
    double k = std::round((target - vblank_) / period_);
    nextFrameAt_ = vblank_ + k * period_ - period_ * 0.5;
}

void App::Render(bool force) {
    if (!rendererReady_ || !haveCur_) return;
    const double now = NowSeconds();
    if (fullscreen_ && !force) return;
    // Covered by other windows: Windows does not show us, so only check now and then.
    if (occluded_ && !force && now - lastDraw_ < 0.5) return;
    int x, y;
    cur_.path.AtPixel(distance_, &x, &y);
    // overview: while zoomed, a frame is due only when the overview asks for one.
    const bool unchanged = overview_.Zoomed() || (x == drawnX_ && y == drawnY_);
    if (!fading_ && !needRedraw_ && !force && !occluded_ && unchanged && !overview_.WantsFrame()) return;
    DrawView a{cur_.cache.get(), cur_.id, x, y};
    HRESULT hr = E_FAIL;
    bool complete = true;
    // overview: the zoomed frame instead of the 1:1 view. A failed Draw has already left the
    // zoom (Zoomed() is false), and the normal draw below shows the exact view.
    bool zoomedDrawn = false;
    if (overview_.Zoomed() && !fading_) {
        hr = overview_.Draw(renderer_);
        zoomedDrawn = SUCCEEDED(hr);
        if (!zoomedDrawn && overview_.Zoomed()) overview_.Cancel();
    }
    if (zoomedDrawn) {
        // overview: presented by Draw.
    } else if (fading_) {
        float t = (float)((now - fadeStart_) / fadeDur_);
        t = t < 0 ? 0 : (t > 1 ? 1 : t);
        t = t * t * (3 - 2 * t);  // smoothstep
        hr = renderer_.Draw(fadeFrom_, &a, t, &complete);
    } else {
        hr = renderer_.Draw(a, nullptr, 0, &complete);
    }
    lastDraw_ = now;
    if (hr == S_OK && !fading_ && !overview_.Active()) MeasureCadence(now);  // overview: not its frames
    else lastPresentAt_ = 0;
    bool occ = hr == DXGI_STATUS_OCCLUDED;
    if (occ != occluded_) {
        occluded_ = occ;
        if (!occ) needRedraw_ = true;
    }
    if (SUCCEEDED(hr)) {
        // overview: after a zoomed frame the next 1:1 frame (the landing) is drawn in full.
        drawnX_ = zoomedDrawn ? INT_MIN : x;
        drawnY_ = zoomedDrawn ? INT_MIN : y;
        needRedraw_ = !complete;  // unreadable tiles were drawn black: try again next frame
    }
    // Look ahead: upload tiles the view will need in the next few seconds.
    if (!fading_ && !occluded_) {
        int px, py;
        cur_.path.AtPixel(distance_ + effFps_ * 4.0, &px, &py);
        renderer_.Prefetch(DrawView{cur_.cache.get(), cur_.id, px, py}, 2);
    }
}

void App::MeasureCadence(double now) {
    if (lastPresentAt_ > 0 && now - lastPresentAt_ < 0.5) {
        int k = (int)std::lround((now - lastPresentAt_) / period_);
        cpuHist_[(std::min)(9, (std::max)(0, k))]++;
    }
    lastPresentAt_ = now;
    DXGI_FRAME_STATISTICS fs{};
    if (renderer_.FrameStats(&fs)) {
        if (lastPresentCount_ && fs.PresentCount == lastPresentCount_ + 1 && fs.SyncRefreshCount > lastSyncRefresh_) {
            UINT d = fs.SyncRefreshCount - lastSyncRefresh_;
            dxgiHist_[(std::min)(9u, d)]++;
        }
        lastPresentCount_ = fs.PresentCount;
        lastSyncRefresh_ = fs.SyncRefreshCount;
    } else {
        lastPresentCount_ = 0;
    }
}

void App::Tick() {
    const double now = NowSeconds();

    if (!haveCur_ && AnyReady()) {
        EnsureWallpaper();  // first image ready: take over the desktop now (sizes the plan)
        // Resume where the last session stopped, if that image is still available.
        PlayState st = LoadState();
        for (size_t i = 0; i < sources_.size() && !haveCur_; i++) {
            if (!ready_[i] || !Enabled(i) || _wcsicmp(FileNameOf(sources_[i]).c_str(), st.image.c_str()) != 0) continue;
            LoadedImage li;
            if (Load(i, &li)) {
                cur_ = std::move(li);
                curIndex_ = i;
                haveCur_ = true;
                const double L = cur_.path.Length();
                const double pos = (std::min)(std::floor(st.distance), L);
                traveled_ = (std::min)(std::floor(st.traveled < 0 ? pos : st.traveled), cur_.span);
                tourStart_ = pos - traveled_;
                if (tourStart_ < 0) tourStart_ += L;
                tourStart_ = (std::max)(0.0, (std::min)(L, tourStart_));
                distance_ = PosAt(traveled_);
                UpdateTiming();
                fading_ = cfg_.fadeSeconds > 0;  // fade in from black
                fadeFrom_ = DrawView{};
                fadeStart_ = now;
                fadeDur_ = (std::min)(cfg_.fadeSeconds, 1.5);
                needRedraw_ = true;
                Log(L"Resuming %s at %.0f px", FileNameOf(cur_.source).c_str(), distance_);
                OverviewRearm();  // overview: a stop at the saved position is not replayed
            }
        }
        if (!haveCur_) StartTransition(+1);
    }

    if (attachDirty_) {
        attachDirty_ = false;
        if (wall_ && !StillAttached(wall_, host_)) {
            EnsureWallpaper();
            needRedraw_ = true;
        }
    }
    // Health checks every 2 s: still attached? fullscreen app running? refresh rate changed?
    if (now - lastHealth_ > 2.0) {
        lastHealth_ = now;
        // Until the first image is ready the normal Windows wallpaper stays visible.
        if ((haveCur_ || AnyReady()) && !EnsureWallpaper()) Log(L"Desktop not available yet; retrying");
        if (cfg_.pauseWhenFullscreen) {
            QUERY_USER_NOTIFICATION_STATE q = QUNS_ACCEPTS_NOTIFICATIONS;
            bool fs = SUCCEEDED(SHQueryUserNotificationState(&q)) &&
                      (q == QUNS_BUSY || q == QUNS_RUNNING_D3D_FULL_SCREEN || q == QUNS_PRESENTATION_MODE);
            if (fs != fullscreen_) {
                fullscreen_ = fs;
                if (!fs) needRedraw_ = true;
                Log(L"Fullscreen app %s", fs ? L"started: drawing paused" : L"ended: drawing resumed");
            }
        }
        if (cfg_.pauseOnBattery) {
            SYSTEM_POWER_STATUS ps{};
            bool batt = GetSystemPowerStatus(&ps) && ps.ACLineStatus == 0;
            if (batt != onBattery_) Log(L"%s", batt ? L"On battery: pan paused" : L"On mains power: pan resumed");
            onBattery_ = batt;
        }
        if (now - lastTiming_ > 10.0) UpdateTiming();  // also re-syncs the vblank phase
    }
    // overview: every tick, animating or not: a fullscreen app or a long pause cancels and
    // frees its memory; a cancelled zoom is redrawn at 1:1.
    if (overview_.Poll(now, Paused(), fullscreen_)) needRedraw_ = true;

    const bool animating = haveCur_ && (fading_ || !Paused());
    if (animating && now >= nextFrameAt_ - 0.0005) {
        ScheduleNextFrame(now);
        if (fading_) {
            if (now - fadeStart_ >= fadeDur_) {
                FinishFade();
                Log(L"Now showing %s", FileNameOf(cur_.source).c_str());
            }
        } else {
            const double span = cur_.span;
            // overview: owns the movement while it brakes, stands still and launches (whole
            // pixels per refresh); otherwise (always with overview = 0) the pan moves step_.
            const OverviewStep ov = overview_.Tick(OverviewHostNow(), now);
            if (ov.owns && ov.advance == 0) {
                // overview: standing still this refresh (or a brake/launch refresh with no whole pixel)
            } else if (traveled_ < span) {
                const double t1 = (std::min)(span, traveled_ + (ov.owns ? ov.advance : step_));
                const double s1 = PosAt(t1);
                // A separate area of the same image, or the wrap from the path's end back to its
                // start (random start): crossfade there instead of panning over the gap.
                if (s1 < distance_ || cur_.path.CrossesJump(distance_, s1)) {
                    int x, y;
                    cur_.path.AtPixel(distance_, &x, &y);
                    fadeFrom_ = DrawView{cur_.cache.get(), cur_.id, x, y};
                    fading_ = true;
                    fadeStart_ = now;
                    fadeDur_ = (std::max)(1.0, (std::min)(cfg_.fadeSeconds, 2.0));
                }
                traveled_ = t1;
                distance_ = s1;
            } else {
                // At least 5 s per image, so a tiny tour with no minimum cannot flip images every frame.
                if (holdUntil_ == 0)
                    holdUntil_ = now + (std::max)(0.0, (std::max)(5.0, cfg_.minSecondsPerImage) - span / effFps_);
                if (now >= holdUntil_) StartTransition(+1);
            }
        }
        Render(false);
    } else if (needRedraw_ && haveCur_) {
        Render(false);  // paused or between frames, but something needs drawing
    }

    if (haveCur_ && now - lastSave_ > 30.0) {
        lastSave_ = now;
        SaveNow();
    }
    if (now - lastTip_ > 5.0) {
        lastTip_ = now;
        UpdateTip();
    }
}

std::wstring App::StatusText() const {
    const std::wstring act = Activity();
    if (!haveCur_) {
        if (!act.empty()) return act;
        return sources_.empty() ? L"No images in " + cfg_.imagesDir : L"Preparing images (first run decodes them once)...";
    }
    const double span = cur_.span;
    double pct = span > 0 ? traveled_ * 100.0 / span : 100.0;
    wchar_t b[512];
    _snwprintf_s(b, _TRUNCATE, L"%s  -  %.1f%%, %s left%s", DisplayName(cur_.source).c_str(), pct,
                 FormatDuration((span - traveled_) / effFps_).c_str(), Paused() ? L" (paused)" : L"");
    return b;
}

void App::UpdateTip() {
    std::wstring tip = std::wstring(APP_TITLE) + L"\n" + StatusText();
    std::wstring act = Activity();
    if (haveCur_ && !act.empty()) tip += L"\n" + act;
    tray_.SetTip(tip);
}

void App::WriteStatusFile() {
    std::wstring p = JoinPath(AppDataDir(), L"status.ini");
    DeleteFileW(p.c_str());
    EnsureUnicodeIni(p);
    auto put = [&](const wchar_t* k, const std::wstring& v) {
        WritePrivateProfileStringW(L"status", k, v.c_str(), p.c_str());
    };
    int x = 0, y = 0;
    if (haveCur_) cur_.path.AtPixel(distance_, &x, &y);
    wchar_t num[64];
    put(L"image", haveCur_ ? cur_.source : L"");
    put(L"cache", haveCur_ ? cur_.cache->Path() : L"");
    put(L"x", std::to_wstring(x));
    put(L"y", std::to_wstring(y));
    put(L"drawn_x", std::to_wstring(drawnX_));
    put(L"drawn_y", std::to_wstring(drawnY_));
    put(L"view_w", std::to_wstring(renderer_.Width()));
    put(L"view_h", std::to_wstring(renderer_.Height()));
    put(L"paused", Paused() ? L"1" : L"0");
    put(L"fading", fading_ ? L"1" : L"0");
    put(L"overview", overview_.StatusName());  // overview: "off", "idle" or the phase playing
    put(L"occluded", occluded_ ? L"1" : L"0");
    put(L"fullscreen", fullscreen_ ? L"1" : L"0");
    put(L"distance", std::to_wstring((long long)distance_));
    put(L"length", haveCur_ ? std::to_wstring((long long)cur_.path.Length()) : L"0");
    put(L"tour_start", std::to_wstring((long long)tourStart_));
    put(L"traveled", std::to_wstring((long long)traveled_));
    put(L"span", haveCur_ ? std::to_wstring((long long)cur_.span) : L"0");
    put(L"step_px", std::to_wstring(step_));
    put(L"passes", haveCur_ ? std::to_wstring(cur_.path.Passes()) : L"0");
    _snwprintf_s(num, _TRUNCATE, L"%.1f", haveCur_ ? cur_.path.Coverage() * 100 : 0.0);
    put(L"coverage_percent", num);
    _snwprintf_s(num, _TRUNCATE, L"%.3f", 1.0 / period_);
    put(L"refresh_hz", num);
    put(L"refreshes_per_frame", std::to_wstring(frameN_));
    _snwprintf_s(num, _TRUNCATE, L"%.3f", effFps_ / step_);
    put(L"fps", num);
    _snwprintf_s(num, _TRUNCATE, L"%.3f", effFps_);
    put(L"speed_px_per_s", num);
    std::wstring dh, ch;
    for (int i = 1; i < 10; i++) {
        dh += std::to_wstring(i) + (i == 9 ? L"+:" : L":") + std::to_wstring(dxgiHist_[i]) + L" ";
        ch += std::to_wstring(i) + (i == 9 ? L"+:" : L":") + std::to_wstring(cpuHist_[i]) + L" ";
    }
    put(L"dxgi_refreshes_between_frames", dh);
    put(L"cpu_refreshes_between_presents", ch);
    put(L"layout", host_.modernLayout ? L"24H2+" : L"legacy");
    put(L"resident_tiles", std::to_wstring(renderer_.ResidentTiles()));
    put(L"status", StatusText());
    put(L"activity", Activity());
    std::wstring readyList;
    for (size_t i = 0; i < sources_.size(); i++)
        readyList += FileNameOf(sources_[i]) + (ready_[i] ? L"=ready; " : L"=preparing; ");
    put(L"images", readyList);
}

void App::Command(WPARAM cmd) {
    switch (cmd) {
    case CMD_NEXT: StartTransition(+1); break;
    case CMD_PREV: StartTransition(-1); break;
    case CMD_TOGGLE_PAUSE: userPaused_ = !userPaused_; break;
    case CMD_PAUSE: userPaused_ = true; break;
    case CMD_RESUME: userPaused_ = false; break;
    case CMD_EXIT: running_ = false; break;
    case CMD_RESCAN:
        Rescan();
        rescanRequested_ = true;
        SetEvent(ingestWake_);
        break;
    case CMD_WRITE_STATUS: WriteStatusFile(); break;
    case CMD_RELOAD_CONFIG: ReloadConfig(); break;
    }
    UpdateTip();
}

LRESULT App::ControlProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == taskbarCreated_ && taskbarCreated_) {
        Log(L"Explorer restarted; re-attaching");
        tray_.Recreate();
        lastHealth_ = 0;  // re-check the desktop right away
        return 0;
    }
    switch (m) {
    case WM_APP_COMMAND: Command(w); return 1;
    case WM_APP_CACHE_READY: Rescan(); return 0;
    case WM_APP_TRAY:
        // NOTIFYICON_VERSION_4: right-click = WM_CONTEXTMENU, left-click = NIN_SELECT.
        switch (LOWORD(l)) {
        case WM_CONTEXTMENU: tray_.ShowMenu(userPaused_, StatusText()); break;
        case NIN_SELECT:
        case NIN_KEYSELECT: Command(CMD_TOGGLE_PAUSE); break;
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDM_NEXT: Command(CMD_NEXT); break;
        case IDM_PREV: Command(CMD_PREV); break;
        case IDM_PAUSE: Command(CMD_TOGGLE_PAUSE); break;
        case IDM_OPEN_IMAGES: ShellExecuteW(nullptr, L"open", cfg_.imagesDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
        case IDM_OPEN_SETTINGS: OpenSettingsWindow(); break;
        case IDM_EXIT: running_ = false; break;
        }
        return 0;
    case WM_WTSSESSION_CHANGE:
        if (w == WTS_SESSION_LOCK) locked_ = true;
        if (w == WTS_SESSION_UNLOCK) {
            locked_ = false;
            needRedraw_ = true;
        }
        return 0;
    case WM_POWERBROADCAST:
        if (w == PBT_POWERSETTINGCHANGE) {
            auto* ps = reinterpret_cast<POWERBROADCAST_SETTING*>(l);
            if (ps && IsEqualGUID(ps->PowerSetting, GUID_CONSOLE_DISPLAY_STATE) && ps->DataLength >= sizeof(DWORD)) {
                DWORD state = *reinterpret_cast<DWORD*>(ps->Data);
                displayOff_ = (state == 0);
                if (!displayOff_) needRedraw_ = true;
            }
        } else if (w == PBT_APMRESUMEAUTOMATIC || w == PBT_APMRESUMESUSPEND) {
            lastHealth_ = 0;
            needRedraw_ = true;
        }
        return TRUE;
    case WM_DISPLAYCHANGE:
    case WM_SETTINGCHANGE:
        lastHealth_ = 0;
        lastTiming_ = 0;
        needRedraw_ = true;
        return 0;
    case WM_ENDSESSION:
        if (w && haveCur_) SaveNow();
        return 0;
    case WM_CLOSE: running_ = false; return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

LRESULT App::WallpaperProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        EndPaint(h, &ps);
        needRedraw_ = true;
        return 0;
    }
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_NCHITTEST: return HTTRANSPARENT;  // clicks go to the desktop
    }
    return DefWindowProcW(h, m, w, l);
}

int App::Run() {
    cfg_ = LoadConfig();
    EnsureDir(cfg_.imagesDir);
    EnsureDir(cfg_.cacheDir);
    Log(L"Starting. images=%s cache=%s speed=%.1f px/s", cfg_.imagesDir.c_str(), cfg_.cacheDir.c_str(), cfg_.speed);

    icon_ = (HICON)LoadImageW(inst_, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON),
                              GetSystemMetrics(SM_CYICON), 0);
    iconSmall_ = (HICON)LoadImageW(inst_, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                   GetSystemMetrics(SM_CYSMICON), 0);
    taskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");
    if (!CreateControlWindow()) return 1;
    ChangeWindowMessageFilterEx(control_, taskbarCreated_, MSGFLT_ALLOW, nullptr);
    tray_.Create(control_, iconSmall_ ? iconSmall_ : icon_);
    WTSRegisterSessionNotification(control_, NOTIFY_FOR_THIS_SESSION);
    HPOWERNOTIFY pn = RegisterPowerSettingNotification(control_, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);

    timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer_) timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    UpdateTiming();

    // Kill-on-close job: a cache builder never outlives the wallpaper.
    ingestJob_ = CreateJobObjectW(nullptr, nullptr);
    if (ingestJob_) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(ingestJob_, JobObjectExtendedLimitInformation, &li, sizeof(li));
    }

    Rescan();
    // Explorer may still be starting at sign-in: retry for up to 30 s, keeping messages flowing.
    for (int i = 0; i < 30 && AnyReady() && !EnsureWallpaper(); i++) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 1000, QS_ALLINPUT);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
    }
    ingestWake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ingest_ = std::thread([this] { IngestThread(); });

    UpdateTip();
    while (running_) {
        Tick();
        const double now = NowSeconds();
        const bool animating = haveCur_ && (fading_ || !Paused());
        double wait = animating ? nextFrameAt_ - now : 0.25;
        if (needRedraw_ && haveCur_ && !animating) wait = 0.05;
        if (wait > 0.25) wait = 0.25;  // keep attachment/health checks responsive
        if (wait > 0.0002) {
            LARGE_INTEGER due;
            due.QuadPart = -(LONGLONG)(wait * 1e7);
            SetWaitableTimerEx(timer_, &due, 0, nullptr, nullptr, nullptr, 0);
            MsgWaitForMultipleObjectsEx(1, &timer_, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) running_ = false;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    Log(L"Exiting");
    if (haveCur_) SaveNow();
    overview_.Shutdown();  // overview: its thread, memory and GPU objects, before the renderer goes
    cancelIngest_ = true;
    CancelActiveDownload();
    SetEvent(ingestWake_);
    if (ingest_.joinable()) ingest_.join();
    if (ingestJob_) CloseHandle(ingestJob_);
    tray_.Remove();
    if (shellHook_) UnhookWinEvent(shellHook_);
    if (pn) UnregisterPowerSettingNotification(pn);
    WTSUnRegisterSessionNotification(control_);
    cur_ = LoadedImage{};
    fadeOld_ = LoadedImage{};
    DestroyWallpaper();
    DestroyWindow(control_);
    return 0;
}

// ---------------------------------------------------------------------------------------
// --check-paths [W H]: plans every prepared image for a W x H view (default: the virtual
// screen) and checks, independently of the planner, that no position along the path shows
// a margin block, then reads the pixels at many positions looking for solid black areas.
int CheckPaths(int argc, wchar_t** argv) {
    Config cfg = LoadConfig();
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (argc >= 4) {
        vw = _wtoi(argv[2]);
        vh = _wtoi(argv[3]);
    }
    int failures = 0;
    for (auto& src : ListSources(cfg.imagesDir, cfg.cacheDir)) {
        std::wstring cp = CachePathFor(cfg.cacheDir, src);
        CacheImage c;
        std::string err;
        if (!CacheIsValid(cp, src) || !c.Open(cp, &err)) {
            printf("%s: not prepared\n", WideToUtf8(FileNameOf(src)).c_str());
            continue;
        }
        PlanParams pp;
        pp.imageW = (int)c.Width();
        pp.imageH = (int)c.Height();
        pp.viewW = vw;
        pp.viewH = vh;
        pp.map = c.Map().data();
        pp.mapW = (int)c.MapW();
        pp.mapH = (int)c.MapH();
        pp.mapBlock = MAP_BLOCK;
        pp.rows = cfg.tour == TourMode::Passes ? cfg.rows : 0;
        pp.overlap = cfg.overlap;
        pp.skipEmpty = cfg.skipEmpty;
        PanPath path;
        path.Build(pp);
        // Map check at every 4th pixel of the path.
        const int mw = (int)c.MapW(), mh = (int)c.MapH(), B = MAP_BLOCK;
        std::vector<int> ps((size_t)(mw + 1) * (mh + 1), 0);
        for (int y = 0; y < mh; y++)
            for (int x = 0; x < mw; x++)
                ps[(size_t)(y + 1) * (mw + 1) + x + 1] = (c.Map()[(size_t)y * mw + x] < 128) +
                    ps[(size_t)y * (mw + 1) + x + 1] + ps[(size_t)(y + 1) * (mw + 1) + x] - ps[(size_t)y * (mw + 1) + x];
        long long checked = 0, bad = 0;
        int x, y;
        for (double sdist = 0; sdist <= path.Length(); sdist += 4) {
            path.AtPixel(sdist, &x, &y);
            int bx0 = (std::max)(0, x / B), by0 = (std::max)(0, y / B);
            int bx1 = (std::min)(mw, (x + vw + B - 1) / B), by1 = (std::min)(mh, (y + vh + B - 1) / B);
            int n = ps[(size_t)by1 * (mw + 1) + bx1] - ps[(size_t)by0 * (mw + 1) + bx1] -
                    ps[(size_t)by1 * (mw + 1) + bx0] + ps[(size_t)by0 * (mw + 1) + bx0];
            bool outside = x < 0 || y < 0 || x + vw > (int)c.Width() || y + vh > (int)c.Height();
            checked++;
            if ((n || outside) && pp.imageW >= vw && pp.imageH >= vh) bad++;
        }
        // Pixel check at 200 positions: longest run of exact black in any row, and any solid
        // black 32x32 block.
        int longestRun = 0, solidBlocks = 0;
        std::vector<uint8_t> rgb;
        for (int k = 0; k <= 200; k++) {
            path.AtPixel(path.Length() * k / 200.0, &x, &y);
            if (!c.ReadRegion(x, y, vw, vh, &rgb)) continue;
            std::vector<uint8_t> blackCol(((size_t)vw + 31) / 32 * (((size_t)vh + 31) / 32), 0);
            std::vector<int> cnt(blackCol.size(), 0);
            for (int yy = 0; yy < vh; yy++) {
                const uint8_t* p = rgb.data() + (size_t)yy * vw * 3;
                int run = 0;
                for (int xx = 0; xx < vw; xx++, p += 3) {
                    bool blk = p[0] == 0 && p[1] == 0 && p[2] == 0;
                    run = blk ? run + 1 : 0;
                    if (run > longestRun) longestRun = run;
                    if (blk) cnt[(size_t)(yy / 32) * ((vw + 31) / 32) + xx / 32]++;
                }
            }
            for (int v : cnt)
                if (v >= 32 * 32) solidBlocks++;
        }
        printf("%-34s %d passes, coverage %5.1f%%, %s, path %.0f px: %lld positions checked, %lld show margin; "
               "pixels: longest black run %d px, solid black 32x32 blocks %d\n",
               WideToUtf8(FileNameOf(src)).c_str(), path.Passes(), path.Coverage() * 100,
               path.Clean() ? "clean" : "NOT CLEAN", path.Length(), checked, bad, longestRun, solidBlocks);
        printf("%-34s row changes: %d, starting sideways: %d, row ends shortened: %lld px\n", "", path.Turns(),
               path.SidewaysStarts(), path.TrimmedPixels());
        if (bad || solidBlocks || !path.Clean()) failures++;
    }
    printf(failures ? "FAIL\n" : "PASS\n");
    return failures ? 1 : 0;
}

// Command line.

bool g_console = false;

void AttachParentConsole() {
    // Output already redirected to a file or pipe: the C runtime is set up to use it.
    DWORD type = GetFileType(GetStdHandle(STD_OUTPUT_HANDLE));
    if (type == FILE_TYPE_DISK || type == FILE_TYPE_PIPE) {
        g_console = true;
        return;
    }
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* f;
        freopen_s(&f, "CONOUT$", "w", stdout);
        freopen_s(&f, "CONOUT$", "w", stderr);
        g_console = true;
        printf("\n");
    }
}

bool SendToRunning(WPARAM cmd) {
    HWND ctl = FindWindowW(CONTROL_CLASS, nullptr);
    if (!ctl) {
        printf("Telescope Background is not running.\n");
        return false;
    }
    DWORD_PTR result = 0;
    return SendMessageTimeoutW(ctl, WM_APP_COMMAND, cmd, 0, SMTO_ABORTIFHUNG, 5000, &result) != 0;
}

int PrepareAll() {
    Config c = LoadConfig();
    EnsureDir(c.cacheDir);
    std::vector<std::wstring> list = ListSources(c.imagesDir, c.cacheDir);
    printf("Images folder: %s (%zu images)\n", WideToUtf8(c.imagesDir).c_str(), list.size());
    int failures = 0;
    for (auto& src : list) {
        std::wstring dst = CachePathFor(c.cacheDir, src);
        if (CacheIsValid(dst, src)) {
            printf("%s: ready\n", WideToUtf8(FileNameOf(src)).c_str());
            continue;
        }
        if (!FileExists(src)) {
            printf("%s: source missing and no valid cache\n", WideToUtf8(FileNameOf(src)).c_str());
            failures++;
            continue;
        }
        std::string err;
        if (!BuildCache(src, dst, DefaultThreads(c), nullptr, &err)) {
            printf("  FAILED: %s\n", err.c_str());
            DeleteFileW((dst + L".tmp").c_str());
            failures++;
        }
    }
    if (HWND ctl = FindWindowW(CONTROL_CLASS, nullptr)) PostMessageW(ctl, WM_APP_COMMAND, CMD_RESCAN, 0);
    return failures ? 1 : 0;
}

void PrintHelp() {
    printf(
        "Telescope Background - live wallpaper that pans across huge images at 1 image pixel per screen pixel.\n\n"
        "  TelescopeBackground.exe                 installed copy: run the wallpaper (started at sign-in);\n"
        "                                          any other copy: open the one-click setup\n"
        "  --run                                   run the wallpaper from this copy without installing\n"
        "  --install [--images DIR] [--cache DIR] [--no-start]\n"
        "                                          install for this user, start at sign-in, start now\n"
        "  --uninstall [--delete-data]             stop and remove; --delete-data also deletes the NASA\n"
        "                                          images, prepared copies and settings\n"
        "  --prepare                               decode all new images into the cache now, with progress\n"
        "  --download-images [DIR]                 download the missing NASA images now (resumable)\n"
        "  --next | --prev | --pause | --resume | --exit   control the running wallpaper\n"
        "  --status                                print what the running wallpaper is showing\n"
        "  --settings                              open the settings window\n"
        "  --verify-screen [W H]                   check that the screen shows exact image pixels\n"
        "  --check-paths [W H]                     check that no planned position shows black margin\n"
        "  --check-overviews [W H] [--zoom Z]      check every planned overview's wide view against the margin;\n"
        "                                          --zoom stands in for overview_zoom (1.5-64), nothing is saved\n\n"
        "Settings: %s\n",
        WideToUtf8(ConfigPath()).c_str());
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // Double-clicked outside the install folder (e.g. the downloaded file): one-click setup.
    if (argc < 2 && _wcsicmp(ExePath().c_str(), InstalledExePath().c_str()) != 0) return RunSetup();

    if (argc >= 2 && wcscmp(argv[1], L"--run") != 0) {
        std::wstring a = argv[1];
        if (a == L"--build-cache" && argc >= 4) {  // internal: used by the ingest thread (stdout -> ingest.log)
            int threads = argc >= 5 ? _wtoi(argv[4]) : 4;
            std::string err;
            bool ok = BuildCache(argv[2], argv[3], (std::max)(1, threads), nullptr, &err);
            if (!ok) {
                printf("  FAILED: %s\n", err.c_str());
                fflush(stdout);
                DeleteFileW((std::wstring(argv[3]) + L".tmp").c_str());
                if (err.find("rename") != std::string::npos) return kExitBusy;
            }
            return ok ? 0 : 1;
        }
        if (a == L"--settings") return RunSettings();
        AttachParentConsole();
        int rc = 0;
        if (a == L"--install") {
            std::wstring images, cache;
            bool start = true;
            for (int i = 2; i < argc; i++) {
                std::wstring o = argv[i];
                if (o == L"--images" && i + 1 < argc) images = argv[++i];
                else if (o == L"--cache" && i + 1 < argc) cache = argv[++i];
                else if (o == L"--no-start") start = false;
            }
            rc = Install(images, cache, start) ? 0 : 1;
        } else if (a == L"--uninstall") {
            bool del = argc >= 3 && wcscmp(argv[2], L"--delete-data") == 0;
            if (!g_console) {  // from Settings > Apps: ask
                int choice = AskUninstall(DataDirsText());
                if (choice == 0) return 1;
                del = choice == 2;
            }
            rc = Uninstall(del) ? 0 : 1;
        } else if (a == L"--prepare") {
            rc = PrepareAll();
        } else if (a == L"--next") {
            rc = SendToRunning(CMD_NEXT) ? 0 : 1;
        } else if (a == L"--prev") {
            rc = SendToRunning(CMD_PREV) ? 0 : 1;
        } else if (a == L"--pause") {
            rc = SendToRunning(CMD_PAUSE) ? 0 : 1;
        } else if (a == L"--resume") {
            rc = SendToRunning(CMD_RESUME) ? 0 : 1;
        } else if (a == L"--exit") {
            rc = StopRunningInstance(15000) ? 0 : 1;
        } else if (a == L"--status") {
            if (SendToRunning(CMD_WRITE_STATUS)) {
                std::wstring p = JoinPath(AppDataDir(), L"status.ini");
                HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
                if (f != INVALID_HANDLE_VALUE) {
                    std::vector<char> buf(65536);
                    DWORD got = 0;
                    ReadFile(f, buf.data(), (DWORD)buf.size() - 2, &got, nullptr);
                    CloseHandle(f);
                    std::wstring text;
                    if (got >= 2 && (uint8_t)buf[0] == 0xFF && (uint8_t)buf[1] == 0xFE)
                        text.assign((const wchar_t*)(buf.data() + 2), (got - 2) / 2);
                    else
                        text = Utf8ToWide(std::string(buf.data(), got));
                    printf("%s\n", WideToUtf8(text).c_str());
                }
            } else {
                rc = 1;
            }
        } else if (a == L"--verify-screen") {
            rc = RunVerifyScreen(argc, argv);
        } else if (a == L"--download-images") {
            // Downloads the missing NASA images into DIR (default: images_dir), with progress.
            Config c = LoadConfig();
            std::wstring dir = argc >= 3 ? argv[2] : c.imagesDir;
            EnsureDir(dir);
            std::atomic<bool> cancel{false};
            for (int i = 0; i < kBuiltinImageCount; i++) {
                std::wstring dst = JoinPath(dir, kBuiltinImages[i].name);
                if (FileExists(dst)) {
                    printf("have  %s\n", WideToUtf8(kBuiltinImages[i].name).c_str());
                    continue;
                }
                printf("get   %s\n", WideToUtf8(kBuiltinImages[i].name).c_str());
                std::string err;
                int lastPct = -1;
                bool ok = DownloadFile(kBuiltinImages[i].url, dst, kBuiltinImages[i].bytes, cancel, [&](uint64_t done, uint64_t total) {
                    int pct = total ? (int)(done * 100 / total) : 0;
                    if (pct / 10 != lastPct / 10) printf("      %3d%%  %.2f GB\n", pct, done / 1073741824.0);
                    lastPct = pct;
                    fflush(stdout);
                }, &err);
                if (!ok) {
                    printf("      FAILED: %s (run again to resume)\n", err.c_str());
                    rc = 1;
                }
            }
        } else if (a == L"--check-paths") {
            rc = CheckPaths(argc, argv);
        } else if (a == L"--check-overviews") {
            Config c = LoadConfig();
            rc = CheckOverviews(argc, argv, ListSources(c.imagesDir, c.cacheDir));
        } else {
            PrintHelp();
            rc = (a == L"--help" || a == L"-h" || a == L"/?") ? 0 : 1;
        }
        if (g_console) fflush(stdout);
        return rc;
    }

    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\TelescopeBackgroundInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        Log(L"Already running; exiting");
        return 0;
    }
    App app;
    g_app = &app;
    int rc = app.Run();
    g_app = nullptr;
    ReleaseMutex(mutex);
    CloseHandle(mutex);
    return rc;
}
