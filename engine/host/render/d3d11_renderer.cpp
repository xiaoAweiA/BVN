#include "d3d11_renderer.h"
#include "premultiply_upload.hpp"
#include "bvn/texture_cache.hpp"
#include "blend.hpp"
#include "io/load_profile.hpp"
#include "decode_image.hpp"

#include <dxgi1_6.h>
#include <cstdlib>
#include <objbase.h>
#include <wincodec.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <string>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

#include "embedded_shaders.hpp"
#include "display/flash_projection.hpp"

struct alignas(16) SpriteConstants {
    float mul[4], add[4], maskUV[8];
    float rows[4][4], bias[4];
    unsigned hasMatrix, pixelArt;
    unsigned padding[2];
    float maskW[4];
};

bool D3DRenderer::init(HWND hwnd, int width, int height) {
    atlasTraffic_={};
    software_ = false;
    instanceCursor_ = 0;
    haveConstants_ = false;
    completion_.Reset();
    completionQueue_.Reset();
    completionEvent_.reset();
    hwnd_ = hwnd;
    width_ = width;
    height_ = height;

    DXGI_SWAP_CHAIN_DESC scd = {};
    scd.BufferCount = 2;
    scd.BufferDesc.Width = width;
    scd.BufferDesc.Height = height;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = hwnd;
    scd.SampleDesc.Count = 1;
    scd.Windowed = TRUE;
    scd.SwapEffect = std::getenv("BVN_FLIP_SWAP") ? DXGI_SWAP_EFFECT_FLIP_DISCARD : DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL fl;
    HRESULT hr=E_FAIL;
    const auto* preferFast=std::getenv("BVN_GPU_HIGH");
    if (!preferFast || *preferFast!='0') {
        ComPtr<IDXGIFactory6> factory;
        ComPtr<IDXGIAdapter1> adapter;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->EnumAdapterByGpuPreference(0,DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,IID_PPV_ARGS(&adapter)))) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags&DXGI_ADAPTER_FLAG_SOFTWARE))
                hr = D3D11CreateDeviceAndSwapChain(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                    nullptr, 0, D3D11_SDK_VERSION, &scd, &swap_, &device_, &fl, &ctx_);
        }
    }
    if (FAILED(hr))
        hr = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &scd, &swap_, &device_, &fl, &ctx_);
    if (FAILED(hr) && scd.SwapEffect!=DXGI_SWAP_EFFECT_DISCARD) {
        scd.SwapEffect=DXGI_SWAP_EFFECT_DISCARD;
        hr=D3D11CreateDeviceAndSwapChain(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,0,
              nullptr,0,D3D11_SDK_VERSION,&scd,&swap_,&device_,&fl,&ctx_);
    }
    if (FAILED(hr)) {
        software_ = true;
        hr = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &scd, &swap_, &device_, &fl, &ctx_);
    }
    if (FAILED(hr)) return false;

    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (SUCCEEDED(device_.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
        SUCCEEDED(adapter->GetDesc(&desc))) {
        char name[512]{};
        WideCharToMultiByte(CP_UTF8,0,desc.Description,-1,name,sizeof(name),nullptr,nullptr);
        adapterName_=name;
        // UMA devices can have a very small dedicated heap. Budget from the
        // OS allowance for this process, leaving room for other resources.
        ComPtr<IDXGIAdapter3> managed;
        DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
        if (!software_ && SUCCEEDED(adapter.As(&managed)) &&
            SUCCEEDED(managed->QueryVideoMemoryInfo(0,DXGI_MEMORY_SEGMENT_GROUP_LOCAL,&memory)) &&
            memory.Budget>memory.CurrentUsage) {
            size_t spare=size_t(memory.Budget-memory.CurrentUsage);
            const bool dedicated=desc.DedicatedVideoMemory>=size_t(2)<<30;
            textureBudget_=dedicated ? std::clamp<size_t>(spare/2,128u<<20,3072u<<20)
                                     : std::clamp<size_t>(spare/5,128u<<20,640u<<20);
        }
        printf("[gpu] %s dedicatedMB=%llu warp=%d\n",name,
               (unsigned long long)(desc.DedicatedVideoMemory>>20),int(software_));
    }
    pendingWidth_ = pendingHeight_ = 0;
    if (!acquireBackbuffer()) return false;
    if (!initPipeline()) return false;
    return true;
}

