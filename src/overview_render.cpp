// Overview drawing (see overview_render.h).
//
// Every zoom frame is one full-screen triangle into a viewW x viewH B8G8R8A8_UNORM_SRGB render
// target, then a CopyResource into the back buffer (B8G8R8A8_UNORM). Both formats are in the
// B8G8R8A8_TYPELESS group, so the copy moves the encoded bytes unchanged: the shader works in
// linear light (the level textures are _SRGB, so the sampler decodes before filtering) and the
// render target encodes once on write. The hold still is level K copied the same way.
//
// Pipeline state: the renderer's crossfade sets every piece of state it uses on every frame
// (viewport, render target, topology, input layout, shaders, constant buffer, resources), and
// leaves rasterizer, blend and depth state at the defaults, which nothing here changes either.
// Render unbinds everything it bound before returning, so no overview object stays referenced
// by the context (Release then really frees the textures) and Draw sees the state it expects.
#include "overview_render.h"

#include "common.h"
#include "overview_stage.h"

#include <d3dcompiler.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <cmath>

namespace {
template <class T> void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

// Share of the cubic B-spline in Fine_0 at blend f: f * kOvBsplineMix (0 = plain clamped
// Catmull-Rom, as first designed). Catmull-Rom is exact where the zoom starts (s = 1: every
// sample on a texel centre), but sampled once per screen pixel while level 0 is minified up to
// 2x it makes single-pixel stars twinkle: their summed brightness swings about -26%..+30% with
// sub-pixel phase at s ~ 1.6. Moving Fine_0 toward the smooth B-spline as the octave advances
// brings that to about -16%..+12% at the same s (and from -13%..+9% to -9%..+10% for stars with
// a 0.6 px Gaussian profile), costs 4 more taps, and leaves s = 1 untouched (share 0).
constexpr float kOvBsplineMix = 1.0f;

// Constant buffer: 5 x float4, layout as in the shader.
struct OvConstants {
    float fineXf[4];    // x: level-k texels per screen pixel, y/z: level-k texel coordinate of screen (0, 0)
    float fineSize[4];  // w, h, 1/w, 1/h of level k
    float coarseXf[4];  // the same for level k + 1
    float coarseSize[4];
    float params[4];    // x: blend f, y: box tap spread (texels), z: B-spline share, w: 1 = cubic Fine_0
};
static_assert(sizeof(OvConstants) == 80, "constant buffer layout");

const char kOverviewShader[] = R"(
Texture2D Fine : register(t0);    // level k
Texture2D Coarse : register(t1);  // level k + 1
SamplerState Lin : register(s0);  // bilinear, clamp
cbuffer Ov : register(b0) {
    float4 fineXf;      // x: texels per screen pixel, yz: texel coordinate of screen point (0, 0)
    float4 fineSize;    // xy: size in texels, zw: 1 / size
    float4 coarseXf;
    float4 coarseSize;
    float4 params;      // x: blend f, y: box tap spread, z: B-spline share, w: 1 = cubic (level 0)
};

float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
}

// Texel coordinates: texel j covers [j, j + 1), its centre is j + 0.5.
float3 Bil(Texture2D t, float2 p, float2 inv) { return t.SampleLevel(Lin, p * inv, 0).rgb; }

