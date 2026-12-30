#include "flash_canvas.hpp"
#include <algorithm>
#include <cmath>
#include <utility>

namespace bvn {
DrawingContext::DrawingContext() {
    // Audio can initialize this thread as MTA before the first canvas. Keep
    // our own COM reference through WIC's thread-local destruction, including
    // when CoInitializeEx reports S_FALSE for an existing apartment.
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (hr == RPC_E_CHANGED_MODE) hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ownsCOM = SUCCEEDED(hr);
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf());
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                        reinterpret_cast<IUnknown**>(write.GetAddressOf()));
    // Device fonts in AIR 19 use independent pixel advances. In particular,
    // a kerned space after a capital can move a word to the preceding line.
    if (write && SUCCEEDED(write->CreateTypography(&deviceText)))
        deviceText->AddFontFeature({DWRITE_FONT_FEATURE_TAG_KERNING,0});
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
}
DrawingContext::~DrawingContext() {
    wic.Reset(); deviceText.Reset(); write.Reset(); d2d.Reset();
    if (ownsCOM) CoUninitialize();
}
namespace {
// EndDraw completes the WIC writes. Keep small text on one target even
// when the next field has a different length or a shape draws in between.
constexpr unsigned textWidth = 2048, textHeight = 128;
struct IdleSurface {
    ComPtr<IWICBitmap> bitmap;
    ComPtr<ID2D1RenderTarget> target;
    unsigned width = 0, height = 0;
};
struct ThreadDrawing {
    // Release targets and bitmaps before the context uninitializes COM.
    DrawingContext context;
    IdleSurface general, text;
};
ThreadDrawing& drawingThread() {
    static thread_local ThreadDrawing thread;
    return thread;
}
}
DrawingContext& drawingContext() {
    return drawingThread().context;
}
D2D1_COLOR_F argbColor(uint32_t color) {
    return D2D1::ColorF(color & 0xffffff, float(color >> 24) / 255.f);
}
Canvas::Canvas(const RtBounds& bounds, bool oversample, Use use) {
    auto& ctx = drawingContext();
    float w = bounds.width(), h = bounds.height();
    if (!ctx.wic || !ctx.d2d || !bounds.valid || !(w > 0 && h > 0 && w <= 8192 && h <= 8192)) return;
    // Oversample normal-sized glyphs. Large overlays stay at stage resolution.
    float scale = (oversample && w * h <= 262144 && w <= 4096 && h <= 4096) ? 2.f : 1.f;
    width = unsigned(std::ceil(w * scale)); height = unsigned(std::ceil(h * scale));
    if (size_t(width) * height > 4 * 1024 * 1024) return;
    textScratch = use == Use::Text && width <= textWidth && height <= textHeight;
    auto& thread = drawingThread();
    auto& idle = textScratch ? thread.text : thread.general;
    if (idle.target && (textScratch || (idle.width == width && idle.height == height))) {
        // Check out both objects. A nested Canvas must get a different pair.
        target = std::move(idle.target);
        bitmap = std::move(idle.bitmap);
    } else {
        if (FAILED(ctx.wic->CreateBitmap(textScratch ? textWidth : width, textScratch ? textHeight : height,
                                         GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bitmap))) return;
        auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        if (FAILED(ctx.d2d->CreateWicBitmapRenderTarget(bitmap.Get(), props, &target))) return;
    }
    target->BeginDraw();
    // Bitmap fills can request aliased edges on the previous draw.
    target->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    if (textScratch) {
        target->SetTransform(D2D1::Matrix3x2F::Identity());
        target->PushAxisAlignedClip({0, 0, float(width), float(height)}, D2D1_ANTIALIAS_MODE_ALIASED);
    }
    target->Clear(D2D1::ColorF(0, 0.f));
    target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    target->SetTransform(D2D1::Matrix3x2F::Translation(-bounds.xmin, -bounds.ymin) *
                         D2D1::Matrix3x2F::Scale(width / w, height / h));
}
ComPtr<ID2D1SolidColorBrush> Canvas::brush(uint32_t argb) {
    ComPtr<ID2D1SolidColorBrush> brush;
    if (target) target->CreateSolidColorBrush(argbColor(argb), &brush);
    return brush;
}
std::shared_ptr<const Raster> Canvas::finish() {
    if (!target) return {};
    if (textScratch) target->PopAxisAlignedClip();
    if (FAILED(target->EndDraw())) { target.Reset(); return {}; }
    auto finished = std::move(target);
    // Retain at most one MiB of WIC pixels per slot. Large surfaces remain transient.
    if (size_t(width) * height > 256 * 1024) finished.Reset();
    auto result = std::make_shared<Raster>();
    result->width = width; result->height = height;
    auto& pixels = result->rgba;
    pixels.resize(size_t(width) * height * 4);
    WICRect rect{0, 0, INT(width), INT(height)};
    auto copy = [&]() { return bitmap->CopyPixels(textScratch ? &rect : nullptr, width * 4,
                                                 UINT(pixels.size()), pixels.data()); };
    if (FAILED(copy())) {
        // A backend that still holds a write lock needs the original order.
        if (!finished) return {};
        finished.Reset();
        if (FAILED(copy())) return {};
    }
    // Device glyphs on AIR have denser stems than grayscale DirectWrite.
    // Restore contrast on the coverage channel once at glyph rasterization.
    // Retain the unpremultiplied ink color and the original logical advances.
    static const auto coverage=[]{
        std::array<uint8_t,256> table{};
        for (int i=0;i<256;++i) {
            const double a=i/255.;
            table[i]=uint8_t(std::min(255.,std::round(255*(a+.8*a*a*a))));
        }
        return table;
    }();
    for (size_t i = 0; i < pixels.size(); i += 4) {
        int a = pixels[i + 3];
        if (!a) continue;
        std::swap(pixels[i], pixels[i + 2]);
        if (a < 255) for (int k = 0; k < 3; ++k)
            pixels[i + k] = uint8_t(std::min(255, (pixels[i + k] * 255 + a / 2) / a));
        if (deviceInk) pixels[i+3]=coverage[a];
    }
    // Only the scratch surface is shared. Each completed Raster owns its
    // pixel buffer, including when another Canvas starts on the same thread.
    if (finished) {
        auto& thread = drawingThread();
        auto& idle = textScratch ? thread.text : thread.general;
        idle.target = std::move(finished);
        idle.bitmap = std::move(bitmap);
        idle.width = width;
        idle.height = height;
    }
    return result;
}
bool placeRaster(DlLeaf& leaf, const RtBounds& bounds, const std::shared_ptr<const Raster>& raster) {
    if (!raster) return false;
    leaf.world = leaf.world.mul(Movement{1, 0, 0, 1, bounds.xmin, bounds.ymin});
    leaf.imageWidth = bounds.width(); leaf.imageHeight = bounds.height();
    leaf.raster = raster;
    return true;
}
}
