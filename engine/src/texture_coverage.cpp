#include "bvn/texture_coverage.hpp"
#include "bvn/texture_cache.hpp"
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <climits>
#include <filesystem>
#include <fstream>

namespace bvn {
SpriteCoverage::SpriteCoverage(const TextureCoverage& mask) {
    constexpr int side=TextureCoverage::side;
    // Prefer fine strips. Join equal runs vertically. For noisy artwork
    // cover a few extra transparent cells rather than emitting many quads.
    Rect chosen[limit]{};
    int bestCost=INT_MAX;
    uint8_t chosenCount=0;
    uint16_t chosenCells=0;
    for (int step=1;step<=side;step*=2) {
        count=0;
        cells=0;
        bool overflow=false;
        for (int y=0;y<side && !overflow;y+=step) {
            unsigned bits=0;
            for (int i=y;i<y+step;++i) bits|=mask.visible[i];
            for (int x=0;x<side;) {
                if (!(bits&(1u<<x))) { ++x; continue; }
                const int left=x;
                while (x<side && (bits&(1u<<x))) ++x;
                cells+=uint16_t(step*(x-left));
                int slot=0;
                while (slot<count && (parts[slot].bottom!=y ||
                       parts[slot].left!=left || parts[slot].right!=x)) ++slot;
                if (slot==limit) { overflow=true; break; }
                if (slot<count) parts[slot].bottom=uint8_t(y+step);
                else parts[count++]={uint8_t(left),uint8_t(y),uint8_t(x),uint8_t(y+step)};
            }
        }
        if (overflow) continue;
        // Compare filled area against vertex and raster setup cost. A
        // dense fringe is cheaper to draw than a long list of tiny strips.
        const int cost=cells+count*8;
        if (cost<bestCost || (cost==bestCost && count<chosenCount)) {
            std::copy_n(parts,count,chosen);
            chosenCount=count;
            chosenCells=cells;
            bestCost=cost;
        }
        if (count<=1) break;
    }
    cells=chosenCells;
    count=chosenCount;
    std::copy_n(chosen,count,parts);
    // Only a proven opaque rectangle may hide something drawn earlier.
    // One rectangle per sprite bounds the cost of the reverse visibility pass.
    int best=0;
    for (int y=0;y<side && (side-y)*side>best;++y) {
        unsigned bits=0xffff;
        for (int end=y;end<side;++end) {
            bits&=mask.opaque[end];
            if (!bits) break;
            for (int x=0;x<side;) {
                if (!(bits&(1u<<x))) { ++x; continue; }
                const int left=x;
                while (x<side && (bits&(1u<<x))) ++x;
                const auto area=(x-left)*(end+1-y);
                if (area>best) {
                    best=area;
                    solid={uint8_t(left),uint8_t(y),uint8_t(x),uint8_t(end+1)};
                }
            }
        }
    }
}
} // namespace bvn

namespace bvn::atlas {
namespace fs=std::filesystem;
namespace {
struct Index {
    uint32_t signature,version,source,count,regions,pages,payload;
};
static_assert(sizeof(Index)==28);
template<class T>
uint32_t crc(const std::vector<T>& data) { return checksum(data.data(),data.size()*sizeof(T)); }
Index identity(const Header& header,const std::vector<Region>& regions,const std::vector<Page>& pages) {
    return {0x434e5642,1,header.source,header.regions,crc(regions),crc(pages),0};
}
}

// Offline only. Scan the existing RGBA, including a clamped texel of
// padding around each cell. A sparse source may be shared by many symbols.
TextureCoverage analyzeAlpha(const uint8_t* rgba,unsigned width,unsigned height,size_t stride) {
    TextureCoverage result;
    constexpr unsigned n=TextureCoverage::side;
    auto start=[](unsigned p,unsigned size) {
        auto v=p*size/n;
        return v ? v-1 : 0u;
    };
    auto end=[](unsigned p,unsigned size) { return std::min(size,((p+1)*size+n-1)/n+1); };
    for (unsigned y=0;y<n;++y) {
        const auto lo=start(y,height),hi=end(y,height);
        for (unsigned x=0;x<n;++x) {
            const auto left=start(x,width),right=end(x,width);
            uint32_t any=0,all=~0u;
            for (unsigned j=lo;j<hi;++j) {
                auto p=rgba+stride*j;
                for (unsigned i=left;i<right;++i) {
                    uint32_t pixel;
                    std::memcpy(&pixel,p+4*i,4);
                    any|=pixel;
                    all&=pixel;
                }
                if ((any>>24) && (all>>24)!=255) break;
            }
            if (any>>24) result.visible[y]|=uint16_t(1u<<x);
            if ((all>>24)==255) result.opaque[y]|=uint16_t(1u<<x);
        }
    }
    return result;
}

std::string coveragePath(const std::string& archive) {
    auto path=fs::u8path(archive);
    return (path.parent_path()/"coverage"/path.filename().replace_extension(".bvc")).generic_u8string();
}

CoverageIndex readCoverage(const std::string& archive,const Header& header,
                           const std::vector<Region>& regions,const std::vector<Page>& pages) {
    if (header.version!=version || !header.regions || header.regions>131072 ||
        regions.size()!=header.regions || pages.size()!=header.pages) return {};
    std::ifstream file(fs::u8path(coveragePath(archive)),std::ios::binary|std::ios::ate);
    const size_t bytes=regions.size()*sizeof(TextureCoverage);
    if (!file || file.tellg()!=std::streamoff(sizeof(Index)+bytes)) return {};
    file.seekg(0);
    Index index{};
    if (!file.read(reinterpret_cast<char*>(&index),sizeof index)) return {};
    auto expected=identity(header,regions,pages);
    const auto payload=index.payload;
    index.payload=0;
    if (std::memcmp(&index,&expected,sizeof index)) return {};
    auto masks=std::make_shared<CoverageList>(regions.size());
    if (!file.read(reinterpret_cast<char*>(masks->data()),bytes) || crc(*masks)!=payload) return {};
    for (const auto& mask:*masks)
        for (int i=0;i<TextureCoverage::side;++i)
            if (mask.opaque[i]&~mask.visible[i]) return {};
    return masks;
}

bool saveCoverage(const std::string& archive,const Header& header,const std::vector<Region>& regions,
                  const std::vector<Page>& pages,const CoverageList& masks) {
    if (masks.empty() || header.version!=version || regions.size()!=header.regions ||
        pages.size()!=header.pages || masks.size()!=regions.size()) return false;
    auto index=identity(header,regions,pages);
    index.payload=crc(masks);
    auto final=fs::u8path(coveragePath(archive));
    std::error_code error;
    fs::create_directories(final.parent_path(),error);
    if (error) return false;
    static std::atomic_uint serial{0};
    auto temp=final;
    temp+="."+std::to_string(GetCurrentProcessId())+"."+std::to_string(++serial)+".tmp";
    std::ofstream file(temp,std::ios::binary|std::ios::trunc);
    file.write(reinterpret_cast<const char*>(&index),sizeof index);
    file.write(reinterpret_cast<const char*>(masks.data()),masks.size()*sizeof(TextureCoverage));
    file.close();
    if (file) {
        fs::rename(temp,final,error);
        if (!error) return true;
    }
    fs::remove(temp,error);
    return false;
}
} // namespace bvn::atlas
