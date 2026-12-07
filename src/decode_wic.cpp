// Windows Imaging Component fallback decoder: frame 0, converted to 24bppRGB, delivered
// top to bottom in bands of 256 rows on the calling thread.
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <vector>

#include "decode_internal.h"

using Microsoft::WRL::ComPtr;

namespace {

std::string HrText(const char* what, HRESULT hr) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "0x%08X", static_cast<unsigned>(hr));
    return std::string(what) + " failed (" + buf + ")";
}

class WicImage final : public SourceImage {
public:
    bool Open(const std::wstring& path, std::string* err) {
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&factory_));
        if (FAILED(hr)) return *err = HrText("WIC: creating imaging factory", hr), false;
        hr = factory_->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                 WICDecodeMetadataCacheOnDemand, &decoder_);
        if (FAILED(hr)) return *err = HrText("WIC: opening image", hr), false;
        hr = decoder_->GetFrame(0, &frame_);
        if (FAILED(hr)) return *err = HrText("WIC: reading frame 0", hr), false;
        UINT w = 0, h = 0;
        hr = frame_->GetSize(&w, &h);
        if (FAILED(hr)) return *err = HrText("WIC: getting size", hr), false;
        if (w == 0 || h == 0) return *err = "WIC: image has zero size", false;
        if (uint64_t(w) * 3 > 0x7FFFFFFF) return *err = "WIC: image too wide", false;
        w_ = w;
        h_ = h;
        GUID fmt{};
        if (SUCCEEDED(decoder_->GetContainerFormat(&fmt))) {
            if (fmt == GUID_ContainerFormatPng) container_ = "PNG";
            else if (fmt == GUID_ContainerFormatJpeg) container_ = "JPEG";
            else if (fmt == GUID_ContainerFormatTiff) container_ = "TIFF";
            else if (fmt == GUID_ContainerFormatBmp) container_ = "BMP";
            else if (fmt == GUID_ContainerFormatGif) container_ = "GIF";
            else if (fmt == GUID_ContainerFormatWmp) container_ = "JPEG XR";
            else container_ = "image";
        }
        return true;
    }

    uint32_t Width() const override { return w_; }
    uint32_t Height() const override { return h_; }
    std::string Describe() const override { return "WIC " + container_ + " (converted to 24bpp RGB)"; }

    bool DecodeAll(const RowSink& sink, int /*threads*/, const std::atomic<bool>* cancel,
                   std::string* err) override {
        auto fail = [&](const std::string& m) {
            if (err) *err = m;
            return false;
        };
        ComPtr<IWICFormatConverter> conv;
        HRESULT hr = factory_->CreateFormatConverter(&conv);
        if (FAILED(hr)) return fail(HrText("WIC: creating format converter", hr));
        hr = conv->Initialize(frame_.Get(), GUID_WICPixelFormat24bppRGB, WICBitmapDitherTypeNone, nullptr, 0.0,
                              WICBitmapPaletteTypeCustom);
        if (FAILED(hr)) return fail(HrText("WIC: initialising format converter", hr));
        const UINT stride = w_ * 3;
        const uint32_t band = 256;
        std::vector<uint8_t> buf;
        try {
            buf.resize(size_t(stride) * band);
        } catch (const std::bad_alloc&) {
            return fail("WIC: out of memory");
        }
        for (uint32_t y = 0; y < h_; y += band) {
            if (cancel && cancel->load()) return fail("cancelled");
            const uint32_t rows = std::min(band, h_ - y);
            const WICRect rc{0, static_cast<INT>(y), static_cast<INT>(w_), static_cast<INT>(rows)};
            hr = conv->CopyPixels(&rc, stride, stride * rows, buf.data());
            if (FAILED(hr)) return fail(HrText("WIC: CopyPixels", hr));
            sink(y, rows, buf.data());
        }
        return true;
    }

private:
    ComPtr<IWICImagingFactory> factory_;
    ComPtr<IWICBitmapDecoder> decoder_;
    ComPtr<IWICBitmapFrameDecode> frame_;
    uint32_t w_ = 0, h_ = 0;
    std::string container_ = "image";
};

}  // namespace

std::unique_ptr<SourceImage> OpenWicImage(const std::wstring& path, std::string* err) {
    auto img = std::make_unique<WicImage>();
    std::string e;
    if (!img->Open(path, &e)) {
        if (err) *err = e;
        return nullptr;
    }
    return img;
}
