// Offline packing. No rescaling, quantization, color adjustments or rotation.
#define NOMINMAX
#include <windows.h>
#include <wincodec.h>
#include <compressapi.h>
#include "bvn/texture_coverage.hpp"
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <set>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <map>
#include <tuple>
#include "bvn/gfx.hpp"
#include "bvn/json.hpp"
using namespace bvn;
using namespace bvn::atlas;
using Microsoft::WRL::ComPtr;
namespace fs=std::filesystem;

static ComPtr<IWICImagingFactory> wic;
static bool pixels(const fs::path& path,unsigned w,unsigned h,std::vector<uint8_t>& rgba) {
    std::vector<uint8_t> bundled;
    ComPtr<IWICStream> source;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> conv;
    UINT width=0,height=0;
    if (readBundledTexture(path.generic_u8string(),bundled)) {
        if (FAILED(wic->CreateStream(&source)) ||
            FAILED(source->InitializeFromMemory(bundled.data(),UINT(bundled.size()))) ||
            FAILED(wic->CreateDecoderFromStream(source.Get(),nullptr,WICDecodeMetadataCacheOnDemand,&decoder)))
            return false;
    } else if (FAILED(wic->CreateDecoderFromFilename(path.c_str(),nullptr,GENERIC_READ,
                       WICDecodeMetadataCacheOnDemand,&decoder))) return false;
    if (FAILED(decoder->GetFrame(0,&frame)) ||
        FAILED(frame->GetSize(&width,&height)) || w!=width || h!=height ||
        FAILED(wic->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(frame.Get(),GUID_WICPixelFormat32bppRGBA,WICBitmapDitherTypeNone,
                                nullptr,0,WICBitmapPaletteTypeCustom))) return false;
    rgba.resize(size_t(w)*h*4);
    return SUCCEEDED(conv->CopyPixels(nullptr,w*4,UINT(rgba.size()),rgba.data()));
}

struct Item {
    unsigned symbol,bitmap;
    const GfxShape* shape;
};
struct Unique {
    std::vector<Item> sources;
    std::vector<uint8_t> rgba;
};

static TransparentMargins findMargins(const std::vector<uint8_t>& rgba,unsigned w,unsigned h) {
    unsigned l=w,r=0,t=h,b=0;
    for (unsigned y=0;y<h;++y) {
        auto p=rgba.data()+size_t(y)*w*4;
        for (unsigned x=0;x<w;++x) {
            if (!p[4*x+3]) continue;
            l=std::min(l,x); r=std::max(r,x+1); t=std::min(t,y); b=y+1;
        }
    }
    if (!b) return {uint16_t(w),uint16_t(h),0,0};
    // Keep an extra transparent texel for the bilinear footprint.
    auto margin=[](unsigned n){return uint16_t(n ? n-1 : 0);};
    return {margin(l),margin(t),margin(w-r),margin(h-b)};
}

