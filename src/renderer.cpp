#include "renderer.h"

#include "cache.h"
#include "common.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>

namespace {
template <class T>
void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

const char kFadeShader[] = R"(
Texture2D A : register(t0);
Texture2D B : register(t1);
cbuffer Fade : register(b0) { float t; float3 pad; };
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 PS(float4 pos : SV_Position) : SV_Target {
    int3 c = int3(pos.xy, 0);
    return lerp(A.Load(c), B.Load(c), t);
}
)";

bool IsDeviceLoss(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG ||
           hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

uint64_t TileKey(int imageId, uint32_t tx, uint32_t ty) {
    return ((uint64_t)(uint32_t)imageId << 40) | ((uint64_t)ty << 20) | tx;
}
}  // namespace

Renderer::~Renderer() { Shutdown(); }

bool Renderer::Init(HWND hwnd, int width, int height) {
    hwnd_ = hwnd;
    width_ = width;
    height_ = height;
    lost_ = false;
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                  D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL got;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &dev_, &got, &ctx_);
    if (FAILED(hr)) {
        Log(L"Hardware D3D11 device failed (%08lx); using WARP", hr);
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                               ARRAYSIZE(levels), D3D11_SDK_VERSION, &dev_, &got, &ctx_);
        if (FAILED(hr)) return false;
    }
    ctx_->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&ctx1_);
    IDXGIDevice* dxgiDev = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIFactory2* factory = nullptr;
    dev_->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev);
    dxgiDev->GetAdapter(&adapter);
    adapter->GetParent(__uuidof(IDXGIFactory2), (void**)&factory);
    DXGI_ADAPTER_DESC ad;
    adapter->GetDesc(&ad);
    Log(L"GPU: %s", ad.Description);

    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = width;
    sd.Height = height;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    sd.Scaling = DXGI_SCALING_NONE;
    hr = factory->CreateSwapChainForHwnd(dev_, hwnd, &sd, nullptr, nullptr, &swap_);
    if (FAILED(hr)) {
        Log(L"Flip-model swap chain failed (%08lx); trying blt model", hr);
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        sd.BufferCount = 1;
        sd.Scaling = DXGI_SCALING_STRETCH;
        hr = factory->CreateSwapChainForHwnd(dev_, hwnd, &sd, nullptr, nullptr, &swap_);
    }
    if (SUCCEEDED(hr)) factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
    SafeRelease(factory);
    SafeRelease(adapter);
    SafeRelease(dxgiDev);
    if (FAILED(hr)) {
        Log(L"CreateSwapChainForHwnd failed: %08lx", hr);
        return false;
    }
    if (!CreateTargets()) return false;

    rgbBuf_ = (uint8_t*)VirtualAlloc(nullptr, TILE_BYTES, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    bgra_.resize((size_t)TILE * TILE);
    // Enough tiles for two full screens (crossfade) plus look-ahead.
    size_t perScreen = (size_t)(width / TILE + 2) * (height / TILE + 2);
    capacity_ = perScreen * 2 + 24;
    Log(L"Renderer ready: %dx%d, tile cache %zu tiles (%zu MB)", width, height, capacity_,
        capacity_ * TILE * TILE * 4 / (1024 * 1024));
    return true;
}

bool Renderer::CreateTargets() {
    HRESULT hr = swap_->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back_);
    if (SUCCEEDED(hr)) hr = dev_->CreateRenderTargetView(back_, nullptr, &backRtv_);
    if (FAILED(hr)) Log(L"Back buffer setup failed: %08lx", hr);
    return SUCCEEDED(hr);
}

void Renderer::ReleaseFadeResources() {
    for (int i = 0; i < 2; i++) {
        SafeRelease(fadeSrv_[i]);
        SafeRelease(fadeRtv_[i]);
        SafeRelease(fadeTex_[i]);
    }
}

void Renderer::ReleaseTargets() {
    if (ctx_) ctx_->OMSetRenderTargets(0, nullptr, nullptr);
    SafeRelease(backRtv_);
    SafeRelease(back_);
    ReleaseFadeResources();
}

