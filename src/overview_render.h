// Overview drawing: the staged wide view as GPU textures and the zoom shader. Every frame is
// drawn into a viewW x viewH sRGB render target and copied raw into the back buffer (same
// type group, so the bytes land unchanged). The hold still is level K copied as is.
//
// GPU objects are created only while the picture is still (Settle) and released during Land.
// The back buffer is passed to each call and never stored. Nothing here is created while
// overviews are off.
#pragma once
#include <windows.h>
#include <d3d11.h>

#include "overview_plan.h"

struct OvStaged;

class OverviewGfx {
public:
    OverviewGfx() = default;
    ~OverviewGfx();  // Release()
    OverviewGfx(const OverviewGfx&) = delete;
    OverviewGfx& operator=(const OverviewGfx&) = delete;

    // Largest texture side overviews may use on dev: 16384 at feature level 11+, 8192 at 10.x,
    // 0 when overviews must stay off (WARP / software adapter, or no device).
    static int MaxTextureDim(ID3D11Device* dev);

    // Binds to dev (AddRef'd: identity check below) and creates the viewW x viewH
    // B8G8R8A8_UNORM_SRGB render target, the shaders (compiled here), the linear clamp sampler
    // and the constant buffer. Releases everything first if bound to another device or size.
    HRESULT Init(ID3D11Device* dev, int viewW, int viewH);
    // Creates level `level` (0..staged.layout.K) as an immutable B8G8R8A8_UNORM_SRGB texture
    // from staged.pixels[level]. One level per call (one per tick during Settle).
    HRESULT Upload(const OvStaged& staged, int level);
    // True when Init succeeded and levels 0..K are uploaded.
    bool Ready() const;
    // Draws frame f into the render target and copies it into back (B8G8R8A8_UNORM, viewW x
    // viewH). Colour = lerp(Fine_k, bilinear(level k+1), f.f) in linear light; only levels k
    // and k+1 are bound. Fine_0 = Catmull-Rom on level 0 (9-tap bilinear form) clamped to the
    // 2x2 nearest texels, mixed toward a cubic B-spline (4 taps) by f.f * kOvBsplineMix, unless
    // disabled; Fine_k>0 = mean of 4 bilinear taps at +-0.5*(f.m - 1) texel. f.f == 0 and 1
    // skip the unused side. Leaves no state bound. back is used only during the call; fails
    // (nothing written) if back is not viewW x viewH in the B8G8R8A8 group.
    HRESULT Render(ID3D11DeviceContext* ctx, ID3D11Texture2D* back, const OvFrame& f);
    // The hold still: CopyResource of level K into back (bit-exact), or Render at s = Z if
    // level K is not viewW x viewH.
    HRESULT CopyHold(ID3D11DeviceContext* ctx, ID3D11Texture2D* back);
    // Constant-buffer flag: false = plain bilinear for Fine_0 (default true).
    void SetCatmullRom(bool on) { catmullRom_ = on; }
    // True if bound to dev (the renderer's current device). False after a device change:
    // the caller cancels the overview and draws the normal way.
    bool SameDevice(ID3D11Device* dev) const { return dev_ != nullptr && dev_ == dev; }
    // Releases every GPU object and the device reference.
    void Release();

private:
    void ReleaseLevels();
    ID3D11Device* dev_ = nullptr;  // AddRef'd while bound
    int viewW_ = 0, viewH_ = 0;
    int K_ = -1;                   // levels 0..K_ expected (from the last Upload's layout)
    ID3D11Texture2D* level_[kOvMaxLevels] = {};
    ID3D11ShaderResourceView* levelSrv_[kOvMaxLevels] = {};
    int levelW_[kOvMaxLevels] = {}, levelH_[kOvMaxLevels] = {};
    OvLayout layout_{};            // of the uploaded levels; another stop's Upload drops them
    uint64_t stagedGen_ = 0;
    int stagedStop_ = -1;
    ID3D11Texture2D* target_ = nullptr;  // viewW x viewH, B8G8R8A8_UNORM_SRGB
    ID3D11RenderTargetView* targetRtv_ = nullptr;
    ID3D11VertexShader* vs_ = nullptr;
    ID3D11PixelShader* ps_ = nullptr;
    ID3D11SamplerState* sampler_ = nullptr;
    ID3D11Buffer* cb_ = nullptr;
    bool catmullRom_ = true;
};
