// Shared helpers: paths, logging, string conversion.
#pragma once
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

#define APP_NAME L"TelescopeBackground"
#define APP_TITLE L"Telescope Background"

// Window class of the hidden control window; other instances talk to the running one through it.
#define CONTROL_CLASS L"TelescopeBackgroundControl"
#define WALLPAPER_CLASS L"TelescopeBackgroundWallpaper"

// Commands sent as WM_APP_COMMAND (wParam = command) to the control window.
enum AppCommand : WPARAM {
    CMD_NEXT = 1,
    CMD_PREV = 2,
    CMD_TOGGLE_PAUSE = 3,
    CMD_EXIT = 4,
    CMD_PAUSE = 5,
    CMD_RESUME = 6,
    CMD_RESCAN = 7,
    CMD_WRITE_STATUS = 8,  // write status.ini (used by --status and the screen test)
    CMD_RELOAD_CONFIG = 9, // re-read config.ini (sent by the settings window)
};
#define WM_APP_COMMAND (WM_APP + 1)
#define WM_APP_TRAY (WM_APP + 2)
#define WM_APP_CACHE_READY (WM_APP + 3)

std::wstring Utf8ToWide(const std::string& s);
std::string WideToUtf8(const std::wstring& s);

// %LOCALAPPDATA%\TelescopeBackground (created if missing).
std::wstring AppDataDir();
std::wstring JoinPath(const std::wstring& a, const std::wstring& b);
std::wstring FileNameOf(const std::wstring& path);
std::wstring ExePath();
bool FileExists(const std::wstring& path);
bool DirExists(const std::wstring& path);
void EnsureDir(const std::wstring& path);  // creates every missing level

// Creates path as an empty UTF-16 file (BOM only) if it does not exist, so the
// *PrivateProfileString* APIs store Unicode text in it.
void EnsureUnicodeIni(const std::wstring& path);

// Appends a timestamped line to AppDataDir()\log.txt (kept below ~1 MB).
void Log(const wchar_t* fmt, ...);

// Seconds from a monotonic high-resolution clock.
double NowSeconds();
