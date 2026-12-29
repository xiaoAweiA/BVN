// Repack the precomputed nontransparent rectangles for the GPU only.
// All data for a transfer comes from one already decoded archive page.
// A single memory read is shared with filters and BitmapData users.
#include "bvn/texture_cache.hpp"
#include <algorithm>
#include <cmath>
#include <tuple>

namespace bvn::atlas {
namespace {
struct Tile {
    unsigned x,y,w,h;
    size_t index;
    bool operator<(const Tile& other) const {
        return std::tie(h,w,y,x)>std::tie(other.h,other.w,other.y,other.x);
    }
    bool same(const Tile& other) const {
        return x==other.x && y==other.y && w==other.w && h==other.h;
    }
};

// Ordered rows keep placement linear after sorting. Identical regions
// from shape/bitmap aliases have one source and one destination.
struct Layout {
    unsigned width=0,height=0;
    std::vector<Transfer::Copy> copies;
    unsigned area() const { return width*height; }
    bool pack(const std::vector<Tile>& tiles,unsigned limit) {
        if (limit>4096) return false;
        unsigned x=0,y=0;
        for (size_t i=0;i<tiles.size();++i) {
            const auto& t=tiles[i];
            if (i && t.same(tiles[i-1])) continue;
            if (x+t.w>limit) { x=0; y=height; }
            if (t.w>limit || y+t.h>4096) return false;
            copies.push_back({uint16_t(t.x),uint16_t(t.y),uint16_t(t.w),uint16_t(t.h),
                              uint16_t(x),uint16_t(y)});
            x+=t.w;
            width=std::max(width,x);
            height=std::max(height,y+t.h);
        }
        return !copies.empty();
    }
};

void place(std::vector<Tile>& tiles,const std::shared_ptr<TexturePage>& source,
           const std::vector<Region>& regions,std::vector<SpriteCoverage>& plans) {
    // Avoid per-row overhead for tiny or dense pages. Count the full
    // padding on the packed side, including the bilinear guard interval.
    const unsigned original=source->width*source->height;
    if (tiles.empty() || original<65536) return;
    const unsigned limit=original-original/6;
    std::sort(tiles.begin(),tiles.end());
    unsigned occupied=0,widest=0;
    for (size_t i=0;i<tiles.size();++i) {
        const auto& t=tiles[i];
        if (i && t.same(tiles[i-1])) continue;
        occupied+=t.w*t.h;
        if (occupied>limit) return;
        widest=std::max(widest,t.w);
    }
    Layout best;
    const unsigned square=unsigned(std::ceil(std::sqrt(double(occupied))));
    unsigned trials[]={widest,std::max(widest,square),source->width,
                       std::max(widest,square*5/4),std::max(widest,1536u)};
    for (auto* it=trials;it!=std::end(trials);++it) {
        if (std::find(trials,it,*it)!=it) continue;
        Layout layout;
        if (layout.pack(tiles,*it) && layout.area()<=limit &&
            (best.copies.empty() || layout.area()<best.area()))
            best=std::move(layout);
        if (best.area()==occupied) break;
    }
    if (best.copies.empty()) return;
    auto recipe=std::make_shared<Transfer>();
    recipe->copies=std::move(best.copies);
    recipe->original=source;
    auto page=std::make_shared<TexturePage>();
    page->width=best.width;
    page->height=best.height;
    page->transfer=recipe;
    // Include the complete layout in the cache identity. A reimport
    // can change trim/aliases while reusing the original compressed bytes.
    const auto stamp=checksum(recipe->copies.data(),recipe->copies.size()*sizeof(Transfer::Copy));
    page->key=source->key+"/trim-"+std::to_string(stamp)+"-"+
              std::to_string(page->width)+"x"+std::to_string(page->height);
    page->archiveBytes=source->archiveBytes;
    size_t slot=0;
    for (size_t i=0;i<tiles.size();++i) {
        if (i && !tiles[i].same(tiles[i-1])) ++slot;
        const auto& copy=recipe->copies[slot];
        const auto& r=regions[tiles[i].index];
        auto& p=plans[tiles[i].index];
        // Keep the UV origin of the *untrimmed* sprite. Subrectangles,
        // mirrors and sparse parts all use the same affine map.
        p.compactX=int(copy.dx)+1-int(r.trim.left);
        p.compactY=int(copy.dy)+1-int(r.trim.top);
        p.compact=page;
    }
}
} // namespace

void planTransfers(const std::vector<Region>& regions,
                   const std::vector<std::shared_ptr<TexturePage>>& pages,
                   std::vector<SpriteCoverage>& plans) {
    if (plans.size()!=regions.size()) return;
    std::vector<std::vector<Tile>> tiles(pages.size());
    for (size_t i=0;i<regions.size();++i) {
        const auto& r=regions[i];
        const auto& m=r.trim;
        if (r.page>=pages.size() || !pages[r.page]) continue;
        const auto& p=*pages[r.page];
        if (p.width>4096 || p.height>4096 || !r.x || !r.y ||
            uint64_t(r.x)+r.w>=p.width || uint64_t(r.y)+r.h>=p.height ||
            unsigned(m.left+m.right)>=r.w || unsigned(m.top+m.bottom)>=r.h) continue;
        tiles[r.page].push_back({r.x+m.left-1,r.y+m.top-1,
                                 r.w+2-m.left-m.right,r.h+2-m.top-m.bottom,i});
    }
    for (size_t i=0;i<tiles.size();++i)
        if (!tiles[i].empty()) place(tiles[i],pages[i],regions,plans);
}
} // namespace bvn::atlas
