// Settings window: a sidebar with four pages (Motion, Overview, Images, System), live estimates
// of how long each image's tour takes with the settings being edited, and OK / Cancel / Apply.
// Plain Win32 and common controls, laid out in device-independent pixels and re-laid out
// when the window moves to a monitor with another DPI.
#include "settings_ui.h"

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <uxtheme.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "cache.h"
#include "common.h"
#include "config.h"
#include "install.h"
#include "tour.h"
#include "version.h"

namespace {

// Client size and regions, in device-independent pixels (96 DPI).
constexpr int kW = 860, kH = 680;
constexpr int kSide = 212;              // sidebar width
constexpr int kX0 = kSide + 32;         // content left
constexpr int kCW = kW - kX0 - 36;      // content width
constexpr int kFoot = 68;               // footer height
constexpr int kNavY = 112, kNavH = 40;  // first sidebar item, item height

const COLORREF kBg = RGB(255, 255, 255);
const COLORREF kSideBg = RGB(243, 244, 248);
const COLORREF kPanelBg = RGB(246, 248, 252);
const COLORREF kLine = RGB(229, 231, 236);
const COLORREF kText = RGB(26, 26, 26);
const COLORREF kMuted = RGB(96, 99, 106);
const COLORREF kAccent = RGB(0, 95, 184);

#define WM_APP_ESTIMATES (WM_APP + 20)
constexpr UINT_PTR kTimerEstimate = 1;

enum Id : int {
    ID_SPEED_TB = 1001,
    ID_SPEED_ED,
    ID_CADENCE,
    ID_PRESET0 = 1010,  // .. ID_PRESET0 + 5
    ID_TOUR_FULL = 1020,
    ID_TOUR_PASSES,
    ID_TOUR_TIME,
    ID_ROWS_ED,
    ID_ROWS_UD,
    ID_MIN_ED,
    ID_MIN_UD,
    ID_FIT_CB,
    ID_OVERLAP_TB,
    ID_OVERLAP_VAL,
    ID_SUMMARY,
    ID_LIST = 1040,
    ID_LIST_SUMMARY,
    ID_ORDER_NAME,
    ID_ORDER_SHUFFLE,
    ID_RANDOM_START,
    ID_FADE_ED,
    ID_FADE_UD,
    ID_HOLD_ED,
    ID_HOLD_UD,
    ID_SKIP_EMPTY,
    ID_P_LOCK = 1060,
    ID_P_FS,
    ID_P_BATT,
    ID_IMG_ED,
    ID_IMG_BR,
    ID_CACHE_ED,
    ID_CACHE_BR,
    ID_DOWNLOAD,
    ID_KEEP,
    ID_THREADS_ED,
    ID_THREADS_UD,
    ID_THREADS_NOTE,
    ID_LINKS,
    ID_STATUS = 1080,
    ID_APPLY,
    ID_OV_ENABLE = 1100,
    ID_OV_EVERY_ED,
    ID_OV_EVERY_UD,
    ID_OV_ZOOM_ED,
    ID_OV_ZOOM_UD,
    ID_OV_ZOOM_NOTE,
    ID_OV_ZOOM_HINT,
    ID_OV_ZOOMSEC_ED,
    ID_OV_ZOOMSEC_UD,
    ID_OV_HOLD_ED,
    ID_OV_HOLD_UD,
    ID_OV_SUMMARY,
    ID_OV_WHOLE,
    ID_OV_WHOLE_ED,
    ID_OV_WHOLE_UD,
};

struct Preset {
    const wchar_t* name;
    double speed;
};
const Preset kPresets[] = {{L"Drift", 10}, {L"Calm", 30}, {L"Steady", 60}, {L"Brisk", 150}, {L"Fast", 400}, {L"Rush", 1000}};

// Pages, in sidebar order. Each control is built with the page it belongs to.
enum Page : int { kPageMotion, kPageOverview, kPageImages, kPageSystem, kPageCount };
const wchar_t* kPages[kPageCount] = {L"Motion", L"Overview", L"Images", L"System"};
// Segoe Fluent Icons / MDL2 Assets glyphs: stopwatch, zoom out, photo, settings.
const wchar_t* kPageIcons[kPageCount] = {L"", L"", L"", L""};

// Time an overview spends braking, settling, landing and launching around its two zooms and
// its hold, in seconds (the phase lengths in overview.h: 1.5 + 0.8 + 0.6 + 1.5).
constexpr double kOverviewRampSeconds = 4.4;
// The overview zoom, as LoadConfig clamps overview_zoom.
constexpr double kMinOverviewZoom = 1.5, kMaxOverviewZoom = 64;

enum class Font { Body, Semibold, Caption, Section, Title, Icon, SideTitle };

std::wstring Fmt(const wchar_t* f, ...) {
    wchar_t b[512];
    va_list a;
    va_start(a, f);
    _vsnwprintf_s(b, _TRUNCATE, f, a);
    va_end(a);
    return b;
}

std::wstring Duration(double s) {
    if (s < 60) return L"under 1 min";
    const long long m = (long long)std::llround(s / 60);
    if (m < 60) return Fmt(L"%lld min", m);
    if (m < 48 * 60) return Fmt(L"%lld h %02lld min", m / 60, m % 60);
    return Fmt(L"%lld d %lld h", m / 1440, (m % 1440 + 30) / 60);
}

// Like Duration, but in seconds below a minute and a half ("24 seconds").
std::wstring ShortDuration(double s) {
    if (s < 90) return Fmt(L"%lld seconds", (long long)std::llround(s));
    return Duration(s);
}

// A value with at most one decimal place and no trailing ".0": 4, 5.5, 12.
std::wstring OneDecimal(double v) {
    const long t = std::lround(v * 10);
    return t % 10 ? Fmt(L"%ld.%ld", t / 10, t % 10) : Fmt(L"%ld", t / 10);
}

// A number typed by hand: digits with an optional decimal point, read the same way whatever
// the locale. '.' and ',' both count as the point (the number pad's decimal key types either).
// Anything after the number is ignored. False if the text does not start with a number.
bool ParseDecimal(const wchar_t* s, double* out) {
    while (*s == L' ') s++;
    double whole = 0, frac = 0, scale = 1;
    bool digits = false, point = false;
    for (; *s; s++) {
        if (*s >= L'0' && *s <= L'9') {
            digits = true;
            if (point) {
                frac = frac * 10 + (*s - L'0');
                scale *= 10;
            } else {
                whole = whole * 10 + (*s - L'0');
            }
        } else if ((*s == L'.' || *s == L',') && !point) {
            point = true;
        } else {
            break;
        }
    }
    if (!digits) return false;
    *out = whole + frac / scale;
    return true;
}

std::wstring Ordinal(int n) {
    if (n == 1) return L"every refresh";
    if (n == 2) return L"every 2nd refresh";
    if (n == 3) return L"every 3rd refresh";
    return Fmt(L"every %dth refresh", n);
}

std::wstring Num(double v) {
    if (v >= 100 || std::fabs(v - std::round(v)) < 0.05) return Fmt(L"%.0f", v);
    return Fmt(L"%.1f", v);
}

bool FontExists(const wchar_t* face) {
    HDC dc = GetDC(nullptr);
    LOGFONTW lf{};
    lf.lfCharSet = DEFAULT_CHARSET;
    wcsncpy_s(lf.lfFaceName, face, _TRUNCATE);
    bool found = false;
    EnumFontFamiliesExW(
        dc, &lf, [](const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM p) -> int {
            *(bool*)p = true;
            return 0;
        },
        (LPARAM)&found, 0);
    ReleaseDC(nullptr, dc);
    return found;
}

// Same listing rules as the wallpaper (ListSources in main.cpp): image files in the images
// folder, plus prepared copies of NASA images that were downloaded and then deleted.
bool HasImageExt(const std::wstring& name) {
    static const wchar_t* exts[] = {L".tif", L".tiff", L".png", L".jpg", L".jpeg", L".bmp", L".webp", L".jxr", L".wdp"};
    size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = name.substr(dot);
    for (auto& c : ext) c = (wchar_t)towlower(c);
    for (auto* e : exts)
        if (ext == e) return true;
    return false;
}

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

std::wstring PrettyName(const std::wstring& file) {
    std::wstring n = file;
    size_t dot = n.find_last_of(L'.');
    if (dot != std::wstring::npos) n.resize(dot);
    std::wstring out;  // "Roman_LargeMagellanicCloud" -> "Roman Large Magellanic Cloud"
    for (size_t i = 0; i < n.size(); i++) {
        wchar_t c = n[i] == L'_' ? L' ' : n[i];
        if (i > 0 && iswupper(c) && iswlower(n[i - 1])) out += L' ';
        out += c;
    }
    return out;
}

bool PickFolder(HWND owner, const wchar_t* title, std::wstring* dir) {
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return false;
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dlg->SetTitle(title);
    IShellItem* start = nullptr;
    if (!dir->empty() && DirExists(*dir) &&
        SUCCEEDED(SHCreateItemFromParsingName(dir->c_str(), nullptr, IID_PPV_ARGS(&start)))) {
        dlg->SetFolder(start);
        start->Release();
    }
    bool ok = false;
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item))) {
            PWSTR p = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
                *dir = p;
                CoTaskMemFree(p);
                ok = true;
            }
            item->Release();
        }
    }
    dlg->Release();
    return ok;
}

// Executable of the running wallpaper (to start it again after a restart).
std::wstring RunningWallpaperExe() {
    HWND ctl = FindWindowW(CONTROL_CLASS, nullptr);
    DWORD pid = 0;
    if (!ctl || !GetWindowThreadProcessId(ctl, &pid)) return L"";
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return L"";
    wchar_t buf[MAX_PATH * 2];
    DWORD n = MAX_PATH * 2;
    std::wstring out = QueryFullProcessImageNameW(p, 0, buf, &n) ? std::wstring(buf, n) : L"";
    CloseHandle(p);
    return out;
}