// Catmull-Rom on level 0 in the 9-tap bilinear form (the two inner weights share a sign, so
// each row and column pair merges into one bilinear tap), clamped to the 2x2 nearest texels so
// the negative lobes cannot ring (no dark halos around bright stars, no overshoot at edges),
// then mixed toward the cubic B-spline (positive: 4 bilinear taps, no clamp needed).
float3 FineCubic(float2 t) {
    float2 inv = fineSize.zw;
    float2 tc = t - 0.5;
    float2 i = floor(tc);
    float2 x = tc - i;  // past the centre of texel i, in [0, 1)

    float2 w0 = x * (-0.5 + x * (1.0 - 0.5 * x));
    float2 w1 = 1.0 + x * x * (-2.5 + 1.5 * x);
    float2 w2 = x * (0.5 + x * (2.0 - 1.5 * x));
    float2 w3 = x * x * (-0.5 + 0.5 * x);
    float2 w12 = w1 + w2;               // >= 1
    float2 p0 = i - 0.5;                // centre of texel i - 1
    float2 p12 = i + 0.5 + w2 / w12;    // between texels i and i + 1
    float2 p3 = i + 2.5;                // centre of texel i + 2
    float3 r0 = Bil(Fine, float2(p0.x, p0.y), inv) * w0.x + Bil(Fine, float2(p12.x, p0.y), inv) * w12.x +
                Bil(Fine, float2(p3.x, p0.y), inv) * w3.x;
    float3 r1 = Bil(Fine, float2(p0.x, p12.y), inv) * w0.x + Bil(Fine, float2(p12.x, p12.y), inv) * w12.x +
                Bil(Fine, float2(p3.x, p12.y), inv) * w3.x;
    float3 r2 = Bil(Fine, float2(p0.x, p3.y), inv) * w0.x + Bil(Fine, float2(p12.x, p3.y), inv) * w12.x +
                Bil(Fine, float2(p3.x, p3.y), inv) * w3.x;
    float3 c = (r0 * w0.y + r1 * w12.y + r2 * w3.y) / ((w0.x + w12.x + w3.x) * (w0.y + w12.y + w3.y));

    int2 last = int2(fineSize.xy) - 1;
    int2 a = clamp(int2(i), int2(0, 0), last);
    int2 b = clamp(int2(i) + 1, int2(0, 0), last);
    float3 t00 = Fine.Load(int3(a.x, a.y, 0)).rgb;
    float3 t10 = Fine.Load(int3(b.x, a.y, 0)).rgb;
    float3 t01 = Fine.Load(int3(a.x, b.y, 0)).rgb;
    float3 t11 = Fine.Load(int3(b.x, b.y, 0)).rgb;
    c = clamp(c, min(min(t00, t10), min(t01, t11)), max(max(t00, t10), max(t01, t11)));

    float share = params.z;
    if (share > 0) {
        float2 y = 1.0 - x;
        float2 b0 = y * y * y / 6.0;
        float2 b1 = (4.0 + x * x * (3.0 * x - 6.0)) / 6.0;
        float2 b2 = (1.0 + 3.0 * x * (1.0 + x * (1.0 - x))) / 6.0;
        float2 b3 = x * x * x / 6.0;
        float2 g0 = b0 + b1;            // >= 1/6
        float2 g1 = b2 + b3;            // >= 1/6
        float2 q0 = i - 0.5 + b1 / g0;  // between texels i - 1 and i
        float2 q1 = i + 1.5 + b3 / g1;  // between texels i + 1 and i + 2
        float3 s = (Bil(Fine, float2(q0.x, q0.y), inv) * g0.x + Bil(Fine, float2(q1.x, q0.y), inv) * g1.x) * g0.y +
                   (Bil(Fine, float2(q0.x, q1.y), inv) * g0.x + Bil(Fine, float2(q1.x, q1.y), inv) * g1.x) * g1.y;
        s /= (g0.x + g1.x) * (g0.y + g1.y);
        c = lerp(c, s, share);
    }
    return c;
}

// Levels above 0 (and level 0 with Catmull-Rom off): mean of 4 bilinear taps at +-spread,
// spread = 0.5 * (m - 1), so plain bilinear at m = 1 (equal to the previous octave's coarse
// side at f = 1: no pop between octaves) widening toward an m-wide box at the octave's end
// (m = 2, or in the last octave of a zoom that is not a power of two, Z / 2^(K-1) in (1, 2]).
float3 FineBox(float2 t) {
    float2 inv = fineSize.zw;
    float h = params.y;
    float3 c;
    [branch] if (h > 0) {
        c = ((Bil(Fine, t + float2(-h, -h), inv) + Bil(Fine, t + float2(h, -h), inv)) +
             (Bil(Fine, t + float2(-h, h), inv) + Bil(Fine, t + float2(h, h), inv))) * 0.25;
    } else {
        c = Bil(Fine, t, inv);
    }
    return c;
}

float4 PS(float4 pos : SV_Position) : SV_Target {
    float2 c = pos.xy;  // pixel centre: px + 0.5
    float f = params.x;
    float3 col = 0;
    // Branches on constants only (uniform across the draw): the side that is not needed costs
    // no fetches.
    [branch] if (f < 1) {
        float2 t = c * fineXf.x + fineXf.yz;
        [branch] if (params.w > 0.5) {
            col = FineCubic(t);
        } else {
            col = FineBox(t);
        }
    }
    [branch] if (f > 0) {
        float3 cc = Bil(Coarse, c * coarseXf.x + coarseXf.yz, coarseSize.zw);
        col = f >= 1 ? cc : lerp(col, cc, f);
    }
    return float4(col, 1);
}
)";

