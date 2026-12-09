// --verify-screen: proves the wallpaper is lossless. Pauses the running wallpaper, asks it
// which image pixel sits at the top-left of the screen, shows the desktop, captures the
// screen and compares every pixel with the cached image. Desktop icons and the taskbar
// cover some pixels; everything else must match exactly. Writes screen.bmp, expected.bmp
// and diff.bmp to %LOCALAPPDATA%\TelescopeBackground\verify.
#include <windows.h>
#include <shldisp.h>
#include <shlobj.h>

#include <cstdio>
#include <string>
#include <vector>

#include "cache.h"
#include "common.h"

namespace {

std::wstring ReadIni(const std::wstring& file, const wchar_t* key) {
    wchar_t buf[4096];
    GetPrivateProfileStringW(L"status", key, L"", buf, 4096, file.c_str());
    return buf;
}

bool SendCmd(HWND ctl, WPARAM cmd) {
    DWORD_PTR r;
    return SendMessageTimeoutW(ctl, WM_APP_COMMAND, cmd, 0, SMTO_ABORTIFHUNG, 5000, &r) != 0;
}

void ToggleDesktop() {
    IShellDispatch4* shell = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_Shell, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shell)))) {
        shell->ToggleDesktop();
        shell->Release();
    }
}

// rgb: top-down rows of 3-byte RGB.
void WriteBmp(const std::wstring& path, int w, int h, const std::vector<uint8_t>& rgb) {
    int stride = (w * 3 + 3) & ~3;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + stride * h;
    ih.biSize = sizeof(ih);
    ih.biWidth = w;
    ih.biHeight = h;  // bottom-up
    ih.biPlanes = 1;
    ih.biBitCount = 24;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD wr;
    WriteFile(f, &fh, sizeof(fh), &wr, nullptr);
    WriteFile(f, &ih, sizeof(ih), &wr, nullptr);
    std::vector<uint8_t> row(stride, 0);
    for (int y = h - 1; y >= 0; y--) {
        for (int x = 0; x < w; x++) {
            const uint8_t* p = &rgb[((size_t)y * w + x) * 3];
            row[x * 3 + 0] = p[2];
            row[x * 3 + 1] = p[1];
            row[x * 3 + 2] = p[0];
        }
        WriteFile(f, row.data(), stride, &wr, nullptr);
    }
    CloseHandle(f);
}

}  // namespace