bool StartWallpaper(const std::wstring& exe) {
    // The installed copy runs the wallpaper by default; any other copy needs --run.
    std::wstring cmd = L"\"" + exe + L"\"";
    if (_wcsicmp(exe.c_str(), InstalledExePath().c_str()) != 0) cmd += L" --run";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// ---------------------------------------------------------------------------------------

struct ImageRow {
    std::wstring source, file, name, cachePath;
    bool ready = false;
    // Worker thread only:
    int w = 0, h = 0;
    std::vector<uint8_t> map;
    int mapW = 0, mapH = 0;
    TourMemo memo;
};

struct RowResult {
    bool ok = false;
    int w = 0, h = 0, passes = 0;
    double coverage = 0, speed = 0, seconds = 0, shown = 0;  // shown: share of the path travelled
    double passSeconds = 0;  // time one pass takes, on average (0 = the image has no passes)
};

struct Control {
    HWND h;
    int page;  // -1 = every page
    int x, y, w, ht;
    Font font;
};

class SettingsWindow {
public:
    int Run();
    LRESULT Proc(HWND h, UINT m, WPARAM w, LPARAM l);

private:
    int S(int v) const { return MulDiv(v, dpi_, 96); }
    HWND Add(int page, const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id,
             Font f = Font::Body, DWORD ex = 0);
    HWND AddLabel(int page, const wchar_t* text, int x, int y, int w, int h, Font f = Font::Body, int id = 0);
    HWND AddCaption(int page, const wchar_t* text, int x, int y, int w, int h, int id = 0);
    HWND AddNumber(int page, int x, int y, int w, int edId, int udId, int lo, int hi);
    HWND AddDecimal(int page, int x, int y, int w, int edId, int udId);
    void Build();
    void MakeFonts();
    void Layout();
    void ShowPage(int p);
    void Paint(HDC dc);
    RECT NavRect(int i) const;
    HWND Ctl(int id) const { return GetDlgItem(hwnd_, id); }

    void SetUi(const Config& c);
    Config FromUi() const;
    double SpeedFromUi() const;
    void SetSpeed(double v, bool updateEdit, bool updateSlider);
    double ZoomFromUi() const;
    void StepZoom(int dir);
    void UpdateEnables();
    void UpdateCadence();
    void Changed();  // something was edited: refresh dirty state and schedule estimates
    void RequestEstimates();
    void OnEstimates(unsigned gen, std::vector<RowResult>* r);
    void UpdateSummaries();
    void UpdateOverviewSummary(const Config& c);
    void SetStatus(const std::wstring& s, bool error = false);
    bool Apply();
    void Worker();
    static bool SamePlayback(const Config& a, const Config& b);
    static bool SameStorage(const Config& a, const Config& b);

    HWND hwnd_ = nullptr;
    UINT dpi_ = 96;
    int page_ = 0, hoverNav_ = -1;
    bool trackingMouse_ = false;
    bool updating_ = false;  // setting controls from code: ignore their change notifications
    std::vector<Control> ctls_;
    std::vector<std::pair<int, int>> spins_;  // (up-down id, edit id)
    std::vector<HWND> captions_, panelCtls_;
    std::vector<std::pair<int, HWND>> panels_;  // (page, heading control) of each painted panel
    HFONT fonts_[7] = {};
    std::wstring bodyFace_ = L"Segoe UI", iconFace_ = L"Segoe MDL2 Assets";
    HBRUSH bgBrush_ = nullptr, panelBrush_ = nullptr;
    HICON icon_ = nullptr;
    bool statusError_ = false;

    Config saved_;    // what config.ini holds
    double hz_ = 60;
    int viewW_ = 0, viewH_ = 0;

    // Estimates, computed on a worker thread.
    std::vector<ImageRow> rows_;
    std::vector<RowResult> results_;
    std::thread worker_;
    HANDLE wake_ = nullptr;
    std::atomic<bool> quit_{false};
    std::mutex mu_;
    Config pending_;
    std::atomic<unsigned> gen_{0};
    unsigned shownGen_ = 0;
};

SettingsWindow* g_win = nullptr;

LRESULT CALLBACK ProcThunk(HWND h, UINT m, WPARAM w, LPARAM l) {
    return g_win ? g_win->Proc(h, m, w, l) : DefWindowProcW(h, m, w, l);
}

HWND SettingsWindow::Add(int page, const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h,
                         int id, Font f, DWORD ex) {
    HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | style, S(x), S(y), S(w), S(h), hwnd_,
                             (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    ctls_.push_back({c, page, x, y, w, h, f});
    return c;
}

HWND SettingsWindow::AddLabel(int page, const wchar_t* text, int x, int y, int w, int h, Font f, int id) {
    return Add(page, WC_STATICW, text, SS_LEFT | SS_NOPREFIX, x, y, w, h, id, f);
}

HWND SettingsWindow::AddCaption(int page, const wchar_t* text, int x, int y, int w, int h, int id) {
    HWND c = Add(page, WC_STATICW, text, SS_LEFT | SS_NOPREFIX, x, y, w, h, id, Font::Caption);
    captions_.push_back(c);
    return c;
}

HWND SettingsWindow::AddNumber(int page, int x, int y, int w, int edId, int udId, int lo, int hi) {
    HWND ed = Add(page, WC_EDITW, L"", WS_TABSTOP | ES_NUMBER | ES_RIGHT | ES_AUTOHSCROLL, x, y, w, 28, edId,
                  Font::Body, WS_EX_CLIENTEDGE);
    HWND ud = Add(page, UPDOWN_CLASSW, L"",
                  UDS_SETBUDDYINT | UDS_ALIGNRIGHT | UDS_ARROWKEYS | UDS_NOTHOUSANDS | UDS_HOTTRACK, 0, 0, 0, 0, udId);
    SendMessageW(ud, UDM_SETBUDDY, (WPARAM)ed, 0);
    SendMessageW(ud, UDM_SETRANGE32, lo, hi);
    spins_.push_back({udId, edId});
    return ed;
}

// A number field that takes decimals. It looks like AddNumber's, but its up-down only reports
// the arrows (UDN_DELTAPOS): the window steps and formats the value itself (StepZoom).
HWND SettingsWindow::AddDecimal(int page, int x, int y, int w, int edId, int udId) {
    HWND ed = Add(page, WC_EDITW, L"", WS_TABSTOP | ES_RIGHT | ES_AUTOHSCROLL, x, y, w, 28, edId, Font::Body,
                  WS_EX_CLIENTEDGE);
    SendMessageW(ed, EM_SETLIMITTEXT, 6, 0);
    HWND ud = Add(page, UPDOWN_CLASSW, L"", UDS_ALIGNRIGHT | UDS_ARROWKEYS | UDS_HOTTRACK, 0, 0, 0, 0, udId);
    SendMessageW(ud, UDM_SETBUDDY, (WPARAM)ed, 0);
    SendMessageW(ud, UDM_SETRANGE32, 0, 2);  // lower < upper: the up arrow is a positive delta
    SendMessageW(ud, UDM_SETPOS32, 0, 1);
    spins_.push_back({udId, edId});
    return ed;
}

void SettingsWindow::Build() {
    const int X = kX0, W = kCW;
    const DWORD vis = WS_VISIBLE;
    const DWORD radio = WS_TABSTOP | BS_AUTORADIOBUTTON, check = WS_TABSTOP | BS_AUTOCHECKBOX;

    // ---- Motion -------------------------------------------------------------------
    int y = 24;
    AddLabel(kPageMotion, L"Motion", X, y, W, 36, Font::Title);
    y += 48;
    AddLabel(kPageMotion, L"Speed", X, y, W, 22, Font::Section);
    y += 26;
    AddCaption(kPageMotion,
               L"How fast the view glides across the image. It always moves in whole pixels, so the picture "
               L"stays perfectly sharp at every speed.",
               X, y, W, 38);
    y += 42;
    HWND tb = Add(kPageMotion, TRACKBAR_CLASSW, L"", WS_TABSTOP | TBS_HORZ | TBS_NOTICKS | TBS_TRANSPARENTBKGND, X - 6,
                  y, W - 150, 32, ID_SPEED_TB);
    SendMessageW(tb, TBM_SETRANGE, TRUE, MAKELPARAM(0, 1000));
    SendMessageW(tb, TBM_SETPAGESIZE, 0, 50);
    Add(kPageMotion, WC_EDITW, L"", WS_TABSTOP | ES_RIGHT | ES_AUTOHSCROLL, X + W - 132, y + 1, 72, 30, ID_SPEED_ED,
        Font::Semibold, WS_EX_CLIENTEDGE);
    AddLabel(kPageMotion, L"px/s", X + W - 52, y + 6, 52, 22);
    y += 36;
    AddCaption(kPageMotion, L"", X, y, W, 20, ID_CADENCE);
    y += 28;
    for (int i = 0; i < 6; i++) {
        std::wstring t = Fmt(L"%s  %s", kPresets[i].name, Num(kPresets[i].speed).c_str());
        Add(kPageMotion, WC_BUTTONW, t.c_str(), WS_TABSTOP | BS_PUSHBUTTON, X + i * (W + 8) / 6, y, (W + 8) / 6 - 8, 30,
            ID_PRESET0 + i);
    }
    y += 48;
    AddLabel(kPageMotion, L"Tour of each image", X, y, W, 22, Font::Section);
    y += 26;
    AddCaption(kPageMotion,
               L"Showing every part of a gigapixel mosaic at full resolution can take most of a day. Choose how "
               L"much of each image to show before moving on to the next.",
               X, y, W, 38);
    y += 42;
    Add(kPageMotion, WC_BUTTONW, L"Show every part of the image", WS_GROUP | radio, X, y, W, 26, ID_TOUR_FULL);
    y += 30;
    Add(kPageMotion, WC_BUTTONW, L"A fixed number of passes:", radio, X, y, 200, 26, ID_TOUR_PASSES);
    AddNumber(kPageMotion, X + 206, y - 1, 76, ID_ROWS_ED, ID_ROWS_UD, 1, 10000);
    AddCaption(kPageMotion, L"evenly spread over the image", X + 294, y + 4, W - 294, 22);
    y += 32;
    Add(kPageMotion, WC_BUTTONW, L"Fit each image into", radio, X, y, 200, 26, ID_TOUR_TIME);
    AddNumber(kPageMotion, X + 206, y - 1, 76, ID_MIN_ED, ID_MIN_UD, 1, 10080);
    AddLabel(kPageMotion, L"minutes", X + 290, y + 4, 62, 22);
    HWND cb = Add(kPageMotion, WC_COMBOBOXW, L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, X + 356, y - 1, W - 356,
                  200, ID_FIT_CB);
    SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)L"with fewer passes, further apart");
    SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)L"by panning faster");
    SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)L"then move on to the next image");
    y += 40;
    AddLabel(kPageMotion, L"Pass overlap", X, y + 5, 120, 22);
    HWND ov = Add(kPageMotion, TRACKBAR_CLASSW, L"", WS_TABSTOP | TBS_HORZ | TBS_NOTICKS | TBS_TRANSPARENTBKGND,
                  X + 120, y, W - 200, 32, ID_OVERLAP_TB);
    SendMessageW(ov, TBM_SETRANGE, TRUE, MAKELPARAM(0, 90));
    SendMessageW(ov, TBM_SETPAGESIZE, 0, 5);
    AddLabel(kPageMotion, L"", X + W - 70, y + 5, 70, 22, Font::Semibold, ID_OVERLAP_VAL);
    y += 34;
    AddCaption(kPageMotion, L"How much of the screen height neighbouring passes share.", X + 120, y, W - 120, 20);
    y += 30;
    // Estimate panel (its background is painted in Paint()).
    HWND s1 = AddLabel(kPageMotion, L"Estimated tour", X + 20, y + 12, W - 40, 22, Font::Semibold);
    HWND s2 = AddLabel(kPageMotion, L"Calculating...", X + 20, y + 36, W - 40, 40, Font::Body, ID_SUMMARY);
    panelCtls_.push_back(s1);
    panelCtls_.push_back(s2);
    panels_.push_back({kPageMotion, s1});

    // ---- Overview -----------------------------------------------------------------
    // One column of fields on the grid of the Images page: label, 76 px field, unit.
    const int F = X + 256, U = X + 342;
    y = 24;
    AddLabel(kPageOverview, L"Overview", X, y, W, 36, Font::Title);
    y += 48;
    AddCaption(kPageOverview,
               L"Every few passes the view can ease to a stop, pull back to show the passes it has just toured "
               L"together, then return to the very same pixel and carry on.",
               X, y, W, 38);  // two lines, with room for their descenders at 150% and above
    y += 42;
    Add(kPageOverview, WC_BUTTONW, L"Zoom out for an overview every", WS_GROUP | check, X, y + 1, 250, 26,
        ID_OV_ENABLE);
    AddNumber(kPageOverview, F, y, 76, ID_OV_EVERY_ED, ID_OV_EVERY_UD, 1, 64);
    AddLabel(kPageOverview, L"passes", U, y + 4, 100, 22);
    y += 48;
    AddLabel(kPageOverview, L"The wide view", X, y, W, 22, Font::Section);
    y += 26;
    AddCaption(kPageOverview,
               L"Where an image has no room for the full zoom, the view pulls back as far as it allows.", X, y, W,
               20);
    y += 32;
    AddLabel(kPageOverview, L"Zoom out to", X, y + 4, 250, 22);
    AddDecimal(kPageOverview, F, y, 76, ID_OV_ZOOM_ED, ID_OV_ZOOM_UD);
    AddLabel(kPageOverview, L"×", U, y + 4, 16, 22);
    AddCaption(kPageOverview, L"", U + 18, y + 5, W - 360, 22, ID_OV_ZOOM_NOTE);
    y += 36;
    AddLabel(kPageOverview, L"Each zoom, out and back, takes", X, y + 4, 250, 22);
    AddNumber(kPageOverview, F, y, 76, ID_OV_ZOOMSEC_ED, ID_OV_ZOOMSEC_UD, 1, 60);
    AddLabel(kPageOverview, L"seconds", U, y + 4, 100, 22);
    y += 36;
    AddLabel(kPageOverview, L"Hold the wide view for", X, y + 4, 250, 22);
    AddNumber(kPageOverview, F, y, 76, ID_OV_HOLD_ED, ID_OV_HOLD_UD, 0, 600);
    AddLabel(kPageOverview, L"seconds", U, y + 4, 100, 22);
    y += 40;
    // Two lines for zooms above 8 (UpdateEnables), with room for their descenders at 150% and above.
    AddCaption(kPageOverview, L"", X, y, W, 38, ID_OV_ZOOM_HINT);
    y += 54;
    AddLabel(kPageOverview, L"The whole image", X, y, W, 22, Font::Section);
    y += 26;
    AddCaption(kPageOverview,
               L"Pulls back until the whole image is on screen, trimmed to its largest rectangle without the "
               L"ragged black edges, with black bars where its shape differs from the screen's.",
               X, y, W, 38);
    y += 42;
    Add(kPageOverview, WC_BUTTONW, L"Show the whole image every", WS_GROUP | check, X, y + 1, 250, 26, ID_OV_WHOLE);
    AddNumber(kPageOverview, F, y, 76, ID_OV_WHOLE_ED, ID_OV_WHOLE_UD, 1, 64);
    AddLabel(kPageOverview, L"overviews (1 = every one)", U, y + 4, W - (U - X), 22);
    y += 48;
    // Timing panel (painted in Paint(), like the estimate panel on the Motion page).
    HWND o1 = AddLabel(kPageOverview, L"Estimated timing", X + 20, y + 12, W - 40, 22, Font::Semibold);
    HWND o2 = AddLabel(kPageOverview, L"Calculating...", X + 20, y + 36, W - 40, 40, Font::Body, ID_OV_SUMMARY);
    panelCtls_.push_back(o1);
    panelCtls_.push_back(o2);
    panels_.push_back({kPageOverview, o1});

    // ---- Images -------------------------------------------------------------------
    y = 24;
    AddLabel(kPageImages, L"Images", X, y, W, 36, Font::Title);
    y += 48;
    AddCaption(kPageImages, L"", X, y, W, 38, ID_LIST_SUMMARY + 100);
    y += 40;
    HWND lv = Add(kPageImages, WC_LISTVIEWW, L"",
                  WS_TABSTOP | WS_BORDER | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_NOSORTHEADER, X, y, W,
                  236, ID_LIST);
    ListView_SetExtendedListViewStyle(lv, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    SetWindowTheme(lv, L"Explorer", nullptr);
    y += 246;
    AddLabel(kPageImages, L"", X, y, W, 22, Font::Semibold, ID_LIST_SUMMARY);
    y += 40;
    AddLabel(kPageImages, L"Order", X, y, W, 22, Font::Section);
    y += 30;
    Add(kPageImages, WC_BUTTONW, L"By name", WS_GROUP | radio, X, y, 140, 26, ID_ORDER_NAME);
    Add(kPageImages, WC_BUTTONW, L"Shuffle", radio, X + 150, y, 140, 26, ID_ORDER_SHUFFLE);
    y += 32;
    Add(kPageImages, WC_BUTTONW, L"Start each image at a random point (the tour wraps round to show the rest)",
        WS_GROUP | check, X, y, W, 26, ID_RANDOM_START);
    y += 40;
    AddLabel(kPageImages, L"Crossfade between images", X, y + 4, 250, 22);
    AddNumber(kPageImages, X + 256, y, 76, ID_FADE_ED, ID_FADE_UD, 0, 30);
    AddLabel(kPageImages, L"seconds", X + 342, y + 4, 100, 22);
    y += 36;
    AddLabel(kPageImages, L"Short tours stay on screen at least", X, y + 4, 250, 22);
    AddNumber(kPageImages, X + 256, y, 76, ID_HOLD_ED, ID_HOLD_UD, 0, 86400);
    AddLabel(kPageImages, L"seconds", X + 342, y + 4, 100, 22);
    y += 40;
    Add(kPageImages, WC_BUTTONW, L"Never show the black margins around mosaics", check, X, y, W, 26, ID_SKIP_EMPTY);

    // ---- System -------------------------------------------------------------------
    y = 24;
    AddLabel(kPageSystem, L"System", X, y, W, 36, Font::Title);
    y += 48;
    AddLabel(kPageSystem, L"When to pause", X, y, W, 22, Font::Section);
    y += 32;
    Add(kPageSystem, WC_BUTTONW, L"Pause while the PC is locked or the display is off", check, X, y, W, 26, ID_P_LOCK);
    y += 30;
    Add(kPageSystem, WC_BUTTONW, L"Stop drawing while a fullscreen game or presentation runs", check, X, y, W, 26,
        ID_P_FS);
    y += 30;
    Add(kPageSystem, WC_BUTTONW, L"Pause while running on battery power", check, X, y, W, 26, ID_P_BATT);
    y += 48;
    AddLabel(kPageSystem, L"Images and storage", X, y, W, 22, Font::Section);
    y += 26;
    AddCaption(kPageSystem, L"Changing these restarts the wallpaper. Your place in each image is kept.", X, y, W, 20);
    y += 32;
    AddLabel(kPageSystem, L"Images folder", X, y, W, 20);
    y += 22;
    Add(kPageSystem, WC_EDITW, L"", WS_TABSTOP | ES_AUTOHSCROLL, X, y, W - 110, 28, ID_IMG_ED, Font::Body,
        WS_EX_CLIENTEDGE);
    Add(kPageSystem, WC_BUTTONW, L"Browse...", WS_TABSTOP | BS_PUSHBUTTON, X + W - 100, y - 1, 100, 30, ID_IMG_BR);
    y += 40;
    AddLabel(kPageSystem, L"Prepared copies (about 3 bytes per image pixel)", X, y, W, 20);
    y += 22;
    Add(kPageSystem, WC_EDITW, L"", WS_TABSTOP | ES_AUTOHSCROLL, X, y, W - 110, 28, ID_CACHE_ED, Font::Body,
        WS_EX_CLIENTEDGE);
    Add(kPageSystem, WC_BUTTONW, L"Browse...", WS_TABSTOP | BS_PUSHBUTTON, X + W - 100, y - 1, 100, 30, ID_CACHE_BR);
    y += 42;
    Add(kPageSystem, WC_BUTTONW, L"Download NASA's Roman Space Telescope images when they are missing", check, X, y, W,
        26, ID_DOWNLOAD);
    y += 30;
    Add(kPageSystem, WC_BUTTONW, L"Keep the downloaded TIFFs after preparing them (about 18 GB more)", check, X, y, W,
        26, ID_KEEP);
    y += 38;
    AddLabel(kPageSystem, L"Decoder threads for new images", X, y + 4, 230, 22);
    AddNumber(kPageSystem, X + 236, y, 76, ID_THREADS_ED, ID_THREADS_UD, 0, 256);
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    AddCaption(kPageSystem, Fmt(L"0 = automatic (%lu here)", (std::max)(1ul, si.dwNumberOfProcessors / 2)).c_str(),
               X + 322, y + 5, W - 322, 22, ID_THREADS_NOTE);
    y += 50;
    Add(kPageSystem, WC_LINK,
        L"<a id=\"cfg\">Edit config.ini</a>      <a id=\"log\">Open the log</a>      "
        L"<a id=\"img\">Open the images folder</a>",
        WS_TABSTOP, X, y, W, 24, ID_LINKS);

    // ---- Footer (every page) ------------------------------------------------------
    const int by = kH - kFoot + 18;
    ShowWindow(AddCaption(-1, L"", kX0, by + 6, kCW - 3 * 104 - 12, 22, ID_STATUS), SW_SHOWNA);
    Add(-1, WC_BUTTONW, L"OK", WS_TABSTOP | BS_DEFPUSHBUTTON | vis, kW - 36 - 3 * 96 - 16, by, 96, 32, IDOK);
    Add(-1, WC_BUTTONW, L"Cancel", WS_TABSTOP | BS_PUSHBUTTON | vis, kW - 36 - 2 * 96 - 8, by, 96, 32, IDCANCEL);
    Add(-1, WC_BUTTONW, L"Apply", WS_TABSTOP | BS_PUSHBUTTON | WS_DISABLED | vis, kW - 36 - 96, by, 96, 32, ID_APPLY);

    // Image list columns and rows.
    struct Col {
        const wchar_t* name;
        int w, fmt;
    } cols[] = {{L"Image", 200, LVCFMT_LEFT},  {L"Size", 116, LVCFMT_LEFT}, {L"Passes", 52, LVCFMT_RIGHT},
                {L"Shown", 54, LVCFMT_RIGHT},  {L"Speed", 54, LVCFMT_RIGHT}, {L"Time", 82, LVCFMT_RIGHT}};
    for (int i = 0; i < 6; i++) {
        LVCOLUMNW c{LVCF_TEXT | LVCF_WIDTH | LVCF_FMT};
        c.pszText = (LPWSTR)cols[i].name;
        c.cx = S(cols[i].w);
        c.fmt = cols[i].fmt;
        ListView_InsertColumn(lv, i, &c);
    }
    updating_ = true;
    for (size_t i = 0; i < rows_.size(); i++) {
        LVITEMW it{LVIF_TEXT};
        it.iItem = (int)i;
        it.pszText = (LPWSTR)rows_[i].name.c_str();
        ListView_InsertItem(lv, &it);
        ListView_SetItemText(lv, (int)i, 5, (LPWSTR)(rows_[i].ready ? L"..." : L"preparing"));
    }
    updating_ = false;
}

