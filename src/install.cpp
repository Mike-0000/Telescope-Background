#include "install.h"

#include "common.h"
#include "config.h"
#include "download.h"
#include "version.h"

#include <shlobj.h>
#include <shobjidl.h>
#include <cstdio>

static const wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t kMutexName[] = L"Local\\TelescopeBackgroundInstance";
static const wchar_t kUninstallKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\TelescopeBackground";

static void SetStr(HKEY k, const wchar_t* name, const std::wstring& v) {
    RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
}
static void SetDword(HKEY k, const wchar_t* name, DWORD v) {
    RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
}

// Settings > Apps entry (per user).
static void RegisterUninstall(const std::wstring& exe) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kUninstallKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) !=
        ERROR_SUCCESS)
        return;
    SetStr(k, L"DisplayName", L"Telescope Background");
    SetStr(k, L"DisplayVersion", L"" APP_VERSION_TEXT);
    SetStr(k, L"Publisher", L"Telescope Background");
    SetStr(k, L"DisplayIcon", exe + L",0");
    SetStr(k, L"InstallLocation", AppDataDir());
    SetStr(k, L"UninstallString", L"\"" + exe + L"\" --uninstall");
    SetStr(k, L"URLInfoAbout", L"https://github.com/Mike-0000/Telescope-Background");
    SetDword(k, L"NoModify", 1);
    SetDword(k, L"NoRepair", 1);
    SetDword(k, L"EstimatedSize", 30u * 1024 * 1024);  // KB: the prepared images
    RegCloseKey(k);
}

std::wstring InstalledExePath() { return JoinPath(AppDataDir(), L"TelescopeBackground.exe"); }

static std::wstring ShortcutPath() {
    PWSTR p = nullptr;
    std::wstring path;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &p))) {
        path = JoinPath(p, L"Telescope Background.lnk");
        CoTaskMemFree(p);
    }
    return path;
}

bool IsInstanceRunning() {
    HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, kMutexName);
    if (m) {
        CloseHandle(m);
        return true;
    }
    return false;
}

bool StopRunningInstance(unsigned timeoutMs) {
    HWND ctl = FindWindowW(CONTROL_CLASS, nullptr);
    HANDLE proc = nullptr;
    if (ctl) {
        DWORD pid = 0;
        GetWindowThreadProcessId(ctl, &pid);
        if (pid) proc = OpenProcess(SYNCHRONIZE, FALSE, pid);
        PostMessageW(ctl, WM_APP_COMMAND, CMD_EXIT, 0);
    }
    if (proc) {  // wait for the process itself: the exe stays locked until it has ended
        DWORD r = WaitForSingleObject(proc, timeoutMs);
        CloseHandle(proc);
        if (r != WAIT_OBJECT_0) return false;
    }
    ULONGLONG end = GetTickCount64() + timeoutMs;
    while (IsInstanceRunning()) {
        if (GetTickCount64() > end) return false;
        Sleep(100);
    }
    return true;
}

static bool CreateShortcut(const std::wstring& target, const std::wstring& lnk) {
    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return false;
    link->SetPath(target.c_str());
    link->SetDescription(L"Live 1:1 panning wallpaper of NASA Roman Space Telescope images");
    link->SetIconLocation(target.c_str(), 0);
    IPersistFile* file = nullptr;
    bool ok = false;
    if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file)))) {
        ok = SUCCEEDED(file->Save(lnk.c_str(), TRUE));
        file->Release();
    }
    link->Release();
    return ok;
}