void Renderer::Shutdown() {
    ReleaseTargets();
    for (auto& kv : tiles_) SafeRelease(kv.second.tex);
    tiles_.clear();
    for (auto* t : freeTex_) t->Release();
    freeTex_.clear();
    SafeRelease(vs_);
    SafeRelease(ps_);
    SafeRelease(cb_);
    SafeRelease(swap_);
    SafeRelease(ctx1_);
    if (ctx_) {
        ctx_->ClearState();
        ctx_->Flush();
    }
    SafeRelease(ctx_);
    SafeRelease(dev_);
    if (rgbBuf_) {
        VirtualFree(rgbBuf_, 0, MEM_RELEASE);
        rgbBuf_ = nullptr;
    }
}

bool Renderer::Resize(int width, int height) {
    if (width == width_ && height == height_) return true;
    ReleaseTargets();
    HRESULT hr = swap_->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr)) {
        Log(L"ResizeBuffers failed: %08lx", hr);
        lost_ = true;
        return false;
    }
    width_ = width;
    height_ = height;
    size_t perScreen = (size_t)(width / TILE + 2) * (height / TILE + 2);
    capacity_ = perScreen * 2 + 24;
    return CreateTargets();
}

void Renderer::DropImage(int imageId) {
    for (auto it = tiles_.begin(); it != tiles_.end();) {
        if ((int)(it->first >> 40) == imageId) {
            freeTex_.push_back(it->second.tex);
            it = tiles_.erase(it);
        } else {
            ++it;
        }
    }
}

void Renderer::EvictIfNeeded() {
    while (tiles_.size() > capacity_) {
        auto oldest = tiles_.end();
        for (auto it = tiles_.begin(); it != tiles_.end(); ++it)
            if (it->second.lastUse < frame_ && (oldest == tiles_.end() || it->second.lastUse < oldest->second.lastUse))
                oldest = it;
        if (oldest == tiles_.end()) break;  // everything is in use this frame
        freeTex_.push_back(oldest->second.tex);
        tiles_.erase(oldest);
    }
}

ID3D11Texture2D* Renderer::GetTile(CacheImage* img, int imageId, uint32_t tx, uint32_t ty) {
    uint64_t key = TileKey(imageId, tx, ty);
    auto it = tiles_.find(key);
    if (it != tiles_.end()) {
        it->second.lastUse = frame_;
        return it->second.tex;
    }
    if (!img->ReadTile(tx, ty, rgbBuf_)) {
        if (NowSeconds() - lastReadErrorLog_ > 10) {
            lastReadErrorLog_ = NowSeconds();
            Log(L"Tile read failed: %s (%u,%u), error %lu", img->Path().c_str(), tx, ty, GetLastError());
        }
        return nullptr;
    }
    // RGB -> BGRA (opaque). The values themselves are not changed.
    const uint8_t* s = rgbBuf_;
    uint32_t* d = bgra_.data();
    for (size_t i = 0, n = (size_t)TILE * TILE; i < n; i++, s += 3)
        d[i] = 0xFF000000u | ((uint32_t)s[0] << 16) | ((uint32_t)s[1] << 8) | s[2];

    ID3D11Texture2D* tex = nullptr;
    if (!freeTex_.empty()) {
        tex = freeTex_.back();
        freeTex_.pop_back();
    } else {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = TILE;
        td.Height = TILE;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        HRESULT hr = dev_->CreateTexture2D(&td, nullptr, &tex);
        if (FAILED(hr)) {
            if (IsDeviceLoss(dev_->GetDeviceRemovedReason())) lost_ = true;
            return nullptr;
        }
    }
    ctx_->UpdateSubresource(tex, 0, nullptr, bgra_.data(), TILE * 4, 0);
    Tile t;
    t.tex = tex;
    t.key = key;
    t.lastUse = frame_;
    tiles_[key] = t;
    EvictIfNeeded();
    return tex;
}