void SettingsWindow::MakeFonts() {
    for (auto& f : fonts_)
        if (f) DeleteObject(f);
    auto mk = [&](int px, int weight, const std::wstring& face) {
        return CreateFontW(-S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           CLEARTYPE_QUALITY, DEFAULT_PITCH, face.c_str());
    };
    const std::wstring display = bodyFace_ == L"Segoe UI Variable Text" ? L"Segoe UI Variable Display" : bodyFace_;
    fonts_[(int)Font::Body] = mk(14, FW_NORMAL, bodyFace_);
    fonts_[(int)Font::Semibold] = mk(14, FW_SEMIBOLD, bodyFace_);
    fonts_[(int)Font::Caption] = mk(13, FW_NORMAL, bodyFace_);
    fonts_[(int)Font::Section] = mk(17, FW_SEMIBOLD, display);
    fonts_[(int)Font::Title] = mk(28, FW_SEMIBOLD, display);
    fonts_[(int)Font::Icon] = mk(16, FW_NORMAL, iconFace_);
    fonts_[(int)Font::SideTitle] = mk(15, FW_SEMIBOLD, display);
}

void SettingsWindow::Layout() {
    for (auto& c : ctls_) {
        if (c.w > 0) MoveWindow(c.h, S(c.x), S(c.y), S(c.w), S(c.ht), FALSE);
        SendMessageW(c.h, WM_SETFONT, (WPARAM)fonts_[(int)c.font], FALSE);
    }
    for (auto& s : spins_) SendMessageW(Ctl(s.first), UDM_SETBUDDY, (WPARAM)Ctl(s.second), 0);
    HWND lv = Ctl(ID_LIST);
    const int widths[] = {200, 116, 52, 54, 54, 82};
    for (int i = 0; i < 6; i++) ListView_SetColumnWidth(lv, i, S(widths[i]));
    InvalidateRect(hwnd_, nullptr, TRUE);
}

