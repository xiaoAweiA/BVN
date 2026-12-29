#include "bvn/texture_cache.hpp"
#include "bvn/texture_coverage.hpp"
#include "atlas_storage.hpp"
#include "bvn/gfx.hpp"
#include "bvn/swf_timeline.hpp"
#define NOMINMAX
#include <windows.h>
#include <compressapi.h>
#include <zlib.h>
#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <fstream>
#include <iterator>
#include <list>
#include <string_view>
#include <mutex>

namespace bvn {
namespace atlas {
// A movie can filter a tiny decoration long after the original sheet
// was evicted. Keep only the unmodified RGBA of those regions when the
// uploader already paid to decode the rest. No GPU readback is needed.
struct FilterCells {
    struct Rect { unsigned x,y,w,h,offset; };
    std::vector<Rect> rects;
    size_t bytes=0;
    std::string key;

    void append(const Region& r) {
        const size_t size=size_t(r.w)*r.h*4;
        if (!size || size>128u*1024 || bytes+size>384u*1024 || rects.size()>=64) return;
        for (auto& e:rects)
            if (r.x==e.x && r.y==e.y && r.w==e.w && r.h==e.h) return;
        rects.push_back({r.x,r.y,r.w,r.h,unsigned(bytes)});
        bytes+=size;
    }

    void finish(const TexturePage& page) {
        // Include the exact region list: a new timeline can use a
        // different subset of the very same physical texture page.
        key=page.key+"/cells/";
        static_assert(sizeof(Rect)==5*sizeof(unsigned));
        key.append(reinterpret_cast<const char*>(rects.data()),rects.size()*sizeof(Rect));
    }

