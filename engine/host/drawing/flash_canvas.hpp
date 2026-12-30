#pragma once
#include "flash_drawing.hpp"
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

namespace bvn {
using Microsoft::WRL::ComPtr;
struct DrawingContext {
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> write;
    ComPtr<IDWriteTypography> deviceText;
    ComPtr<IWICImagingFactory> wic;
    bool ownsCOM = false;
    DrawingContext();
    ~DrawingContext();
};
DrawingContext& drawingContext();
D2D1_COLOR_F argbColor(uint32_t argb);

// A local offscreen drawing surface. WIC stores premultiplied BGRA, while the
// D3D sprite pipeline takes straight RGBA. Convert once when the content changes.
struct Canvas {
    ComPtr<IWICBitmap> bitmap;
    ComPtr<ID2D1RenderTarget> target;
    unsigned width = 0, height = 0;
    enum class Use { General, Text };
    bool textScratch = false;
    bool deviceInk = false;
    explicit Canvas(const RtBounds& bounds, bool oversample=true, Use use=Use::General);
    ComPtr<ID2D1SolidColorBrush> brush(uint32_t argb);
    std::shared_ptr<const Raster> finish();
};
bool placeRaster(DlLeaf& leaf, const RtBounds& bounds, const std::shared_ptr<const Raster>& raster);
std::shared_ptr<const Raster> rasterizeBitmapFill(const Raster& image,const RtBounds& bounds,
                                                   const D2D1::Matrix3x2F& matrix,bool repeat,bool smoothing);
void installTextClasses(uint64_t global);
}