void SettingsWindow::ShowPage(int p) {
    page_ = p;
    for (auto& c : ctls_) {
        if (c.page < 0) continue;
        if (c.w == 0) {  // up-down: follows its edit's page
            ShowWindow(c.h, c.page == p ? SW_SHOWNA : SW_HIDE);
            continue;
        }
        ShowWindow(c.h, c.page == p ? SW_SHOWNA : SW_HIDE);
    }
    InvalidateRect(hwnd_, nullptr, TRUE);
}

RECT SettingsWindow::NavRect(int i) const {
    return RECT{S(12), S(kNavY + i * (kNavH + 4)), S(kSide - 12), S(kNavY + i * (kNavH + 4) + kNavH)};
}

void SettingsWindow::Paint(HDC dc) {
    RECT rc;
    GetClientRect(hwnd_, &rc);
    auto fill = [&](RECT r, COLORREF c) {
        HBRUSH b = CreateSolidBrush(c);
        FillRect(dc, &r, b);
        DeleteObject(b);
    };
    auto round = [&](RECT r, int radius, COLORREF fillC, COLORREF lineC) {
        HBRUSH b = CreateSolidBrush(fillC);
        HPEN p = CreatePen(PS_SOLID, 1, lineC);
        HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
        RoundRect(dc, r.left, r.top, r.right, r.bottom, S(radius), S(radius));
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(b);
        DeleteObject(p);
    };
    fill(rc, kBg);
    // Sidebar.
    RECT side{0, 0, S(kSide), rc.bottom};
    fill(side, kSideBg);
    SetBkMode(dc, TRANSPARENT);
    if (icon_) DrawIconEx(dc, S(22), S(30), icon_, S(32), S(32), 0, nullptr, DI_NORMAL);
    SelectObject(dc, fonts_[(int)Font::SideTitle]);
    SetTextColor(dc, kText);
    RECT t{S(64), S(26), S(kSide - 10), S(70)};
    DrawTextW(dc, L"Telescope\nBackground", -1, &t, DT_LEFT | DT_NOPREFIX);
    SelectObject(dc, fonts_[(int)Font::Caption]);
    SetTextColor(dc, kMuted);
    RECT v{S(22), S(74), S(kSide - 10), S(96)};
    DrawTextW(dc, L"Settings  ·  version " L"" APP_VERSION_TEXT, -1, &v, DT_LEFT | DT_NOPREFIX | DT_SINGLELINE);
    for (int i = 0; i < kPageCount; i++) {
        RECT r = NavRect(i);
        if (i == page_) {
            round(r, 8, RGB(255, 255, 255), RGB(226, 229, 236));
            RECT bar{r.left + S(1), r.top + S(11), r.left + S(4), r.bottom - S(11)};
            round(bar, 3, kAccent, kAccent);
        } else if (i == hoverNav_) {
            round(r, 8, RGB(233, 235, 241), RGB(233, 235, 241));
        }
        SelectObject(dc, fonts_[(int)Font::Icon]);
        SetTextColor(dc, i == page_ ? kAccent : kMuted);
        RECT ir{r.left + S(14), r.top, r.left + S(42), r.bottom};
        DrawTextW(dc, kPageIcons[i], -1, &ir, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dc, fonts_[(int)(i == page_ ? Font::Semibold : Font::Body)]);
        SetTextColor(dc, kText);
        RECT tr{r.left + S(44), r.top, r.right - S(8), r.bottom};
        DrawTextW(dc, kPages[i], -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }
    // Sidebar foot: the display the estimates are for.
    SelectObject(dc, fonts_[(int)Font::Caption]);
    SetTextColor(dc, kMuted);
    RECT f{S(22), rc.bottom - S(78), S(kSide - 8), rc.bottom - S(22)};
    std::wstring disp = Fmt(L"Estimates are for this\n%d × %d desktop, %.0f Hz", viewW_, viewH_, hz_);
    DrawTextW(dc, disp.c_str(), -1, &f, DT_LEFT | DT_BOTTOM | DT_NOPREFIX | DT_WORDBREAK);
    // Footer separator.
    RECT line{S(kSide), rc.bottom - S(kFoot), rc.right, rc.bottom - S(kFoot) + (std::max)(1, S(1))};
    fill(line, kLine);
    // Panel of the page shown: the estimate on the Motion page, the timing on the Overview page.
    for (auto& p : panels_) {
        if (p.first != page_) continue;
        RECT pr;
        GetWindowRect(p.second, &pr);
        MapWindowPoints(nullptr, hwnd_, (POINT*)&pr, 2);
        RECT panel{S(kX0), pr.top - S(12), S(kX0 + kCW), pr.top + S(64)};
        round(panel, 10, kPanelBg, kLine);
    }
}

// ---------------------------------------------------------------------------------------

double SettingsWindow::SpeedFromUi() const {
    wchar_t b[64];
    GetWindowTextW(Ctl(ID_SPEED_ED), b, 64);
    double v = _wtof(b);
    if (!(v > 0)) v = saved_.speed;
    return (std::min)(kMaxSpeed, (std::max)(kMinSpeed, v));
}

// Slider: logarithmic, 5 to 2000 px/s.
static int SpeedToPos(double v) {
    v = (std::min)(2000.0, (std::max)(5.0, v));
    return (int)std::lround(1000.0 * std::log(v / 5.0) / std::log(400.0));
}
static double PosToSpeed(int p) {
    double v = 5.0 * std::pow(400.0, p / 1000.0);
    // Round to friendly numbers.
    if (v < 20) return std::round(v);
    if (v < 100) return std::round(v / 2) * 2;
    if (v < 500) return std::round(v / 5) * 5;
    return std::round(v / 10) * 10;
}

void SettingsWindow::SetSpeed(double v, bool updateEdit, bool updateSlider) {
    updating_ = true;
    if (updateEdit) SetWindowTextW(Ctl(ID_SPEED_ED), Num(v).c_str());
    if (updateSlider) SendMessageW(Ctl(ID_SPEED_TB), TBM_SETPOS, TRUE, SpeedToPos(v));
    updating_ = false;
}

// The zoom typed into its field, kept inside the range config.ini allows and rounded to one
// decimal place; the saved zoom while the field is empty or does not hold a number.
double SettingsWindow::ZoomFromUi() const {
    wchar_t b[32];
    GetWindowTextW(Ctl(ID_OV_ZOOM_ED), b, 32);
    double v = 0;
    if (!ParseDecimal(b, &v)) return saved_.overviewZoom;
    v = std::round((std::min)(kMaxOverviewZoom, (std::max)(kMinOverviewZoom, v)) * 10) / 10;
    // Still showing the saved zoom (as SetUi rounded it): keep the exact saved value, as FromUi
    // does for the other fields.
    return std::lround(v * 10) == std::lround(saved_.overviewZoom * 10) ? saved_.overviewZoom : v;
}

// The zoom field's arrows, and the up and down keys in it: to the next step in that direction,
// on a grid of halves up to 8x, wholes to 16x, twos to 32x and fours to 64x.
void SettingsWindow::StepZoom(int dir) {
    const double v = ZoomFromUi();
    const double step = dir > 0 ? (v < 8 - 1e-6 ? 0.5 : v < 16 - 1e-6 ? 1 : v < 32 - 1e-6 ? 2 : 4)
                                : (v > 32 + 1e-6 ? 4 : v > 16 + 1e-6 ? 2 : v > 8 + 1e-6 ? 1 : 0.5);
    const double next = dir > 0 ? (std::floor(v / step + 1e-6) + 1) * step : (std::ceil(v / step - 1e-6) - 1) * step;
    SetWindowTextW(Ctl(ID_OV_ZOOM_ED),
                   OneDecimal((std::min)(kMaxOverviewZoom, (std::max)(kMinOverviewZoom, next))).c_str());
}

void SettingsWindow::SetUi(const Config& c) {
    updating_ = true;
    SetSpeed(c.speed, true, true);
    updating_ = true;
    CheckRadioButton(hwnd_, ID_TOUR_FULL, ID_TOUR_TIME,
                     c.tour == TourMode::Full ? ID_TOUR_FULL : c.tour == TourMode::Passes ? ID_TOUR_PASSES : ID_TOUR_TIME);
    SetDlgItemInt(hwnd_, ID_ROWS_ED, (UINT)(std::max)(1, c.rows), FALSE);
    SetDlgItemInt(hwnd_, ID_MIN_ED, (UINT)std::lround(c.minutesPerImage), FALSE);
    SendMessageW(Ctl(ID_FIT_CB), CB_SETCURSEL, (WPARAM)(int)c.timeFit, 0);
    SendMessageW(Ctl(ID_OVERLAP_TB), TBM_SETPOS, TRUE, std::lround(c.overlap * 100));
    CheckRadioButton(hwnd_, ID_ORDER_NAME, ID_ORDER_SHUFFLE, c.shuffle ? ID_ORDER_SHUFFLE : ID_ORDER_NAME);
    CheckDlgButton(hwnd_, ID_RANDOM_START, c.randomStart ? BST_CHECKED : BST_UNCHECKED);
    SetDlgItemInt(hwnd_, ID_FADE_ED, (UINT)std::lround(c.fadeSeconds), FALSE);
    SetDlgItemInt(hwnd_, ID_HOLD_ED, (UINT)std::lround(c.minSecondsPerImage), FALSE);
    CheckDlgButton(hwnd_, ID_SKIP_EMPTY, c.skipEmpty ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd_, ID_OV_ENABLE, c.overview ? BST_CHECKED : BST_UNCHECKED);
    SetDlgItemInt(hwnd_, ID_OV_EVERY_ED, (UINT)(std::max)(1, c.overviewEveryPasses), FALSE);
    SetWindowTextW(Ctl(ID_OV_ZOOM_ED),
                   OneDecimal((std::min)(kMaxOverviewZoom, (std::max)(kMinOverviewZoom, c.overviewZoom))).c_str());
    SetDlgItemInt(hwnd_, ID_OV_ZOOMSEC_ED, (UINT)std::lround(c.overviewZoomSeconds), FALSE);
    SetDlgItemInt(hwnd_, ID_OV_HOLD_ED, (UINT)std::lround(c.overviewHoldSeconds), FALSE);
    CheckDlgButton(hwnd_, ID_OV_WHOLE, c.overviewWholeEvery > 0 ? BST_CHECKED : BST_UNCHECKED);
    SetDlgItemInt(hwnd_, ID_OV_WHOLE_ED, (UINT)(std::max)(1, c.overviewWholeEvery), FALSE);
    CheckDlgButton(hwnd_, ID_P_LOCK, c.pauseWhenLocked ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd_, ID_P_FS, c.pauseWhenFullscreen ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd_, ID_P_BATT, c.pauseOnBattery ? BST_CHECKED : BST_UNCHECKED);
    SetWindowTextW(Ctl(ID_IMG_ED), c.imagesDir.c_str());
    SetWindowTextW(Ctl(ID_CACHE_ED), c.cacheDir.c_str());
    CheckDlgButton(hwnd_, ID_DOWNLOAD, c.downloadImages ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd_, ID_KEEP, c.keepDownloads ? BST_CHECKED : BST_UNCHECKED);
    SetDlgItemInt(hwnd_, ID_THREADS_ED, (UINT)(std::max)(0, c.ingestThreads), FALSE);
    HWND lv = Ctl(ID_LIST);
    for (size_t i = 0; i < rows_.size(); i++) ListView_SetCheckState(lv, (int)i, IsImageEnabled(c, rows_[i].file));
    updating_ = false;
    UpdateEnables();
    UpdateCadence();
    UpdateOverviewSummary(c);
}

Config SettingsWindow::FromUi() const {
    Config c = saved_;
    BOOL ok = FALSE;
    // A control still showing the saved value (as SetUi rounded it) keeps the exact saved
    // value, so hand-edited values the controls cannot show (1.5 s, overlap 0.75) survive.
    auto num = [&](int id, int lo, int hi, double saved) -> double {
        int v = (int)GetDlgItemInt(hwnd_, id, &ok, FALSE);
        if (!ok) return saved;
        v = (std::min)(hi, (std::max)(lo, v));
        return v == (int)std::lround(saved) ? saved : v;
    };
    wchar_t sp[64];
    GetWindowTextW(Ctl(ID_SPEED_ED), sp, 64);
    c.speed = Num(saved_.speed) == sp ? saved_.speed : SpeedFromUi();
    c.tour = IsDlgButtonChecked(hwnd_, ID_TOUR_PASSES) ? TourMode::Passes
             : IsDlgButtonChecked(hwnd_, ID_TOUR_TIME) ? TourMode::Time
                                                       : TourMode::Full;
    c.rows = (int)num(ID_ROWS_ED, 1, 10000, saved_.rows);
    c.minutesPerImage = num(ID_MIN_ED, 1, 10080, saved_.minutesPerImage);
    int fit = (int)SendMessageW(Ctl(ID_FIT_CB), CB_GETCURSEL, 0, 0);
    c.timeFit = fit == 1 ? TimeFit::Speed : fit == 2 ? TimeFit::Cut : TimeFit::Passes;
    const int ov = (int)SendMessageW(Ctl(ID_OVERLAP_TB), TBM_GETPOS, 0, 0);
    c.overlap = ov == (int)std::lround(saved_.overlap * 100) ? saved_.overlap : ov / 100.0;
    c.shuffle = IsDlgButtonChecked(hwnd_, ID_ORDER_SHUFFLE) == BST_CHECKED;
    c.randomStart = IsDlgButtonChecked(hwnd_, ID_RANDOM_START) == BST_CHECKED;
    c.fadeSeconds = num(ID_FADE_ED, 0, 30, saved_.fadeSeconds);
    c.minSecondsPerImage = num(ID_HOLD_ED, 0, 86400, saved_.minSecondsPerImage);
    c.skipEmpty = IsDlgButtonChecked(hwnd_, ID_SKIP_EMPTY) == BST_CHECKED;
    c.overview = IsDlgButtonChecked(hwnd_, ID_OV_ENABLE) == BST_CHECKED;
    c.overviewEveryPasses = (int)num(ID_OV_EVERY_ED, 1, 64, saved_.overviewEveryPasses);
    c.overviewZoom = ZoomFromUi();
    c.overviewZoomSeconds = num(ID_OV_ZOOMSEC_ED, 1, 60, saved_.overviewZoomSeconds);
    c.overviewHoldSeconds = num(ID_OV_HOLD_ED, 0, 600, saved_.overviewHoldSeconds);
    c.overviewWholeEvery = IsDlgButtonChecked(hwnd_, ID_OV_WHOLE) == BST_CHECKED
                               ? (int)num(ID_OV_WHOLE_ED, 1, 64, (std::max)(1, saved_.overviewWholeEvery))
                               : 0;
    c.pauseWhenLocked = IsDlgButtonChecked(hwnd_, ID_P_LOCK) == BST_CHECKED;
    c.pauseWhenFullscreen = IsDlgButtonChecked(hwnd_, ID_P_FS) == BST_CHECKED;
    c.pauseOnBattery = IsDlgButtonChecked(hwnd_, ID_P_BATT) == BST_CHECKED;
    wchar_t b[2048];
    GetWindowTextW(Ctl(ID_IMG_ED), b, 2048);
    if (b[0]) c.imagesDir = b;
    GetWindowTextW(Ctl(ID_CACHE_ED), b, 2048);
    if (b[0]) c.cacheDir = b;
    c.downloadImages = IsDlgButtonChecked(hwnd_, ID_DOWNLOAD) == BST_CHECKED;
    c.keepDownloads = IsDlgButtonChecked(hwnd_, ID_KEEP) == BST_CHECKED;
    c.ingestThreads = (int)num(ID_THREADS_ED, 0, 256, saved_.ingestThreads);
    // Disabled images: unticked rows, plus names from config.ini that are not in the list.
    c.disabledImages.clear();
    for (auto& n : saved_.disabledImages) {
        bool listed = false;
        for (auto& r : rows_) listed |= _wcsicmp(r.file.c_str(), n.c_str()) == 0;
        if (!listed) c.disabledImages.push_back(n);
    }
    HWND lv = Ctl(ID_LIST);
    for (size_t i = 0; i < rows_.size(); i++)
        if (!ListView_GetCheckState(lv, (int)i)) c.disabledImages.push_back(rows_[i].file);
    return c;
}

bool SettingsWindow::SamePlayback(const Config& a, const Config& b) {
    if (a.disabledImages.size() != b.disabledImages.size()) return false;
    for (auto& n : a.disabledImages)  // same names, in any order
        if (IsImageEnabled(b, n)) return false;
    return a.speed == b.speed && a.tour == b.tour && a.rows == b.rows && a.minutesPerImage == b.minutesPerImage &&
           a.timeFit == b.timeFit && a.overlap == b.overlap && a.skipEmpty == b.skipEmpty && a.shuffle == b.shuffle &&
           a.randomStart == b.randomStart && a.minSecondsPerImage == b.minSecondsPerImage &&
           a.fadeSeconds == b.fadeSeconds && a.pauseWhenLocked == b.pauseWhenLocked &&
           a.pauseWhenFullscreen == b.pauseWhenFullscreen && a.pauseOnBattery == b.pauseOnBattery &&
           a.overview == b.overview && a.overviewEveryPasses == b.overviewEveryPasses &&
           std::fabs(a.overviewZoom - b.overviewZoom) < 1e-6 && a.overviewZoomSeconds == b.overviewZoomSeconds &&
           a.overviewHoldSeconds == b.overviewHoldSeconds && a.overviewWholeEvery == b.overviewWholeEvery;
}

bool SettingsWindow::SameStorage(const Config& a, const Config& b) {
    return _wcsicmp(a.imagesDir.c_str(), b.imagesDir.c_str()) == 0 &&
           _wcsicmp(a.cacheDir.c_str(), b.cacheDir.c_str()) == 0 && a.downloadImages == b.downloadImages &&
           a.keepDownloads == b.keepDownloads && a.ingestThreads == b.ingestThreads;
}

void SettingsWindow::UpdateEnables() {
    const bool passes = IsDlgButtonChecked(hwnd_, ID_TOUR_PASSES) == BST_CHECKED;
    const bool time = IsDlgButtonChecked(hwnd_, ID_TOUR_TIME) == BST_CHECKED;
    EnableWindow(Ctl(ID_ROWS_ED), passes);
    EnableWindow(Ctl(ID_ROWS_UD), passes);
    EnableWindow(Ctl(ID_MIN_ED), time);
    EnableWindow(Ctl(ID_MIN_UD), time);
    EnableWindow(Ctl(ID_FIT_CB), time);
    EnableWindow(Ctl(ID_OVERLAP_TB), !passes);
    EnableWindow(Ctl(ID_KEEP), IsDlgButtonChecked(hwnd_, ID_DOWNLOAD) == BST_CHECKED);
    SetWindowTextW(Ctl(ID_OVERLAP_VAL),
                   Fmt(L"%d%%", (int)SendMessageW(Ctl(ID_OVERLAP_TB), TBM_GETPOS, 0, 0)).c_str());
    const bool overview = IsDlgButtonChecked(hwnd_, ID_OV_ENABLE) == BST_CHECKED;
    for (int id : {ID_OV_EVERY_ED, ID_OV_EVERY_UD, ID_OV_ZOOM_ED, ID_OV_ZOOM_UD, ID_OV_ZOOMSEC_ED, ID_OV_ZOOMSEC_UD,
                   ID_OV_HOLD_ED, ID_OV_HOLD_UD, ID_OV_WHOLE})
        EnableWindow(Ctl(id), overview);
    const bool whole = overview && IsDlgButtonChecked(hwnd_, ID_OV_WHOLE) == BST_CHECKED;
    EnableWindow(Ctl(ID_OV_WHOLE_ED), whole);
    EnableWindow(Ctl(ID_OV_WHOLE_UD), whole);
    const double zoom = ZoomFromUi();
    SetWindowTextW(Ctl(ID_OV_ZOOM_NOTE),
                   Fmt(L"an area %s screens wide and tall", OneDecimal(zoom).c_str()).c_str());
    // The wide view is read from the image before each overview, and its area grows with the
    // square of the zoom; each image stops the view at the largest zoom it allows.
    SetWindowTextW(Ctl(ID_OV_ZOOM_HINT),
                   overview && std::lround(zoom * 10) > 80
                       ? L"Larger zooms read much more of the image before each overview. The view stops at what "
                         L"each image allows, so a high value pulls back as far as each image can."
                       : L"");
}

void SettingsWindow::UpdateCadence() {
    const Cadence c = ChooseCadence(hz_, SpeedFromUi());
    std::wstring t;
    if (c.step == 1)
        t = Fmt(L"On this %.0f Hz display: 1 px %s, %s px/s.", hz_, Ordinal(c.n).c_str(), Num(c.speed).c_str());
    else
        t = Fmt(L"On this %.0f Hz display: %d px %s (%.0f frames/s), %s px/s.", hz_, c.step, Ordinal(c.n).c_str(), c.fps,
                Num(c.speed).c_str());
    SetWindowTextW(Ctl(ID_CADENCE), t.c_str());
}

void SettingsWindow::SetStatus(const std::wstring& s, bool error) {
    statusError_ = error;
    SetWindowTextW(Ctl(ID_STATUS), s.c_str());
    InvalidateRect(Ctl(ID_STATUS), nullptr, TRUE);
}

void SettingsWindow::Changed() {
    if (updating_) return;
    UpdateEnables();
    UpdateCadence();
    const Config c = FromUi();
    const bool dirty = !SamePlayback(c, saved_) || !SameStorage(c, saved_);
    EnableWindow(Ctl(ID_APPLY), dirty);
    if (dirty) SetStatus(L"");
    SetTimer(hwnd_, kTimerEstimate, 150, nullptr);  // estimates once the edits pause
    UpdateSummaries();                               // ticked images change the totals at once
}

void SettingsWindow::RequestEstimates() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        pending_ = FromUi();
        gen_++;
    }
    SetEvent(wake_);
}