constexpr DXGI_FORMAT kLevelFormat = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;

bool InBgraGroup(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_TYPELESS;
}

// back must match the render target for CopyResource: same size, one mip, one slice, no MSAA,
// a format of the same type group.
bool BackMatches(ID3D11Texture2D* back, int w, int h) {
    D3D11_TEXTURE2D_DESC d;
    back->GetDesc(&d);
    return (int)d.Width == w && (int)d.Height == h && d.MipLevels == 1 && d.ArraySize == 1 && d.SampleDesc.Count == 1 &&
           InBgraGroup(d.Format);
}

bool IsSoftwareAdapter(ID3D11Device* dev) {
    bool software = false;
    IDXGIDevice* dxgiDev = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIAdapter1* adapter1 = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev)) &&
        SUCCEEDED(dxgiDev->GetAdapter(&adapter)) &&
        SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter1), (void**)&adapter1))) {
        DXGI_ADAPTER_DESC1 d;
        if (SUCCEEDED(adapter1->GetDesc1(&d))) {
            // WARP and the Microsoft Basic Render Driver (vendor 0x1414, device 0x8c).
            software = (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 || (d.VendorId == 0x1414 && d.DeviceId == 0x8c);
        }
    } else {
        software = true;  // cannot tell: stay off
    }
    SafeRelease(adapter1);
    SafeRelease(adapter);
    SafeRelease(dxgiDev);
    return software;
}
}  // namespace

OverviewGfx::~OverviewGfx() { Release(); }

int OverviewGfx::MaxTextureDim(ID3D11Device* dev) {
    if (!dev || IsSoftwareAdapter(dev)) return 0;
    const D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
    int dim = 0;
    if (fl >= D3D_FEATURE_LEVEL_11_0)
        dim = 16384;
    else if (fl >= D3D_FEATURE_LEVEL_10_0)
        dim = 8192;
    if (!dim) return 0;
    UINT support = 0;
    const UINT need = D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE |
                      D3D11_FORMAT_SUPPORT_SHADER_LOAD | D3D11_FORMAT_SUPPORT_RENDER_TARGET;
    if (FAILED(dev->CheckFormatSupport(kLevelFormat, &support)) || (support & need) != need) return 0;
    return dim;
}

HRESULT OverviewGfx::Init(ID3D11Device* dev, int viewW, int viewH) {
    if (!dev || viewW <= 0 || viewH <= 0) return E_INVALIDARG;
    if (dev_ == dev && viewW_ == viewW && viewH_ == viewH && target_ && targetRtv_ && vs_ && ps_ && sampler_ && cb_)
        return S_OK;
    Release();
    dev_ = dev;
    dev_->AddRef();
    viewW_ = viewW;
    viewH_ = viewH;

    // Compiled at runtime like the crossfade shader (vs/ps_4_0: feature level 10.0 and up).
    ID3DBlob *vsb = nullptr, *psb = nullptr, *errb = nullptr;
    HRESULT hr = D3DCompile(kOverviewShader, sizeof(kOverviewShader) - 1, "overview", nullptr, nullptr, "VS", "vs_4_0",
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsb, &errb);
    if (SUCCEEDED(hr))
        hr = D3DCompile(kOverviewShader, sizeof(kOverviewShader) - 1, "overview", nullptr, nullptr, "PS", "ps_4_0",
                        D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psb, &errb);
    if (SUCCEEDED(hr)) hr = dev_->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs_);
    if (SUCCEEDED(hr)) hr = dev_->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps_);
    if (FAILED(hr))
        Log(L"Overview shader setup failed (%08lx): %S", hr, errb ? (const char*)errb->GetBufferPointer() : "");
    SafeRelease(vsb);
    SafeRelease(psb);
    SafeRelease(errb);

    if (SUCCEEDED(hr)) {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxAnisotropy = 1;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MinLOD = 0;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        hr = dev_->CreateSamplerState(&sd, &sampler_);
    }
    if (SUCCEEDED(hr)) {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(OvConstants);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        hr = dev_->CreateBuffer(&bd, nullptr, &cb_);
    }
    if (SUCCEEDED(hr)) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = (UINT)viewW;
        td.Height = (UINT)viewH;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        hr = dev_->CreateTexture2D(&td, nullptr, &target_);
        if (SUCCEEDED(hr)) hr = dev_->CreateRenderTargetView(target_, nullptr, &targetRtv_);
    }
    if (FAILED(hr)) {
        Log(L"Overview GPU setup failed (%08lx)", hr);
        Release();
    }
    return hr;
}

