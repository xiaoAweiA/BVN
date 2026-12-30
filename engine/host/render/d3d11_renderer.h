// 最小 D3D11 2D 渲染器：正交投影、纹理四边形、字体图集、WIC PNG 加载、离屏 RT + GPU readback。
#pragma once
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <wincodec.h>
#include <array>
#include <algorithm>
#include <list>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include "raster.hpp"
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace bvn { struct PlaneProjection; struct GfxPack; struct TexturePage; struct TextureRegion; struct TimelinePrefetch; }

// Each instance carries one complete quad. The same six indices select
// its four corners, including when drawing a projective display object.
struct SpriteInstance {
    float xy[8];
    float uv[4];
    float tint[4];
    std::array<float,4> offset{};
    float w[4]{1,1,1,1};
};
static_assert(sizeof(SpriteInstance)==96);

class D3DRenderer {
public:
    bool init(HWND hwnd, int width, int height);
    void shutdown();
    void beginFrame(float clearR, float clearG, float clearB);
    void endFrame(bool vsync = true);
    bool resize(int width, int height);

    // AIR documents may append a separate tester panel to the game.
    float canvasWidth = 800.f;
    int width() const { return offscreen_ ? offW_ : width_; }
    int height() const { return offscreen_ ? offH_ : height_; }

    // 绘制彩色矩形（逻辑坐标 800x600 映射到窗口）
    void drawRect(float x, float y, float w, float h, float r, float g, float b, float a);
    void drawRectOutline(float x, float y, float w, float h, float t, float r, float g, float b, float a);
    // 用纹理绘制矩形（uv 0..1）
    void drawTex(ID3D11ShaderResourceView* srv, float x, float y, float w, float h,
                 float r = 1, float g = 1, float b = 1, float a = 1, bool flipX = false);
    // 文本（内嵌 5x7 字体图集）
    void drawText(const std::string& text, float x, float y, float scale,
                  float r, float g, float b, float a = 1.0f);
    float textWidth(const std::string& text, float scale) const;
    // 任意四角纹理四边形（TL,TR,BR,BL 屏幕坐标，UV 0..1）
    void drawQuadTex(ID3D11ShaderResourceView* srv, float x0, float y0, float x1, float y1,
                     float x2, float y2, float x3, float y3, float r, float g, float b, float a);
    // 任意四角纹理四边形 + 单独 UV（用于 shape bounds 子区）
    void drawQuadTexUV(ID3D11ShaderResourceView* srv, float x0, float y0, float x1, float y1,
                       float x2, float y2, float x3, float y3,
                       float u0, float v0, float u1, float v1, float r, float g, float b, float a,
                     const float* weights=nullptr);

    // ---- §9 扩展：ColorTransform 批处理、轴向裁剪、混合模式、离屏 RT 与 GPU readback ----
    // 当前帧的全局 2D 裁剪矩形（设备像素；始终与 800×600 画面区域相交）
    void setScissor(int x, int y, int w, int h, bool enable);
    // bvn::Blend, shared by SWF placements and AS3 BitmapData operations.
    void setBlendMode(int mode);
    void setColorMatrix(const float* matrix);
    enum class Sampling { Point, Linear, PixelArt };
    void setSampling(Sampling mode);
    enum ShaderPath {
        General, Sprite, Pixel, Matrix, Mask, VectorMask, Blend, Backdrop,
        PixelMask, PixelVectorMask, PixelMatrix, ShaderCount
    };
    struct DrawStats {
        unsigned shaders[ShaderCount] = {};
        unsigned shaderSwitches=0, constantUpdates=0;
        unsigned images=0, rasters=0, batches=0;
        unsigned culled=0, occluded=0, sparse=0, fragments=0, atlasReuse=0;
        double skippedArea=0;
        double decode=0, upload=0;
    } stats;

    // Count uncompressed RGBA payload accepted by the live atlas cache,
    // including background work completed between draw calls. This does
    // not measure driver-specific PCIe traffic or allocated VRAM.
    struct AtlasTraffic {
        uint64_t pages=0, compactPages=0, sourceBytes=0, payloadBytes=0, expanded=0;
    };
    AtlasTraffic atlasTraffic() const { return atlasTraffic_; }
    // 当前批次的 ColorTransform（乘数 0..1 / 偏移 -1..1 归一）；resetColorTransform 恢复恒等
    void setColorTransform(float mr, float mg, float mb, float ma, float ar, float ag, float ab, float aa);
    // Return the flat tint for drawQuadTexUV. Keep additive transforms on
    // the uniform path, preserving the order of multiply and add.
    std::array<float,4> setQuadTransform(float mr, float mg, float mb, float ma,
                                          float ar, float ag, float ab, float aa);
    void resetColorTransform();
    // 清空（不走 swapchain）；用于离屏/测试渲染。flush 当前批次。
    void flushAll();
    // Diagnostic barrier. Gameplay leaves the CPU and GPU pipelined.
    bool finishGpu();
    bool softwareDevice() const { return software_; }
    const std::string& adapterName() const { return adapterName_; }