bool D3DRenderer::initPipeline() {
    using namespace bvn::shaders;
    if (FAILED(device_->CreateVertexShader(vertex, sizeof(vertex), nullptr, &vs_))) return false;
    const auto create = [&](ShaderPath path, const auto& bytes) {
        return SUCCEEDED(device_->CreatePixelShader(bytes, sizeof(bytes), nullptr, &shaders_[path]));
    };
    if (!create(General, general) || !create(Sprite, sprite) || !create(Pixel, pixelSprite) ||
        !create(Matrix, matrixSprite) || !create(Mask, maskedSprite) ||
        !create(VectorMask, vectorSprite) || !create(Blend, blendSprite) ||
        !create(Backdrop, backdropSprite) || !create(PixelMask, pixelMaskedSprite) ||
        !create(PixelVectorMask, pixelVectorSprite) || !create(PixelMatrix, pixelMatrixSprite)) return false;
    const auto* reference = std::getenv("BVN_REFERENCE_SHADER");
    specialize_ = !reference || *reference != '1';

    auto attribute=[](const char* name,UINT index,UINT offset) -> D3D11_INPUT_ELEMENT_DESC {
        return {name,index,DXGI_FORMAT_R32G32B32A32_FLOAT,0,offset,D3D11_INPUT_PER_INSTANCE_DATA,1};
    };
    const D3D11_INPUT_ELEMENT_DESC ied[] = {
        attribute("POSITION",0,offsetof(SpriteInstance,xy)),
        attribute("POSITION",1,offsetof(SpriteInstance,xy)+16),
        attribute("TEXCOORD",0,offsetof(SpriteInstance,uv)),
        attribute("COLOR",0,offsetof(SpriteInstance,tint)),
        attribute("COLOR",1,offsetof(SpriteInstance,offset)),
        attribute("TEXCOORD",1,offsetof(SpriteInstance,w)),
    };
    if (FAILED(device_->CreateInputLayout(ied, UINT(std::size(ied)), vertex, sizeof(vertex), &layout_))) return false;

    D3D11_BUFFER_DESC bd = {};
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.ByteWidth = sizeof(SpriteInstance) * kMaxQuads;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device_->CreateBuffer(&bd, nullptr, &vb_))) return false;
    // Winding and diagonal match the original two triangles.
    constexpr std::array<uint16_t,6> index{0,1,2,0,2,3};
    D3D11_BUFFER_DESC ib{};
    ib.Usage=D3D11_USAGE_IMMUTABLE;
    ib.BindFlags=D3D11_BIND_INDEX_BUFFER;
    ib.ByteWidth=UINT(index.size()*sizeof(uint16_t));
    D3D11_SUBRESOURCE_DATA init{index.data(),0,0};
    if (FAILED(device_->CreateBuffer(&ib,&init,&quadIndices_))) return false;

    D3D11_BUFFER_DESC cbd = {};
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.ByteWidth = 16;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    device_->CreateBuffer(&cbd, nullptr, &cb_);

    D3D11_BUFFER_DESC cbd2 = {};
    cbd2.Usage = D3D11_USAGE_DYNAMIC;
    cbd2.ByteWidth = sizeof(SpriteConstants);
    cbd2.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd2.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    device_->CreateBuffer(&cbd2, nullptr, &cbCt_);

    auto mkBlend = [&](D3D11_BLEND srcRGB, D3D11_BLEND dstRGB, D3D11_BLEND srcA, D3D11_BLEND dstA,
                       D3D11_BLEND_OP rgbOp=D3D11_BLEND_OP_ADD) {
        D3D11_BLEND_DESC d = {};
        d.RenderTarget[0].BlendEnable = TRUE;
        d.RenderTarget[0].SrcBlend = srcRGB;
        d.RenderTarget[0].DestBlend = dstRGB;
        d.RenderTarget[0].BlendOp = rgbOp;
        d.RenderTarget[0].SrcBlendAlpha = srcA;
        d.RenderTarget[0].DestBlendAlpha = dstA;
        d.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        d.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        ComPtr<ID3D11BlendState> bs;
        device_->CreateBlendState(&d, &bs);
        return bs;
    };
    blend_ = mkBlend(D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA);
    blendAdd_ = mkBlend(D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA);
    // Flash subtracts the premultiplied source and saturates only the final
    // value. Use the blend unit so overlapping sprites can stay in one batch.
    blendSubtract_ = mkBlend(D3D11_BLEND_SRC_ALPHA,D3D11_BLEND_ONE,D3D11_BLEND_ONE,D3D11_BLEND_ONE,
                             D3D11_BLEND_OP_REV_SUBTRACT);
    if (!blendSubtract_) return false;
    blendMul_ = mkBlend(D3D11_BLEND_DEST_COLOR, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA);
    // Destination-in and destination-out use only the source alpha.
    blendAlpha_ = mkBlend(D3D11_BLEND_ZERO, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_ZERO, D3D11_BLEND_SRC_ALPHA);
    blendErase_ = mkBlend(D3D11_BLEND_ZERO, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_ZERO, D3D11_BLEND_INV_SRC_ALPHA);
    blendScr_ = mkBlend(D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_COLOR, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA);
    curBlend_ = blend_;

    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    rd.ScissorEnable = FALSE;
    device_->CreateRasterizerState(&rd, &raster_);
    rd.ScissorEnable = TRUE;
    device_->CreateRasterizerState(&rd, &rasterScissor_);

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    device_->CreateSamplerState(&sd, &sampler_);
    sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    device_->CreateSamplerState(&sd, &smoothSampler_);

    D3D11_DEPTH_STENCIL_DESC dsd = {};
    dsd.DepthEnable = FALSE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    device_->CreateDepthStencilState(&dsd, &depthOff_);

    instances_.reserve(kMaxQuads);
    whiteTexture();
    return true;
}

void D3DRenderer::shutdown() {
    layerTarget_.Reset();
    layerView_.Reset();
    layerWidth_=layerHeight_=0;
    insideLayer_=false;
    completion_.Reset();
    completionQueue_.Reset();
    completionEvent_.reset();
    uploads_.reset();
    failedPages_.clear();
    curSrv_ = boundSrv_ = boundMask_ = nullptr;
    maskSrv_.Reset();
    rasters_.clear();
    rasterBytes_ = 0;
    for (auto& order: textureOrder_) order.clear();
    compactBytes_=textureClock_=0;
    textures_.clear();
    textureBytes_ = 0;
    imageFactory_.Reset();
    backdrop_.Reset();
    backdropSrv_.Reset();
    destroyOffscreen();
}

bool D3DRenderer::acquireBackbuffer() {
    ComPtr<ID3D11Texture2D> back;
    if (!swap_ || FAILED(swap_->GetBuffer(0, IID_PPV_ARGS(&back)))) return false;
    ComPtr<ID3D11RenderTargetView> view;
    if (FAILED(device_->CreateRenderTargetView(back.Get(), nullptr, &view))) return false;
    D3D11_TEXTURE2D_DESC desc{};
    back->GetDesc(&desc);
    width_ = int(desc.Width);
    height_ = int(desc.Height);
    rtv_ = std::move(view);
    return true;
}

bool D3DRenderer::resize(int width, int height) {
    if (!swap_ || width <= 0 || height <= 0 ||
        width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) return false;
    pendingWidth_ = pendingHeight_ = 0;
    if (width == width_ && height == height_ && rtv_) return true;
    if (!offscreen_) {
        flushBatch();
        ctx_->OMSetRenderTargets(0, nullptr, nullptr);
    }
    rtv_.Reset();
    HRESULT hr = swap_->ResizeBuffers(0, UINT(width), UINT(height), DXGI_FORMAT_UNKNOWN, 0);
    // An outstanding reference can prevent ResizeBuffers from committing.
    // Rebind the actual buffer even on failure so the old size stays usable.
    bool ready = acquireBackbuffer();
    if (FAILED(hr)) {
        pendingWidth_ = width;
        pendingHeight_ = height;
        return false;
    }
    return ready;
}

ID3D11ShaderResourceView* D3DRenderer::whiteTexture() {
    if (white_) return white_.Get();
    uint32_t px = 0xFFFFFFFF;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = 1;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sub = {&px, 4, 0};
    ComPtr<ID3D11Texture2D> tex;
    device_->CreateTexture2D(&td, &sub, &tex);
    device_->CreateShaderResourceView(tex.Get(), nullptr, &white_);
    return white_.Get();
}

