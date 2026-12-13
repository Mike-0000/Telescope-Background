#include "config.h"

#include "common.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

std::wstring ConfigPath() { return JoinPath(AppDataDir(), L"config.ini"); }
static std::wstring StatePath() { return JoinPath(AppDataDir(), L"state.ini"); }

static std::wstring ReadStr(const std::wstring& file, const wchar_t* sec, const wchar_t* key,
                            const std::wstring& def) {
    wchar_t buf[4096];
    GetPrivateProfileStringW(sec, key, def.c_str(), buf, 4096, file.c_str());
    std::wstring s = buf;
    // Strip a trailing comment: a ';' at the start or after whitespace (folder names may
    // contain ';' themselves).
    for (size_t c = 0; c < s.size(); c++) {
        if (s[c] == L';' && (c == 0 || iswspace(s[c - 1]))) {
            s.resize(c);
            break;
        }
    }
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    if (s.size() >= 2 && s.front() == L'"' && s.back() == L'"') s = s.substr(1, s.size() - 2);
    return s;
}

static double ReadNum(const std::wstring& file, const wchar_t* sec, const wchar_t* key, double def) {
    std::wstring s = ReadStr(file, sec, key, L"");
    if (s.empty()) return def;
    wchar_t* end = nullptr;
    double v = wcstod(s.c_str(), &end);
    return end == s.c_str() ? def : v;
}

static bool ReadBool(const std::wstring& file, const wchar_t* sec, const wchar_t* key, bool def) {
    std::wstring s = ReadStr(file, sec, key, L"");
    if (s.empty()) return def;
    wchar_t c = (wchar_t)towlower(s[0]);
    return c == L'1' || c == L't' || c == L'y' || (c == L'o' && s.size() > 1 && towlower(s[1]) == L'n');
}

void WriteDefaultConfig(const std::wstring& path) {
    const wchar_t* text =
        L"; Telescope Background settings. Easiest to change from the tray icon > Settings, which\r\n"
        L"; applies them right away. Edited by hand, they apply when the wallpaper restarts.\r\n"
        L"[wallpaper]\r\n"
        L"; Folder with the source images (TIFF/BigTIFF, PNG, JPEG, BMP, ...).\r\n"
        L"images_dir=%s\r\n"
        L"; Folder for the decoded tile caches (about 3 bytes per image pixel).\r\n"
        L"cache_dir=%s\r\n"
        L"; Pan speed in pixels per second (1-2000). The view always moves whole pixels (no blur, no\r\n"
        L"; resampling), timed to the display refresh, so the real speed is the nearest such beat.\r\n"
        L"speed=30\r\n"
        L"; How much of each image to show: full (every part), passes (exactly `rows` passes) or\r\n"
        L"; time (each image takes at most minutes_per_image).\r\n"
        L"tour=full\r\n"
        L"rows=8\r\n"
        L"minutes_per_image=60\r\n"
        L"; tour=time, image would take longer: passes (fewer passes, further apart), speed (pan\r\n"
        L"; faster) or cut (move on to the next image when the time is up).\r\n"
        L"time_fit=passes\r\n"
        L"; Fraction of the screen height that neighbouring passes share.\r\n"
        L"overlap=0.10\r\n"
        L"; Random image order (1) or by file name (0).\r\n"
        L"shuffle=0\r\n"
        L"; Start each new image at a random point of its tour (it wraps round to show the rest).\r\n"
        L"random_start=0\r\n"
        L"; Images whose tour is shorter stay on screen at least this many seconds.\r\n"
        L"min_seconds_per_image=120\r\n"
        L"; File names left out of the rotation, separated by |.\r\n"
        L"disabled_images=\r\n"
        L"; Hold the pan while running on battery power.\r\n"
        L"pause_on_battery=0\r\n"
        L"; Never show the empty black margins around mosaics (the view stays inside the image data).\r\n"
        L"skip_empty=1\r\n"
        L"; Crossfade between images, in seconds (0 = cut).\r\n"
        L"fade_seconds=3\r\n"
        L"; Every few passes, ease to a stop, zoom out to show the passes just toured, hold, then zoom\r\n"
        L"; back in to the same pixel and carry on (1), or always pan at 1:1 (0).\r\n"
        L"overview=1\r\n"
        L"; Passes between overviews (1-64).\r\n"
        L"overview_every_passes=4\r\n"
        L"; How far to zoom out, 1.5 to 64 times (decimals allowed, e.g. 5.5). Where that much does\r\n"
        L"; not fit the image, the overview zooms out as far as it can, so a high value means as far as\r\n"
        L"; each image allows. Large zooms read much more of the image before each overview.\r\n"
        L"overview_zoom=4\r\n"
        L"; Every Nth overview shows the whole image instead (its largest rectangle without the ragged\r\n"
        L"; black edges, fitted to the screen with black bars), 1-64; 0 = never. 1 = every overview.\r\n"
        L"overview_whole_every=0\r\n"
        L"; Seconds each zoom (out, and back in) takes (1-60).\r\n"
        L"overview_zoom_seconds=6\r\n"
        L"; Seconds the zoomed-out view is held (0-600).\r\n"
        L"overview_hold_seconds=8\r\n"
        L"; Hold the pan while the PC is locked or the display is off.\r\n"
        L"pause_when_locked=1\r\n"
        L"; Stop drawing while a fullscreen game or presentation runs.\r\n"
        L"pause_when_fullscreen=1\r\n"
        L"; Decoder threads used when a new image is first prepared. 0 = half the logical CPUs.\r\n"
        L"ingest_threads=0\r\n"
        L"; Download NASA's Roman Space Telescope first images (about 18 GB) when they are missing.\r\n"
        L"download_nasa_images=1\r\n"
        L"; Keep the downloaded TIFFs after preparing them. 0 = delete them (saves about 18 GB; the\r\n"
        L"; prepared copies in cache_dir keep playing). Images you add yourself are never deleted.\r\n"
        L"keep_downloaded_images=0\r\n";
    std::wstring images = JoinPath(AppDataDir(), L"images");
    std::wstring cache = JoinPath(AppDataDir(), L"cache");
    wchar_t buf[8192];
    _snwprintf_s(buf, _TRUNCATE, text, images.c_str(), cache.c_str());
    // UTF-16 with a BOM: the profile APIs then read and write Unicode paths correctly.
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD w;
    const wchar_t bom = 0xFEFF;
    WriteFile(f, &bom, sizeof(bom), &w, nullptr);
    WriteFile(f, buf, (DWORD)(wcslen(buf) * sizeof(wchar_t)), &w, nullptr);
    CloseHandle(f);
}