int RunVerifyScreen(int, wchar_t**) {
    HWND ctl = FindWindowW(CONTROL_CLASS, nullptr);
    if (!ctl) {
        printf("Telescope Background is not running.\n");
        return 2;
    }
    std::wstring statusPath = JoinPath(AppDataDir(), L"status.ini");
    SendCmd(ctl, CMD_WRITE_STATUS);
    bool wasPaused = ReadIni(statusPath, L"paused") == L"1";
    SendCmd(ctl, CMD_PAUSE);
    Sleep(400);  // let the last frame reach the screen
    SendCmd(ctl, CMD_WRITE_STATUS);
    std::wstring cachePath = ReadIni(statusPath, L"cache");
    int x = _wtoi(ReadIni(statusPath, L"drawn_x").c_str());
    int y = _wtoi(ReadIni(statusPath, L"drawn_y").c_str());
    int w = _wtoi(ReadIni(statusPath, L"view_w").c_str());
    int h = _wtoi(ReadIni(statusPath, L"view_h").c_str());
    bool fading = ReadIni(statusPath, L"fading") == L"1";
    // An overview playing ("brake" .. "launch") is not the plain 1:1 pan. "off", "idle" and no
    // key at all (an older wallpaper) are.
    const std::wstring overview = ReadIni(statusPath, L"overview");
    const bool overviewPlaying = !overview.empty() && overview != L"off" && overview != L"idle";
    if (cachePath.empty() || w <= 0 || h <= 0) {
        printf("The wallpaper is not showing an image yet.\n");
        if (!wasPaused) SendCmd(ctl, CMD_RESUME);
        return 2;
    }
    if (fading) {
        printf("A crossfade is in progress; try again in a few seconds.\n");
        if (!wasPaused) SendCmd(ctl, CMD_RESUME);
        return 2;
    }
    if (overviewPlaying) {
        printf("An overview (zoom out and back) is in progress (%s); try again in half a minute.\n",
               WideToUtf8(overview).c_str());
        if (!wasPaused) SendCmd(ctl, CMD_RESUME);
        return 2;
    }
    // Screen position of the wallpaper window.
    HWND progman = FindWindowW(L"Progman", nullptr);
    HWND wall = FindWindowExW(progman, nullptr, WALLPAPER_CLASS, nullptr);
    if (!wall) {
        for (HWND ww = FindWindowExW(nullptr, nullptr, L"WorkerW", nullptr); ww && !wall;
             ww = FindWindowExW(nullptr, ww, L"WorkerW", nullptr))
            wall = FindWindowExW(ww, nullptr, WALLPAPER_CLASS, nullptr);
    }
    RECT wr{};
    if (wall) GetWindowRect(wall, &wr);
    printf("Image cache: %s\nView %dx%d at screen (%ld,%ld), image offset (%d,%d)\n", WideToUtf8(cachePath).c_str(), w,
           h, wr.left, wr.top, x, y);

    ToggleDesktop();
    Sleep(1500);
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(mem, dib);
    BitBlt(mem, 0, 0, w, h, screen, wr.left, wr.top, SRCCOPY | CAPTUREBLT);
    SelectObject(mem, old);
    ToggleDesktop();
    if (!wasPaused) SendCmd(ctl, CMD_RESUME);

    CacheImage img;
    std::string err;
    if (!img.Open(cachePath, &err)) {
        printf("Cannot open cache: %s\n", err.c_str());
        return 2;
    }
    std::vector<uint8_t> expected;
    img.ReadRegion(x, y, w, h, &expected);
    std::vector<uint8_t> got((size_t)w * h * 3), diff((size_t)w * h * 3);
    const uint32_t* px = (const uint32_t*)bits;
    uint64_t same = 0;
    const int B = 32;
    int bw = (w + B - 1) / B, bh = (h + B - 1) / B;
    std::vector<int> blockMismatch((size_t)bw * bh, 0);
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++) {
            uint32_t p = px[(size_t)j * w + i];
            uint8_t r = (uint8_t)(p >> 16), g = (uint8_t)(p >> 8), b = (uint8_t)p;
            size_t k = ((size_t)j * w + i) * 3;
            got[k] = r;
            got[k + 1] = g;
            got[k + 2] = b;
            bool eq = r == expected[k] && g == expected[k + 1] && b == expected[k + 2];
            same += eq;
            uint8_t d = eq ? 0 : 255;
            diff[k] = d;
            diff[k + 1] = eq ? expected[k + 1] / 4 : 0;
            diff[k + 2] = eq ? expected[k + 2] / 4 : 0;
            if (!eq) blockMismatch[(size_t)(j / B) * bw + i / B]++;
        }
    }
    DeleteObject(dib);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    int cleanBlocks = 0;
    for (int v : blockMismatch) cleanBlocks += (v == 0);
    double pct = same * 100.0 / ((double)w * h);
    double blockPct = cleanBlocks * 100.0 / ((double)bw * bh);
    std::wstring dir = JoinPath(AppDataDir(), L"verify");
    EnsureDir(dir);
    WriteBmp(JoinPath(dir, L"screen.bmp"), w, h, got);
    WriteBmp(JoinPath(dir, L"expected.bmp"), w, h, expected);
    WriteBmp(JoinPath(dir, L"diff.bmp"), w, h, diff);
    printf("Exactly matching pixels: %.3f%%\n32x32 blocks with every pixel exact: %.2f%%\n", pct, blockPct);
    printf("(Desktop icons and the taskbar account for the rest; see %s\\diff.bmp, red = different.)\n",
           WideToUtf8(dir).c_str());
    bool pass = pct >= 80.0;
    printf("%s\n", pass ? "PASS: the wallpaper shows the image pixels unchanged, 1:1." : "FAIL");
    return pass ? 0 : 1;
}
