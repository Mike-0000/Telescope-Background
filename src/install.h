// Per-user install: copies the program to %LOCALAPPDATA%\TelescopeBackground, starts it at
// sign-in (HKCU Run key) and adds a Start menu shortcut. No administrator rights needed.
#pragma once
#include <string>

std::wstring InstalledExePath();
// imagesDir/cacheDir: empty = keep what config.ini says (or the defaults). Also registers
// it in Settings > Apps. *err (optional) receives a message on failure.
bool Install(const std::wstring& imagesDir, const std::wstring& cacheDir, bool start, std::wstring* err = nullptr);
// deleteData: also delete the NASA images, all prepared copies, settings and logs.
bool Uninstall(bool deleteData);
// Image and cache folders from config.ini, one per line (for the uninstall question).
std::wstring DataDirsText();
// Asks a running instance to exit and waits for it (up to timeoutMs). True if none is left.
bool StopRunningInstance(unsigned timeoutMs);
bool IsInstanceRunning();
