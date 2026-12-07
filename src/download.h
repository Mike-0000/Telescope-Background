// Downloads NASA's Roman Space Telescope first images with WinHTTP (part of Windows).
// Downloads resume from a .part file after an interruption.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

struct BuiltinImage {
    const wchar_t* name;  // file name in the images folder
    const wchar_t* url;
    uint64_t bytes;       // size of the download
    uint64_t cacheBytes;  // size of its prepared copy (.tbc)
};
extern const BuiltinImage kBuiltinImages[];
extern const int kBuiltinImageCount;
uint64_t BuiltinImagesTotalBytes();
// Most disk space needed at once while downloading and preparing all of them: every
// prepared copy plus the largest download still on disk while it is prepared.
uint64_t BuiltinImagesPeakBytes();

// Downloads url to dest (via dest + ".part", resumed if present). progress(done, total) is
// called now and then. Returns false on error or when cancel becomes true. The length the
// server reports is checked (Content-Length / Content-Range); without one, the result must be
// expectedBytes long. Text replies (error pages) are refused.
bool DownloadFile(const std::wstring& url, const std::wstring& dest, uint64_t expectedBytes,
                  const std::atomic<bool>& cancel, const std::function<void(uint64_t done, uint64_t total)>& progress,
                  std::string* err);
// Aborts a download in progress on another thread (it fails at once, even mid-request).
void CancelActiveDownload();