void SettingsWindow::Worker() {
    // Validity maps of the prepared images (a few MB each).
    for (auto& r : rows_) {
        if (!r.ready || quit_) continue;
        CacheImage c;
        std::string err;
        if (!c.Open(r.cachePath, &err)) continue;
        r.w = (int)c.Width();
        r.h = (int)c.Height();
        r.map = c.Map();
        r.mapW = (int)c.MapW();
        r.mapH = (int)c.MapH();
    }
    unsigned done = 0;
    while (!quit_) {
        if (gen_ == done) WaitForSingleObject(wake_, INFINITE);
        if (quit_) break;
        Config cfg;
        unsigned gen;
        {
            std::lock_guard<std::mutex> lock(mu_);
            cfg = pending_;
            gen = gen_;
        }
        auto* res = new std::vector<RowResult>(rows_.size());
        bool stale = false;
        for (size_t i = 0; i < rows_.size() && !stale && !quit_; i++) {
            ImageRow& r = rows_[i];
            if (r.w <= 0) continue;
            PlanParams base;
            base.imageW = r.w;
            base.imageH = r.h;
            base.viewW = viewW_;
            base.viewH = viewH_;
            base.map = r.map.data();
            base.mapW = r.mapW;
            base.mapH = r.mapH;
            base.mapBlock = MAP_BLOCK;
            Tour t;
            PlanTour(cfg, base, hz_, &t, &r.memo);
            RowResult& o = (*res)[i];
            o.ok = true;
            o.w = r.w;
            o.h = r.h;
            o.passes = t.path.Passes();
            o.coverage = t.path.Coverage();
            o.speed = ChooseCadence(hz_, t.speed, t.atLeast).speed;
            o.passSeconds = o.passes > 0 && o.speed > 0 ? t.path.Length() / o.passes / o.speed : 0;
            o.seconds = t.seconds;
            o.shown = t.path.Length() > 0 ? t.span / t.path.Length() : 1;
            stale = gen_ != gen;
        }
        done = gen;
        if (stale || quit_ || !PostMessageW(hwnd_, WM_APP_ESTIMATES, gen, (LPARAM)res)) delete res;
    }
}