// WIC/COM：渲染器首次需要 COM 时初始化（STA；多线程服务器用 MTA 亦可）
static void ensureComInit() {
    static bool done = false;
    if (!done) {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        // RPC_E_CHANGED_MODE 表示调用者已以其他模式初始化 → 可直接使用 WIC
        (void)hr;
        done = true;
    }
}

ID3D11ShaderResourceView* D3DRenderer::loadPng(const std::string& path) {
    return loadImage(path, nullptr);
}

ID3D11ShaderResourceView* D3DRenderer::loadImage(const std::string& path, const std::vector<uint8_t>* encoded) {
    ensureComInit();
    auto cached = textures_.find(path);
    if (cached != textures_.end()) {
        touchTexture(cached->second);
        return cached->second.srv.Get();
    }
    if (uploads_) if (auto view=claimImage(path)) return view;
    auto& fac = imageFactory_;
    bvn::LoadProfile timing(true);
    if (!fac) CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac));
    if (!fac) return nullptr;
    std::vector<uint8_t> bundled;
    if (!encoded && bvn::readBundledTexture(path,bundled)) encoded=&bundled;
    UINT w=0,h=0;
    std::vector<uint8_t> px;
    if (!bvn::decodePrgba(fac.Get(),path,encoded,w,h,px)) return nullptr;
    stats.images++;
    const auto decodeMs=timing.lap();
    stats.decode+=decodeMs;
    if (std::getenv("BVN_TEXTURE_TRACE"))
        printf("[texture] source=%s size=%ux%u decode=%.2f ms\n",path.c_str(),w,h,decodeMs);
    auto srv = uploadRGBA(w, h, px.data());
    stats.upload+=timing.lap();
    if (!srv) return nullptr;
    return remember(path,srv,px.size());
}

ID3D11ShaderResourceView* D3DRenderer::loadRaster(const std::shared_ptr<const bvn::Raster>& image) {
    if (!image || !image->width || !image->height || image->width > 16384 || image->height > 16384 ||
        !image->resolve()) return nullptr;
    auto it = rasters_.find(image.get());
    if (it != rasters_.end() && !it->second.source.expired()) {
        it->second.lastUse = ++rasterClock_;
        return it->second.srv.Get();
    }
    // The CPU raster API stays straight-alpha. Interpolate premultiplied
    // pixels on the GPU to avoid black or colored fringes at transparent edges.
    const size_t count=size_t(image->width)*image->height;
    if (image->rgba.size()<count*4) return nullptr;
    std::vector<uint8_t> temporary;
    auto& pixels=count<=2u*1024*1024 ? rasterUpload_ : temporary;
    if (pixels.size()<count*4) pixels.resize(count*4);
    bvn::premultiplyUpload(image->rgba.data(),pixels.data(),count);
    stats.rasters++;
    auto srv = uploadRGBA(image->width, image->height, pixels.data());
    if (!srv) return nullptr;
    auto evict = [&](auto victim) {
        if (curSrv_ == victim->second.srv.Get()) { flushBatch(); curSrv_ = nullptr; }
        rasterBytes_ -= victim->second.bytes;
        rasters_.erase(victim);
    };
    if (it != rasters_.end()) evict(it);
    while (!rasters_.empty() && (rasters_.size() >= 256 || rasterBytes_ + image->rgba.size() > 32u * 1024 * 1024)) {
        auto oldest = rasters_.begin();
        for (auto i = rasters_.begin(); i != rasters_.end(); ++i) {
            if (i->second.source.expired()) { oldest = i; break; }
            if (i->second.lastUse < oldest->second.lastUse) oldest = i;
        }
        evict(oldest);
    }
    rasterBytes_ += image->rgba.size();
    image->uploaded=true;
    rasters_.emplace(image.get(), RasterEntry{image, srv, ++rasterClock_, image->rgba.size()});
    return srv.Get();
}

size_t D3DRenderer::releaseExpiredRasters() {
    if (!instances_.empty() || maskSrv_) return 0;
    const auto before = rasterBytes_;
    for (auto it = rasters_.begin(); it != rasters_.end();) {
        if (!it->second.source.expired()) { ++it; continue; }
        if (curSrv_ == it->second.srv.Get()) curSrv_ = nullptr;
        rasterBytes_ -= it->second.bytes;
        it = rasters_.erase(it);
    }
    if (rasterUpload_.capacity() > (1u << 20)) std::vector<uint8_t>().swap(rasterUpload_);
    return before - rasterBytes_;
}

static void updateLetterbox(int w, int h, float canvasWidth, float& scale, float& offX, float& offY) {
    float sx = w / canvasWidth, sy = h / 600.0f;
    scale = std::min(sx, sy);
    offX = (w - canvasWidth * scale) * 0.5f;
    offY = (h - 600.0f * scale) * 0.5f;
}

void D3DRenderer::applyViewport(float vw, float vh) {
    curVW_ = vw; curVH_ = vh;
    updateLetterbox((int)vw, (int)vh, canvasWidth, scale_, offX_, offY_);
    // A pixel belongs to the logical stage if its centre lies in [lo, hi).
    // Compute the edges in double so odd margins keep the top-left fill rule.
    double x = std::max(0., (vw - vh * double(canvasWidth) / 600.) * .5);
    double y = std::max(0., (vh - vw * 600. / canvasWidth) * .5);
    auto edge = [](double p) { return LONG(std::ceil(p - .5)); };
    stageClip_ = {edge(x), edge(y), edge(vw-x), edge(vh-y)};
    D3D11_VIEWPORT vp = {0, 0, vw, vh, 0, 1};
    ctx_->RSSetViewports(1, &vp);
    float xf4[4] = {
        2.0f * scale_ / vw,
        2.0f * scale_ / vh,
        2.0f * offX_ / vw,
        2.0f * offY_ / vh
    };
    D3D11_MAPPED_SUBRESOURCE ms;
    ctx_->Map(cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &ms);
    memcpy(ms.pData, xf4, 16);
    ctx_->Unmap(cb_.Get(), 0);
}

void D3DRenderer::beginFrame(float r, float g, float b) {
    receiveUploads();
    offscreen_ = false;
    if (pendingWidth_) resize(pendingWidth_, pendingHeight_);
    if (!rtv_ && !acquireBackbuffer()) return;
    beginTarget(rtv_.Get(), r, g, b);
}

