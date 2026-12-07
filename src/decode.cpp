// OpenSourceImage: sniffs the file header and picks the custom TIFF decoder or WIC.
#include "decode.h"

#include <windows.h>

#include "decode_internal.h"

std::unique_ptr<SourceImage> OpenSourceImage(const std::wstring& path, std::string* err) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = "cannot open file (error " + std::to_string(GetLastError()) + ")";
        return nullptr;
    }
    unsigned char hdr[4] = {0};
    DWORD got = 0;
    const BOOL ok = ReadFile(h, hdr, 4, &got, nullptr);
    CloseHandle(h);
    if (!ok) {
        if (err) *err = "cannot read file (error " + std::to_string(GetLastError()) + ")";
        return nullptr;
    }
    if (got == 4) {
        const bool tiff = (hdr[0] == 'I' && hdr[1] == 'I' && (hdr[2] == 42 || hdr[2] == 43) && hdr[3] == 0) ||
                          (hdr[0] == 'M' && hdr[1] == 'M' && hdr[2] == 0 && (hdr[3] == 42 || hdr[3] == 43));
        if (tiff) return OpenTiffImage(path, err);
    }
    return OpenWicImage(path, err);
}