void OverviewGfx::ReleaseLevels() {
    for (int i = 0; i < kOvMaxLevels; i++) {
        SafeRelease(levelSrv_[i]);
        SafeRelease(level_[i]);
        levelW_[i] = levelH_[i] = 0;
    }
    layout_ = OvLayout{};
    stagedGen_ = 0;
    stagedStop_ = -1;
    K_ = -1;
}

HRESULT OverviewGfx::Upload(const OvStaged& staged, int level) {
    if (!dev_) return E_ILLEGAL_METHOD_CALL;
    const OvLayout& L = staged.layout;
    if (L.K < 1 || L.K > kOvMaxK || level < 0 || level > L.K) return E_INVALIDARG;
    const OvLevel& lv = L.level[level];
    if (lv.w <= 0 || lv.h <= 0 || staged.pixels[level].size() != (size_t)lv.w * (size_t)lv.h) return E_INVALIDARG;

    // Levels of another stop (or another layout) are never mixed with these.
    bool same = K_ == L.K && layout_.zoom == L.zoom && layout_.hx == L.hx && layout_.hy == L.hy &&
                stagedGen_ == staged.generation && stagedStop_ == staged.stopIndex;
    for (int i = 0; same && i <= L.K; i++) {
        const OvLevel &a = layout_.level[i], &b = L.level[i];
        same = a.a == b.a && a.b == b.b && a.w == b.w && a.h == b.h;
    }
    if (!same) {
        ReleaseLevels();
        layout_ = L;
        stagedGen_ = staged.generation;
        stagedStop_ = staged.stopIndex;
        K_ = L.K;
    }
    SafeRelease(levelSrv_[level]);
    SafeRelease(level_[level]);
    levelW_[level] = levelH_[level] = 0;

    // Immutable and _SRGB: the bytes are the staged sRGB codes; sampling decodes them to linear
    // light before filtering.
    D3D11_TEXTURE2D_DESC td{};
    td.Width = (UINT)lv.w;
    td.Height = (UINT)lv.h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = kLevelFormat;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = staged.pixels[level].data();
    init.SysMemPitch = (UINT)lv.w * 4;
    HRESULT hr = dev_->CreateTexture2D(&td, &init, &level_[level]);
    if (SUCCEEDED(hr)) hr = dev_->CreateShaderResourceView(level_[level], nullptr, &levelSrv_[level]);
    if (FAILED(hr)) {
        Log(L"Overview level %d upload failed (%dx%d, %08lx)", level, lv.w, lv.h, hr);
        SafeRelease(levelSrv_[level]);
        SafeRelease(level_[level]);
        return hr;
    }
    levelW_[level] = lv.w;
    levelH_[level] = lv.h;
    return S_OK;
}

bool OverviewGfx::Ready() const {
    if (!dev_ || !target_ || !targetRtv_ || !vs_ || !ps_ || !sampler_ || !cb_ || K_ < 1 || K_ > kOvMaxK) return false;
    for (int i = 0; i <= K_; i++)
        if (!level_[i] || !levelSrv_[i]) return false;
    return true;
}