void D3DRenderer::beginTarget(ID3D11RenderTargetView* target, float r, float g, float b) {
    float col[4] = {r, g, b, 1};
    ctx_->ClearRenderTargetView(target, col);
    ctx_->OMSetRenderTargets(1, &target, nullptr);
    applyViewport(float(width()), float(height()));

    ctx_->IASetInputLayout(layout_.Get());
    ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx_->VSSetShader(vs_.Get(), nullptr, 0);
    UINT stride = sizeof(SpriteInstance), offset = 0;
    ID3D11Buffer* vb = vb_.Get();
    ctx_->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    ctx_->IASetIndexBuffer(quadIndices_.Get(),DXGI_FORMAT_R16_UINT,0);
    activeShader_ = ShaderCount;
    boundSrv_ = boundMask_ = nullptr;
    ID3D11Buffer* cbPtr = cb_.Get();
    ctx_->VSSetConstantBuffers(0, 1, &cbPtr);
    ID3D11Buffer* cbCtPtr = cbCt_.Get();
    ctx_->VSSetConstantBuffers(1, 1, &cbCtPtr);
    ctx_->PSSetConstantBuffers(1, 1, &cbCtPtr);
    float bf[4] = {0, 0, 0, 0};
    blendMode_ = 0;
    curBlend_ = blend_;
    ctx_->OMSetBlendState(curBlend_.Get(), bf, 0xFFFFFFFF);
    scissorOn_ = false;
    applyScissor();
    ctx_->OMSetDepthStencilState(depthOff_.Get(), 0);
    // Dynamic vector masks use linear taps even under an unsmoothed Bitmap.
    ID3D11SamplerState* samplers[] = {sampler_.Get(),smoothSampler_.Get()};
    ctx_->PSSetSamplers(0, 2, samplers);
    sampling_ = Sampling::Point;
    instances_.clear();
    curSrv_ = nullptr;
    maskSrv_.Reset();
    maskUV_[3] = 0;
    resetColorTransform();
}

void D3DRenderer::setScissor(int x, int y, int w, int h, bool enable) {
    if (scissorOn_ == enable && (!enable || (x == scX_ && y == scY_ && w == scW_ && h == scH_))) return;
    flushBatch();
    scissorOn_ = enable;
    scX_ = x; scY_ = y; scW_ = w; scH_ = h;
    applyScissor();
}

// Disabling a scrollRect restores the stage clip, never the full window.
void D3DRenderer::applyScissor() {
    auto& rc = activeClip_;
    rc = stageClip_;
    if (scissorOn_) {
        auto intersect = [](LONG& low, LONG& high, int start, int length) {
            low = std::clamp(LONG(start), low, high);
            high = LONG(std::clamp<int64_t>(int64_t(start) + length, low, high));
        };
        intersect(rc.left, rc.right, scX_, scW_);
        intersect(rc.top, rc.bottom, scY_, scH_);
    } else if (!rc.left && !rc.top && rc.right == width() && rc.bottom == height()) {
        ctx_->RSSetState(raster_.Get());
        return;
    }
    ctx_->RSSetScissorRects(1, &rc);
    ctx_->RSSetState(rasterScissor_.Get());
}

void D3DRenderer::setSampling(Sampling mode) {
    if (sampling_ == mode) return;
    flushBatch();
    sampling_ = mode;
    ID3D11SamplerState* state = mode == Sampling::Point ? sampler_.Get() : smoothSampler_.Get();
    ctx_->PSSetSamplers(0, 1, &state);
}

void D3DRenderer::setBlendMode(int mode) {
    if (mode < 0 || mode > bvn::Erase) mode = 0;
    if (mode == blendMode_) return;
    flushBatch();
    blendMode_ = mode;
    curBlend_ = getBlend(mode);
    float bf[4] = {0, 0, 0, 0};
    ctx_->OMSetBlendState(curBlend_.Get(), bf, 0xFFFFFFFF);
}

void D3DRenderer::setColorMatrix(const float* matrix) {
    if (hasMatrix_ == bool(matrix) && (!matrix || !memcmp(matrix_, matrix, sizeof(matrix_)))) return;
    flushBatch();
    hasMatrix_ = matrix != nullptr;
    if (matrix) memcpy(matrix_, matrix, sizeof(matrix_));
}

ComPtr<ID3D11BlendState> D3DRenderer::getBlend(int mode) {
    switch (mode) {
        case 1: return blendAdd_;
        case 2: return blendMul_;
        case 3: return blendScr_;
        case bvn::Subtract: return blendSubtract_;
        case bvn::Alpha: return blendAlpha_;
        case bvn::Erase: return blendErase_;
        default: return blend_;
    }
}

void D3DRenderer::setColorTransform(float mr, float mg, float mb, float ma,
                                    float ar, float ag, float ab, float aa) {
    // ColorTransform 是 per-batch 常量：改变前先冲刷已有顶点（否则已入批的四边形会用新 CT 渲染）
    if (mr != ctMul_[0] || mg != ctMul_[1] || mb != ctMul_[2] || ma != ctMul_[3] ||
        ar != ctAdd_[0] || ag != ctAdd_[1] || ab != ctAdd_[2] || aa != ctAdd_[3]) {
        flushBatch();
    }
    quadOffset_={};
    ctMul_[0] = mr; ctMul_[1] = mg; ctMul_[2] = mb; ctMul_[3] = ma;
    ctAdd_[0] = ar; ctAdd_[1] = ag; ctAdd_[2] = ab; ctAdd_[3] = aa;
}
std::array<float,4> D3DRenderer::setQuadTransform(float mr, float mg, float mb, float ma,
                                                 float ar, float ag, float ab, float aa) {
    // Animated offsets, including negative and fractional values, are
    // instance attributes. A change does not split a compatible batch.
    if (specialize_) {
        setColorTransform(1,1,1,1,0,0,0,0);
        quadOffset_={ar,ag,ab,aa};
        return {mr,mg,mb,ma};
    }
    setColorTransform(mr,mg,mb,ma,ar,ag,ab,aa);
    return {1,1,1,1};
}
void D3DRenderer::resetColorTransform() {
    quadOffset_={};
    setColorMatrix(nullptr);
    if (ctMul_[0] != 1.0f || ctMul_[1] != 1.0f || ctMul_[2] != 1.0f || ctMul_[3] != 1.0f ||
        ctAdd_[0] != 0.0f || ctAdd_[1] != 0.0f || ctAdd_[2] != 0.0f || ctAdd_[3] != 0.0f) {
        flushBatch();
    }
    ctMul_[0] = ctMul_[1] = ctMul_[2] = ctMul_[3] = 1.0f;
    ctAdd_[0] = ctAdd_[1] = ctAdd_[2] = ctAdd_[3] = 0.0f;
}