struct Layout {
    static constexpr unsigned limit=1536;
    static constexpr unsigned singleLimit=4096;
    static bool supported(const GfxShape& shape) {
        return shape.w>0 && shape.h>0 && shape.w<=int(singleLimit)-2 && shape.h<=int(singleLimit)-2;
    }
    unsigned x=0,y=0,row=0,width=0,height=0;
    std::vector<std::pair<Region,const Unique*>> images;
    bool place(const Unique& data,unsigned index) {
        auto& item=data.sources.front();
        unsigned w=item.shape->w+2,h=item.shape->h+2;
        if (w>limit || h>limit) {
            if (!images.empty() || w>singleLimit || h>singleLimit) return false;
            images.push_back({{item.symbol,item.bitmap,index,1,1,w-2,h-2,{}},&data});
            width=w; height=h; y=limit;
            return true;
        }
        if (x+w>limit) { y+=row; x=0; row=0; }
        if (y+h>limit) return false;
        images.push_back({{item.symbol,item.bitmap,index,x+1,y+1,w-2,h-2,{}},&data});
        row=std::max(row,h);
        width=std::max(width,x+w);
        height=std::max(height,y+h);
        x+=w;
        return true;
    }
};
static bool build(const fs::path& src) {
    auto json=readTextFile(src.generic_string());
    GfxPack pack;
    if (!pack.load(src.generic_string(),true)) return false;
    std::vector<Item> items;
    for (unsigned bitmap:{0u,1u}) {
        for (auto& [id,s]:bitmap?pack.bitmaps:pack.shapes) {
            if (!Layout::supported(s)) continue;
            items.push_back({unsigned(id),bitmap,&s});
        }
    }
    if (items.empty()) return true;
    std::stable_sort(items.begin(),items.end(),[](const auto& a,const auto& b) {
        if (a.bitmap!=b.bitmap) return a.bitmap<b.bitmap;
        return a.shape->h>b.shape->h;
    });
    // A bitmap and the shapes referring to it often contain the same RGBA.
    // Use the checksum only as an index. Compare every byte before sharing.
    std::vector<Unique> unique;
    std::map<std::tuple<int,int,uint32_t>,std::vector<size_t>> candidates;
    // Several mod fighters exceed 2 GiB at their original RGBA dimensions.
    // Bound the retained working set, re-decoding a PNG on demand for an
    // equality check or when its packed page is emitted.
    constexpr size_t maxStored=128u<<20;
    size_t retained=0;
    std::vector<uint8_t> raw, scratch;
    auto load=[&](const Unique& data)->const std::vector<uint8_t>* {
        if (!data.rgba.empty()) return &data.rgba;
        const auto& shape=*data.sources.front().shape;
        if (!pixels(fs::u8path(pack.dir)/fs::u8path(shape.tex),shape.w,shape.h,scratch)) return nullptr;
        return &scratch;
    };
    for (auto& item:items) {
        auto& shape=*item.shape;
        auto path=fs::u8path(pack.dir)/fs::u8path(shape.tex);
        if (!pixels(path,shape.w,shape.h,raw)) {
            fprintf(stderr,"decode or dimension mismatch %s\n",path.string().c_str());
            return false;
        }
        auto& group=candidates[{shape.w,shape.h,atlas::checksum(raw.data(),raw.size())}];
        size_t match=unique.size();
        for (size_t index:group) {
            const auto* previous=load(unique[index]);
            if (!previous) return false;
            if (*previous==raw) {match=index; break;}
        }
        if (match!=unique.size()) unique[match].sources.push_back(item);
        else {
            group.push_back(unique.size());
            if (retained+raw.capacity()<=maxStored) {
                retained+=raw.capacity();
                unique.push_back({{item},std::move(raw)});
            } else unique.push_back({{item},{}});
        }
    }
    std::vector<Layout> layouts(1);
    for (auto& item:unique) {
        if (layouts.back().place(item,unsigned(layouts.size()-1))) continue;
        layouts.emplace_back();
        if (!layouts.back().place(item,unsigned(layouts.size()-1))) return false;
    }
    std::vector<Page> pages;
    std::vector<Region> regions;
    CoverageList masks;
    auto final=atlas::path(pack.id);
    fs::create_directories(fs::path(final).parent_path());
    auto temporary=final+"."+std::to_string(GetCurrentProcessId())+".tmp";
    struct Cleanup {
        fs::path path;
        ~Cleanup() {std::error_code error; fs::remove(path,error);}
    } cleanup{temporary};
    std::ofstream file(temporary,std::ios::binary|std::ios::trunc);
    Header header{atlas::magic,atlas::version,atlas::checksum(json.data(),json.size()),
                  unsigned(items.size()),unsigned(layouts.size())};
    file.seekp(sizeof header+items.size()*sizeof(Region)+layouts.size()*sizeof(Page));
    size_t texels=0,coverage=0;
    for (auto& page:layouts) {
        size_t stride=page.width*4;
        std::vector<uint8_t> buffer(stride*page.height);
        for (auto& [r,data]:page.images) {
            auto* source=load(*data);
            if (!source) return false;
            auto& src=*source;
            auto& t=r.trim;
            t=findMargins(src,r.w,r.h);
            auto mask=analyzeAlpha(src.data(),r.w,r.h,size_t(r.w)*4);
            texels+=size_t(r.w)*r.h;
            coverage+=size_t(r.w-t.left-t.right)*(r.h-t.top-t.bottom);
            for (unsigned j=0;j<r.h;++j) {
                auto out=buffer.data()+stride*(r.y+j)+4*r.x;
                memcpy(out,src.data()+r.w*j*4,r.w*4);
                memcpy(out-4,out,4);
                memcpy(out+4*r.w,out+4*r.w-4,4);
            }
            auto top=buffer.data()+stride*r.y+4*r.x-4;
            memcpy(top-stride,top,(r.w+2)*4);
            memcpy(top+stride*r.h,top+stride*(r.h-1),(r.w+2)*4);
            for (auto& item:data->sources) {
                r.symbol=item.symbol;
                r.bitmap=item.bitmap;
                regions.push_back(r);
                masks.push_back(mask);
            }
        }
        auto packed=atlas::compress(buffer);
        if (packed.empty() || file.tellp()<0 ||
            uint64_t(file.tellp())+packed.size()>UINT32_MAX) return false;
        pages.push_back({page.width,page.height,unsigned(packed.size()),unsigned(file.tellp()),
                         atlas::checksum(packed.data(),packed.size())});
        file.write((const char*)packed.data(),packed.size());
    }
    auto size=file.tellp();
    file.seekp(0);
    file.write((const char*)&header,sizeof header);
    file.write((const char*)regions.data(),regions.size()*sizeof(Region));
    file.write((const char*)pages.data(),pages.size()*sizeof(Page));
    file.close();
    if (!file) return false;
    fs::rename(temporary,final);
    // Coverage is an optional acceleration index. The atlas is usable
    // independently, including on older players.
    if (!saveCoverage(final,header,regions,pages,masks))
        fprintf(stderr,"coverage unavailable %s\n",pack.id.c_str());
    // Read the just-written file through the engine, including its index,
    // bounds, checksums and decoder. Reject unusable pages during the build.
    if (!atlas::open(pack,json)) return false;
    std::set<std::string> checked;
    for (auto& item:items) {
        auto& page=item.shape->region.page;
        if (!page || (checked.insert(page->key).second && !page->read())) return false;
    }
    printf("pack=%s regions=%zu pages=%zu bytes=%lld unique=%zu texels=%zu coverage=%zu\n",
           pack.id.c_str(),regions.size(),pages.size(),(long long)size,unique.size(),texels,coverage);
    return true;
}
// Upgrade an existing atlas in one sequential pass. Never unpack it to
// individual image files or rewrite the original BVT. Limit scratch storage
// to one compressed page and one RGBA buffer even for multi-GiB libraries.
static bool indexCoverage(const std::string& id) {
    const auto archive=atlas::path(id);
    std::ifstream file(fs::u8path(archive),std::ios::binary|std::ios::ate);
    if (!file) return false;
    const auto size=file.tellg();
    file.seekg(0);
    Header header{};
    if (!file.read(reinterpret_cast<char*>(&header),sizeof header) || header.magic!=atlas::magic ||
        header.version!=atlas::version || !header.regions || header.regions>131072 ||
        !header.pages || header.pages>4096) return false;
    std::vector<Region> regions(header.regions);
    std::vector<Page> pages(header.pages);
    if (!file.read(reinterpret_cast<char*>(regions.data()),regions.size()*sizeof(Region)) ||
        !file.read(reinterpret_cast<char*>(pages.data()),pages.size()*sizeof(Page))) return false;
    std::streamoff start=file.tellg();
    std::vector<std::vector<size_t>> members(pages.size());
    for (auto& p:pages) {
        if (!p.width || !p.height || p.width>4096 || p.height>4096 || !p.bytes ||
            p.bytes>80u*1024*1024 || p.offset!=start || start+p.bytes>size) return false;
        start+=p.bytes;
    }
    if (start!=size) return false;
    for (size_t i=0;i<regions.size();++i) {
        const auto& r=regions[i];
        if (r.page>=pages.size() || r.bitmap>1 || !r.x || !r.y || !r.w || !r.h ||
            uint64_t(r.x)+r.w>=pages[r.page].width || uint64_t(r.y)+r.h>=pages[r.page].height) return false;
        members[r.page].push_back(i);
    }
    if (readCoverage(archive,header,regions,pages)) {
        printf("current=%s regions=%u\n",id.c_str(),header.regions);
        return true;
    }
    CoverageList masks(regions.size());
    std::vector<uint8_t> compressed,rgba;
    struct Decoder {
        DECOMPRESSOR_HANDLE handle=nullptr;
        ~Decoder(){ if (handle) CloseDecompressor(handle); }
    } decoder;
    if (!CreateDecompressor(COMPRESS_ALGORITHM_XPRESS_HUFF,nullptr,&decoder.handle)) return false;
    uint64_t bytes=0;
    for (size_t i=0;i<pages.size();++i) {
        const auto& p=pages[i];
        compressed.resize(p.bytes);
        if (!file.read(reinterpret_cast<char*>(compressed.data()),p.bytes) ||
            atlas::checksum(compressed.data(),p.bytes)!=p.checksum) return false;
        rgba.resize(size_t(p.width)*p.height*4);
        bytes+=rgba.size();
        SIZE_T written=0;
        if (!Decompress(decoder.handle,compressed.data(),p.bytes,rgba.data(),rgba.size(),&written) ||
            written!=rgba.size()) return false;
        std::map<std::array<unsigned,4>,size_t> aliases;
        for (auto k:members[i]) {
            const auto& r=regions[k];
            auto cell=aliases.emplace(std::array<unsigned,4>{r.x,r.y,r.w,r.h},k);
            if (!cell.second) masks[k]=masks[cell.first->second];
            else masks[k]=analyzeAlpha(rgba.data()+4*(size_t(r.y)*p.width+r.x),r.w,r.h,4*p.width);
        }
    }
    if (!saveCoverage(archive,header,regions,pages,masks) ||
        !readCoverage(archive,header,regions,pages)) return false;
    printf("indexed=%s regions=%u pages=%u bytes=%llu\n",id.c_str(),header.regions,header.pages,
           (unsigned long long)bytes);
    return true;
}