void SettingsWindow::OnEstimates(unsigned gen, std::vector<RowResult>* r) {
    std::unique_ptr<std::vector<RowResult>> own(r);
    if (gen < shownGen_) return;
    shownGen_ = gen;
    results_ = *r;
    HWND lv = Ctl(ID_LIST);
    const double base = SpeedFromUi();
    for (size_t i = 0; i < results_.size() && i < rows_.size(); i++) {
        const RowResult& o = results_[i];
        if (!o.ok) continue;
        auto set = [&](int col, const std::wstring& s) { ListView_SetItemText(lv, (int)i, col, (LPWSTR)s.c_str()); };
        set(1, Fmt(L"%d × %d", o.w, o.h));
        set(2, std::to_wstring(o.passes));
        set(3, Fmt(L"%.0f%%", o.coverage * o.shown * 100));
        const bool boosted = o.speed > ChooseCadence(hz_, base).speed * 1.01;
        set(4, Num(o.speed) + (boosted ? L"↑" : L""));
        set(5, Duration(o.seconds));
    }
    UpdateSummaries();
}

void SettingsWindow::UpdateSummaries() {
    HWND lv = Ctl(ID_LIST);
    const Config c = FromUi();
    int enabled = 0, counted = 0;
    double total = 0, longest = 0;
    std::wstring longestName;
    for (size_t i = 0; i < rows_.size(); i++) {
        if (!ListView_GetCheckState(lv, (int)i)) continue;
        enabled++;
        if (i >= results_.size() || !results_[i].ok) continue;
        counted++;
        total += results_[i].seconds + c.fadeSeconds;
        if (results_[i].seconds > longest) {
            longest = results_[i].seconds;
            longestName = rows_[i].name;
        }
    }
    std::wstring head = Fmt(L"%d of %zu images in the rotation", enabled, rows_.size());
    std::wstring loop;
    if (counted == 0) {
        loop = results_.empty() ? L"Calculating..." : L"No prepared images to estimate yet.";
    } else {
        loop = Fmt(L"One loop of %d image%s takes about %s.", counted, counted == 1 ? L"" : L"s", Duration(total).c_str());
        if (counted > 1) loop += Fmt(L" Longest: %s, %s.", longestName.c_str(), Duration(longest).c_str());
    }
    if (counted && counted < enabled) loop += Fmt(L" (%d still being prepared.)", enabled - counted);
    SetWindowTextW(Ctl(ID_SUMMARY), loop.c_str());
    SetWindowTextW(Ctl(ID_LIST_SUMMARY), (head + L"  ·  " + (counted ? Duration(total) + L" per loop" : loop)).c_str());
    SetWindowTextW(Ctl(ID_LIST_SUMMARY + 100),
                   L"Untick an image to leave it out. Times are for your screen with the Motion settings; "
                   L"“Shown” is the share of the image that its tour puts on screen.");
    UpdateOverviewSummary(c);
}