void D3DRenderer::flushAll() { flushBatch(); }

// Convert pixel centres in SV_POSITION back into texture coordinates of the mask.
bool D3DRenderer::setAlphaMask(ID3D11ShaderResourceView* mask, float a, float b, float c, float d,
                               float x, float y, bool vectorMask) {
    float denom = (a * d - b * c) * scale_;
    if (!mask || !std::isfinite(denom) || denom == 0) return false;
    x = x * scale_ + offX_;
    y = y * scale_ + offY_;
    return bindMask(mask, {d / denom, -c / denom, (c * y - d * x) / denom, vectorMask ? 2.f : 1.f,
                           -b / denom, a / denom, (b * x - a * y) / denom, 0}, {0,0,1,0});
}

bool D3DRenderer::setProjectedMask(ID3D11ShaderResourceView* mask,
                                   const bvn::PlaneProjection& map,bool vectorMask) {
    const bvn::PlaneProjection viewport{scale_,0,0,scale_,offX_,offY_};
    bvn::PlaneProjection inv;
    if (!mask || !viewport.compose(map).inverse(inv)) return false;
    return bindMask(mask, {float(inv.a),float(inv.c),float(inv.tx),vectorMask ? 2.f : 1.f,
                           float(inv.b),float(inv.d),float(inv.ty),0},
                    {float(inv.p),float(inv.q),float(inv.w),0});
}

bool D3DRenderer::bindMask(ID3D11ShaderResourceView* mask, const std::array<float,8>& uv,
                            const std::array<float,4>& w) {
    // Siblings may share the same scroll mask. Reuse only an identical
    // mapping, including the projective divisor and the vector sampling flag.
    if (specialize_ && maskSrv_.Get()==mask && !memcmp(maskUV_,uv.data(),sizeof(maskUV_)) &&
        !memcmp(maskW_,w.data(),sizeof(maskW_))) return true;
    flushBatch();
    maskSrv_=mask;
    memcpy(maskUV_,uv.data(),sizeof(maskUV_));
    memcpy(maskW_,w.data(),sizeof(maskW_));
    return true;
}

void D3DRenderer::clearAlphaMask() {
    if (!maskSrv_) return;
    flushBatch();
    maskSrv_ = nullptr;
    maskUV_[3] = 0;
}

bool D3DRenderer::ensureWindowLayer() const {
    if (width()==layerWidth_ && height()==layerHeight_ && layerView_ && layerTarget_) return true;
    if (width()<=0 || height()<=0 || int64_t(width())*height()>16*1024*1024 || !device_) return false;
    D3D11_TEXTURE2D_DESC td{};
    td.Width=UINT(width()); td.Height=UINT(height());
    td.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    td.ArraySize=td.MipLevels=td.SampleDesc.Count=1;
    td.BindFlags=D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(device_->CreateTexture2D(&td,nullptr,&tex)) ||
        FAILED(device_->CreateRenderTargetView(tex.Get(),nullptr,&rtv)) ||
        FAILED(device_->CreateShaderResourceView(tex.Get(),nullptr,&srv))) return false;
    layerTarget_=std::move(rtv); layerView_=std::move(srv);
    layerWidth_=width(); layerHeight_=height();
    return true;
}
void D3DRenderer::beginWindowLayer() {
    flushBatch();
    clearAlphaMask();
    setScissor(0,0,0,0,false);
    const float clear[]={0,0,0,0};
    ctx_->ClearRenderTargetView(layerTarget_.Get(),clear);
    auto target=layerTarget_.Get();
    ctx_->OMSetRenderTargets(1,&target,nullptr);
    insideLayer_=true;
}
void D3DRenderer::endWindowLayer(int blend,float opacity) {
    clearAlphaMask();
    endMaskedWindowLayer(blend,opacity);
}
void D3DRenderer::endMaskedWindowLayer(int blend,float opacity) {
    flushBatch();
    insideLayer_=false;
    auto parent=(offscreen_ ? offRtv_ : rtv_).Get();
    ctx_->OMSetRenderTargets(1,&parent,nullptr);
    setScissor(0,0,0,0,false);
    resetColorTransform();
    setSampling(Sampling::Point);
    setBlendMode(blend);
    // Use the entire target, including fractional letterbox margins. The
    // stage scissor clips them; unprojection keeps source texels 1:1.
    const float l=-offX_/scale_,t=-offY_/scale_;
    const float r=(float(width())-offX_)/scale_,b=(float(height())-offY_)/scale_;
    drawQuadTex(layerView_.Get(),l,t,r,t,r,b,l,b,1,1,1,opacity);
    flushBatch();
    clearAlphaMask();
    ID3D11ShaderResourceView* empty=nullptr;
    ctx_->PSSetShaderResources(0,1,&empty);
    boundSrv_=curSrv_=nullptr;
}

