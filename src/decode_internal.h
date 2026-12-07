// Internal entry points of the decode module (used by decode.cpp and tests/decode_test.cpp).
#pragma once
#include "decode.h"

// Custom TIFF / BigTIFF decoder.
std::unique_ptr<SourceImage> OpenTiffImage(const std::wstring& path, std::string* err);
// Windows Imaging Component decoder (any format WIC can read). Requires COM initialised.
std::unique_ptr<SourceImage> OpenWicImage(const std::wstring& path, std::string* err);