HRESULT OverviewGfx::Render(ID3D11DeviceContext* ctx, ID3D11Texture2D* back, const OvFrame& f) {
    if (!Ready()) return E_ILLEGAL_METHOD_CALL;
    if (!ctx || !back || f.K != K_ || !BackMatches(back, viewW_, viewH_)) return E_INVALIDARG;
    const int k = (std::min)((std::max)(f.k, 0), K_ - 1);
    const double blend = (std::min)((std::max)(f.f, 0.0), 1.0);
    const double m = (std::min)((std::max)(f.m, 1.0), 2.0);

    // Per-level transforms are computed in double by FrameAt relative to each level's first
    // stored texel, so the float values stay small (level 0: under ~2 * viewW texels, about
    // 1/1000 texel of float resolution).
    OvConstants c{};
    const int lv[2] = {k, k + 1};
    float* xf[2] = {c.fineXf, c.coarseXf};
    float* size[2] = {c.fineSize, c.coarseSize};
    for (int j = 0; j < 2; j++) {
        const int i = lv[j];
        xf[j][0] = (float)f.scale[i];
        xf[j][1] = (float)f.offX[i];
        xf[j][2] = (float)f.offY[i];
        size[j][0] = (float)levelW_[i];
        size[j][1] = (float)levelH_[i];
        size[j][2] = (float)(1.0 / levelW_[i]);
        size[j][3] = (float)(1.0 / levelH_[i]);
    }
    const bool cubic = k == 0 && catmullRom_;
    c.params[0] = (float)blend;  // exactly 0 and 1 at the octave ends
    c.params[1] = k == 0 ? 0.0f : (float)(0.5 * (m - 1.0));
    c.params[2] = cubic ? (float)blend * kOvBsplineMix : 0.0f;
    c.params[3] = cubic ? 1.0f : 0.0f;

    ctx->UpdateSubresource(cb_, 0, nullptr, &c, 0, 0);
    D3D11_VIEWPORT vp{0, 0, (float)viewW_, (float)viewH_, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(nullptr);  // the defaults, which the renderer also relies on
    ctx->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    ctx->OMSetDepthStencilState(nullptr, 0);
    ctx->OMSetRenderTargets(1, &targetRtv_, nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->IASetInputLayout(nullptr);
    ctx->VSSetShader(vs_, nullptr, 0);
    ctx->PSSetShader(ps_, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &cb_);
    ID3D11ShaderResourceView* srv[2] = {levelSrv_[k], levelSrv_[k + 1]};
    ctx->PSSetShaderResources(0, 2, srv);
    ctx->PSSetSamplers(0, 1, &sampler_);
    ctx->Draw(3, 0);

    // Unbind everything: nothing of ours stays referenced by the context.
    ID3D11ShaderResourceView* noSrv[2] = {};
    ID3D11SamplerState* noSampler = nullptr;
    ID3D11Buffer* noCb = nullptr;
    ctx->PSSetShaderResources(0, 2, noSrv);
    ctx->PSSetSamplers(0, 1, &noSampler);
    ctx->PSSetConstantBuffers(0, 1, &noCb);
    ctx->VSSetShader(nullptr, nullptr, 0);
    ctx->PSSetShader(nullptr, nullptr, 0);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);

    ctx->CopyResource(back, target_);  // raw bytes: _SRGB -> _UNORM, same type group
    return S_OK;
}

HRESULT OverviewGfx::CopyHold(ID3D11DeviceContext* ctx, ID3D11Texture2D* back) {
    if (!Ready()) return E_ILLEGAL_METHOD_CALL;
    if (!ctx || !back || !BackMatches(back, viewW_, viewH_)) return E_INVALIDARG;
    if (levelW_[K_] == viewW_ && levelH_[K_] == viewH_) {
        ctx->CopyResource(back, level_[K_]);  // bit-exact: the staged sRGB codes
        return S_OK;
    }
    // Not view-sized (should not happen): draw s = Z, where the view is exactly V (ox = x1 + hx)
    // and x0 does not matter.
    OvStop st;
    st.zoom = layout_.zoom;
    st.hx = layout_.hx;
    st.hy = layout_.hy;
    const OvFrame f = FrameAt(st, layout_, viewW_, viewH_, layout_.zoom);
    if (f.K != K_ || !f.hold) return E_INVALIDARG;
    return Render(ctx, back, f);
}

void OverviewGfx::Release() {
    ReleaseLevels();
    SafeRelease(targetRtv_);
    SafeRelease(target_);
    SafeRelease(vs_);
    SafeRelease(ps_);
    SafeRelease(sampler_);
    SafeRelease(cb_);
    if (dev_) {
        // D3D11 destroys lazily; a flush lets the driver reclaim the VRAM now.
        ID3D11DeviceContext* ctx = nullptr;
        dev_->GetImmediateContext(&ctx);
        if (ctx) {
            ctx->Flush();
            ctx->Release();
        }
    }
    SafeRelease(dev_);
    viewW_ = viewH_ = 0;
}