bool Renderer::Compose(const DrawView& v, ID3D11Texture2D* dst, ID3D11RenderTargetView* dstRtv) {
    const float black[4] = {0, 0, 0, 1};
    if (!v.image) {
        ctx_->ClearRenderTargetView(dstRtv, black);
        return true;
    }
    const int W = (int)v.image->Width(), H = (int)v.image->Height();
    const int ix0 = (std::max)(0, v.x), iy0 = (std::max)(0, v.y);
    const int ix1 = (std::min)(W, v.x + width_), iy1 = (std::min)(H, v.y + height_);
    if (ix0 > v.x || iy0 > v.y || ix1 < v.x + width_ || iy1 < v.y + height_)
        ctx_->ClearRenderTargetView(dstRtv, black);  // part of the screen is outside the image
    if (ix1 <= ix0 || iy1 <= iy0) return true;
    bool ok = true;
    for (int ty = iy0 / (int)TILE; ty <= (iy1 - 1) / (int)TILE; ty++) {
        for (int tx = ix0 / (int)TILE; tx <= (ix1 - 1) / (int)TILE; tx++) {
            ID3D11Texture2D* tex = GetTile(v.image, v.imageId, tx, ty);
            const int tx0 = tx * (int)TILE, ty0 = ty * (int)TILE;
            if (!tex) {
                // Unreadable tile: black instead of whatever the buffer held before.
                ok = false;
                if (ctx1_) {
                    D3D11_RECT r;
                    r.left = (std::max)(ix0, tx0) - v.x;
                    r.top = (std::max)(iy0, ty0) - v.y;
                    r.right = (std::min)(ix1, tx0 + (int)TILE) - v.x;
                    r.bottom = (std::min)(iy1, ty0 + (int)TILE) - v.y;
                    ctx1_->ClearView(dstRtv, black, &r, 1);
                } else {
                    ctx_->ClearRenderTargetView(dstRtv, black);
                }
                continue;
            }
            D3D11_BOX box;
            box.left = (UINT)((std::max)(ix0, tx0) - tx0);
            box.top = (UINT)((std::max)(iy0, ty0) - ty0);
            box.right = (UINT)((std::min)(ix1, tx0 + (int)TILE) - tx0);
            box.bottom = (UINT)((std::min)(iy1, ty0 + (int)TILE) - ty0);
            box.front = 0;
            box.back = 1;
            ctx_->CopySubresourceRegion(dst, 0, (UINT)(tx0 + (int)box.left - v.x), (UINT)(ty0 + (int)box.top - v.y),
                                        0, tex, 0, &box);
        }
    }
    return ok;
}

bool Renderer::EnsureFadeResources() {
    if (fadeBroken_) return false;
    if (!vs_ || !ps_ || !cb_) {
        SafeRelease(vs_);
        SafeRelease(ps_);
        SafeRelease(cb_);
        ID3DBlob *vsb = nullptr, *psb = nullptr, *errb = nullptr;
        HRESULT hr = D3DCompile(kFadeShader, sizeof(kFadeShader) - 1, "fade", nullptr, nullptr, "VS", "vs_4_0", 0, 0,
                                &vsb, &errb);
        if (SUCCEEDED(hr))
            hr = D3DCompile(kFadeShader, sizeof(kFadeShader) - 1, "fade", nullptr, nullptr, "PS", "ps_4_0", 0, 0, &psb,
                            &errb);
        if (SUCCEEDED(hr)) hr = dev_->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs_);
        if (SUCCEEDED(hr)) hr = dev_->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps_);
        if (SUCCEEDED(hr)) {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = 16;
            bd.Usage = D3D11_USAGE_DEFAULT;
            bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            hr = dev_->CreateBuffer(&bd, nullptr, &cb_);
        }
        if (FAILED(hr)) {
            Log(L"Crossfade shader setup failed (%08lx): %S; images will cut instead", hr,
                errb ? (const char*)errb->GetBufferPointer() : "");
            SafeRelease(vs_);
            SafeRelease(ps_);
            SafeRelease(cb_);
            fadeBroken_ = true;
        }
        SafeRelease(vsb);
        SafeRelease(psb);
        SafeRelease(errb);
        if (fadeBroken_) return false;
    }
    if (!fadeTex_[0] || !fadeTex_[1] || !fadeRtv_[0] || !fadeRtv_[1] || !fadeSrv_[0] || !fadeSrv_[1]) {
        ReleaseFadeResources();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = width_;
        td.Height = height_;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        for (int i = 0; i < 2; i++) {
            if (FAILED(dev_->CreateTexture2D(&td, nullptr, &fadeTex_[i])) ||
                FAILED(dev_->CreateRenderTargetView(fadeTex_[i], nullptr, &fadeRtv_[i])) ||
                FAILED(dev_->CreateShaderResourceView(fadeTex_[i], nullptr, &fadeSrv_[i]))) {
                ReleaseFadeResources();  // try again on a later frame
                return false;
            }
        }
    }
    return true;
}

