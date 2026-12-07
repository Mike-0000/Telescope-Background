// Notification-area icon and its menu.
#pragma once
#include <windows.h>
#include <string>

enum TrayMenuId : UINT {
    IDM_STATUS = 100,
    IDM_NEXT = 101,
    IDM_PREV = 102,
    IDM_PAUSE = 103,
    IDM_OPEN_IMAGES = 104,
    IDM_OPEN_SETTINGS = 105,
    IDM_EXIT = 106,
};

class Tray {
public:
    void Create(HWND owner, HICON icon);  // sends WM_APP_TRAY to owner
    void Recreate();                      // after Explorer restarts
    void Remove();
    void SetTip(const std::wstring& tip);
    // Shows the context menu at the cursor; the choice arrives as WM_COMMAND.
    void ShowMenu(bool paused, const std::wstring& status);

private:
    HWND owner_ = nullptr;
    HICON icon_ = nullptr;
    std::wstring tip_;
    bool added_ = false;
};
