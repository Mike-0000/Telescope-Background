// Puts a window into the desktop's wallpaper layer: behind the desktop icons, above the
// static wallpaper. Handles both Explorer layouts:
//  * Windows 11 24H2 and later: Progman owns SHELLDLL_DefView (icons) and a WorkerW (the
//    static wallpaper) as child windows. Our window becomes a child of Progman placed
//    directly below SHELLDLL_DefView.
//  * Older Windows 10/11: after message 0x052C, Explorer splits the desktop into a
//    top-level WorkerW holding SHELLDLL_DefView and a second WorkerW behind it that draws
//    the wallpaper. Our window becomes a child of that second WorkerW.
#pragma once
#include <windows.h>

struct DesktopHost {
    HWND parent = nullptr;     // window we are a child of
    HWND insertAfter = nullptr; // z-order anchor (SHELLDLL_DefView in the new layout)
    bool modernLayout = false;
    RECT rect{};               // our client area, in parent client coordinates
};

// Finds (and if needed asks Explorer to create) the wallpaper layer.
bool FindDesktopHost(DesktopHost* host);
// Re-parents hwnd into the host and sizes it to cover the whole desktop. In the 24H2+ layout
// it also (re)starts the slideshow guard (see StartSlideshowGuard).
bool AttachToDesktop(HWND hwnd, const DesktopHost& host);
// True if hwnd is still correctly attached (Explorer may have restarted).
bool StillAttached(HWND hwnd, const DesktopHost& host, const wchar_t** why = nullptr);
// If the only thing wrong is the z-order (24H2+ layout), moves hwnd back directly below the
// icon layer without talking to Explorer. Returns true if hwnd is correctly attached afterwards;
// false means a full FindDesktopHost/AttachToDesktop is needed.
bool RestoreZOrder(HWND hwnd, const DesktopHost& host);
// Keeps Windows slideshow changes off the screen (24H2+ layout). For each new picture Explorer
// creates a new WorkerW, moves it directly below SHELLDLL_DefView (above hwnd) and shows it,
// fully painted, about a millisecond later. A background thread watches for it and puts hwnd
// back on top before it is shown. AttachToDesktop starts it; call from the UI thread (the one
// that owns hwnd). StopSlideshowGuard must be called before hwnd is destroyed.
void StartSlideshowGuard(HWND hwnd, const DesktopHost& host);
void StopSlideshowGuard();
// Makes Explorer repaint the static wallpaper (after our window goes away).
void RefreshStaticWallpaper();