HRESULT Renderer::Draw(const DrawView& a, const DrawView* b, float t, bool* complete) {
    if (complete) *complete = true;
    if (lost_ || !swap_) return DXGI_ERROR_DEVICE_REMOVED;
    frame_++;
    if (b && t >= 1.0f) return Draw(*b, nullptr, 0, complete);
    bool ok = true;
    if (!b || t <= 0.0f || !EnsureFadeResources()) {
        // Exact path: tiles copied straight into the back buffer.
        ok = Compose(b && t >= 0.5f ? *b : a, back_, backRtv_);
    } else {
        ok = Compose(a, fadeTex_[0], fadeRtv_[0]);
        ok = Compose(*b, fadeTex_[1], fadeRtv_[1]) && ok;
        float cb[4] = {t, 0, 0, 0};
        ctx_->UpdateSubresource(cb_, 0, nullptr, cb, 0, 0);
        D3D11_VIEWPORT vp{0, 0, (float)width_, (float)height_, 0, 1};
        ctx_->RSSetViewports(1, &vp);
        ctx_->OMSetRenderTargets(1, &backRtv_, nullptr);
        ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx_->IASetInputLayout(nullptr);
        ctx_->VSSetShader(vs_, nullptr, 0);
        ctx_->PSSetShader(ps_, nullptr, 0);
        ctx_->PSSetConstantBuffers(0, 1, &cb_);
        ctx_->PSSetShaderResources(0, 2, fadeSrv_);
        ctx_->Draw(3, 0);
        ID3D11ShaderResourceView* none[2] = {};
        ctx_->PSSetShaderResources(0, 2, none);
        ctx_->OMSetRenderTargets(0, nullptr, nullptr);
    }
    if (complete) *complete = ok;
    HRESULT hr = swap_->Present(1, 0);
    if (IsDeviceLoss(hr)) {
        Log(L"GPU device lost (%08lx, reason %08lx)", hr, dev_->GetDeviceRemovedReason());
        lost_ = true;
    }
    if (lost_) return DXGI_ERROR_DEVICE_REMOVED;
    return hr;
}

void Renderer::Prefetch(const DrawView& v, int maxTiles) {
    if (!v.image || lost_) return;
    const int W = (int)v.image->Width(), H = (int)v.image->Height();
    const int ix0 = (std::max)(0, v.x), iy0 = (std::max)(0, v.y);
    const int ix1 = (std::min)(W, v.x + width_), iy1 = (std::min)(H, v.y + height_);
    if (ix1 <= ix0 || iy1 <= iy0) return;
    int loaded = 0;
    for (int ty = iy0 / (int)TILE; ty <= (iy1 - 1) / (int)TILE && loaded < maxTiles; ty++)
        for (int tx = ix0 / (int)TILE; tx <= (ix1 - 1) / (int)TILE && loaded < maxTiles; tx++)
            if (!tiles_.count(TileKey(v.imageId, tx, ty))) {
                GetTile(v.image, v.imageId, tx, ty);
                loaded++;
            }
}

HRESULT Renderer::DrawExternal(const std::function<HRESULT(ID3D11DeviceContext*, ID3D11Texture2D*)>& fill) {
    if (lost_ || !swap_) return DXGI_ERROR_DEVICE_REMOVED;
    if (!back_ || !fill) return E_FAIL;
    frame_++;
    HRESULT hr = fill(ctx_, back_);
    if (FAILED(hr)) {
        // Nothing is presented: the back buffer may hold a partial frame.
        if (IsDeviceLoss(hr) || IsDeviceLoss(dev_->GetDeviceRemovedReason())) {
            Log(L"GPU device lost (%08lx, reason %08lx)", hr, dev_->GetDeviceRemovedReason());
            lost_ = true;
            return DXGI_ERROR_DEVICE_REMOVED;
        }
        return hr;
    }
    return PresentBack();
}

HRESULT Renderer::PresentBack() {
    // Same as the end of Draw.
    HRESULT hr = swap_->Present(1, 0);
    if (IsDeviceLoss(hr)) {
        Log(L"GPU device lost (%08lx, reason %08lx)", hr, dev_->GetDeviceRemovedReason());
        lost_ = true;
    }
    if (lost_) return DXGI_ERROR_DEVICE_REMOVED;
    return hr;
}
