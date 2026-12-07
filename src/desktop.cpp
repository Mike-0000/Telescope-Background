#include "desktop.h"

#include "common.h"

namespace {
const UINT kSpawnWorkerW = 0x052C;  // undocumented Progman message used by all live-wallpaper tools

struct FindCtx {
    HWND workerWithIcons = nullptr;
    HWND wallpaperWorker = nullptr;
};

BOOL CALLBACK EnumTop(HWND h, LPARAM lp) {
    auto* ctx = reinterpret_cast<FindCtx*>(lp);
    HWND defView = FindWindowExW(h, nullptr, L"SHELLDLL_DefView", nullptr);
    if (defView) {
        ctx->workerWithIcons = h;
        // The wallpaper WorkerW is the next top-level WorkerW after the one with the icons.
        ctx->wallpaperWorker = FindWindowExW(nullptr, h, L"WorkerW", nullptr);
    }
    return TRUE;
}

// Slideshow guard (24H2+ layout). For each new picture Explorer creates a new WorkerW in
// Progman, moves it directly below SHELLDLL_DefView (above our window) and shows it, fully
// painted, about a millisecond later; it reaches the screen on the next composed frame.
// A dedicated thread hears EVENT_OBJECT_CREATE immediately (it owns no window, so unlike the
// UI thread its input is not attached to Explorer's busy desktop thread, and it is never
// busy rendering) and moves our window back on top within a fraction of a millisecond,
// normally before Explorer shows the new window.
struct Guard {
    HANDLE thread = nullptr;
    DWORD threadId = 0;
    HANDLE started = nullptr;
    // Written only while no guard thread runs.
    HWND wall = nullptr, parent = nullptr, defView = nullptr;
    DWORD explorerPid = 0;
} g_guard;

void KeepAboveNewWorker(HWND created) {
    const HWND wall = g_guard.wall, defView = g_guard.defView;
    if (!created || created == wall || GetParent(created) != g_guard.parent) return;
    wchar_t cls[16];
    if (!GetClassNameW(created, cls, 16) || wcscmp(cls, L"WorkerW") != 0) return;
    if (!IsWindow(wall) || GetParent(wall) != g_guard.parent || !IsWindow(defView)) return;
    // SWP_NOSENDCHANGING: the z-order changes at once, without first waiting for the UI
    // thread (which owns the window) to answer WM_WINDOWPOSCHANGING.
    const UINT swp = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING;
    LARGE_INTEGER freq, start, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);
    const LONGLONG limit = freq.QuadPart / 40;  // watch for at most 25 ms
    bool moved = false, movedWhileShown = false, timedOut = false;
    for (;;) {
        if (GetWindow(defView, GW_HWNDNEXT) != wall) {
            const bool shown = IsWindowVisible(created) != FALSE;
            SetWindowPos(wall, defView, 0, 0, 0, 0, swp);
            moved = true;
            movedWhileShown |= shown;
        } else if (IsWindowVisible(created) || !IsWindow(created)) {
            break;  // shown below us, or gone: done
        }
        QueryPerformanceCounter(&now);
        if (now.QuadPart - start.QuadPart > limit) {
            timedOut = true;
            break;
        }
        YieldProcessor();
    }
    if (movedWhileShown)
        Log(L"New desktop window %p was already shown when moved below ours; it may have been visible briefly",
            created);
    else if (timedOut && !moved)
        Log(L"New desktop window %p still hidden after 25 ms; the regular re-attach check will handle it", created);
}

void CALLBACK GuardEvent(HWINEVENTHOOK, DWORD, HWND hwnd, LONG idObject, LONG idChild, DWORD, DWORD) {
    if (idObject == OBJID_WINDOW && idChild == CHILDID_SELF) KeepAboveNewWorker(hwnd);
}

DWORD WINAPI GuardThread(void*) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    MSG msg;
    PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);  // create the message queue
    HWINEVENTHOOK hook = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_CREATE, nullptr, GuardEvent,
                                         g_guard.explorerPid, 0, WINEVENT_OUTOFCONTEXT);
    SetEvent(g_guard.started);
    if (!hook) return 1;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
    UnhookWinEvent(hook);
    return 0;
}
}  // namespace

void StopSlideshowGuard() {
    if (!g_guard.thread) return;
    PostThreadMessageW(g_guard.threadId, WM_QUIT, 0, 0);
    // The guard thread may be waiting for this (UI) thread to process a message sent by
    // SetWindowPos, so keep handling sent messages while waiting for it to end.
    const ULONGLONG deadline = GetTickCount64() + 2000;
    for (;;) {
        ULONGLONG t = GetTickCount64();
        if (t >= deadline) break;
        DWORD r = MsgWaitForMultipleObjects(1, &g_guard.thread, FALSE, (DWORD)(deadline - t), QS_SENDMESSAGE);
        if (r != WAIT_OBJECT_0 + 1) break;
        MSG msg;
        PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);  // dispatches sent messages
    }
    CloseHandle(g_guard.thread);
    g_guard.thread = nullptr;
    g_guard.threadId = 0;
}

