#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace bvn {
struct TexturePage;
// The grid covers the original, untrimmed UV rectangle. A cell includes
// a guard texel on every side for point, bilinear and pixel-art sampling.
// No mipmaps are used for atlas sprites.
struct TextureCoverage {
    static constexpr int side=16;
    using Rows=std::array<uint16_t,side>;
    Rows visible{},opaque{};
};
static_assert(sizeof(TextureCoverage)==64);

// Small immutable drawing plan shared by every placement of a symbol.
// Coordinates are in sixteenths of the original, untrimmed texture.
struct SpriteCoverage {
    struct Rect { uint8_t left=0,top=0,right=0,bottom=0; };
    static constexpr int limit=12;
    Rect parts[limit]{},solid{};
    uint16_t cells=0;
    uint8_t count=0;
    // Optional GPU-only page. Offsets include the removed margins and
    // may be negative. CPU bitmaps retain original coordinates and RGBA.
    std::shared_ptr<const TexturePage> compact;
    int compactX=0,compactY=0;
    explicit SpriteCoverage(const TextureCoverage& mask);
};

namespace atlas {
struct Transfer {
    struct Copy { uint16_t x,y,w,h,dx,dy; };
    std::shared_ptr<const TexturePage> original;
    std::vector<Copy> copies;
};
struct Header;
struct Page;
struct Region;
using CoverageList=std::vector<TextureCoverage>;
using CoverageIndex=std::shared_ptr<const CoverageList>;

void planTransfers(const std::vector<Region>& regions,
                   const std::vector<std::shared_ptr<TexturePage>>& pages,
                   std::vector<SpriteCoverage>& plans);

TextureCoverage analyzeAlpha(const uint8_t* rgba,unsigned width,unsigned height,size_t stride);
std::string coveragePath(const std::string& archive);
CoverageIndex readCoverage(const std::string& archive,const Header& header,
                           const std::vector<Region>& regions,const std::vector<Page>& pages);
bool saveCoverage(const std::string& archive,const Header& header,const std::vector<Region>& regions,
                  const std::vector<Page>& pages,const CoverageList& masks);
} // namespace atlas
} // namespace bvn