    std::shared_ptr<const std::vector<uint8_t>> extract(const TexturePage& page,
                                                      const std::vector<uint8_t>& rgba) const {
        if (rgba.size()!=size_t(page.width)*page.height*4) return {};
        auto pixels=std::make_shared<std::vector<uint8_t>>(bytes);
        for (const auto& r:rects) {
            auto src=rgba.data()+4*(size_t(r.y)*page.width+r.x);
            auto dst=pixels->data()+r.offset;
            for (unsigned i=0;i<r.h;++i)
                std::memcpy(dst+i*r.w*4,src+i*page.width*4,r.w*4);
        }
        return pixels;
    }
};
uint32_t checksum(const void* data,size_t length) {
    return crc32(0,static_cast<const Bytef*>(data),uInt(length));
}
std::string path(const std::string& id) {
    const char* root=std::getenv("BVN_ATLAS_PATH");
    const char* folder=id.rfind("mod_",0)==0 ? "data/mod_cache/textures" : "data/cache/textures";
    return std::string(root && *root ? root : folder)+"/"+id+".bvt";
}
std::vector<uint8_t> compress(const std::vector<uint8_t>& pixels) {
    COMPRESSOR_HANDLE encoder=nullptr;
    if (!CreateCompressor(COMPRESS_ALGORITHM_XPRESS_HUFF,nullptr,&encoder)) return {};
    SIZE_T size=0;
    auto source=const_cast<uint8_t*>(pixels.data());
    Compress(encoder,source,pixels.size(),nullptr,0,&size);
    std::vector<uint8_t> result(size);
    if (!size || !Compress(encoder,source,pixels.size(),result.data(),size,&size)) size=0;
    CloseCompressor(encoder);
    result.resize(size);
    return result;
}
namespace {
// A spatial filter renders its subtree through a CPU surface. Follow every
// frame, including placements that inherited the filter from a keyframe.
// Dynamic filters and ordinary BitmapData operations remain demand-driven.
std::unordered_set<int> filteredSymbols(const RtSwfTimeline& movie) {
    std::vector<int> pending;
    std::unordered_set<int> seen;
    auto add=[&](int symbol) {
        if (symbol>0 && seen.insert(symbol).second) pending.push_back(symbol);
    };
    auto discover=[&](const auto& frames) {
        for (auto& frame:frames) for (auto& [depth,p]:frame.state)
            if (p.filters && std::any_of(p.filters->begin(),p.filters->end(),
                [](const RtFilter& f){ return f.type!=RtFilter::ColorMatrix; })) add(p.charId);
    };
    discover(movie.topFrames);
    for (auto& [id,s]:movie.sprites) discover(s.frames);
    while (!pending.empty()) {
        auto it=movie.sprites.find(pending.back());
        pending.pop_back();
        if (it==movie.sprites.end()) continue;
        for (auto& frame:it->second.frames) for (auto& [depth,p]:frame.state) add(p.charId);
    }
    return seen;
}
}
bool open(GfxPack& pack,const std::string& json,const RtSwfTimeline* timeline) {
    if (getenv("BVN_NO_ATLAS")) return false;
    auto name=path(pack.id);
    std::ifstream file(name,std::ios::binary|std::ios::ate);
    if (!file) return false;
    auto length=file.tellg();
    file.seekg(0);
    Header header{};
    if (!file.read((char*)&header,sizeof header) || header.magic!=magic || (header.version!=version && header.version!=1) ||
        header.pages>4096 || header.regions>131072 || header.source!=checksum(json.data(),json.size())) return false;
    std::vector<Region> entries(header.regions);
    std::vector<Page> pages(header.pages);
    if (header.version==1) {
        for (auto& region:entries) if (!file.read((char*)&region,7*sizeof(uint32_t))) return false;
    } else if (!file.read((char*)entries.data(),std::streamsize(sizeof(Region)*entries.size()))) return false;
    if (!file.read((char*)pages.data(),std::streamsize(sizeof(Page)*pages.size()))) return false;
    const auto minOffset=file.tellg();
    std::vector<std::shared_ptr<TexturePage>> refs;
    const auto stamp=checksum(pages.data(),sizeof(Page)*pages.size());
    uint64_t archiveBytes=0;
    for (auto& page:pages) {
        if (!page.width || !page.height || !page.bytes || page.width>4096 || page.height>4096 ||
            page.bytes>80u*1024*1024 || std::streamoff(page.offset)<minOffset ||
            std::streamoff(page.offset)+page.bytes>length) return false;
        auto ptr=std::make_shared<TexturePage>();
        ptr->path=name;
        ptr->archiveStamp=stamp;
        ptr->key=name+"#"+std::to_string(refs.size())+"-"+std::to_string(page.checksum)+
                 "-"+std::to_string(page.width)+"x"+std::to_string(page.height);
        ptr->width=page.width; ptr->height=page.height;
        ptr->bytes=page.bytes; ptr->offset=page.offset; ptr->checksum=page.checksum;
        archiveBytes+=uint64_t(page.width)*page.height*4;
        refs.push_back(ptr);
    }
    for (auto& region:entries) {
        auto& t=region.trim;
        if (region.page>=pages.size() || region.bitmap>1 ||
            unsigned(t.left+t.right)>region.w || unsigned(t.top+t.bottom)>region.h) return false;
        auto& p=pages[region.page];
        auto& dict=region.bitmap?pack.bitmaps:pack.shapes;
        auto it=dict.find(int(region.symbol));
        if (it==dict.end() || int(region.w)!=it->second.w || int(region.h)!=it->second.h ||
            !region.x || !region.y || uint64_t(region.x)+region.w>=p.width ||
            uint64_t(region.y)+region.h>=p.height) return false;
    }
    for (auto& ref:refs) ref->archiveBytes=archiveBytes;
    auto masks=std::getenv("BVN_NO_COVERAGE") ? CoverageIndex{} : readCoverage(name,header,entries,pages);
    std::shared_ptr<std::vector<SpriteCoverage>> plans;
    if (masks) {
        plans=std::make_shared<std::vector<SpriteCoverage>>();
        plans->reserve(masks->size());
        for (const auto& mask:*masks) plans->emplace_back(mask);
        if (!std::getenv("BVN_NO_COMPACT") && !std::getenv("BVN_NO_TRIM"))
            planTransfers(entries,refs,*plans);
    }
    const auto filtered=timeline && !pages.empty() ? filteredSymbols(*timeline) : std::unordered_set<int>{};
    std::vector<uint64_t> coverage(pages.size());
    for (auto& region:entries) {
        if (!filtered.empty() && filtered.count(int(region.symbol)))
            coverage[region.page]+=uint64_t(region.w)*region.h;
        auto& s=(region.bitmap?pack.bitmaps:pack.shapes).at(int(region.symbol));
        s.region={refs[region.page],int(region.x),int(region.y),region.trim,{}};
        if (plans) s.region.coverage=std::shared_ptr<const SpriteCoverage>(plans,&(*plans)[&region-entries.data()]);
    }
    // Tiny decorations alone do not warrant keeping a multi-megabyte page.
    for (size_t i=0;i<refs.size();++i) {
        refs[i]->filtered=coverage[i]*4>=uint64_t(pages[i].width)*pages[i].height;
    }
    if (!filtered.empty() && !std::getenv("BVN_NO_FILTER_CELLS")) {
        std::vector<std::shared_ptr<FilterCells>> cells(pages.size());
        for (const auto& r:entries) {
            if (refs[r.page]->filtered || !filtered.count(int(r.symbol))) continue;
            auto& block=cells[r.page];
            if (!block) block=std::make_shared<FilterCells>();
            block->append(r);
        }
        for (size_t i=0;i<cells.size();++i) {
            if (!cells[i] || !cells[i]->bytes) continue;
            cells[i]->finish(*refs[i]);
            refs[i]->filterCells=std::move(cells[i]);
        }
    }
    return true;
}
namespace {
using Bytes=ArchiveBytes;
// Cache compressed pages, not decoded canvases. Reopening a PNG or a page
// for every first-use sprite is especially expensive on a removable drive.
// Only small archives occupy private RAM. Larger ones are read-only views.
// Reserve physical memory for the VM, decoded pixels and the graphics driver.
size_t archiveBudget() {
    static const size_t budget=[]()->size_t {
        MEMORYSTATUSEX mem{};
        mem.dwLength=sizeof(mem);
        if (!GlobalMemoryStatusEx(&mem)) return 128u<<20;
        auto spare=mem.ullAvailPhys>uint64_t(1024u<<20) ? mem.ullAvailPhys-(1024u<<20) : 0;
        return size_t(std::clamp<uint64_t>(std::min(mem.ullTotalPhys/32,spare/4),64u<<20,256ull<<20));
    }();
    return budget;
}
struct ArchiveCache {
    std::mutex guard;
    std::list<std::pair<std::string,Bytes>> entries;
    size_t total=0;
    Bytes find(const std::string& file) {
        std::lock_guard<std::mutex> lock(guard);
        for (auto it=entries.begin(); it!=entries.end(); ++it) {
            if (it->first!=file) continue;
            entries.splice(entries.begin(),entries,it);
            return entries.front().second;
        }
        return {};
    }
    void add(const std::string& path, Bytes bytes) {
        const auto budget=archiveBudget();
        if (bytes->cost()>budget) return;
        std::lock_guard<std::mutex> lock(guard);
        for (auto it=entries.begin(); it!=entries.end(); ++it) {
            if (it->first!=path) continue;
            total-=it->second->cost();
            entries.erase(it);
            break;
        }
        while (!entries.empty() && (total+bytes->cost()>budget || entries.size()>=128)) {
            total-=entries.back().second->cost();
            entries.pop_back();
        }
        total+=bytes->cost();
        entries.emplace_front(path,std::move(bytes));
    }
};
ArchiveCache& archives() { static ArchiveCache c; return c; }
}

// A dense page may hold hundreds of animation cells read by BitmapData
// before they ever appear in a draw call. Decode a small, bounded set on
// the background loader and share those original straight-alpha pixels with
// both the upload thread and the rasterizer. No display-list work runs here.
static void warmDenseCells(const GfxPack& pack) {
    struct Cells { const TexturePage* page; size_t count=0; };
    std::unordered_map<const TexturePage*,size_t> usage;
    for (const auto& [id,shape]:pack.shapes) {
        auto* page=shape.region.page.get();
        if (!page || page->filtered || !shape.w || !shape.h ||
            uint64_t(shape.w)*shape.h*32 >= uint64_t(page->width)*page->height) continue;
        ++usage[page];
    }
    std::vector<Cells> candidates;
    for (const auto& [page,count]:usage) if (count>=64) candidates.push_back({page,count});
    std::sort(candidates.begin(),candidates.end(),[](const Cells& a,const Cells& b) {
        return a.count!=b.count ? a.count>b.count : a.page->key<b.page->key;
    });
    size_t remaining=24u<<20;
    unsigned warmed=0;
    for (const auto& item:candidates) {
        auto* page=item.page;
        auto bytes=size_t(page->width)*page->height*4;
        if (bytes>remaining) continue;
        page->read(TexturePage::Use::Raster);
        remaining-=bytes;
        if (++warmed==3) break;
    }
}

// Short UI movies often place a whole sheet on the very first frame.
// Decode just their densest page while the loader still owns the movie.
// The shared upload cache can evict this hint ahead of any live bitmap.
static void warmFirstSheet(const GfxPack& pack) {
    if (std::getenv("BVN_NO_SHEET_WARMUP")) return;
    std::unordered_map<const TexturePage*,unsigned> uses;
    const TexturePage* first=nullptr;
    unsigned best=0;
    for (auto* images:{&pack.shapes,&pack.bitmaps}) {
        for (const auto& [id,image]:*images) {
            auto* p=image.region.page.get();
            if (!p || !p->width || !p->height || p->width*p->height>1536u*1536) continue;
            auto count=++uses[p];
            if (count>best || (count==best && p->key<first->key)) { first=p; best=count; }
        }
        if (first) break;
    }
    if (first && best>=8) first->read(TexturePage::Use::Upload);
}

void warm(const GfxPack& pack) {
    // Only called by a background movie preparation task. One sequential
    // read is far cheaper than reopening hundreds of files mid-animation.
    if (std::getenv("BVN_NO_ATLAS_READAHEAD")) return;
    const TexturePage* first=nullptr;
    for (auto* set:{&pack.shapes,&pack.bitmaps}) {
        for (auto& item:*set) {
            first=item.second.region.page.get();
            if (first) break;
        }
        if (first) break;
    }
    if (!first) return;
    if (auto cached=first->residentFile();cached &&
        checksum(cached->data()+first->offset,first->bytes)==first->checksum) return;
    std::ifstream file(first->path,std::ios::binary|std::ios::ate);
    auto length=file.tellg();
    if (!file || length<=0) return;
    if (uint64_t(length)<=UINT32_MAX) {
        prepareArchive(first->path,size_t(length),first->archiveStamp,
                       [](const std::string& path,ArchiveBytes data){ archives().add(path,std::move(data)); });
    }
    if (first->archiveBytes>=(128u<<20)) warmDenseCells(pack);
    else if (first->archiveBytes<=(64u<<20)) warmFirstSheet(pack);
}
} // namespace atlas

std::shared_ptr<const atlas::Archive> TexturePage::residentFile() const {
    auto file=atlas::archives().find(path);
    if (file && uint64_t(offset)+bytes<=file->size()) return file;
    return {};
}

namespace {
using Buffer=std::shared_ptr<const std::vector<uint8_t>>;
struct DecodedCache {
    // Speculative uploads of filtered sheets must never displace the
    // straight-alpha sprites used by the VM in the current frame.
    enum Priority { Upload, Filter, SmallFilter, Raster };
    struct Entry { std::string key; Buffer pixels; Priority priority; };
    struct Flight {
        std::condition_variable ready;
        Buffer result;
        bool done=false;
        Priority priority=Upload;
    };
    std::mutex guard;
    // Each tier has its own LRU. Splicing preserves both list iterators
    // and the backing storage of the immutable keys used by the index.
    using Queue=std::list<Entry>;
    Queue pages[Raster+1];
    std::unordered_map<std::string_view,Queue::iterator> index;
    std::unordered_map<std::string,std::shared_ptr<Flight>> active;
    size_t used=0;
    static constexpr size_t budget=96u<<20;