    // 离屏渲染目标（可与窗口尺寸不同；内部逻辑坐标固定 800x600）
    // Scale only the stage render target. Camera, layout, masks and input
    // keep using the same logical stage coordinates in every preset.
    bool beginScaledStage(int maxWidth);
    void endScaledStage();
    bool createOffscreen(int w, int h);
    void destroyOffscreen();
    void beginOffscreen(float clearR, float clearG, float clearB);
    void endOffscreen();
    // 从当前离屏 RT 读回 RGBA8（width*height*4，行序自上而下）
    bool readbackOffscreen(std::vector<uint8_t>& out, int* wOut = nullptr, int* hOut = nullptr);
    // 把离屏 RT 保存为 PNG 文件（WIC）
    static bool writePng(const std::string& path, const std::vector<uint8_t>& rgba, int w, int h);
    bool saveOffscreenPng(const std::string& path);
    bool saveBackbufferPng(const std::string& path);
    // 直接读回主窗口后备缓冲（需在 endFrame 前调用；会先 flush）
    bool readbackBackbuffer(std::vector<uint8_t>& out, int* wOut = nullptr, int* hOut = nullptr);

    // PNG 加载（WIC）→ 纹理
    ID3D11ShaderResourceView* loadPng(const std::string& path);
    ID3D11ShaderResourceView* loadAtlas(const std::shared_ptr<const bvn::TexturePage>& page);
    ID3D11ShaderResourceView* loadRegion(const bvn::TextureRegion& region);
    // Pin a verified foreground surface without starting an upload.
    ComPtr<ID3D11ShaderResourceView> residentAtlas(const bvn::TexturePage& page);
    ID3D11ShaderResourceView* loadMask(const std::string& path, const bvn::TextureRegion& region, int w, int h);
    // True if the working set exceeds the initial read-ahead budget.
    struct LoadBudget {
        size_t remaining=0,perPack=0,png=0,largePng=0;
        // Leave space for wide scenery when GUI packs register first.
        // Large images can use either pool, small images only the shared one.
        bool reserveImage(size_t bytes) {
            if (bytes<(512u<<10) || bytes>(24u<<20)) return false;
            size_t reserved=bytes>=(2u<<20) ? std::min(bytes,largePng) : 0;
            if (bytes-reserved>png) return false;
            largePng-=reserved;
            png-=bytes-reserved;
            return true;
        }
    };
    bool prefetch(const bvn::GfxPack& pack,LoadBudget* loading=nullptr);
    void prefetchTimeline(const bvn::TimelinePrefetch& forecast);
    void prefetchImage(const std::string& key, std::shared_ptr<const std::vector<uint8_t>> bytes,
                       size_t estimate, bool priority=false);
    bool waitForUploads();
    size_t residentTextureBytes() const { return textureBytes_; }
    size_t textureBudget() const { return textureBudget_; }
    ID3D11ShaderResourceView* loadImage(const std::string& key, const std::vector<uint8_t>* encoded);
    ID3D11ShaderResourceView* loadRaster(const std::shared_ptr<const bvn::Raster>& image);
    ID3D11ShaderResourceView* createFontAtlas();
    ID3D11ShaderResourceView* whiteTexture();
    // A transparent target, independent of both the swapchain and the
    // optional reduced-resolution stage. One allocation per surface size.
    bool ensureWindowLayer() const;
    void beginWindowLayer();
    void endWindowLayer(int blend,float opacity);
    void endMaskedWindowLayer(int blend,float opacity);
    void flushBatch();
    // Drop derived resources only after the corresponding CPU snapshots expire.
    size_t releaseExpiredRasters();
    bool setAlphaMask(ID3D11ShaderResourceView* mask, float a, float b, float c, float d,
                      float x, float y, bool vectorMask=false);
    bool setProjectedMask(ID3D11ShaderResourceView* mask,const bvn::PlaneProjection& map,bool vectorMask);
    void clearAlphaMask();
    void ensureSrv(ID3D11ShaderResourceView* srv);
    void quad(float x, float y, float w, float h, float r, float g, float b, float a);

private:
    using Texture = ComPtr<ID3D11ShaderResourceView>;
    struct Uploads;
    std::shared_ptr<Uploads> uploads_;
    std::unordered_set<std::string> failedPages_;
    AtlasTraffic atlasTraffic_{};
    void countAtlas(const bvn::TexturePage& page);
    void receiveUploads();
    ID3D11ShaderResourceView* claimImage(const std::string& key);
    ID3D11ShaderResourceView* remember(const std::string& path, Texture srv, size_t bytes, bool compact=false);
    Texture uploadRGBA(unsigned w, unsigned h, const uint8_t* pixels);
    struct RasterEntry {
        std::weak_ptr<const bvn::Raster> source;
        Texture srv;
        uint64_t lastUse;
        size_t bytes;
    };
    void applyViewport(float vw, float vh);
    bool initPipeline();
    bool acquireBackbuffer();
    void beginTarget(ID3D11RenderTargetView* target, float r, float g, float b);
    void applyScissor();
    HWND hwnd_ = nullptr;
    int width_ = 0, height_ = 0;
    int pendingWidth_ = 0, pendingHeight_ = 0;
    float scale_ = 1.0f, offX_ = 0.0f, offY_ = 0.0f;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<ID3D11Query> completion_;
    ComPtr<IDXGIDevice2> completionQueue_;
    std::unique_ptr<void,decltype(&CloseHandle)> completionEvent_{nullptr,&CloseHandle};
    bool software_ = false;
    std::string adapterName_;
    ComPtr<IDXGISwapChain> swap_;
    ComPtr<ID3D11RenderTargetView> rtv_;
    ComPtr<ID3D11VertexShader> vs_;
    friend struct ShaderProbe;
    ComPtr<ID3D11PixelShader> shaders_[ShaderCount];
    ShaderPath selectShader() const;
    ShaderPath activeShader_ = ShaderCount;
    bool specialize_ = true;
    ID3D11ShaderResourceView* boundSrv_ = nullptr;
    ID3D11ShaderResourceView* boundMask_ = nullptr;
    ComPtr<ID3D11InputLayout> layout_;
    ComPtr<ID3D11Buffer> vb_,quadIndices_;
    ComPtr<ID3D11Buffer> cb_;
    ComPtr<ID3D11Buffer> cbCt_;
    UINT instanceCursor_ = 0;
    unsigned char uploadedConstants_[176] = {};
    bool haveConstants_ = false;
    ComPtr<ID3D11BlendState> blend_;
    ComPtr<ID3D11BlendState> blendAdd_;
    ComPtr<ID3D11BlendState> blendSubtract_;
    ComPtr<ID3D11BlendState> blendMul_;
    ComPtr<ID3D11BlendState> blendScr_;
    ComPtr<ID3D11BlendState> blendAlpha_;
    ComPtr<ID3D11BlendState> blendErase_;
    ComPtr<ID3D11BlendState> curBlend_;
    int blendMode_ = 0;
    mutable ComPtr<ID3D11RenderTargetView> layerTarget_;
    mutable ComPtr<ID3D11ShaderResourceView> layerView_;
    mutable int layerWidth_=0, layerHeight_=0;
    bool insideLayer_=false;
    ComPtr<ID3D11Texture2D> backdrop_;
    ComPtr<ID3D11ShaderResourceView> backdropSrv_;
    bool copyBackdrop(const SpriteInstance& quad);
    float matrix_[20] = {};
    bool hasMatrix_ = false;
    ComPtr<ID3D11RasterizerState> raster_;
    ComPtr<ID3D11RasterizerState> rasterScissor_;
    ComPtr<ID3D11SamplerState> sampler_;
    ComPtr<ID3D11SamplerState> smoothSampler_;
    Sampling sampling_ = Sampling::Point;
    ComPtr<ID3D11DepthStencilState> depthOff_;
    std::vector<SpriteInstance> instances_;
    std::array<float,4> quadOffset_{};
    // Keys in unordered_map remain at fixed addresses across rehashes.
    // A compact atlas and a streaming atlas have independent LRU orders.
    using TextureOrder = std::list<const std::string*>;
    struct ImageEntry {
        Texture srv;
        uint64_t lastUse;
        size_t bytes;
        bool compact;
        TextureOrder::iterator position;
    };
    std::array<TextureOrder,2> textureOrder_;
    size_t compactBytes_ = 0;
    void touchTexture(ImageEntry& entry);
    bool bindMask(ID3D11ShaderResourceView* mask, const std::array<float,8>& uv,
                  const std::array<float,4>& w);
    std::unordered_map<std::string, ImageEntry> textures_;
    ComPtr<IWICImagingFactory> imageFactory_;
    uint64_t textureClock_ = 0;
    size_t textureBytes_ = 0;
    size_t textureBudget_ = 256u*1024*1024;
    std::unordered_map<const bvn::Raster*, RasterEntry> rasters_;
    uint64_t rasterClock_ = 0;
    size_t rasterBytes_ = 0;
    std::vector<uint8_t> rasterUpload_;
    ComPtr<ID3D11ShaderResourceView> white_;
    ComPtr<ID3D11ShaderResourceView> fontAtlas_;
    ID3D11ShaderResourceView* curSrv_ = nullptr;
    // A large texture upload can evict a raster while its mask is selected.
    Texture maskSrv_;
    float maskUV_[8] = {};
    float maskW_[4] = {0,0,1,0};
    static constexpr int kMaxQuads = 4096;
    void appendQuad(SpriteInstance instance,const float* weights=nullptr);
    // 离屏 RT
    int offW_ = 0, offH_ = 0;
    ComPtr<ID3D11Texture2D> offTex_;
    ComPtr<ID3D11RenderTargetView> offRtv_;
    ComPtr<ID3D11ShaderResourceView> stageView_;
    bool offscreen_ = false;
    float curVW_ = 0, curVH_ = 0;
    D3D11_RECT stageClip_{}, activeClip_{};
    bool scissorOn_ = false;
    int scX_ = 0, scY_ = 0, scW_ = 0, scH_ = 0;
    float ctMul_[4] = {1, 1, 1, 1};
    float ctAdd_[4] = {0, 0, 0, 0};
    ComPtr<ID3D11BlendState> getBlend(int mode);
};