int main(int argc,char** argv) {
    setvbuf(stdout,nullptr,_IONBF,0);
    if (argc>1 && std::string(argv[1])=="--coverage") {
        if (argc<3) return 2;
        int failed=0;
        for (int i=2;i<argc;++i) {
            const std::string id=argv[i];
            if (id.empty() || id.size()>128 || id.find_first_not_of(
                "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-")!=std::string::npos) return 2;
            try {
                if (indexCoverage(id)) continue;
            } catch (const std::exception& e) {
                fprintf(stderr,"coverage error %s\n",e.what());
            }
            fprintf(stderr,"FAIL %s\n",id.c_str());
            ++failed;
        }
        printf("checked=%d failed=%d\n",argc-2,failed);
        return failed?1:0;
    }
    CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&wic)))) return 2;
    std::vector<fs::path> jobs;
    if (argc>1 && std::string(argv[1])=="--mods") {
        if (argc<3) return 2;
        for (int i=2;i<argc;++i) {
            std::string id=argv[i];
            if (id.size()!=28 || id.rfind("mod_",0)!=0 ||
                id.find_first_not_of("0123456789abcdef",4)!=std::string::npos) return 2;
            jobs.emplace_back("data/mod_cache/gfxpack/gfxpack_"+id+".json");
        }
    } else if (argc>1) {
        for (int i=1;i<argc;++i) jobs.emplace_back("data/gfxpack/gfxpack_"+std::string(argv[i])+".json");
    } else {
        for (auto& f:fs::directory_iterator("data/gfxpack")) {
            if (f.path().extension()==".json" && f.path().filename().string().rfind("gfxpack_",0)==0)
                jobs.push_back(f.path());
        }
    }
    fs::create_directories(fs::path(atlas::path("sample")).parent_path());
    int failed=0;
    for (auto& p:jobs) {
        try {
            if (build(p)) continue;
        } catch (const std::exception& e) {
            fprintf(stderr,"packing exception %s\n",e.what());
        }
        fprintf(stderr,"FAIL %s\n",p.string().c_str());
        ++failed;
    }
    printf("checked=%zu failed=%d\n",jobs.size(),failed);
    wic.Reset();
    CoUninitialize();
    return failed?1:0;
}