    Buffer find(const std::string& key,Priority priority) {
        auto hit=index.find(key);
        if (hit==index.end()) return {};
        auto it=hit->second;
        const auto prior=it->priority;
        it->priority=std::max(prior,priority);
        auto& dest=pages[it->priority];
        dest.splice(dest.begin(),pages[prior],it);
        return it->pixels;
    }

    void admit(const std::string& key,const Buffer& pixels,Priority priority) {
        if (!pixels || pixels->size()>budget) return;
        while (used+pixels->size()>budget || index.size()>=1024) {
            int tier=Upload;
            while (tier<=priority && pages[tier].empty()) ++tier;
            if (tier>priority) return;
            const auto& victim=pages[tier].back();
            used-=victim.pixels->size();
            index.erase(victim.key);
            pages[tier].pop_back();
        }
        auto& dest=pages[priority];
        dest.push_front({key,pixels,priority});
        try {
            index.emplace(dest.front().key,dest.begin());
        } catch (...) {
            dest.pop_front();
            throw;
        }
        used+=pixels->size();
    }
};
DecodedCache& decoded() { static DecodedCache cache; return cache; }
}

std::shared_ptr<const std::vector<uint8_t>> TexturePage::findCell(
        unsigned x,unsigned y,unsigned w,unsigned h,size_t& offset) const {
    if (!filterCells || transfer) return {};
    for (const auto& r:filterCells->rects) {
        if (r.x!=x || r.y!=y || r.w!=w || r.h!=h) continue;
        auto& cache=decoded();
        std::lock_guard<std::mutex> lock(cache.guard);
        auto result=cache.find(filterCells->key,DecodedCache::Raster);
        if (result && result->size()==filterCells->bytes) {
            offset=r.offset;
            return result;
        }
        break;
    }
    return {};
}

std::shared_ptr<const std::vector<uint8_t>> TexturePage::read(Use use) const {
    if (transfer) return {};
    auto& cache=decoded();
    const auto priority=use!=Use::Upload ? DecodedCache::Raster : filtered ? DecodedCache::Filter : DecodedCache::Upload;
    std::unique_lock<std::mutex> lock(cache.guard);
    if (auto hit=cache.find(key,priority)) return hit;
    if (use==Use::CachedRaster) return {};
    // Only wait for this exact page, never a different atlas in a hash bucket.
    // The flight pins its result for concurrent readers even if it is not
    // admitted to the CPU cache. Failed decodes remain retryable.
    if (auto it=cache.active.find(key); it!=cache.active.end()) {
        auto flight=it->second;
        flight->priority=std::max(flight->priority,priority);
        flight->ready.wait(lock,[&]{return flight->done;});
        return flight->result;
    }
    auto flight=std::make_shared<DecodedCache::Flight>();
    flight->priority=priority;
    cache.active.emplace(key,flight);
    lock.unlock();
    auto decode=[&]() -> Buffer {
        auto memory=residentFile();
        std::vector<uint8_t> packed;
        const uint8_t* src=memory ? memory->data()+offset : nullptr;
        // A reimport may replace a file under the same pack ID. Never use a
        // stale page, even while other domains are reading the old snapshot.
        if (!src || atlas::checksum(src,bytes)!=checksum) {
            std::ifstream file(path,std::ios::binary);
            packed.resize(bytes);
            if (!file.seekg(offset).read((char*)packed.data(),bytes) ||
                atlas::checksum(packed.data(),packed.size())!=checksum) return {};
            src=packed.data();
        }
        auto pixels=std::make_shared<std::vector<uint8_t>>(size_t(width)*height*4);
        DECOMPRESSOR_HANDLE decoder=nullptr;
        if (!CreateDecompressor(COMPRESS_ALGORITHM_XPRESS_HUFF,nullptr,&decoder)) return {};
        SIZE_T actual=0;
        bool ok=Decompress(decoder,const_cast<uint8_t*>(src),bytes,pixels->data(),pixels->size(),&actual)!=FALSE;
        CloseDecompressor(decoder);
        if (!ok || actual!=pixels->size()) return {};
        return pixels;
    };
    auto finish=[&] {
        flight->done=true;
        cache.active.erase(key);
        lock.unlock();
        flight->ready.notify_all();
    };
    try {
        auto pixels=decode();
        Buffer cells;
        if (pixels && filterCells) cells=filterCells->extract(*this,*pixels);
        lock.lock();
        if (cells && !cache.find(filterCells->key,DecodedCache::SmallFilter))
            cache.admit(filterCells->key,cells,DecodedCache::SmallFilter);
        cache.admit(key,pixels,flight->priority);
        flight->result=pixels;
        finish();
        return pixels;
    } catch (...) {
        if (!lock.owns_lock()) lock.lock();
        finish();
        throw;
    }
}
} // namespace bvn
