// One-click setup: double-clicking TelescopeBackground.exe anywhere but its install folder
// shows this dialog. It installs for the current user (no administrator rights) and starts
// the wallpaper, which then downloads NASA's images and prepares them in the background.
#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <string>

#include "common.h"
#include "config.h"
#include "download.h"
#include "install.h"
#include "version.h"

namespace {

constexpr uint64_t kGB = 1ull << 30;
// Every prepared copy plus the largest download while it is prepared, plus 2 GB to spare.
uint64_t NeedBytes() { return BuiltinImagesPeakBytes() + 2 * kGB; }
const wchar_t kTitle[] = L"Telescope Background " L"" APP_VERSION_TEXT;

uint64_t FreeBytes(const std::wstring& dir) {
    // The folder may not exist yet: ask about its drive.
    std::wstring root = dir.size() >= 3 ? dir.substr(0, 3) : dir;
    ULARGE_INTEGER f{};
    if (!GetDiskFreeSpaceExW(DirExists(dir) ? dir.c_str() : root.c_str(), &f, nullptr, nullptr)) return 0;
    return f.QuadPart;
}

// The local app data folder if its drive has room, else the fixed drive with the most room.
std::wstring DefaultBase() {
    std::wstring base = AppDataDir();
    if (FreeBytes(base) >= NeedBytes() + 10 * kGB) return base;
    DWORD drives = GetLogicalDrives();
    uint64_t best = FreeBytes(base);
    for (int i = 0; i < 26; i++) {
        if (!(drives & (1u << i))) continue;
        wchar_t root[4] = {(wchar_t)(L'A' + i), L':', L'\\', 0};
        if (GetDriveTypeW(root) != DRIVE_FIXED) continue;
        uint64_t f = FreeBytes(root);
        if (f > best) {
            best = f;
            base = std::wstring(root) + L"TelescopeBackground";
        }
    }
    return base;
}

bool PickFolder(HWND owner, std::wstring* base) {
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return false;
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dlg->SetTitle(L"Where should Telescope Background keep its images?");
    bool ok = false;
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item))) {
            PWSTR p = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
                std::wstring dir = p;
                CoTaskMemFree(p);
                *base = _wcsicmp(FileNameOf(dir).c_str(), L"TelescopeBackground") == 0
                            ? dir
                            : JoinPath(dir, L"TelescopeBackground");
                ok = true;
            }
            item->Release();
        }
    }
    dlg->Release();
    return ok;
}

int Dialog(const wchar_t* main, const std::wstring& content, const TASKDIALOG_BUTTON* buttons, UINT count,
           int defaultButton, PCWSTR icon, bool cancel = true) {
    TASKDIALOGCONFIG tc{sizeof(tc)};
    tc.hInstance = GetModuleHandleW(nullptr);
    tc.dwFlags = TDF_USE_COMMAND_LINKS | TDF_POSITION_RELATIVE_TO_WINDOW | (cancel ? TDF_ALLOW_DIALOG_CANCELLATION : 0);
    tc.pszWindowTitle = kTitle;
    tc.pszMainIcon = icon;
    tc.pszMainInstruction = main;
    tc.pszContent = content.c_str();
    tc.pButtons = buttons;
    tc.cButtons = count;
    tc.nDefaultButton = defaultButton;
    tc.dwCommonButtons = cancel ? TDCBF_CANCEL_BUTTON : 0;
    int pressed = IDCANCEL;
    if (FAILED(TaskDialogIndirect(&tc, &pressed, nullptr, nullptr))) return IDCANCEL;
    return pressed;
}

std::wstring Gb(uint64_t bytes) {
    wchar_t b[32];
    _snwprintf_s(b, _TRUNCATE, L"%.0f GB", (double)bytes / kGB);
    return b;
}

}  // namespace

int RunSetup() {
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    const bool update = FileExists(InstalledExePath()) && FileExists(ConfigPath());
    std::wstring err;
    if (update) {
        Config c = LoadConfig();
        TASKDIALOG_BUTTON b[] = {{100, L"Update\nInstall this version. Your images, progress and settings stay."}};
        std::wstring text = L"Telescope Background is already installed.\n\nImages: " + c.imagesDir +
                            L"\nPrepared copies: " + c.cacheDir;
        if (Dialog(L"Update Telescope Background?", text, b, 1, 100, TD_INFORMATION_ICON) != 100) return 1;
        if (!Install(L"", L"", true, &err)) {
            Dialog(L"The update failed", err, nullptr, 0, 0, TD_ERROR_ICON);
            return 1;
        }
        Dialog(L"Telescope Background is updated", L"The wallpaper has restarted with this version.", nullptr, 0, 0,
               TD_INFORMATION_ICON);
        return 0;
    }

    std::wstring base = DefaultBase();
    for (;;) {
        const uint64_t free = FreeBytes(base);
        const bool roomy = free >= NeedBytes();
        std::wstring text =
            L"A live desktop wallpaper: a slow, pixel-perfect pan across the first images from NASA's Nancy Grace "
            L"Roman Space Telescope, one image pixel per screen pixel, moving on to the next image when done.\n\n"
            L"Setup downloads the six full-resolution images from NASA (" +
            Gb(BuiltinImagesTotalBytes()) +
            L") and prepares each one once. Their prepared copies need about 30 GB, kept in:\n" + base + L"\n(" +
            Gb(free) + L" free" + (roomy ? L")" : L": not enough, choose another folder)") +
            L"\n\nInstalls for your account only, no administrator rights. Starts with Windows. Remove it any "
            L"time in Settings > Apps.";
        TASKDIALOG_BUTTON b[] = {
            {100, L"Install\nDownloads in the background; the first image appears in a few minutes."},
            {101, L"Choose another folder..."},
        };
        int r = Dialog(L"Install Telescope Background?", text, b, 2, roomy ? 100 : 101,
                       roomy ? TD_INFORMATION_ICON : TD_WARNING_ICON);
        if (r == 101) {
            PickFolder(nullptr, &base);
            continue;
        }
        if (r != 100) return 1;
        break;
    }
    if (!Install(JoinPath(base, L"images"), JoinPath(base, L"cache"), true, &err)) {
        Dialog(L"Setup failed", err, nullptr, 0, 0, TD_ERROR_ICON);
        return 1;
    }
    Dialog(L"Telescope Background is installed",
           L"It is downloading the images from NASA now. The first one (Fornax A, 1.1 GB) replaces your wallpaper "
           L"in a few minutes, depending on your connection; the others follow in the background.\n\n"
           L"Right-click the star icon in the notification area for options (pause, next image, settings). "
           L"Hover over it to see the download progress.",
           nullptr, 0, 0, TD_INFORMATION_ICON);
    return 0;
}

// Asked when uninstalling from Settings > Apps. Returns 0 = cancel, 1 = keep images, 2 = delete them.
int AskUninstall(const std::wstring& dirs) {
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    TASKDIALOG_BUTTON b[] = {
        {102, L"Uninstall and delete the images\nFrees the disk space used by the NASA images and their prepared "
              L"copies. Images you added yourself are kept."},
        {101, L"Uninstall, keep the images"},
    };
    int r = Dialog(L"Uninstall Telescope Background?", L"Image folders:\n" + dirs, b, 2, 102, TD_WARNING_ICON);
    return r == 102 ? 2 : r == 101 ? 1 : 0;
}