bool Install(const std::wstring& imagesDir, const std::wstring& cacheDir, bool start, std::wstring* err) {
    std::wstring self = ExePath(), target = InstalledExePath();
    auto fail = [&](const std::wstring& msg) {
        printf("%s\n", WideToUtf8(msg).c_str());
        if (err) *err = msg;
        return false;
    };
    if (!StopRunningInstance(15000)) return fail(L"The running wallpaper did not exit. Try again.");
    EnsureDir(AppDataDir());
    if (_wcsicmp(self.c_str(), target.c_str()) != 0) {
        // A cache builder child of the old version may still be ending: retry for a while.
        BOOL copied = FALSE;
        for (int i = 0; i < 50 && !(copied = CopyFileW(self.c_str(), target.c_str(), FALSE)); i++) {
            DWORD e = GetLastError();
            if (e != ERROR_SHARING_VIOLATION && e != ERROR_ACCESS_DENIED && e != ERROR_LOCK_VIOLATION) break;
            Sleep(200);
        }
        if (!copied)
            return fail(L"Copying the program to " + target + L" failed (error " + std::to_wstring(GetLastError()) +
                        L").");
    }
    std::wstring cfg = ConfigPath();
    if (!FileExists(cfg)) WriteDefaultConfig(cfg);
    if (!imagesDir.empty()) WritePrivateProfileStringW(L"wallpaper", L"images_dir", imagesDir.c_str(), cfg.c_str());
    if (!cacheDir.empty()) WritePrivateProfileStringW(L"wallpaper", L"cache_dir", cacheDir.c_str(), cfg.c_str());
    Config c = LoadConfig();
    EnsureDir(c.imagesDir);
    EnsureDir(c.cacheDir);

    HKEY key;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return fail(L"Cannot register the wallpaper to start with Windows.");
    std::wstring cmd = L"\"" + target + L"\"";
    RegSetValueExW(key, APP_NAME, 0, REG_SZ, (const BYTE*)cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    std::wstring lnk = ShortcutPath();
    if (!lnk.empty()) CreateShortcut(target, lnk);
    RegisterUninstall(target);

    printf("Installed to   %s\n", WideToUtf8(target).c_str());
    printf("Settings       %s\n", WideToUtf8(cfg).c_str());
    printf("Images folder  %s\n", WideToUtf8(c.imagesDir).c_str());
    printf("Cache folder   %s\n", WideToUtf8(c.cacheDir).c_str());
    printf("Starts automatically at sign-in (HKCU Run) and from the Start menu.\n");
    if (start) {
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi;
        std::wstring line = cmd;
        if (CreateProcessW(target.c_str(), line.data(), nullptr, nullptr, FALSE, 0, nullptr, AppDataDir().c_str(), &si,
                           &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            printf("Started.\n");
        } else {
            printf("Could not start it (error %lu).\n", GetLastError());
        }
    }
    return true;
}

std::wstring DataDirsText() {
    Config c = LoadConfig();
    return c.imagesDir + L"\n" + c.cacheDir;
}

static void DeleteMatching(const std::wstring& dir, const wchar_t* pattern) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(JoinPath(dir, pattern).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW(JoinPath(dir, fd.cFileName).c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

bool Uninstall(bool deleteData) {
    bool stopped = StopRunningInstance(15000);
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS) {
        RegDeleteValueW(key, APP_NAME);
        RegCloseKey(key);
    }
    RegDeleteKeyW(HKEY_CURRENT_USER, kUninstallKey);
    std::wstring lnk = ShortcutPath();
    if (!lnk.empty()) DeleteFileW(lnk.c_str());
    Config c = LoadConfig();
    const std::wstring app = AppDataDir();
    if (deleteData) {
        // Prepared copies are ours; of the images, only NASA's (images added by hand stay).
        DeleteMatching(c.cacheDir, L"*.tbc");
        DeleteMatching(c.cacheDir, L"*.tbc.tmp");
        DeleteMatching(c.cacheDir, L"*.downloaded");
        for (int i = 0; i < kBuiltinImageCount; i++) {
            std::wstring img = JoinPath(c.imagesDir, kBuiltinImages[i].name);
            DeleteFileW(img.c_str());
            DeleteFileW((img + L".part").c_str());
        }
        RemoveDirectoryW(c.cacheDir.c_str());   // only if empty
        RemoveDirectoryW(c.imagesDir.c_str());
        for (const std::wstring& d : {c.cacheDir, c.imagesDir}) {  // X:\TelescopeBackground, if now empty
            std::wstring parent = d.substr(0, d.find_last_of(L'\\'));
            if (_wcsicmp(FileNameOf(parent).c_str(), L"TelescopeBackground") == 0) RemoveDirectoryW(parent.c_str());
        }
        for (const wchar_t* f : {L"config.ini", L"state.ini", L"status.ini", L"log.txt", L"log.old.txt", L"ingest.log"})
            DeleteFileW(JoinPath(app, f).c_str());
        DeleteMatching(JoinPath(app, L"verify"), L"*.bmp");
        RemoveDirectoryW(JoinPath(app, L"verify").c_str());
    }
    std::wstring target = InstalledExePath();
    if (_wcsicmp(ExePath().c_str(), target.c_str()) == 0) {
        // A running exe cannot delete itself: a hidden cmd does it once we have exited.
        // It tries for about 20 s, in case the wallpaper takes a moment to exit.
        const std::wstring q = L"\"" + target + L"\"";
        std::wstring cmd = L"cmd.exe /d /c for /l %i in (1,1,10) do (ping -n 3 127.0.0.1 >nul & del /f /q " + q +
                           L" 2>nul & if not exist " + q + L" (rmdir \"" + app + L"\" 2>nul & exit))";
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi;
        wchar_t sys[MAX_PATH];
        GetSystemDirectoryW(sys, MAX_PATH);
        const std::wstring cmdExe = JoinPath(sys, L"cmd.exe");
        if (CreateProcessW(cmdExe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, sys, &si,
                           &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    } else {
        DeleteFileW(target.c_str());
        RemoveDirectoryW(app.c_str());
    }
    if (deleteData)
        printf("Uninstalled%s. Deleted the NASA images, prepared copies and settings.\n",
               stopped ? "" : " (the running wallpaper did not exit; it stops at sign-out)");
    else
        printf("Uninstalled%s. Kept your settings, images and prepared copies:\n  %s\n  %s\n  %s\n",
               stopped ? "" : " (the running wallpaper did not exit; it stops at sign-out)",
               WideToUtf8(app).c_str(), WideToUtf8(c.imagesDir).c_str(), WideToUtf8(c.cacheDir).c_str());
    return true;
}
