#include "download.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <vector>

#define NASA_BASE L"https://assets.science.nasa.gov/content/dam/science/missions/rst/releases/2026/12/"

// Full-resolution "For Print" TIFFs from the release of 2026-12-07
// (https://science.nasa.gov/mission/roman-space-telescope/first-images/). Smallest first, so
// the first image is ready quickly on a new install.
const BuiltinImage kBuiltinImages[] = {
    {L"Roman_FornaxA.tif", NASA_BASE L"STScI-01M90ZZTSTZEH4SZN6SVCJZVN4.jpg/jcr:content/renditions/Full-Res-For-Print.tif",
     1134078538ull, 1888031521ull},
    {L"Roman_Abell3128.tif", NASA_BASE L"STScI-01M8YEM6DKGDVYNZAXYC0F3DBX.jpg/jcr:content/renditions/Full-Res-For-Print.tif",
     1953021750ull, 2015479513ull},
    {L"Roman_Carina.tif", NASA_BASE L"STScI-01M9127D0NP9VQR3GVYXKY7AYM.jpg/jcr:content/renditions/Full-Res-For-Print.tif",
     2229179222ull, 3964889440ull},
    {L"Roman_LargeMagellanicCloud.tif",
     NASA_BASE L"STScI-01M912A0QA0JKBN3A99GAVHWZQ.jpg/jcr:content/renditions/Full-Res-For-Print.tif", 2835509388ull, 4894775200ull},
    {L"Roman_Orion.tif", NASA_BASE L"STScI-01M912197P56F57W76FA1F75HH.jpg/jcr:content/renditions/Full-Res-For-Print.tif",
     5021126673ull, 9689613072ull},
    // The galactic-centre mosaic is 97501 x 107819; NASA's largest single file is the 50% version.
    {L"Roman_GalacticCenter_50pct.tif",
     NASA_BASE L"STScI-01M91239P2E7R443PXVB8R7Y3H.jpg/jcr:content/renditions/50-Full-Res-For-Print.tif", 6431889220ull, 8005304068ull},
};
const int kBuiltinImageCount = (int)(sizeof(kBuiltinImages) / sizeof(kBuiltinImages[0]));

uint64_t BuiltinImagesTotalBytes() {
    uint64_t t = 0;
    for (int i = 0; i < kBuiltinImageCount; i++) t += kBuiltinImages[i].bytes;
    return t;
}

uint64_t BuiltinImagesPeakBytes() {
    uint64_t caches = 0, peak = 0;
    for (int i = 0; i < kBuiltinImageCount; i++) caches += kBuiltinImages[i].cacheBytes;
    for (int i = 0; i < kBuiltinImageCount; i++) peak = (std::max)(peak, kBuiltinImages[i].bytes);
    return caches + peak;
}

namespace {

std::atomic<HINTERNET> g_activeRequest{nullptr};

struct Handle {
    HINTERNET h = nullptr;
    ~Handle() {
        if (h) WinHttpCloseHandle(h);
    }
};

uint64_t FileSizeOf(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return 0;
    return ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
}

std::string Fail(const char* what) {
    char b[160];
    snprintf(b, sizeof(b), "%s (error %lu)", what, GetLastError());
    return b;
}

std::wstring QueryHeader(HINTERNET req, DWORD which) {
    wchar_t buf[256] = {};
    DWORD size = sizeof(buf);
    if (!WinHttpQueryHeaders(req, which, WINHTTP_HEADER_NAME_BY_INDEX, buf, &size, WINHTTP_NO_HEADER_INDEX)) return L"";
    return buf;
}

// "bytes 100-199/1000" -> first 100, total 1000; "bytes */1000" -> first -1, total 1000.
bool ParseContentRange(const std::wstring& v, int64_t* first, uint64_t* total) {
    if (v.compare(0, 6, L"bytes ") != 0) return false;
    size_t slash = v.find(L'/');
    if (slash == std::wstring::npos || v[slash + 1] == L'*') return false;
    *total = _wcstoui64(v.c_str() + slash + 1, nullptr, 10);
    *first = v[6] == L'*' ? -1 : (int64_t)_wcstoui64(v.c_str() + 6, nullptr, 10);
    return *total > 0;
}

}  // namespace

void CancelActiveDownload() {
    HINTERNET h = g_activeRequest.exchange(nullptr);
    if (h) WinHttpCloseHandle(h);  // makes the blocked call on the download thread fail
}