// Flash blend modes which depend on the destination read a GPU-only snapshot.
// Reuse a single texture and copy just the covered rectangle, never the CPU.
bool D3DRenderer::copyBackdrop(const SpriteInstance& quad) {
    ComPtr<ID3D11Resource> target;
    (insideLayer_ ? layerTarget_ : (offscreen_ ? offRtv_ : rtv_))->GetResource(&target);
    auto texture = static_cast<ID3D11Texture2D*>(target.Get());
    D3D11_TEXTURE2D_DESC src{}, dst{};
    texture->GetDesc(&src);
    if (backdrop_) backdrop_->GetDesc(&dst);
    if (src.Width != dst.Width || src.Height != dst.Height || src.Format != dst.Format || !backdropSrv_) {
        backdropSrv_.Reset();
        backdrop_.Reset();
        src.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        src.MiscFlags = 0;
        if (FAILED(device_->CreateTexture2D(&src, nullptr, &backdrop_)) ||
            FAILED(device_->CreateShaderResourceView(backdrop_.Get(), nullptr, &backdropSrv_))) return false;
    }
    float x0 = float(activeClip_.right), y0 = float(activeClip_.bottom);
    float x1 = float(activeClip_.left), y1 = float(activeClip_.top);
    for (int i = 0; i < 4; ++i) {
        if (quad.w[i]<=0) {
            x0=float(activeClip_.left); y0=float(activeClip_.top);
            x1=float(activeClip_.right); y1=float(activeClip_.bottom);
            break;
        }
        float x = quad.xy[i*2] * scale_ + offX_, y = quad.xy[i*2+1] * scale_ + offY_;
        x0 = std::min(x0, x); y0 = std::min(y0, y);
        x1 = std::max(x1, x); y1 = std::max(y1, y);
    }
    // Intersect before converting to unsigned coordinates. A fully clipped
    // negative quad must not produce a wrapped D3D11_BOX or a backdrop copy.
    x0 = std::max(x0, float(activeClip_.left));
    y0 = std::max(y0, float(activeClip_.top));
    x1 = std::min(x1, float(activeClip_.right));
    y1 = std::min(y1, float(activeClip_.bottom));
    if (x1 <= x0 || y1 <= y0) return false;
    D3D11_BOX box{UINT(x0), UINT(y0), 0, UINT(std::ceil(x1)), UINT(std::ceil(y1)), 1};
    ctx_->CopySubresourceRegion(backdrop_.Get(), 0, box.left, box.top, 0, texture, 0, &box);
    return true;
}

bool D3DRenderer::finishGpu() {
    flushBatch();
    if (!completion_) {
        D3D11_QUERY_DESC desc{D3D11_QUERY_EVENT,0};
        if (FAILED(device_->CreateQuery(&desc,&completion_))) return false;
        if (SUCCEEDED(device_.As(&completionQueue_)))
            completionEvent_.reset(CreateEventW(nullptr,FALSE,FALSE,nullptr));
    }
    ctx_->End(completion_.Get());
    ctx_->Flush();
    const auto start=GetTickCount64();
    // A tight GetData loop can trigger driver backoff for a full scheduler
    // tick. Sleep on a queue notification, then verify the original query.
    // Older DXGI implementations keep using the polling path.
    if (completionEvent_) {
        const HANDLE ready=completionEvent_.get();
        if (SUCCEEDED(completionQueue_->EnqueueSetEvent(ready))) {
            // Auto-reset, with a single waiter on the immediate context.
            // Never reuse a notification that might still be queued.
            if (WaitForSingleObject(ready,5000)!=WAIT_OBJECT_0) {
                completionEvent_.reset();
                return false;
            }
        }
    }
    // Allow one submission to service any deferred query result. Only
    // poll without flushing if the device still reports S_FALSE.
    UINT flags=0;
    for (;;) {
        auto status=ctx_->GetData(completion_.Get(),nullptr,0,flags);
        flags=D3D11_ASYNC_GETDATA_DONOTFLUSH;
        if (status==S_OK) return true;
        if (status!=S_FALSE || GetTickCount64()-start>5000) return false;
        SwitchToThread();
    }
}

D3DRenderer::ShaderPath D3DRenderer::selectShader() const {
    if (!specialize_) return General;
    const bool fixed = blendMode_ == bvn::Subtract || blendMode_ < bvn::Multiply || blendMode_ > bvn::HardLight;
    if (maskSrv_) {
        if (!fixed || hasMatrix_ || maskW_[0] != 0 || maskW_[1] != 0 || maskW_[2] != 1)
            return General;
        const bool vector = maskUV_[3] > 1.5f;
        if (sampling_ == Sampling::PixelArt) return vector ? PixelVectorMask : PixelMask;
        return vector ? VectorMask : Mask;
    }
    if (hasMatrix_) {
        if (!fixed) return General;
        return sampling_ == Sampling::PixelArt ? PixelMatrix : Matrix;
    }
    if (sampling_ == Sampling::PixelArt) return fixed ? Pixel : General;
    if (fixed) return Sprite;
    return blendMode_ < bvn::Subtract ? Blend : Backdrop;
}

void D3DRenderer::flushBatch() {
    if (!instances_.empty()) ++stats.batches;
    if (instances_.empty() || !curSrv_ || (!offscreen_ && !rtv_)) { instances_.clear(); return; }
    const auto path = selectShader();
    ++stats.shaders[path];
    if (activeShader_ != path) {
        ctx_->PSSetShader(shaders_[path].Get(), nullptr, 0);
        activeShader_ = path;
        ++stats.shaderSwitches;
    }
    // Ignore state the chosen program cannot read. Changing the sampling or
    // fixed-function blend alone no longer discards a constant buffer.
    SpriteConstants ctd{};
    memcpy(ctd.mul, ctMul_, 16);
    memcpy(ctd.add, ctAdd_, 16);
    if (maskSrv_) {
        memcpy(ctd.maskUV, maskUV_, sizeof(maskUV_));
        if (path == General) memcpy(ctd.maskW, maskW_, sizeof(maskW_));
    }
    if (path == General || path == Backdrop) {
        ctd.maskUV[7] = blendMode_ != bvn::Subtract && blendMode_ <= bvn::HardLight ? float(blendMode_) : 0;
        if (insideLayer_ && (blendMode_==bvn::Lighten || blendMode_==bvn::Darken))
            ctd.maskUV[7]+=16; // transparent destination, see backdropColor
    }
    ctd.pixelArt = path == General && sampling_ == Sampling::PixelArt;
    if (hasMatrix_) {
        ctd.hasMatrix = path == General;
        for (int k = 0; k < 4; ++k) {
            memcpy(ctd.rows[k], &matrix_[5*k], 16);
            ctd.bias[k] = matrix_[5*k+4] / 255.f;
        }
    }
    static_assert(sizeof(SpriteConstants)==sizeof(uploadedConstants_));
    if (!haveConstants_ || memcmp(uploadedConstants_, &ctd, sizeof(ctd))) {
        D3D11_MAPPED_SUBRESOURCE msC{};
        if (FAILED(ctx_->Map(cbCt_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &msC))) {
            instances_.clear();
            return;
        }
        memcpy(msC.pData, &ctd, sizeof(ctd));
        ctx_->Unmap(cbCt_.Get(), 0);
        memcpy(uploadedConstants_, &ctd, sizeof(ctd));
        haveConstants_ = true;
        ++stats.constantUpdates;
    }
    // Append only to unused space until the buffer wraps. A discard on
    // every texture change would rename the whole buffer for one quad.
    if (instanceCursor_ + instances_.size() > kMaxQuads) instanceCursor_ = 0;
    D3D11_MAPPED_SUBRESOURCE ms{};
    const auto mode = instanceCursor_ ? D3D11_MAP_WRITE_NO_OVERWRITE : D3D11_MAP_WRITE_DISCARD;
    if (FAILED(ctx_->Map(vb_.Get(), 0, mode, 0, &ms))) {
        instances_.clear();
        return;
    }
    memcpy(static_cast<SpriteInstance*>(ms.pData)+instanceCursor_, instances_.data(), instances_.size() * sizeof(SpriteInstance));
    ctx_->Unmap(vb_.Get(), 0);
    if (!boundSrv_ || boundMask_ != maskSrv_.Get()) {
        ID3D11ShaderResourceView* resources[] = {curSrv_, maskSrv_.Get()};
        ctx_->PSSetShaderResources(0, 2, resources);
        boundMask_ = maskSrv_.Get();
        boundSrv_ = curSrv_;
    } else if (boundSrv_ != curSrv_) {
        ctx_->PSSetShaderResources(0, 1, &curSrv_);
        boundSrv_ = curSrv_;
    }
    if (blendMode_ <= bvn::Subtract || blendMode_ > bvn::HardLight) {
        ctx_->DrawIndexedInstanced(6,UINT(instances_.size()),0,0,instanceCursor_);
    } else {
        // Adjacent quads can overlap, so each sees the previous draw.
        for (UINT i = 0; i < instances_.size(); ++i) {
            if (!copyBackdrop(instances_[i])) continue;
            auto srv = backdropSrv_.Get();
            ctx_->PSSetShaderResources(2, 1, &srv);
            ctx_->DrawIndexedInstanced(6,1,0,0,instanceCursor_+i);
            srv = nullptr;
            ctx_->PSSetShaderResources(2, 1, &srv);
        }
    }
    instanceCursor_ += static_cast<UINT>(instances_.size());
    instances_.clear();
}