void StartSlideshowGuard(HWND hwnd, const DesktopHost& host) {
    StopSlideshowGuard();
    if (!host.modernLayout) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(host.parent, &pid);
    if (!pid) return;
    g_guard.wall = hwnd;
    g_guard.parent = host.parent;
    g_guard.defView = host.insertAfter;
    g_guard.explorerPid = pid;
    if (!g_guard.started) g_guard.started = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_guard.thread = CreateThread(nullptr, 0, GuardThread, nullptr, 0, &g_guard.threadId);
    if (g_guard.thread) WaitForSingleObject(g_guard.started, 2000);
}

bool FindDesktopHost(DesktopHost* host) {
    *host = DesktopHost{};
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman) return false;
    DWORD_PTR result;
    SendMessageTimeoutW(progman, kSpawnWorkerW, 0xD, 0x1, SMTO_NORMAL, 1000, &result);
    SendMessageTimeoutW(progman, kSpawnWorkerW, 0, 0, SMTO_NORMAL, 1000, &result);

    HWND defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
    if (defView) {
        // 24H2+ layout (icons stay inside Progman).
        host->parent = progman;
        host->insertAfter = defView;
        host->modernLayout = true;
    } else {
        FindCtx ctx;
        EnumWindows(EnumTop, reinterpret_cast<LPARAM>(&ctx));
        if (!ctx.wallpaperWorker) return false;
        host->parent = ctx.wallpaperWorker;
        host->insertAfter = HWND_TOP;
    }
    GetClientRect(host->parent, &host->rect);
    if (host->rect.right <= 0 || host->rect.bottom <= 0) {
        // Fall back to the virtual screen size.
        host->rect = {0, 0, GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN)};
    }
    return true;
}

bool AttachToDesktop(HWND hwnd, const DesktopHost& host) {
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    style = (style & ~(LONG_PTR)(WS_POPUP | WS_OVERLAPPEDWINDOW)) | WS_CHILD | WS_CLIPSIBLINGS;
    SetWindowLongPtrW(hwnd, GWL_STYLE, style);
    if (!SetParent(hwnd, host.parent)) {
        Log(L"SetParent failed: %lu", GetLastError());
        return false;
    }
    SetWindowPos(hwnd, host.insertAfter, host.rect.left, host.rect.top, host.rect.right - host.rect.left,
                 host.rect.bottom - host.rect.top, SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
    ShowWindow(hwnd, SW_SHOWNA);
    StartSlideshowGuard(hwnd, host);  // no-op (stops any old guard) in the legacy layout
    Log(L"Attached to %s layout, parent %p, %ldx%ld", host.modernLayout ? L"24H2+" : L"legacy WorkerW",
        host.parent, host.rect.right - host.rect.left, host.rect.bottom - host.rect.top);
    return true;
}

bool StillAttached(HWND hwnd, const DesktopHost& host, const wchar_t** why) {
    const wchar_t* dummy;
    if (!why) why = &dummy;
    *why = L"";
    if (!host.parent || !IsWindow(host.parent)) { *why = L"desktop window gone"; return false; }
    if (GetParent(hwnd) != host.parent) { *why = L"not a child of the desktop window"; return false; }
    if (host.modernLayout) {
        // Our window must stay directly below the icon layer.
        HWND defView = FindWindowExW(host.parent, nullptr, L"SHELLDLL_DefView", nullptr);
        if (defView != host.insertAfter) { *why = L"icon layer replaced"; return false; }
        if (GetWindow(defView, GW_HWNDNEXT) != hwnd) { *why = L"z-order changed"; return false; }
    }
    if (!IsWindowVisible(hwnd)) { *why = L"hidden"; return false; }
    RECT r;
    GetClientRect(host.parent, &r);
    if (!EqualRect(&r, &host.rect)) { *why = L"desktop size changed"; return false; }
    return true;
}

bool RestoreZOrder(HWND hwnd, const DesktopHost& host) {
    if (!host.modernLayout || !host.parent || !IsWindow(host.parent) || GetParent(hwnd) != host.parent) return false;
    HWND defView = FindWindowExW(host.parent, nullptr, L"SHELLDLL_DefView", nullptr);
    if (!defView || defView != host.insertAfter) return false;
    if (GetWindow(defView, GW_HWNDNEXT) != hwnd) {
        SetWindowPos(hwnd, defView, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        Log(L"Restored z-order below the desktop icons");
    }
    return StillAttached(hwnd, host);
}

void RefreshStaticWallpaper() {
    // Repaint the desktop windows. Re-applying the wallpaper with SPI_SETDESKWALLPAPER
    // would also work but would switch a slideshow or Spotlight background to a single
    // picture, so it is avoided.
    const UINT flags = RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW | RDW_FRAME;
    if (HWND progman = FindWindowW(L"Progman", nullptr)) RedrawWindow(progman, nullptr, nullptr, flags);
    for (HWND w = FindWindowExW(nullptr, nullptr, L"WorkerW", nullptr); w;
         w = FindWindowExW(nullptr, w, L"WorkerW", nullptr))
        RedrawWindow(w, nullptr, nullptr, flags);
}
