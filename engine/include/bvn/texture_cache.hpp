#pragma once
#include "texture_coverage.hpp"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace bvn {
struct GfxPack;
namespace atlas { struct Archive; struct FilterCells; }
struct RtSwfTimeline;
bool readBundledTexture(const std::string& path,std::vector<uint8_t>& bytes);
// A page contains straight-alpha RGBA texels. The CPU and the graphics
// uploader share its backing buffer. The GPU premultiplies on upload only.
struct TexturePage {
    std::string path, key;
    // Only compact GPU descriptors carry a transfer. They never own
    // another compressed file or participate in CPU pixel reads.
    std::shared_ptr<const atlas::Transfer> transfer;
    unsigned width=0,height=0,bytes=0,offset=0,checksum=0;
    // A prepared movie can share the compressed file between the upload
    // worker, the software rasterizer and a first-use texture request.
    std::shared_ptr<const atlas::Archive> residentFile() const;
    // Spatial filters can request straight RGBA long after a GPU upload.
    // A streaming upload should not evict pages the rasterizer can still use.
    enum class Use { Raster, Upload, CachedRaster };
    // Uncompressed footprint of the complete atlas, without counting
    // aliases of the same page more than once.
    uint64_t archiveBytes=0;
    uint32_t archiveStamp=0; // CRC of the authoritative compressed page index
    bool filtered=false;
    std::shared_ptr<const atlas::FilterCells> filterCells;
    // Returns only an exact, already cached straight-alpha subrectangle.
    // offset is in bytes and the output stride is w*4.
    std::shared_ptr<const std::vector<uint8_t>> findCell(
        unsigned x,unsigned y,unsigned w,unsigned h,size_t& offset) const;
    std::shared_ptr<const std::vector<uint8_t>> read(Use use=Use::Raster) const;
};

// Only the rasterizer can skip these margins. BitmapData and display
// bounds always see the original pixels and registration point.
struct TransparentMargins {
    uint16_t left=0,top=0,right=0,bottom=0;
};
struct TextureRegion {
    std::shared_ptr<const TexturePage> page;
    int x=0,y=0;
    TransparentMargins trim;
    std::shared_ptr<const SpriteCoverage> coverage;
    const std::shared_ptr<const TexturePage>& displayPage() const {
        return coverage && coverage->compact ? coverage->compact : page;
    }
    // Invoke only on a private draw command after both UV axes have
    // been clipped against trim. Never mutate the pack or a mask.
    void useTrimmedPage() {
        if (coverage && coverage->compact) {
            page=coverage->compact;
            x=coverage->compactX;
            y=coverage->compactY;
        }
    }
};

namespace atlas {
struct Header {
    uint32_t magic, version, source, regions, pages;
};
struct Page {
    uint32_t width,height,bytes,offset,checksum;
};
struct Region {
    uint32_t symbol,bitmap,page,x,y,w,h;
    TransparentMargins trim;
};
static_assert(sizeof(Region)==36);
constexpr uint32_t magic=0x41545642,version=2;
uint32_t checksum(const void* data,size_t length);
std::string path(const std::string& id);
std::vector<uint8_t> compress(const std::vector<uint8_t>& pixels);
bool open(GfxPack& pack,const std::string& json,const RtSwfTimeline* timeline=nullptr);
void warm(const GfxPack& pack);
}
} // namespace bvn