Config LoadConfig() {
    std::wstring path = ConfigPath();
    if (!FileExists(path)) WriteDefaultConfig(path);
    Config c;
    const wchar_t* S = L"wallpaper";
    c.imagesDir = ReadStr(path, S, L"images_dir", L"");
    c.cacheDir = ReadStr(path, S, L"cache_dir", L"");
    // Only absolute folders (X:\... or \\server\...): anything else would depend on the
    // current folder, which differs between sign-in, setup and uninstall.
    auto slash = [](wchar_t ch) { return ch == L'\\' || ch == L'/'; };
    auto absolute = [&](const std::wstring& d) {
        return d.size() >= 3 && ((iswalpha(d[0]) && d[1] == L':' && slash(d[2])) || (slash(d[0]) && slash(d[1])));
    };
    while (c.imagesDir.size() > 3 && slash(c.imagesDir.back())) c.imagesDir.pop_back();
    while (c.cacheDir.size() > 3 && slash(c.cacheDir.back())) c.cacheDir.pop_back();
    if (!absolute(c.imagesDir)) c.imagesDir = JoinPath(AppDataDir(), L"images");
    if (!absolute(c.cacheDir)) c.cacheDir = JoinPath(AppDataDir(), L"cache");
    c.speed = ReadNum(path, S, L"speed", ReadNum(path, S, L"fps", c.speed));
    if (!(c.speed >= 1)) c.speed = 1;
    if (c.speed > 2000) c.speed = 2000;
    const int rows = (int)ReadNum(path, S, L"rows", 0);
    std::wstring tour = ReadStr(path, S, L"tour", L"");
    if (_wcsicmp(tour.c_str(), L"passes") == 0) c.tour = TourMode::Passes;
    else if (_wcsicmp(tour.c_str(), L"time") == 0) c.tour = TourMode::Time;
    else if (_wcsicmp(tour.c_str(), L"full") == 0) c.tour = TourMode::Full;
    else c.tour = rows > 0 ? TourMode::Passes : TourMode::Full;  // files from before "tour"
    if (rows > 0) c.rows = (std::min)(rows, 10000);
    c.minutesPerImage = ReadNum(path, S, L"minutes_per_image", c.minutesPerImage);
    if (!(c.minutesPerImage >= 1)) c.minutesPerImage = 1;
    if (c.minutesPerImage > 7 * 24 * 60) c.minutesPerImage = 7 * 24 * 60;
    std::wstring fit = ReadStr(path, S, L"time_fit", L"passes");
    c.timeFit = _wcsicmp(fit.c_str(), L"speed") == 0 ? TimeFit::Speed
                : _wcsicmp(fit.c_str(), L"cut") == 0  ? TimeFit::Cut
                                                       : TimeFit::Passes;
    c.shuffle = ReadBool(path, S, L"shuffle", c.shuffle);
    c.randomStart = ReadBool(path, S, L"random_start", c.randomStart);
    c.minSecondsPerImage = ReadNum(path, S, L"min_seconds_per_image", c.minSecondsPerImage);
    if (!(c.minSecondsPerImage >= 0)) c.minSecondsPerImage = 0;
    if (c.minSecondsPerImage > 24 * 3600) c.minSecondsPerImage = 24 * 3600;
    std::wstring dis = ReadStr(path, S, L"disabled_images", L"");
    for (size_t a = 0; a <= dis.size();) {
        size_t b = dis.find(L'|', a);
        if (b == std::wstring::npos) b = dis.size();
        std::wstring name = dis.substr(a, b - a);
        while (!name.empty() && iswspace(name.back())) name.pop_back();
        while (!name.empty() && iswspace(name.front())) name.erase(name.begin());
        if (!name.empty()) c.disabledImages.push_back(name);
        a = b + 1;
    }
    c.pauseOnBattery = ReadBool(path, S, L"pause_on_battery", c.pauseOnBattery);
    c.overlap = ReadNum(path, S, L"overlap", c.overlap);
    if (c.overlap < 0) c.overlap = 0;
    if (c.overlap > 0.9) c.overlap = 0.9;
    c.skipEmpty = ReadBool(path, S, L"skip_empty", c.skipEmpty);
    c.fadeSeconds = ReadNum(path, S, L"fade_seconds", c.fadeSeconds);
    if (c.fadeSeconds < 0) c.fadeSeconds = 0;
    if (c.fadeSeconds > 30) c.fadeSeconds = 30;
    c.overview = ReadBool(path, S, L"overview", c.overview);
    double every = ReadNum(path, S, L"overview_every_passes", c.overviewEveryPasses);
    if (!(every >= 1)) every = 1;
    if (every > 64) every = 64;
    c.overviewEveryPasses = (int)every;
    // overview_zoom: any decimal in [1.5, 64], also written with a decimal comma ("5,5", as typed
    // where that is the custom). Only this key: the others stay as ReadNum reads them.
    double zoom = c.overviewZoom;
    {
        std::wstring z = ReadStr(path, S, L"overview_zoom", L"");
        for (wchar_t& ch : z)
            if (ch == L',') {
                ch = L'.';
                break;
            }
        wchar_t* end = nullptr;
        const double v = z.empty() ? 0 : wcstod(z.c_str(), &end);
        if (!z.empty() && end != z.c_str()) zoom = v;
    }
    c.overviewZoom = zoom != zoom ? 4.0 : zoom < 1.5 ? 1.5 : zoom > 64 ? 64.0 : zoom;  // NaN -> the default
    double whole = ReadNum(path, S, L"overview_whole_every", c.overviewWholeEvery);
    if (!(whole >= 0)) whole = 0;
    if (whole > 64) whole = 64;
    c.overviewWholeEvery = (int)whole;
    c.overviewZoomSeconds = ReadNum(path, S, L"overview_zoom_seconds", c.overviewZoomSeconds);
    if (!(c.overviewZoomSeconds >= 1)) c.overviewZoomSeconds = 1;
    if (c.overviewZoomSeconds > 60) c.overviewZoomSeconds = 60;
    c.overviewHoldSeconds = ReadNum(path, S, L"overview_hold_seconds", c.overviewHoldSeconds);
    if (!(c.overviewHoldSeconds >= 0)) c.overviewHoldSeconds = 0;
    if (c.overviewHoldSeconds > 600) c.overviewHoldSeconds = 600;
    c.pauseWhenLocked = ReadBool(path, S, L"pause_when_locked", c.pauseWhenLocked);
    c.pauseWhenFullscreen = ReadBool(path, S, L"pause_when_fullscreen", c.pauseWhenFullscreen);
    c.ingestThreads = (int)ReadNum(path, S, L"ingest_threads", 0);
    c.downloadImages = ReadBool(path, S, L"download_nasa_images", c.downloadImages);
    c.keepDownloads = ReadBool(path, S, L"keep_downloaded_images", c.keepDownloads);
    return c;
}

