// Settings window (tray icon > Settings). It runs as its own process, started with
// --settings, so the wallpaper keeps panning while it is open. Apply saves config.ini and
// asks the running wallpaper to reload it.
#pragma once

#define SETTINGS_CLASS L"TelescopeBackgroundSettings"

// --settings: shows the window (or brings an open one to the front) and returns when it closes.
int RunSettings();
// From the wallpaper: brings an open settings window to the front, or starts one.
void OpenSettingsWindow();