// The timing panel of the Overview page: how long one overview lasts, and how far apart the
// overviews are on the images in the rotation (every N passes, at the speed of their tours).
void SettingsWindow::UpdateOverviewSummary(const Config& c) {
    std::wstring t = L"Off. The view stays at full resolution the whole time.";
    if (c.overview) {
        const double each = 2 * c.overviewZoomSeconds + c.overviewHoldSeconds + kOverviewRampSeconds;
        t = Fmt(L"Each overview lasts about %s.", ShortDuration(each).c_str());
        HWND lv = Ctl(ID_LIST);
        int known = 0, fits = 0;
        double lo = 0, hi = 0;
        for (size_t i = 0; i < rows_.size() && i < results_.size(); i++) {
            const RowResult& o = results_[i];
            if (!o.ok || !ListView_GetCheckState(lv, (int)i)) continue;
            known++;
            // No overview on an image that cannot fit even the smallest zoom.
            if (!(o.passSeconds > 0) || o.w < (int)std::ceil(kMinOverviewZoom * viewW_) ||
                o.h < (int)std::ceil(kMinOverviewZoom * viewH_))
                continue;
            // An image with fewer passes has one overview, on its last pass.
            const double every = (std::min)(c.overviewEveryPasses, o.passes) * o.passSeconds + each;
            lo = fits ? (std::min)(lo, every) : every;
            hi = fits ? (std::max)(hi, every) : every;
            fits++;
        }
        const std::wstring a = ShortDuration(lo), b = ShortDuration(hi);
        if (!known)
            t += shownGen_ ? L" No prepared images to estimate how often yet." : L" Calculating how often...";
        else if (!fits)
            t += L" The images in the rotation are too small to zoom out on this desktop.";
        else if (a == b)
            t += Fmt(L" With the current Motion settings there is one about every %s.", a.c_str());
        else
            t += Fmt(L" With the current Motion settings there is one every %s to %s, depending on the image.",
                     a.c_str(), b.c_str());
    }
    SetWindowTextW(Ctl(ID_OV_SUMMARY), t.c_str());
}

bool SettingsWindow::Apply() {
    Config c = FromUi();
    bool anyEnabled = false;
    for (size_t i = 0; i < rows_.size(); i++) anyEnabled |= ListView_GetCheckState(Ctl(ID_LIST), (int)i) != FALSE;
    if (!rows_.empty() && !anyEnabled) {
        SetStatus(L"Tick at least one image on the Images page.", true);
        ShowPage(kPageImages);
        return false;
    }
    const bool storage = !SameStorage(c, saved_);
    if (storage && _wcsicmp(c.cacheDir.c_str(), saved_.cacheDir.c_str()) != 0) {
        TASKDIALOGCONFIG tc{sizeof(tc)};
        tc.hwndParent = hwnd_;
        tc.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
        tc.pszWindowTitle = L"Telescope Background";
        tc.pszMainIcon = TD_WARNING_ICON;
        tc.pszMainInstruction = L"Use a new folder for the prepared copies?";
        tc.pszContent = L"The prepared copies already made are not moved. The wallpaper prepares every image again "
                        L"in the new folder (about 3 bytes per pixel, and it takes a while). To skip that, move the "
                        L".tbc files there yourself first.";
        tc.dwCommonButtons = TDCBF_OK_BUTTON | TDCBF_CANCEL_BUTTON;
        int pressed = IDCANCEL;
        if (FAILED(TaskDialogIndirect(&tc, &pressed, nullptr, nullptr)) || pressed != IDOK) return false;
    }
    if (!SaveConfig(c)) {
        SetStatus(L"Could not save " + ConfigPath(), true);
        return false;
    }
    saved_ = LoadConfig();  // as the wallpaper will read it (clamped values)
    EnableWindow(Ctl(ID_APPLY), FALSE);
    HWND ctl = FindWindowW(CONTROL_CLASS, nullptr);
    if (!ctl) {
        SetStatus(L"Saved. The wallpaper is not running; it uses these settings when it starts.");
        return true;
    }
    if (storage) {
        SetStatus(L"Restarting the wallpaper...");
        UpdateWindow(Ctl(ID_STATUS));
        std::wstring exe = RunningWallpaperExe();
        if (exe.empty()) exe = FileExists(InstalledExePath()) ? InstalledExePath() : ExePath();
        if (!StopRunningInstance(15000) || !StartWallpaper(exe)) {
            SetStatus(L"Saved, but the wallpaper did not restart. Restart it from the Start menu.", true);
            return true;
        }
        SetStatus(L"Saved. The wallpaper restarted with the new folders.");
        return true;
    }
    DWORD_PTR r = 0;
    SendMessageTimeoutW(ctl, WM_APP_COMMAND, CMD_RELOAD_CONFIG, 0, SMTO_ABORTIFHUNG, 10000, &r);
    SetStatus(L"Applied. The wallpaper is using the new settings.");
    return true;
}