void D3DRenderer::appendQuad(SpriteInstance instance,const float* weights) {
    if (instances_.size()==kMaxQuads) flushBatch();
    instance.offset=quadOffset_;
    if (weights) std::copy_n(weights,4,instance.w);
    instances_.push_back(instance);
}

void D3DRenderer::ensureSrv(ID3D11ShaderResourceView* srv) {
    if (srv != curSrv_) {
        flushBatch();
        curSrv_ = srv;
    }
}

void D3DRenderer::endFrame(bool vsync) {
    flushBatch();
    if (rtv_) swap_->Present(vsync ? 1 : 0, 0);
}

void D3DRenderer::quad(float x, float y, float w, float h, float r, float g, float b, float a) {
    ensureSrv(whiteTexture());
    appendQuad({{x,y, x+w,y, x+w,y+h, x,y+h},{.5f,.5f,.5f,.5f},{r,g,b,a}});
}

void D3DRenderer::drawRect(float x, float y, float w, float h, float r, float g, float b, float a) {
    quad(x, y, w, h, r, g, b, a);
}

void D3DRenderer::drawRectOutline(float x, float y, float w, float h, float t, float r, float g, float b, float a) {
    quad(x, y, w, t, r, g, b, a);
    quad(x, y + h - t, w, t, r, g, b, a);
    quad(x, y, t, h, r, g, b, a);
    quad(x + w - t, y, t, h, r, g, b, a);
}

void D3DRenderer::drawTex(ID3D11ShaderResourceView* srv, float x, float y, float w, float h,
                          float r, float g, float b, float a, bool flipX) {
    if (!srv) srv = whiteTexture();
    ensureSrv(srv);
    float u0 = flipX ? 1.0f : 0.0f, u1 = flipX ? 0.0f : 1.0f;
    appendQuad({{x,y, x+w,y, x+w,y+h, x,y+h},{u0,0,u1,1},{r,g,b,a}});
}

ID3D11ShaderResourceView* D3DRenderer::createFontAtlas() {
    if (fontAtlas_) return fontAtlas_.Get();
    const int W = 128, H = 48;
    std::vector<uint8_t> rgba(W * H * 4);
    extern const uint8_t* bvn_font_data_ptr();
    const uint8_t* src = bvn_font_data_ptr();
    for (int i = 0; i < W * H; i++) {
        rgba[i * 4 + 0] = 255;
        rgba[i * 4 + 1] = 255;
        rgba[i * 4 + 2] = 255;
        rgba[i * 4 + 3] = src[i];
    }
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = W; td.Height = H;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sub = {rgba.data(), W * 4, 0};
    ComPtr<ID3D11Texture2D> tex;
    device_->CreateTexture2D(&td, &sub, &tex);
    device_->CreateShaderResourceView(tex.Get(), nullptr, &fontAtlas_);
    return fontAtlas_.Get();
}

void D3DRenderer::drawText(const std::string& text, float x, float y, float scale,
                           float r, float g, float b, float a) {
    ID3D11ShaderResourceView* srv = createFontAtlas();
    ensureSrv(srv);
    float cx = x;
    for (unsigned char c : text) {
        if (c == '\n') { y += 8 * scale; cx = x; continue; }
        if (c < 32 || c > 127) c = '?';
        int code = c;
        int sx = (code - 32) % 16, sy = (code - 32) / 16;
        float u0 = sx * 8 / 128.0f, v0 = sy * 8 / 48.0f;
        float u1 = u0 + 8 / 128.0f, v1 = v0 + 8 / 48.0f;
        float w = 8 * scale, h = 8 * scale;
        appendQuad({{cx,y, cx+w,y, cx+w,y+h, cx,y+h},{u0,v0,u1,v1},{r,g,b,a}});
        cx += 6 * scale;
    }
}

float D3DRenderer::textWidth(const std::string& text, float scale) const {
    return (float)text.size() * 6 * scale;
}

void D3DRenderer::drawQuadTex(ID3D11ShaderResourceView* srv, float x0, float y0, float x1, float y1,
                              float x2, float y2, float x3, float y3, float r, float g, float b, float a) {
    if (!srv) srv = whiteTexture();
    ensureSrv(srv);
    appendQuad({{x0,y0,x1,y1,x2,y2,x3,y3},{0,0,1,1},{r,g,b,a}});
}

