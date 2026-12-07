#include "tray.h"

#include "common.h"

#include <shellapi.h>

static void FillData(NOTIFYICONDATAW* d, HWND owner) {
    *d = NOTIFYICONDATAW{};
    d->cbSize = sizeof(*d);
    d->hWnd = owner;
    d->uID = 1;
}

void Tray::Create(HWND owner, HICON icon) {
    owner_ = owner;
    icon_ = icon;
    Recreate();
}

void Tray::Recreate() {
    NOTIFYICONDATAW d;
    FillData(&d, owner_);
    d.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    d.uCallbackMessage = WM_APP_TRAY;
    d.hIcon = icon_;
    wcsncpy_s(d.szTip, tip_.empty() ? APP_TITLE : tip_.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_DELETE, &d);
    added_ = Shell_NotifyIconW(NIM_ADD, &d) != FALSE;
    d.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &d);
}

void Tray::Remove() {
    if (!added_) return;
    NOTIFYICONDATAW d;
    FillData(&d, owner_);
    Shell_NotifyIconW(NIM_DELETE, &d);
    added_ = false;
}

void Tray::SetTip(const std::wstring& tip) {
    if (tip == tip_) return;
    tip_ = tip;
    if (!added_) return;
    NOTIFYICONDATAW d;
    FillData(&d, owner_);
    d.uFlags = NIF_TIP | NIF_SHOWTIP;
    wcsncpy_s(d.szTip, tip_.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &d);
}

void Tray::ShowMenu(bool paused, const std::wstring& status) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | MF_GRAYED, IDM_STATUS, status.c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_NEXT, L"Next image");
    AppendMenuW(m, MF_STRING, IDM_PREV, L"Previous image");
    AppendMenuW(m, MF_STRING, IDM_PAUSE, paused ? L"Resume panning" : L"Pause panning");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_OPEN_IMAGES, L"Open images folder");
    AppendMenuW(m, MF_STRING, IDM_OPEN_SETTINGS, L"Settings...");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"Exit");
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(owner_);  // required so the menu closes when clicking elsewhere
    TrackPopupMenuEx(m, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, owner_, nullptr);
    PostMessageW(owner_, WM_NULL, 0, 0);
    DestroyMenu(m);
}