bool SaveConfig(const Config& c) {
    const std::wstring path = ConfigPath();
    if (!FileExists(path)) WriteDefaultConfig(path);
    const wchar_t* S = L"wallpaper";
    bool ok = true;
    auto put = [&](const wchar_t* key, const std::wstring& v) {
        ok &= WritePrivateProfileStringW(S, key, v.c_str(), path.c_str()) != FALSE;
    };
    auto num = [&](const wchar_t* key, double v) {
        wchar_t b[64];
        _snwprintf_s(b, _TRUNCATE, L"%g", v);
        put(key, b);
    };
    auto flag = [&](const wchar_t* key, bool v) { put(key, v ? L"1" : L"0"); };
    put(L"images_dir", c.imagesDir);
    put(L"cache_dir", c.cacheDir);
    num(L"speed", c.speed);
    WritePrivateProfileStringW(S, L"fps", nullptr, path.c_str());  // replaced by speed
    put(L"tour", c.tour == TourMode::Passes ? L"passes" : c.tour == TourMode::Time ? L"time" : L"full");
    num(L"rows", c.rows);
    num(L"minutes_per_image", c.minutesPerImage);
    put(L"time_fit", c.timeFit == TimeFit::Speed ? L"speed" : c.timeFit == TimeFit::Cut ? L"cut" : L"passes");
    num(L"overlap", c.overlap);
    flag(L"skip_empty", c.skipEmpty);
    flag(L"shuffle", c.shuffle);
    flag(L"random_start", c.randomStart);
    num(L"min_seconds_per_image", c.minSecondsPerImage);
    std::wstring dis;
    for (auto& n : c.disabledImages) dis += (dis.empty() ? L"" : L"|") + n;
    put(L"disabled_images", dis);
    num(L"fade_seconds", c.fadeSeconds);
    flag(L"overview", c.overview);
    num(L"overview_every_passes", c.overviewEveryPasses);
    num(L"overview_zoom", c.overviewZoom);
    num(L"overview_whole_every", c.overviewWholeEvery);
    num(L"overview_zoom_seconds", c.overviewZoomSeconds);
    num(L"overview_hold_seconds", c.overviewHoldSeconds);
    flag(L"pause_when_locked", c.pauseWhenLocked);
    flag(L"pause_when_fullscreen", c.pauseWhenFullscreen);
    flag(L"pause_on_battery", c.pauseOnBattery);
    num(L"ingest_threads", c.ingestThreads);
    flag(L"download_nasa_images", c.downloadImages);
    flag(L"keep_downloaded_images", c.keepDownloads);
    return ok;
}

bool IsImageEnabled(const Config& c, const std::wstring& fileName) {
    for (auto& n : c.disabledImages)
        if (_wcsicmp(n.c_str(), fileName.c_str()) == 0) return false;
    return true;
}

PlayState LoadState() {
    PlayState s;
    std::wstring p = StatePath();
    s.image = ReadStr(p, L"state", L"image", L"");
    s.distance = ReadNum(p, L"state", L"distance", 0);
    if (s.distance < 0) s.distance = 0;
    s.traveled = ReadNum(p, L"state", L"traveled", -1);
    return s;
}

void SaveState(const PlayState& s) {
    std::wstring p = StatePath();
    EnsureUnicodeIni(p);
    wchar_t num[64];
    _snwprintf_s(num, _TRUNCATE, L"%.3f", s.distance);
    WritePrivateProfileStringW(L"state", L"image", s.image.c_str(), p.c_str());
    WritePrivateProfileStringW(L"state", L"distance", num, p.c_str());
    _snwprintf_s(num, _TRUNCATE, L"%.3f", s.traveled < 0 ? s.distance : s.traveled);
    WritePrivateProfileStringW(L"state", L"traveled", num, p.c_str());
}