void D3DRenderer::drawQuadTexUV(ID3D11ShaderResourceView* srv, float x0, float y0, float x1, float y1,
                                float x2, float y2, float x3, float y3,
                                float u0, float v0, float u1, float v1,
                                float r, float g, float b, float a,const float* weights) {
    if (!srv) srv = whiteTexture();
    ensureSrv(srv);
    appendQuad({{x0,y0,x1,y1,x2,y2,x3,y3},{u0,v0,u1,v1},{r,g,b,a}},weights);
}

bool D3DRenderer::beginScaledStage(int maxWidth) {
    const int targetHeight=int(maxWidth*600./canvasWidth);
    if (maxWidth<=0 || offscreen_ || !rtv_ || width_<=maxWidth || height_<=targetHeight)
        return false;
    if ((offW_!=maxWidth || offH_!=targetHeight) && !createOffscreen(maxWidth,targetHeight))
        return false;
    if (!stageView_ && FAILED(device_->CreateShaderResourceView(offTex_.Get(),nullptr,&stageView_)))
        return false;
    flushBatch();
    offscreen_=true;
    beginTarget(offRtv_.Get(),0,0,0);
    return true;
}

void D3DRenderer::endScaledStage() {
    endOffscreen();
    beginTarget(rtv_.Get(),0,0,0);
    setSampling(Sampling::Linear);
    drawQuadTex(stageView_.Get(),0,0,canvasWidth,0,canvasWidth,600,0,600,1,1,1,1);
    flushBatch();
    // Explicitly unbind before the next frame writes to this texture.
    ID3D11ShaderResourceView* empty=nullptr;
    ctx_->PSSetShaderResources(0,1,&empty);
    boundSrv_=curSrv_=nullptr;
}

bool D3DRenderer::createOffscreen(int w, int h) {
    if (w <= 0 || h <= 0) return false;
    destroyOffscreen();
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w; td.Height = h;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = device_->CreateTexture2D(&td, nullptr, &offTex_);
    if (FAILED(hr)) return false;
    hr = device_->CreateRenderTargetView(offTex_.Get(), nullptr, &offRtv_);
    if (FAILED(hr)) return false;
    offW_ = w; offH_ = h;
    return true;
}

void D3DRenderer::destroyOffscreen() {
    stageView_.Reset();
    offRtv_.Reset();
    offTex_.Reset();
    offW_ = offH_ = 0;
    offscreen_ = false;
}

void D3DRenderer::beginOffscreen(float r, float g, float b) {
    receiveUploads();
    if (!offRtv_ || offW_ <= 0 || offH_ <= 0) return;
    offscreen_ = true;
    beginTarget(offRtv_.Get(), r, g, b);
}

void D3DRenderer::endOffscreen() {
    flushBatch();
    offscreen_ = false;
}

static bool readbackTexture(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* src,
                            std::vector<uint8_t>& out, int* wOut, int* hOut) {
    if (!src) return false;
    D3D11_TEXTURE2D_DESC td = {};
    src->GetDesc(&td);
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &staging))) return false;
    ctx->CopyResource(staging.Get(), src);
    D3D11_MAPPED_SUBRESOURCE ms;
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &ms))) return false;
    out.resize((size_t)td.Width * td.Height * 4);
    for (UINT y = 0; y < td.Height; y++) {
        const uint8_t* row = (const uint8_t*)ms.pData + (size_t)y * ms.RowPitch;
        memcpy(out.data() + (size_t)y * td.Width * 4, row, (size_t)td.Width * 4);
    }
    ctx->Unmap(staging.Get(), 0);
    if (wOut) *wOut = (int)td.Width;
    if (hOut) *hOut = (int)td.Height;
    return true;
}

bool D3DRenderer::readbackOffscreen(std::vector<uint8_t>& out, int* wOut, int* hOut) {
    if (!offTex_) return false;
    flushBatch();
    return readbackTexture(device_.Get(), ctx_.Get(), offTex_.Get(), out, wOut, hOut);
}

bool D3DRenderer::readbackBackbuffer(std::vector<uint8_t>& out, int* wOut, int* hOut) {
    if (!swap_) return false;
    flushBatch();
    ComPtr<ID3D11Texture2D> back;
    if (FAILED(swap_->GetBuffer(0, IID_PPV_ARGS(&back)))) return false;
    return readbackTexture(device_.Get(), ctx_.Get(), back.Get(), out, wOut, hOut);
}

bool D3DRenderer::writePng(const std::string& path, const std::vector<uint8_t>& px, int w, int h) {
    if (w <= 0 || h <= 0 || size_t(w)*h*4 != px.size() || px.size() > UINT_MAX) return false;
    ensureComInit();
    ComPtr<IWICImagingFactory> fac;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac));
    if (!fac) return false;
    const auto wp=std::filesystem::u8path(path).wstring();
    ComPtr<IWICStream> stream;
    if (FAILED(fac->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromFilename(wp.c_str(), GENERIC_WRITE))) return false;
    ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(fac->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc))) return false;
    if (FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(enc->CreateNewFrame(&frame, nullptr))) return false;
    if (FAILED(frame->Initialize(nullptr))) return false;
    frame->SetSize(w, h);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    frame->SetPixelFormat(&fmt);
    std::vector<uint8_t> bgra(px.size());
    for (size_t i = 0; i + 3 < px.size(); i += 4) {
        bgra[i] = px[i + 2]; bgra[i + 1] = px[i + 1]; bgra[i + 2] = px[i]; bgra[i + 3] = px[i + 3];
    }
    if (FAILED(frame->WritePixels((UINT)h, (UINT)w * 4, (UINT)bgra.size(), bgra.data()))) return false;
    if (FAILED(frame->Commit())) return false;
    if (FAILED(enc->Commit())) return false;
    return true;
}

bool D3DRenderer::saveOffscreenPng(const std::string& path) {
    std::vector<uint8_t> pixels;
    int w, h;
    return readbackOffscreen(pixels, &w, &h) && writePng(path, pixels, w, h);
}

bool D3DRenderer::saveBackbufferPng(const std::string& path) {
    std::vector<uint8_t> pixels;
    int w, h;
    return readbackBackbuffer(pixels, &w, &h) && writePng(path, pixels, w, h);
}
