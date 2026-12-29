#pragma once
#include <cstdint>
#include <functional>
#include <vector>
#include <utility>

namespace bvn {
// Immutable, straight-alpha pixels shared by the display tree, BitmapData snapshots
// and the renderer. The raster dimensions are independent of the logical quad.
struct Raster {
    unsigned width = 0, height = 0;
    mutable std::vector<uint8_t> rgba;
    // Optional exact subpixel membership of a vector stencil.
    std::vector<uint16_t> coverage4x4;
    // A short ByteArray can leave the last row of setPixels unconverted.
    // Only such rows need exact CPU readback values outside straight RGBA.
    mutable std::vector<std::pair<uint32_t,uint32_t>> partialRow;
    // Even after the last snapshot is dropped, a weak GPU texture key
    // may still name this identity. A subsequent write must renew it.
    mutable bool uploaded = false;
    // Materialize on the display thread only. Atlas workers do not access
    // Raster objects. All copies of a BitmapData snapshot share this result.
    mutable std::function<std::vector<uint8_t>()> deferred;
    bool resolve() const {
        if (deferred) {
            auto work=std::move(deferred);
            deferred=nullptr;
            rgba=work();
        }
        return width && height && rgba.size()==size_t(width)*height*4;
    }
};
}