bool DownloadFile(const std::wstring& url, const std::wstring& dest, uint64_t expectedBytes,
                  const std::atomic<bool>& cancel, const std::function<void(uint64_t, uint64_t)>& progress,
                  std::string* err) {
    URL_COMPONENTSW uc{sizeof(uc)};
    wchar_t host[256], path[2048];
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) {
        *err = Fail("bad URL");
        return false;
    }
    const std::wstring part = dest + L".part";
    Handle session, connect;
    // The request handle is shared with CancelActiveDownload, which may close it first.
    struct Request {
        HINTERNET h = nullptr;
        ~Request() {
            HINTERNET mine = h;
            if (mine && g_activeRequest.compare_exchange_strong(mine, nullptr)) WinHttpCloseHandle(h);
        }
    } request;
    session.h = WinHttpOpen(L"TelescopeBackground/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                            WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session.h) {
        *err = Fail("WinHttpOpen failed");
        return false;
    }
    WinHttpSetTimeouts(session.h, 30000, 30000, 30000, 60000);
    connect.h = WinHttpConnect(session.h, host, uc.nPort, 0);
    if (!connect.h) {
        *err = Fail("cannot connect");
        return false;
    }
    request.h = WinHttpOpenRequest(connect.h, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                   uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
    if (!request.h) {
        *err = Fail("cannot create the request");
        return false;
    }
    g_activeRequest = request.h;
    if (cancel) {
        *err = "cancelled";
        return false;
    }
    uint64_t have = FileSizeOf(part);
    std::wstring headers;
    if (have) headers = L"Range: bytes=" + std::to_wstring(have) + L"-\r\n";
    if (!WinHttpSendRequest(request.h, headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
                            headers.empty() ? 0 : (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.h, nullptr)) {
        *err = Fail("request failed");
        return false;
    }
    DWORD status = 0, sz = sizeof(status);
    WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &sz, WINHTTP_NO_HEADER_INDEX);
    if (status == 416 && have) {  // nothing after what we have: complete only if it is the whole file
        int64_t first;
        uint64_t total = 0;
        if (ParseContentRange(QueryHeader(request.h, WINHTTP_QUERY_CONTENT_RANGE), &first, &total) && total == have) {
            if (!MoveFileExW(part.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                *err = Fail("cannot rename the download");
                return false;
            }
            return true;
        }
        DeleteFileW(part.c_str());  // longer than the file, or the file changed: start over
        *err = "partial download did not match the file; starting over";
        return false;
    }
    if (status != 200 && status != 206) {
        *err = "server answered HTTP " + std::to_string(status);
        return false;
    }
    if (QueryHeader(request.h, WINHTTP_QUERY_CONTENT_TYPE).compare(0, 5, L"text/") == 0) {
        *err = "server sent a web page instead of the image";
        return false;
    }
    uint64_t total = 0;
    if (status == 206) {
        int64_t first;
        if (!ParseContentRange(QueryHeader(request.h, WINHTTP_QUERY_CONTENT_RANGE), &first, &total) ||
            first != (int64_t)have) {
            DeleteFileW(part.c_str());
            *err = "server resumed at the wrong place; starting over";
            return false;
        }
    } else {
        have = 0;  // no resume: start over
        std::wstring len = QueryHeader(request.h, WINHTTP_QUERY_CONTENT_LENGTH);
        total = len.empty() ? expectedBytes : _wcstoui64(len.c_str(), nullptr, 10);
    }
    if (!total) total = expectedBytes;

    HANDLE f = CreateFileW(part.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        *err = Fail("cannot write the download");
        return false;
    }
    LARGE_INTEGER pos;
    pos.QuadPart = (LONGLONG)have;
    SetFilePointerEx(f, pos, nullptr, FILE_BEGIN);
    SetEndOfFile(f);
    std::vector<char> buf(1 << 20);
    uint64_t done = have;
    bool ok = true;
    ULONGLONG lastReport = 0;
    for (;;) {
        if (cancel || !g_activeRequest) {
            *err = "cancelled";
            ok = false;
            break;
        }
        DWORD got = 0;
        if (!WinHttpReadData(request.h, buf.data(), (DWORD)buf.size(), &got)) {
            *err = Fail("connection lost");
            ok = false;
            break;
        }
        if (got == 0) break;
        DWORD wrote = 0;
        if (!WriteFile(f, buf.data(), got, &wrote, nullptr) || wrote != got) {
            *err = Fail("cannot write the download (disk full?)");
            ok = false;
            break;
        }
        done += got;
        if (GetTickCount64() - lastReport > 500) {
            lastReport = GetTickCount64();
            if (progress) progress(done, total);
        }
    }
    CloseHandle(f);
    if (!ok) return false;
    if (!total || done != total) {
        if (done > total) DeleteFileW(part.c_str());
        *err = done < total ? "download ended early" : "download has the wrong length";
        return false;
    }
    if (progress) progress(done, total);
    if (!MoveFileExW(part.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        *err = Fail("cannot rename the download");
        return false;
    }
    return true;
}
