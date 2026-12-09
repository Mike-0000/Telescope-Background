// Direct3D 11 renderer. Image tiles live in GPU textures and are copied to the swap
// chain with CopySubresourceRegion: an exact, unfiltered copy, so each image pixel lands
// on exactly one screen pixel with its original value. A pixel shader is used only while
// two images crossfade.
#pragma once
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>

#include <cstdint>
#include <functional>
#include <list>
#include <unordered_map>
#include <vector>

class CacheImage;

struct DrawView {
    CacheImage* image = nullptr;  // null = black
    int imageId = 0;              // unique per loaded image (tile cache key)
    int x = 0, y = 0;             // image pixel at the top-left screen pixel
};

class Renderer {
public:
    ~Renderer();
    bool Init(HWND hwnd, int width, int height);
    void Shutdown();
    bool Resize(int width, int height);
    int Width() const { return width_; }
    int Height() const { return height_; }

    // Draws a (or a blended with b by t in [0,1] when b is given) and presents.
    // Returns the Present result (S_OK, DXGI_STATUS_OCCLUDED, or an error). *complete is
    // false if some tile could not be read (that area is drawn black; draw again later).
    HRESULT Draw(const DrawView& a, const DrawView* b, float t, bool* complete = nullptr);
    // Uploads up to maxTiles tiles of v that are not resident yet (call when idle).
    void Prefetch(const DrawView& v, int maxTiles);
    // Forgets the tiles of an image that is about to be closed.
    void DropImage(int imageId);
    // True after the GPU device was lost; call Shutdown + Init again.
    bool DeviceLost() const { return lost_; }
    size_t ResidentTiles() const { return tiles_.size(); }
    // DXGI statistics of the frames actually shown (false when unavailable).
    bool FrameStats(DXGI_FRAME_STATISTICS* fs) const { return swap_ && SUCCEEDED(swap_->GetFrameStatistics(fs)); }

    // Overview support (overview_render.h). The device and immediate context, for the
    // overview's own GPU objects; null before Init and after Shutdown.
    ID3D11Device* Device() const { return dev_; }
    ID3D11DeviceContext* Context() const { return ctx_; }
    // Draws a frame the caller fills itself, then presents it exactly as Draw does. fill gets
    // the immediate context and the current back buffer (Width() x Height(),
    // B8G8R8A8_UNORM); it must write every pixel and must not keep the back buffer. If fill
    // fails nothing is presented and its HRESULT is returned (DXGI_ERROR_DEVICE_REMOVED if
    // the device was lost), so the caller can draw the normal way instead. Otherwise returns
    // what Draw would: S_OK, DXGI_STATUS_OCCLUDED or an error. Draw needs no invalidation
    // afterwards: Compose rewrites every pixel of every frame.
    HRESULT DrawExternal(const std::function<HRESULT(ID3D11DeviceContext* ctx, ID3D11Texture2D* back)>& fill);

private:
    struct Tile {
        ID3D11Texture2D* tex = nullptr;
        uint64_t key = 0;
        uint64_t lastUse = 0;
    };
    bool CreateTargets();
    void ReleaseTargets();
    ID3D11Texture2D* GetTile(CacheImage* img, int imageId, uint32_t tx, uint32_t ty);
    bool Compose(const DrawView& v, ID3D11Texture2D* dst, ID3D11RenderTargetView* dstRtv);
    bool EnsureFadeResources();
    void ReleaseFadeResources();
    void EvictIfNeeded();
    HRESULT PresentBack();  // DrawExternal's present: a copy of Draw's

    HWND hwnd_ = nullptr;
    int width_ = 0, height_ = 0;
    ID3D11Device* dev_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;
    ID3D11DeviceContext1* ctx1_ = nullptr;  // for ClearView (black fill of unreadable tiles)
    IDXGISwapChain1* swap_ = nullptr;
    ID3D11Texture2D* back_ = nullptr;
    ID3D11RenderTargetView* backRtv_ = nullptr;
    // Crossfade resources.
    ID3D11Texture2D* fadeTex_[2] = {};
    ID3D11RenderTargetView* fadeRtv_[2] = {};
    ID3D11ShaderResourceView* fadeSrv_[2] = {};
    ID3D11VertexShader* vs_ = nullptr;
    ID3D11PixelShader* ps_ = nullptr;
    ID3D11Buffer* cb_ = nullptr;

    std::unordered_map<uint64_t, Tile> tiles_;
    std::vector<ID3D11Texture2D*> freeTex_;
    size_t capacity_ = 64;
    uint64_t frame_ = 0;
    uint8_t* rgbBuf_ = nullptr;   // aligned buffer for unbuffered tile reads
    std::vector<uint32_t> bgra_;  // converted tile
    bool lost_ = false;
    bool fadeBroken_ = false;     // shader setup failed: crossfades become cuts
    double lastReadErrorLog_ = 0;
};