LRESULT SettingsWindow::Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ old = SelectObject(mem, bmp);
        Paint(mem);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC dc = (HDC)w;
        HWND c = (HWND)l;
        const bool panel = std::find(panelCtls_.begin(), panelCtls_.end(), c) != panelCtls_.end();
        const bool caption = std::find(captions_.begin(), captions_.end(), c) != captions_.end();
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, c == Ctl(ID_STATUS) && statusError_ ? RGB(196, 43, 28) : caption ? kMuted : kText);
        SetBkColor(dc, panel ? kPanelBg : kBg);
        return (LRESULT)(panel ? panelBrush_ : bgBrush_);
    }
    case WM_LBUTTONDOWN: {
        POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        for (int i = 0; i < kPageCount; i++) {
            RECT r = NavRect(i);
            if (PtInRect(&r, p) && i != page_) ShowPage(i);
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        int hv = -1;
        for (int i = 0; i < kPageCount; i++) {
            RECT r = NavRect(i);
            if (PtInRect(&r, p)) hv = i;
        }
        if (hv != hoverNav_) {
            hoverNav_ = hv;
            RECT side{0, 0, S(kSide), S(kH)};
            InvalidateRect(h, &side, FALSE);
        }
        if (!trackingMouse_) {
            TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, h, 0};
            trackingMouse_ = TrackMouseEvent(&t) != FALSE;
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        trackingMouse_ = false;
        if (hoverNav_ >= 0) {
            hoverNav_ = -1;
            RECT side{0, 0, S(kSide), S(kH)};
            InvalidateRect(h, &side, FALSE);
        }
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(l) == HTCLIENT && hoverNav_ >= 0) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        break;
    case WM_HSCROLL:
        if ((HWND)l == Ctl(ID_SPEED_TB) && !updating_) {
            SetSpeed(PosToSpeed((int)SendMessageW(Ctl(ID_SPEED_TB), TBM_GETPOS, 0, 0)), true, false);
            Changed();
        } else if ((HWND)l == Ctl(ID_OVERLAP_TB)) {
            Changed();
        }
        return 0;
    case WM_COMMAND: {
        const int id = LOWORD(w), code = HIWORD(w);
        if (id >= ID_PRESET0 && id < ID_PRESET0 + 6) {
            SetSpeed(kPresets[id - ID_PRESET0].speed, true, true);
            Changed();
            return 0;
        }
        switch (id) {
        case IDOK:
            if (!IsWindowEnabled(Ctl(ID_APPLY)) || Apply()) DestroyWindow(h);
            return 0;
        case IDCANCEL: DestroyWindow(h); return 0;
        case ID_APPLY: Apply(); return 0;
        case ID_SPEED_ED:
            if (code == EN_CHANGE && !updating_) {
                SetSpeed(SpeedFromUi(), false, true);
                Changed();
            } else if (code == EN_KILLFOCUS) {
                SetSpeed(SpeedFromUi(), true, true);
            }
            return 0;
        case ID_OV_ZOOM_ED:
            if (code == EN_KILLFOCUS) {  // show the zoom as it is used: in range, one decimal place
                updating_ = true;
                SetWindowTextW(Ctl(ID_OV_ZOOM_ED), OneDecimal(ZoomFromUi()).c_str());
                updating_ = false;
            }
            break;
        case ID_IMG_BR:
        case ID_CACHE_BR: {
            const int ed = id == ID_IMG_BR ? ID_IMG_ED : ID_CACHE_ED;
            wchar_t b[2048];
            GetWindowTextW(Ctl(ed), b, 2048);
            std::wstring dir = b;
            if (PickFolder(h, id == ID_IMG_BR ? L"Folder with the images" : L"Folder for the prepared copies", &dir))
                SetWindowTextW(Ctl(ed), dir.c_str());
            return 0;
        }
        }
        if (code == BN_CLICKED || code == EN_CHANGE || code == CBN_SELCHANGE) Changed();
        return 0;
    }
    case WM_NOTIFY: {
        auto* nm = (NMHDR*)l;
        if (nm->idFrom == ID_LIST && nm->code == LVN_ITEMCHANGED) {
            auto* lv = (NMLISTVIEW*)l;
            if ((lv->uChanged & LVIF_STATE) && ((lv->uNewState ^ lv->uOldState) & LVIS_STATEIMAGEMASK)) Changed();
        } else if (nm->idFrom == ID_OV_ZOOM_UD && nm->code == UDN_DELTAPOS) {
            StepZoom(((NMUPDOWN*)l)->iDelta);
            return 1;  // the arrows step the field; the up-down's own position stays where it is
        } else if (nm->idFrom == ID_LINKS && (nm->code == NM_CLICK || nm->code == NM_RETURN)) {
            auto* link = (NMLINK*)l;
            std::wstring which = link->item.szID;
            if (which == L"cfg")
                ShellExecuteW(h, L"open", L"notepad.exe", ConfigPath().c_str(), nullptr, SW_SHOWNORMAL);
            else if (which == L"log")
                ShellExecuteW(h, L"open", JoinPath(AppDataDir(), L"log.txt").c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            else if (which == L"img")
                ShellExecuteW(h, L"open", saved_.imagesDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        return 0;
    }
    case WM_TIMER:
        if (w == kTimerEstimate) {
            KillTimer(h, kTimerEstimate);
            RequestEstimates();
        }
        return 0;
    case WM_APP_ESTIMATES: OnEstimates((unsigned)w, (std::vector<RowResult>*)l); return 0;
    case WM_DPICHANGED: {
        dpi_ = HIWORD(w);
        MakeFonts();
        Layout();
        auto* r = (RECT*)l;
        RECT want{0, 0, S(kW), S(kH)};
        AdjustWindowRectExForDpi(&want, GetWindowLongW(h, GWL_STYLE), FALSE, GetWindowLongW(h, GWL_EXSTYLE), dpi_);
        SetWindowPos(h, nullptr, r->left, r->top, want.right - want.left, want.bottom - want.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int SettingsWindow::Run() {
    saved_ = LoadConfig();
    hz_ = DisplayRefreshHz();
    viewW_ = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    viewH_ = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (FontExists(L"Segoe UI Variable Text")) bodyFace_ = L"Segoe UI Variable Text";
    if (FontExists(L"Segoe Fluent Icons")) iconFace_ = L"Segoe Fluent Icons";
    for (auto& src : ListSources(saved_.imagesDir, saved_.cacheDir)) {
        ImageRow r;
        r.source = src;
        r.file = FileNameOf(src);
        r.name = PrettyName(r.file);
        r.cachePath = CachePathFor(saved_.cacheDir, src);
        r.ready = CacheIsValid(r.cachePath, src);
        rows_.push_back(std::move(r));
    }

    HINSTANCE inst = GetModuleHandleW(nullptr);
    icon_ = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, 256, 256, 0);
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = ProcThunk;
    wc.hInstance = inst;
    wc.lpszClassName = SETTINGS_CLASS;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON),
                                 GetSystemMetrics(SM_CYICON), 0);
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                   GetSystemMetrics(SM_CYSMICON), 0);
    RegisterClassExW(&wc);
    bgBrush_ = CreateSolidBrush(kBg);
    panelBrush_ = CreateSolidBrush(kPanelBg);

    // Centre on the monitor under the cursor, at that monitor's DPI.
    POINT cur;
    GetCursorPos(&cur);
    HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    UINT dx = 96, dy = 96;
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    if (HMODULE shcore = LoadLibraryW(L"shcore.dll")) {
        if (auto fn = (GetDpiForMonitorFn)GetProcAddress(shcore, "GetDpiForMonitor")) fn(mon, 0, &dx, &dy);
    }
    dpi_ = dx ? dx : 96;
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    const DWORD ex = WS_EX_CONTROLPARENT;
    RECT want{0, 0, S(kW), S(kH)};
    AdjustWindowRectExForDpi(&want, style, FALSE, ex, dpi_);
    const int ww = want.right - want.left, wh = want.bottom - want.top;
    const RECT& wa = mi.rcWork;
    hwnd_ = CreateWindowExW(ex, SETTINGS_CLASS, L"Telescope Background settings", style,
                            wa.left + ((wa.right - wa.left) - ww) / 2, wa.top + ((wa.bottom - wa.top) - wh) / 2, ww, wh,
                            nullptr, nullptr, inst, nullptr);
    if (!hwnd_) return 1;
    dpi_ = GetDpiForWindow(hwnd_);
    MakeFonts();
    Build();
    Layout();
    SetUi(saved_);
    ShowPage(kPageMotion);
    if (!FindWindowW(CONTROL_CLASS, nullptr))
        SetStatus(L"The wallpaper is not running. Settings are saved for when it starts.");
    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    SetFocus(Ctl(ID_SPEED_ED));
    SendMessageW(Ctl(ID_SPEED_ED), EM_SETSEL, 0, -1);

    wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    {
        std::lock_guard<std::mutex> lock(mu_);
        pending_ = saved_;
        gen_ = 1;
    }
    worker_ = std::thread([this] { Worker(); });

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(hwnd_, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    quit_ = true;
    SetEvent(wake_);
    if (worker_.joinable()) worker_.join();
    CloseHandle(wake_);
    for (auto& f : fonts_)
        if (f) DeleteObject(f);
    DeleteObject(bgBrush_);
    DeleteObject(panelBrush_);
    return 0;
}

}  // namespace

int RunSettings() {
    if (HWND open = FindWindowW(SETTINGS_CLASS, nullptr)) {
        if (IsIconic(open)) ShowWindow(open, SW_RESTORE);
        SetForegroundWindow(open);
        return 0;
    }
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES | ICC_BAR_CLASSES | ICC_UPDOWN_CLASS |
                                              ICC_LISTVIEW_CLASSES | ICC_LINK_CLASS};
    InitCommonControlsEx(&icc);
    SettingsWindow w;
    g_win = &w;
    int rc = w.Run();
    g_win = nullptr;
    return rc;
}

void OpenSettingsWindow() {
    if (HWND open = FindWindowW(SETTINGS_CLASS, nullptr)) {
        if (IsIconic(open)) ShowWindow(open, SW_RESTORE);
        SetForegroundWindow(open);
        return;
    }
    std::wstring cmd = L"\"" + ExePath() + L"\" --settings";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        AllowSetForegroundWindow(pi.dwProcessId);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}
