// BitmapData remains a list of immutable drawing commands until a pixel operation
// needs the composed image. No GPU readback or per-frame CPU filter passes.
#include "flash_pixels.hpp"
#include "display/flash_projection.hpp"
#include "flash_pixel_workers.hpp"
#include "bvn/texture_cache.hpp"
#include "flash_filters.hpp"
#include "render/blend.hpp"
#include "flash_canvas.hpp"
#include "flash/flash_api.hpp"
#include "io/load_profile.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <zlib.h>

namespace bvn {
namespace {
using Surface = DisplayList::Surface;
using Pixels = std::shared_ptr<Raster>;
constexpr size_t maxPixels = 4 * 1024 * 1024;
// A materialized BitmapData can exceed the transient filter-layer budget.
// Bound its single RGBA plane separately, including for 4K documents.
constexpr size_t bitmapPixels = 16 * 1024 * 1024;
float value(uint64_t obj, const char* key, float fallback = 0) {
    if (as3rt_tag_of(obj) != 7) return fallback;
    auto v = as3rt_get_prop(obj, key);
    if (as3rt_tag_of(v) == 5 || as3rt_tag_of(v) == 4) return fallback;
    double x = as3rt_to_number(v);
    return std::isfinite(x) ? float(x) : fallback;
}
int coord(uint64_t obj, const char* key) { return int(std::clamp(value(obj,key), -65536.f, 65536.f)); }
uint8_t channel(float x) { return uint8_t(std::clamp(x + .5f, 0.f, 255.f)); }
void put(uint8_t* p, uint32_t argb) {
    p[0] = uint8_t(argb >> 16); p[1] = uint8_t(argb >> 8); p[2] = uint8_t(argb); p[3] = uint8_t(argb >> 24);
}
Pixels allocate(int w, int h,size_t limit=maxPixels) {
    if (w < 1 || h < 1 || w > 32767 || h > 32767 || size_t(w) * h > limit) return {};
    auto r = std::make_shared<Raster>();
    r->width = w; r->height = h;
    r->rgba.resize(size_t(w) * h * 4);
    return r;
}
void replace(Surface& s, Pixels image) {
    s.readCache.reset();
    s.layers.clear();
    if (!image) return;
    DlLeaf leaf;
    leaf.raster = std::move(image);
    leaf.imageWidth = s.width; leaf.imageHeight = s.height;
    s.layers.push_back(std::move(leaf));
}
Pixels decode(const std::string& path, const std::vector<uint8_t>* bytes) {
    auto& wic = drawingContext().wic;
    if (!wic) return {};
    std::vector<uint8_t> bundled;
    if (!bytes && readBundledTexture(path,bundled)) bytes=&bundled;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICStream> stream;
    if (bytes) {
        if (bytes->empty() || bytes->size() > UINT32_MAX || FAILED(wic->CreateStream(&stream)) ||
            FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(bytes->data()), DWORD(bytes->size()))) ||
            FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder))) return {};
    } else if (FAILED(wic->CreateDecoderFromFilename(std::filesystem::u8path(path).c_str(), nullptr, GENERIC_READ,
                WICDecodeMetadataCacheOnLoad, &decoder))) return {};
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> conv;
    UINT w = 0, h = 0;
    if (FAILED(decoder->GetFrame(0, &frame)) || FAILED(wic->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                nullptr, 0.0, WICBitmapPaletteTypeCustom)) || FAILED(conv->GetSize(&w, &h))) return {};
    auto r = allocate(w,h);
    if (!r || FAILED(conv->CopyPixels(nullptr, w * 4, UINT(r->rgba.size()), r->rgba.data()))) return {};
    return r;
}
// A view keeps the decoded page alive through the whole draw. Comparing a
// small subregion of an atlas doesn't copy the other pixels to a temporary.
struct PixelView {
    std::shared_ptr<const void> owner;
    const uint8_t* pixels=nullptr;
    unsigned width=0,height=0,stride=0;
    const uint8_t* row(unsigned y) const { return pixels+size_t(y)*stride; }
};
PixelView view(std::shared_ptr<const Raster> source) {
    if (!source || !source->resolve()) return {};
    return {source,source->rgba.data(),source->width,source->height,4*source->width};
}
PixelView sourceImage(const DlLeaf& leaf, RtBounds& b, bool boundsOnly=false) {
    b = {0,0,leaf.imageWidth,leaf.imageHeight,true};
    if (boundsOnly && (leaf.imageWidth || leaf.raster || leaf.image)) return {};
    if (leaf.raster) return view(leaf.raster);
    if (leaf.image) return view(decode({}, leaf.image.get()));
    if (!DisplayList::g_active) return {};
    auto& dl = *DisplayList::g_active;
    auto pack = dl.graphicsPack(leaf.gfxpackId);
    if (pack) {
        auto sh = pack->shape(leaf.charId);
        auto bi = pack->bitmaps.find(leaf.charId);
        if (!sh && bi != pack->bitmaps.end()) sh = &bi->second;
        if (sh) {
            if (!leaf.imageWidth) b = {sh->bx, sh->by, sh->bx + sh->bw, sh->by + sh->bh, true};
            if (boundsOnly) return {};
            if (const auto& page=sh->region.page) {
                LoadProfile timing;
                if (page->filterCells) {
                    size_t offset=0;
                    if (auto cells=page->findCell(sh->region.x,sh->region.y,sh->w,sh->h,offset)) {
                        static const bool trace=std::getenv("BVN_TEXTURE_TRACE")!=nullptr;
                        if (trace) std::printf("[filter-cell] symbol=%d size=%dx%d page=%s\n",
                                              leaf.charId,sh->w,sh->h,page->key.c_str());
                        return {cells,cells->data()+offset,unsigned(sh->w),unsigned(sh->h),4u*sh->w};
                    }
                }
                // A 40px hit-test or BitmapData pixel may share an atlas
                // with hundreds of sprites. On a cold, sparse CPU read use
                // that one lossless source instead of inflating a whole sheet.
                const bool tiny=uint64_t(sh->w)*sh->h*32 < uint64_t(page->width)*page->height &&
                                !sh->tex.empty() && !page->filtered;
                auto pixels=page->read(tiny ? TexturePage::Use::CachedRaster : TexturePage::Use::Raster);
                // Never reopen the individual PNG on a slow volume when
                // the verified atlas is already available in memory.
                if (!pixels && tiny && page->residentFile()) pixels=page->read();
                if (!pixels && tiny) {
                    auto source=decode(pack->dir+"/"+sh->tex,nullptr);
                    if (source && source->width==sh->w && source->height==sh->h) {
                        if (auto ms=timing.lap();ms>1.)
                            std::printf("[raster] symbol=%d source=%s/%s size=%dx%d read=%.2f ms\n",
                                        leaf.charId,pack->dir.c_str(),sh->tex.c_str(),sh->w,sh->h,ms);
                        return view(std::move(source));
                    }
                    pixels=page->read();
                }
                if (pixels) {
                    if (auto ms=timing.lap();ms>1.)
                        printf("[raster] symbol=%d page=%s read=%.2f ms\n",leaf.charId,page->key.c_str(),ms);
                    size_t offset=size_t(sh->region.y)*page->width+sh->region.x;
                    return {pixels,pixels->data()+4*offset,unsigned(sh->w),unsigned(sh->h),4*page->width};
                }
            }
            return view(decode(pack->dir + "/" + sh->tex, nullptr));
        }
    }
    auto mv = dl.movie(leaf.movieId);
    if (mv && mv->timeline && mv->timeline->jpegImages.count(leaf.charId)) {
        if (!leaf.imageWidth) b = mv->timeline->boundsOf(leaf.charId);
        if (boundsOnly) return {};
        return view(decode({}, mv->timeline->jpegImages.at(leaf.charId).get()));
    }
    return {};
}
// AIR composites premultiplied bytes. Applying opacity to straight RGBA
// and premultiplying afterwards loses one or more counts on each pass.
static inline int scaledPremul(int c,int a,int scale) {
    return ((c*a+127)/255*scale)>>8;
}

static inline int blendPremul(int mode,int u,int v,int b,int a) {
    switch (mode) {
    case Normal: return v+((u*(256-a))>>8);
    case Alpha: return u*a/255;
    case Erase: return u*(255-a)/255;
    case Add: return std::min(255,u+v);
    case Subtract: return std::max(0,u-v);
    case Invert: return (a*(255-u)+(255-a)*u)/255;
    case Screen: return (255*(u+v)-u*v)/255;
    case Multiply: return (u*(255-a)+v*(255-b)+u*v)/255;
    case Lighten: return (255*(u+v)-std::min(u*a,v*b))/255;
    case Darken: return (255*(u+v)-std::max(u*a,v*b))/255;
    case Difference: return (255*(u+v)-2*std::min(u*a,v*b))/255;
    case Overlay: case HardLight: {
        // The reflected branch rounds down at exact multiples of 255.
        const bool low = mode==Overlay ? u*2<=b : v*2<=a;
        int mix=low ? 2*u*v : a*b-2*(b-u)*(a-v)-1;
        return (u*(255-a)+v*(255-b)+mix)/255;
    }
    default: return v+((u*(256-a))>>8);
    }
}

static inline void composite(uint8_t* dst,const uint8_t* src,int mode,int scale=256) {
    const int a=(src[3]*scale)>>8,b=dst[3];
    if (!a && mode!=Alpha && mode!=Overlay) return;
    if ((mode==Normal && a==255 && scale==256) ||
        (!b && scale==256 && (mode==Normal || mode==Multiply || mode==Screen))) {
        std::memcpy(dst,src,4);
        return;
    }
    const int opacity=mode==Alpha || mode==Erase || mode==Normal ? blendPremul(mode,b,a,b,a)
        : mode==Add || mode==Subtract ? std::min(255,a+b) : a+b*(255-a)/255;
    if (!opacity) { std::memset(dst,0,4); return; }
    for (int k=0;k<3;++k) {
        int u=(dst[k]*b+127)/255, v=scaledPremul(src[k],src[3],scale);
        int c=blendPremul(mode,u,v,b,a);
        // Store straight bytes that round-trip back to the blended premul.
        dst[k]=uint8_t(opacity==255 ? c : std::min(255,(c*255+opacity/2)/opacity));
    }
    dst[3]=uint8_t(opacity);
}

void matrixPixel(uint8_t* pixel, const float* matrix) {
    uint8_t v[4];
    std::memcpy(v, pixel, 4);
    for (int k = 0; k < 4; ++k) {
        auto m = matrix + 5*k;
        pixel[k] = channel(m[0]*v[0]+m[1]*v[1]+m[2]*v[2]+m[3]*v[3]+m[4]);
    }
}
// Interpolate premultiplied channels. Straight-RGB interpolation introduces
// dark fringes on transparent edges, especially on the white attack flashes.
void sampleRgba(const PixelView& src,float u,float v,bool smooth,float coverage,uint8_t* out) {
    auto at=[&](int x,int y) {
        return src.row(std::clamp(y,0,int(src.height)-1))+4*std::clamp(x,0,int(src.width)-1);
    };
    float px=u*src.width,py=v*src.height;
    if (!smooth && coverage==1) {
        std::memcpy(out,at(int(px),int(py)),4);
        return;
    }
    int x=int(std::floor(px-.5f)),y=int(std::floor(py-.5f));
    float fx=px-.5f-x,fy=py-.5f-y;
    if (!smooth) { x=int(px); y=int(py); fx=fy=0; }
    auto a=at(x,y),b=at(x+1,y),c=at(x,y+1),d=at(x+1,y+1);
    for (int k=3;k>=0;--k) {
        auto get=[&](const uint8_t* p){return k==3 ? int(p[3]) : (p[k]*p[3]+127)/255;};
        float line0=get(a)*(1-fx)+get(b)*fx,line1=get(c)*(1-fx)+get(d)*fx;
        int value=int(std::floor((line0*(1-fy)+line1*fy)*coverage+.0001f));
        if (k==3) out[3]=uint8_t(std::clamp(value,0,255));
        else out[k]=out[3] ? uint8_t(std::min(255,(value*255+out[3]/2)/out[3])) : 0;
    }
}
// AIR reduces even-sized smooth bitmaps in 2x2 blocks while both axes
// shrink by at least two. Average premultiplied bytes, then expose straight
// RGBA like other PixelViews. Only the current and next levels are live.
static int premulByte(const uint8_t* p,int k) {
    return k==3 ? p[3] : (p[k]*p[3]+127)/255;
}
static void storePremul(uint8_t* out,const int color[4],bool premultiplied) {
    const int a=color[3];
    out[3]=uint8_t(a);
    for (int k=0;k<3;++k)
        out[k]=uint8_t(premultiplied || !a ? color[k] :
            std::min(255,(color[k]*255+a/2)/a));
}
// A bounded decode for SWFs loaded without a matching texture in the
// graphics pack. Share this immutable source, never the AS3 BitmapData.
static bool expandPixels(const uint8_t* src,size_t size,std::vector<uint8_t>& dst) {
    if (!size || size>UINT32_MAX || dst.empty() || dst.size()>UINT32_MAX) return false;
    z_stream z{};
    z.next_in=const_cast<Bytef*>(src);
    z.avail_in=uInt(size);
    z.next_out=dst.data();
    z.avail_out=uInt(dst.size());
    if (inflateInit(&z)!=Z_OK) return false;
    const bool done=inflate(&z,Z_FINISH)==Z_STREAM_END;
    inflateEnd(&z);
    if (!done) return false;
    dst.resize(z.total_out);
    return true;
}

static std::vector<uint8_t> decodeEmbedded(unsigned tag,const std::vector<uint8_t>& bytes,
                                          unsigned width,unsigned height) {
    const size_t count=size_t(width)*height;
    if (!width || !height || count>maxPixels || bytes.size()<5) return {};
    if (tag==35 || tag==90) {
        size_t start=tag==35 ? 4 : 6;
        uint32_t off=0;
        for (int i=0;i<4;++i) off|=uint32_t(bytes[i])<<(i*8);
        const size_t end=off ? 4+size_t(off) : bytes.size();
        if (start>=end || end>bytes.size()) return {};
        if (end-start>=2 && bytes[start]==0xff && bytes[start+1]==0xd9) start+=2;
        std::vector<uint8_t> encoded(bytes.begin()+start,bytes.begin()+end);
        auto image=decode({},&encoded);
        if (!image || image->width!=width || image->height!=height) return {};
        if (end<bytes.size()) {
            std::vector<uint8_t> alpha(count);
            if (!expandPixels(bytes.data()+end,bytes.size()-end,alpha)) return {};
            if (alpha.empty() && !encoded.empty() && (encoded[0]==0x89 || encoded[0]=='G'))
                return std::move(image->rgba);
            if (alpha.size()!=count) return {};
            for (size_t i=0;i<count;++i) {
                auto* pixel=image->rgba.data()+4*i;
                const int channels[]{pixel[0],pixel[1],pixel[2],alpha[i]};
                storePremul(pixel,channels,false);
            }
        }
        return std::move(image->rgba);
    }
    const unsigned format=bytes[0];
    const bool alpha=tag==36;
    if ((tag!=20 && tag!=36) || (format!=3 && format!=4 && format!=5) ||
        (alpha && format==4)) return {};
    const unsigned bpp=1u<<(format-3);
    const unsigned stride=(bpp*width+3)&~3u;
    const unsigned entry=alpha ? 4 : 3;
    const size_t start=format==3 ? 6 : 5;
    if (start>=bytes.size()) return {};
    const size_t rows=size_t(stride)*height;
    // Some authoring tools write an incorrect last palette index. Treat
    // the decompressed, padded row size as authoritative, like swf_gfx.
    std::vector<uint8_t> raw(rows+(format==3 ? 256*entry : 0));
    if (!expandPixels(bytes.data()+start,bytes.size()-start,raw) || raw.size()<rows) return {};
    const auto table=raw.size()-rows;
    bool straight=false;
    if (format==3) {
        if (!table || table%entry) return {};
        if (alpha) for (size_t i=0;i<table;i+=4) {
            auto* p=raw.data()+i;
            if (p[3] && std::max({p[0],p[1],p[2]})>p[3]) straight=true;
        }
    }
    std::vector<uint8_t> rgba(4*count);
    for (unsigned y=0;y<height;++y) {
        auto* src=raw.data()+table+stride*y;
        auto* dst=rgba.data()+4*width*y;
        for (unsigned x=0;x<width;++x,src+=bpp,dst+=4) {
            if (format==3) {
                const auto index=src[0]*entry;
                const auto* p=raw.data()+(index<table ? index : 0);
                const int channels[]{p[0],p[1],p[2],alpha ? p[3] : 255};
                storePremul(dst,channels,straight);
            } else if (format==4) {
                // AIR expands network-order RGB555 with a legacy lookup
                // table. The duplicate values at 12 and 28 are intentional.
                constexpr uint8_t expand[]{0,15,23,31,39,47,55,63,71,79,87,95,95,111,119,127,135,143,151,159,167,175,183,191,199,207,215,223,223,239,247,255};
                const unsigned rgb=unsigned(src[0])*256+src[1];
                for (int k=0;k<3;++k) dst[k]=expand[(rgb>>(10-5*k))&31];
                dst[3]=255;
            } else {
                const int channels[]{src[1],src[2],src[3],alpha ? src[0] : 255};
                storePremul(dst,channels,false);
            }
        }
    }
    return rgba;
}

static bool reduceBitmap(PixelView& src) {
    auto image=allocate(src.width/2,src.height/2);
    if (!image) return false;
    auto* dst=image->rgba.data();
    for (unsigned y=0;y<src.height;y+=2) {
        auto first=src.row(y),second=src.row(y+1);
        for (unsigned x=0;x<src.width;x+=2,first+=8,second+=8,dst+=4) {
            int color[4];
            for (int k=0;k<4;++k)
                color[k]=(premulByte(first,k)+premulByte(first+4,k)
                         +premulByte(second,k)+premulByte(second+4,k))/4;
            storePremul(dst,color,false);
        }
    }
    src=view(std::move(image));
    return true;
}

// Smooth minification uses a clipped area sample at the border and the
// ordinary bilinear sampler in the interior. The footprint extends from
// the inverse-mapped pixel centre in increasing source coordinates, even
// if the sprite is reflected.
struct BitmapReduction {
    double sx=0,sy=0,x0=0,y0=0;
    void prepare(PixelView& src,const DlLeaf& leaf,const RtBounds& box) {
        const auto& m=leaf.world;
        if (leaf.sampling!=DlLeaf::Sampling::Linear || m.b || m.c ||
            leaf.u0 || leaf.v0 || leaf.u1!=1 || leaf.v1!=1) return;
        double a=src.width/(double(m.a)*box.width());
        double b=src.height/(double(m.d)*box.height());
        while (std::abs(a)>=2 && std::abs(b)>=2 && !(src.width&1) && !(src.height&1)) {
            if (!reduceBitmap(src)) return;
            a*=.5; b*=.5;
        }
        if (std::abs(a)<=1 && std::abs(b)<=1) return;
        sx=a; sy=b;
        x0=m.tx+double(m.a)*box.xmin;
        y0=m.ty+double(m.d)*box.ymin;
    }
    bool edge(const PixelView& src,int x,int y,float coverage,uint8_t* out,bool premul) const {
        // The inverse sample location is a float. For example, a 0.8f
        // scale lands exactly on the final texel at 6 / scale - 0.5.
        const double u=float((x+.5-x0)*sx-.5),v=float((y+.5-y0)*sy-.5);
        if (coverage==1 && u>=1 && u<src.width-1 && v>=1 && v<src.height-1) return false;
        double left=std::max(0.,u),right=std::min(double(src.width),u+std::abs(sx));
        double top=std::max(0.,v),bottom=std::min(double(src.height),v+std::abs(sy));
        int color[4];
        if (left>=right || top>=bottom) {
            auto p=src.row(unsigned(std::clamp(v,0.,double(src.height-1))))
                  +4*unsigned(std::clamp(u,0.,double(src.width-1)));
            for (int k=0;k<4;++k) color[k]=int(premulByte(p,k)*coverage);
        } else {
            double sum[4]={};
            for (int j=int(top);j<bottom;++j) {
                auto row=src.row(j);
                double height=std::min(j+1.,bottom)-std::max(double(j),top);
                for (int i=int(left);i<right;++i) {
                    double area=height*(std::min(i+1.,right)-std::max(double(i),left));
                    for (int k=0;k<4;++k) sum[k]+=area*premulByte(row+4*i,k);
                }
            }
            double area=(right-left)*(bottom-top);
            for (int k=0;k<4;++k) color[k]=int(int(sum[k]/area)*coverage);
        }
        storePremul(out,color,premul);
        return true;
    }
};

// A single unmodified layer over transparent black needs no blend or
// color transform. Cache its horizontal bilinear taps: as the destination
// grows, adjacent rows and columns often read the same source samples.
void scaleLinear(const PixelView& src,const DlLeaf& leaf,const RtBounds& box,float det,
                 Raster& dst,int left,int top,float x0,float y0,float x1,float y1,bool premultiplied,
                 const BitmapReduction& reduction) {
    if (!(x1>x0 && y1>y0)) return;
    int right=int(std::min(float(dst.width),std::ceil(x1)));
    int bottom=int(std::min(float(dst.height),std::ceil(y1)));
    if (right<=left || bottom<=top) return;
    struct Tap { int lo,hi; float fraction,coverage; };
    auto tap=[](int pos,float start,float end,float uv,int count) {
        float pixel=uv*count-.5f;
        int i=int(std::floor(pixel));
        return Tap{std::clamp(i,0,count-1),std::clamp(i+1,0,count-1),pixel-i,
                   std::min(pos+1.f,end)-std::max(float(pos),start)};
    };
    const auto& m=leaf.world;
    int width=right-left;
    std::vector<Tap> columns(width);
    for (int i=0;i<width;++i) {
        int x=left+i;
        float u=std::clamp(((x+.5f-m.tx)*m.d/det-box.xmin)/box.width(),0.f,1.f);
        columns[i]=tap(x,x0,x1,leaf.u0+(leaf.u1-leaf.u0)*u,src.width);
    }
    using Row=std::vector<std::array<float,4>>;
    auto lanes=pixelWorkers(bottom-top,uint64_t(width)*(bottom-top)*2);
    std::vector<Row> rows(lanes*2);
    for (auto& line:rows) line.resize(width);
    auto horizontal=[&](Row& line,int index) {
        auto base=src.row(index);
        for (int i=0;i<width;++i) {
            const auto& t=columns[i];
            auto a=base+4*t.lo,b=base+4*t.hi;
            if (!a[3] && !b[3]) { line[i]={}; continue; }
            for (int k=0;k<3;++k)
                line[i][k]=((a[k]*a[3]+127)/255)*(1-t.fraction)+((b[k]*b[3]+127)/255)*t.fraction;
            line[i][3]=a[3]*(1-t.fraction)+b[3]*t.fraction;
        }
    };
    // Column taps are immutable. Keep each pair of cached scanlines
    // local to the worker consuming it, including when scaling backwards.
    pixelRows(bottom-top,lanes,[&](unsigned lane,int first,int end) {
        auto& above=rows[lane*2];
        auto& below=rows[lane*2+1];
        int cachedLo=-1,cachedHi=-1;
        for (int y=top+first;y<top+end;++y) {
            float v=std::clamp(((y+.5f-m.ty)*m.a/det-box.ymin)/box.height(),0.f,1.f);
            auto t=tap(y,y0,y1,leaf.v0+(leaf.v1-leaf.v0)*v,src.height);
            if (cachedHi==t.lo || cachedLo==t.hi) {
                std::swap(cachedLo,cachedHi);
                above.swap(below);
            }
            if (cachedLo!=t.lo) { horizontal(above,t.lo); cachedLo=t.lo; }
            if (cachedHi!=t.hi) { horizontal(below,t.hi); cachedHi=t.hi; }
            auto out=dst.rgba.data()+4*(size_t(y)*dst.width+left);
            for (int i=0;i<width;++i,out+=4) {
                float coverage=columns[i].coverage*t.coverage;
                if (reduction.sx && reduction.edge(src,left+i,y,coverage,out,premultiplied)) continue;
                auto value=[&](int k) {
                    float color=above[i][k]*(1-t.fraction)+below[i][k]*t.fraction;
                    return int(color*coverage+.0001f);
                };
                int a=value(3);
                if (!a) continue;
                out[3]=uint8_t(a);
                if (premultiplied) {
                    for (int k=0;k<3;++k) out[k]=uint8_t(value(k));
                } else {
                    for (int k=0;k<3;++k) out[k]=uint8_t(std::min(255,(value(k)*255+a/2)/a));
                }
            }
        }
    });
}

// Flash uses two fixed-point color paths. An opacity in [0,1] scales
// premultiplied bytes directly. RGB transforms, offsets or excess opacity
// first recover straight bytes with a truncated reciprocal, transform those,
// then premultiply with (alpha + 1). getPixel32 uses the same reciprocal
// with a different rounding rule.
constexpr auto reciprocals=[] {
    std::array<unsigned,256> table{};
    for (unsigned i=1;i<table.size();++i) table[i]=(255<<8)/i;
    return table;
}();

struct LayerChannels {
    uint8_t table[4][256];
    int mul[4],add[4];
    bool precomputed=false;
    bool opacityOnly=false,postFilter=false;

    int transform(int k,int v) const {
        // The filtered surface uses a downward-biased fixed-point
        // reciprocal. Exact positive RGB products lose the low unit.
        int product=v*mul[k];
        if (postFilter && k!=3 && product>0) --product;
        return std::clamp((product>>8)+add[k],0,255);
    }
    int mapped(int k,int v) const {
        return precomputed ? table[k][v] : transform(k,v);
    }
    void prepare(const DlLeaf& leaf,bool large) {
        auto bounded=[](double x) {
            return std::isfinite(x) ? int(std::clamp(x,-32768.,32767.)) : 0;
        };
        opacityOnly=true;
        postFilter=leaf.postFilterColor;
        for (int k=0;k<4;++k) {
            mul[k]=bounded((k==3 ? leaf.alpha : 1.)*leaf.ctMul[k]*256.);
            add[k]=bounded(std::round(leaf.ctAdd[k]*255.));
            opacityOnly &= !add[k] && (k==3 ? mul[k]>=0 && mul[k]<=256 : mul[k]==256);
        }
        precomputed=large && !opacityOnly;
        if (precomputed) for (int k=0;k<4;++k) for (int i=0;i<256;++i)
            table[k][i]=uint8_t(transform(k,i));
    }
    void apply(const uint8_t* p,uint8_t* out) const {
        if (!p[3]) { std::memset(out,0,4); return; }
        int c[4];
        c[3]=mapped(3,p[3]);
        for (int k=0;k<3;++k) {
            int v=premulByte(p,k);
            if (opacityOnly) c[k]=(v*mul[3])>>8;
            else {
                int u=(v*reciprocals[p[3]])>>8;
                c[k]=(mapped(k,u)*(c[3]+1))>>8;
            }
        }
        storePremul(out,c,false);
    }
};

static inline void copyOrBlend(uint8_t* dst,const uint8_t* source,int mode,
                               const LayerChannels* channels) {
    uint8_t transformed[4];
    if (!source[3]) return;
    if (channels) {
        if (channels->opacityOnly) {
            composite(dst,source,mode,channels->mul[3]);
            return;
        }
        channels->apply(source,transformed);
        source=transformed;
        if (!source[3]) return;
    }
    if (!dst[3] || (source[3]==255 && mode==Normal)) std::memcpy(dst,source,4);
    else composite(dst,source,mode);
}

// Most cached animation frames are unfiltered bitmap shapes. Precompute
// the horizontal source indices once for an axis-aligned nearest draw.
static void blitNearest(const PixelView& src, const DlLeaf& leaf, const RtBounds& box,
                        float det, Raster& out, int left, int top, int right, int bottom,
                        const LayerChannels* channels) {
    const auto& m=leaf.world;
    std::vector<int> offsets(size_t(right-left),-1);
    for (int x=left;x<right;++x) {
        float u=(((x+.5f-m.tx)*m.d)/det-box.xmin)/box.width();
        if (!(u>=0 && u<1)) continue;
        float su=leaf.u0+(leaf.u1-leaf.u0)*u;
        offsets[x-left]=int(std::min(src.width-1,unsigned(std::max(0.f,su)*src.width))*4);
    }
    for (int y=top;y<bottom;++y) {
        float v=(((y+.5f-m.ty)*m.a)/det-box.ymin)/box.height();
        if (!(v>=0 && v<1)) continue;
        float sv=leaf.v0+(leaf.v1-leaf.v0)*v;
        auto line=src.row(std::min(src.height-1,unsigned(std::max(0.f,sv)*src.height)));
        auto dst=out.rgba.data()+(size_t(y)*out.width+left)*4;
        for (int offset:offsets) {
            if (offset>=0) copyOrBlend(dst,line+offset,leaf.blendMode,channels);
            dst+=4;
        }
    }
}

// Nearest bitmap fills advance the inverse transform in 16.16 units.
// AIR rounds the increment, half-pixel and translation independently.
// Use double for the grid arithmetic so large unclipped coordinates cannot
// overflow a signed fixed-point accumulator.
struct BitmapSampleAxis {
    double start=0, step=0;
    void set(float scale,float origin,float low,float span,unsigned count) {
        const double ratio=double(count)/span;
        const double advance=std::nearbyint(65536.*ratio/scale);
        const double shift=std::nearbyint(65536.*ratio*(double(origin)/scale+low));
        start=(std::nearbyint(advance*.5)-shift)/65536.;
        step=advance/65536.;
    }
    unsigned sample(int at,unsigned count) const {
        return unsigned(std::clamp(start+step*at,0.,double(count-1)));
    }
};

static FilterMargins surfaceMargins(const RtFilter& filter) {
    // The blur kernel needs transparent neighbours even for an
    // inner shadow. These temporary margins do not change AS3 bounds.
    auto margins=bitmapFilterMargins(filter);
    if (filter.inner) {
        margins.left=margins.right=std::max(margins.left,margins.right);
        margins.top=margins.bottom=std::max(margins.top,margins.bottom);
    }
    return margins;
}

// Quarter-pixel span endpoints for a transformed bitmap. Computing the
// four edge intersections once per scan line keeps interior pixels cheap.
struct RotatedCoverage {
    struct Point { float x,y; };
    Point corners[4]{};
    float l[4],r[4],left=0,right=0;
    void prepare(const Movement& m,const RtBounds& b) {
        int i=0;
        for (auto x:{b.xmin,b.xmax}) for (auto y:{b.ymin,b.ymax}) {
            auto& p=corners[i++];
            m.apply(x,y,p.x,p.y);
            p.x=std::round(p.x*4);p.y=std::round(p.y*4);
        }
        std::swap(corners[2],corners[3]);
    }
    void row(int y) {
        left=-INFINITY;right=INFINITY;
        for(int j=0;j<4;++j) {
            float h=float(4*y+j);
            l[j]=INFINITY;r[j]=-INFINITY;
            for (int k=0;k<4;++k) {
                auto a=corners[k],b=corners[(k+1)%4];
                if ((a.y>h)==(b.y>h)) continue;
                float t=std::round(a.x+(h-a.y)*(b.x-a.x)/(b.y-a.y));
                l[j]=std::min(l[j],t);r[j]=std::max(r[j],t);
            }
            left=std::max(left,l[j]);right=std::min(right,r[j]);
        }
    }
    float coverage(int x) const {
        float start=4.f*x;
        if(start>=left && start+4<=right)return 1;
        float total=0;
        for (int j=0;j<4;++j)
            total+=std::max(0.f,std::min(start+4,r[j])-std::max(start,l[j]));
        return total/16;
    }
};
struct LayerBounds {float x0,x1,y0,y1;};
static LayerBounds layerBounds(const DlLeaf& lf,const RtBounds& box) {
    const auto& m=lf.world;
    // A group can extend to the left or above the origin. Clip to a
    // destination only after measuring its actual extent in world pixels.
    float x0=INFINITY,x1=-INFINITY,y0=INFINITY,y1=-INFINITY;
    for (auto x:{box.xmin,box.xmax}) for (auto y:{box.ymin,box.ymax}) {
        float u,v; m.apply(x,y,u,v);
        x0=std::min(x0,u); y0=std::min(y0,v); x1=std::max(x1,u); y1=std::max(y1,v);
    }
    if (lf.hasScrollRect) {
        x0=std::max(x0,float(lf.srX)); x1=std::min(x1,float(lf.srX+lf.srW));
        y0=std::max(y0,float(lf.srY)); y1=std::min(y1,float(lf.srY+lf.srH));
    }
    if (!m.b && !m.c && lf.sampling!=DlLeaf::Sampling::Inherit) {
        // Flash uses four samples per axis for bitmap coverage. Round the
        // projected extent before adding the bitmap origin. A half-subpixel
        // tie can round differently at the opposite edge of a mirrored view.
        auto edge=[](float coordinate,float origin) {
            return origin+std::nearbyint((coordinate-origin)*4.f)*.25f;
        };
        x0=edge(x0,m.tx); x1=edge(x1,m.tx);
        y0=edge(y0,m.ty); y1=edge(y1,m.ty);
    }
    return {x0,x1,y0,y1};
}

// The renderer consumes the same immutable mask, in normalized UV space.
// Axis-aligned masks already have their outer edge covered by layerBounds.
// Clamp that last fractional pixel and sample interior holes independently.
static unsigned maskAt(const Raster& mask,const Movement& m,float px,float py) {
    float dx=px-m.tx,dy=py-m.ty;
    float det=m.a*m.d-m.b*m.c;
    if (!det) return 0;
    float u=(dx*m.d-dy*m.c)/det,v=(dy*m.a-dx*m.b)/det;
    if (!std::isfinite(u) || !std::isfinite(v)) return 0;
    if ((m.b || m.c) && (u<0 || v<0 || u>=1 || v>=1)) return 0;
    // The boundary of a magnified stencil covers at most one screen
    // pixel. Blend the two samples only when that pixel crosses the edge.
    auto axis=[](float local,unsigned count,float extent,float distance) {
        float edge=std::nearbyint(local*count);
        float projected=std::nearbyint((edge*80.f)*(extent/count*.05f))*.25f;
        float delta=extent<0 ? projected-distance : distance-projected;
        return std::clamp(edge-.5f+std::clamp(delta,-.5f,.5f),0.f,float(count-1));
    };
    bool aligned=!m.b && !m.c;
    float fx=aligned ? axis(u,mask.width,m.a,dx) : std::clamp(u*mask.width-.5f,0.f,float(mask.width-1));
    float fy=aligned ? axis(v,mask.height,m.d,dy) : std::clamp(v*mask.height-.5f,0.f,float(mask.height-1));
    unsigned x0=unsigned(fx),x1=std::min(x0+1,mask.width-1);
    unsigned y0=unsigned(fy),y1=std::min(y0+1,mask.height-1);
    auto row=[&](unsigned at) {
        const auto* p=mask.rgba.data()+at*mask.width*4+3;
        return p[x0*4]+(p[x1*4]-p[x0*4])*(fx-x0);
    };
    float a=row(y0);
    return unsigned(a+(row(y1)-a)*(fy-y0));
}

// A vector edge and its stencil can occupy the same subpixels. Multiplying
// their separately averaged alpha would darken a coincident edge twice.
static bool intersectSamples(const Raster& mask,const Movement& m,int x,int y,
                             float l,float t,float r,float b,unsigned& alpha) {
    if (mask.coverage4x4.empty() || m.b || m.c || m.a!=mask.width || m.d!=mask.height ||
        m.tx!=std::floor(m.tx) || m.ty!=std::floor(m.ty)) return false;
    auto u=x-m.tx,v=y-m.ty;
    if (!(u>=0 && v>=0 && u<m.a && v<m.d)) return false;
    auto bits=mask.coverage4x4[size_t(v)*mask.width+size_t(u)];
    int count=0;
    for (int row=0;row<4;++row) for (int col=0;col<4;++col) {
        float cx=x+(col+.5f)*.25f,cy=y+(row+.5f)*.25f;
        if (cx>=l && cx<r && cy>=t && cy<b) count+=(bits>>(row*4+col))&1;
    }
    alpha=unsigned(count*255/16);
    return true;
}

// A sample grid only proves inequality. A match still requires an exact
// comparison. Both paths use the same source, transform and color math.
template<bool sample=false,bool trackCoverage=false>
Pixels flatten(const Surface& s,const std::vector<RtFilter>& filters={},bool preserveGaps=false, double opacity=1) {
    LoadProfile bitmapCost;
    double readsMs=0;
    auto next=filters.begin();
    int w=int(s.width),h=int(s.height);
    const auto limit=filters.empty() ? bitmapPixels : maxPixels;
    if (w<1 || h<1 || w>32767 || h>32767 || size_t(w)*h>limit) return {};
    const int dx=sample?(w+15)/16:1,dy=sample?(h+15)/16:1;
    auto r=allocate((w+dx-1)/dx,(h+dy-1)/dy,limit);
    if (!r) return {};
    std::vector<uint8_t> touched;
    if constexpr (trackCoverage) touched.resize(size_t(w)*h);
    for (auto& lf : s.layers) {
        RtBounds box;
        auto before=bitmapCost.active ? LoadProfile::Clock::now() : LoadProfile::Clock::time_point{};
        auto source=sourceImage(lf,box);
        if (bitmapCost.active) readsMs+=LoadProfile::Millis(LoadProfile::Clock::now()-before).count();
        if (!source.pixels || !source.width || !source.height) return {};
        auto& m=lf.world;
        float det=m.a*m.d-m.b*m.c;
        if (!det || box.width()<=0 || box.height()<=0) continue;
        if (!trackCoverage && s.layers.size()==1 && m.a==1 && m.d==1 && !m.b && !m.c &&
            !lf.colorMatrix && !lf.hasScrollRect && !lf.maskRaster && lf.alpha==1 && !lf.blendMode &&
            !lf.u0 && !lf.v0 && lf.u1==1 && lf.v1==1 &&
            std::abs(box.xmin+m.tx)<.0001f && std::abs(box.ymin+m.ty)<.0001f &&
            box.width()>=s.width && box.height()>=s.height &&
            (lf.sampling!=DlLeaf::Sampling::Linear || (source.width==box.width() && source.height==box.height())) &&
            std::all_of(lf.ctMul,lf.ctMul+4,[](float v){return v==1;}) &&
            std::all_of(lf.ctAdd,lf.ctAdd+4,[](float v){return v==0;})) {
            const bool oneToOne=source.width==box.width() && source.height==box.height();
            std::vector<unsigned> offsets;
            if (!oneToOne) {
                offsets.resize(r->width);
                for (unsigned x=0;x<r->width;++x)
                    offsets[x]=std::min(source.width-1,unsigned((x*dx+.5f)/box.width()*source.width))*4;
            }
            for (unsigned y=0;y<r->height;++y) {
                unsigned row=oneToOne?y*dy:std::min(source.height-1,unsigned((y*dy+.5f)/box.height()*source.height));
                auto in=source.row(row);
                auto out=r->rgba.data()+y*r->width*4;
                for (unsigned x=0;x<r->width;++x) {
                    uint32_t pixel;
                    std::memcpy(&pixel,in+(oneToOne?4*x*dx:offsets[x]),4);
                    if (!(pixel>>24)) pixel=0;
                    std::memcpy(out+x*4,&pixel,4);
                }
            }
            break;
        }
        auto [x0,x1,y0,y1]=layerBounds(lf,box);
        if (!(x1>x0 && y1>y0)) continue;
        BitmapReduction reduction;
        reduction.prepare(source,lf,box);
        int left=(int(std::clamp(x0,0.f,s.width))+dx-1)/dx*dx;
        int top=(int(std::clamp(y0,0.f,s.height))+dy-1)/dy*dy;
        if constexpr (!sample && !trackCoverage) {
            // A single RGB blend over an empty destination preserves the
            // source. Alpha and Erase act on destination coverage instead.
            if (s.layers.size()==1 && !lf.maskRaster && lf.sampling==DlLeaf::Sampling::Linear &&
                !m.b && !m.c && !lf.colorMatrix && lf.alpha==1 &&
                lf.blendMode!=Alpha && lf.blendMode!=Erase &&
                lf.blendMode!=Subtract && lf.blendMode!=Invert && lf.blendMode!=HardLight &&
                std::all_of(lf.ctMul,lf.ctMul+4,[](float v){return v==1;}) &&
                std::all_of(lf.ctAdd,lf.ctAdd+4,[](float v){return v==0;})) {
                // Bilinear taps and blur both operate in premultiplied space.
                // For any byte c <= a, premul(unmul(c,a),a) returns c exactly.
                bool blur=next!=filters.end() && next->type==RtFilter::Blur;
                scaleLinear(source,lf,box,det,*r,left,top,x0,y0,x1,y1,blur,reduction);
                if (blur) blurPremultiplied(*r,*next++);
                break;
            }
        }
        bool direct=!lf.colorMatrix && !lf.maskRaster &&
            (lf.blendMode==Normal || lf.blendMode==Multiply || lf.blendMode==Screen);
        LayerChannels table;
        const LayerChannels* channels=nullptr;
        if (lf.alpha!=1 ||
            std::any_of(lf.ctMul,lf.ctMul+4,[](float v){return v!=1;}) ||
            std::any_of(lf.ctAdd,lf.ctAdd+4,[](float v){return v!=0;})) {
            table.prepare(lf,!sample && (x1-left)*(y1-top)>=1024);
            // A zero-alpha object never participates in the display list,
            // even in Alpha mode. A transparent texel still participates.
            if (!table.mul[3] && !table.add[3] && !lf.colorMatrix) continue;
            channels=&table;
        }
        if constexpr (!sample && !trackCoverage) {
            if (direct && lf.sampling==DlLeaf::Sampling::Inherit && !m.b && !m.c) {
                if (!(x1>left && y1>top)) continue;
                int right=int(std::ceil(std::min(x1,float(w))));
                int bottom=int(std::ceil(std::min(y1,float(h))));
                if (right>left && bottom>top)
                    blitNearest(source,lf,box,det,*r,left,top,right,bottom,channels);
                continue;
            }
        }
        const bool rotated=(m.b || m.c) && lf.sampling!=DlLeaf::Sampling::Inherit;
        RotatedCoverage spans;
        if (rotated) spans.prepare(m,box);
        bool axisAligned=lf.sampling!=DlLeaf::Sampling::Inherit && !m.b && !m.c;
        bool nearest=axisAligned && lf.sampling==DlLeaf::Sampling::Point &&
                     !lf.u0 && !lf.v0 && lf.u1==1 && lf.v1==1;
        BitmapSampleAxis col,row;
        if (nearest) {
            col.set(m.a,m.tx,box.xmin,box.width(),source.width);
            row.set(m.d,m.ty,box.ymin,box.height(),source.height);
        }
        for (int y=top; y<h && y<y1; y+=dy) {
            if(rotated) spans.row(y);
            const auto iy=nearest ? row.sample(y,source.height) : 0;
            for (int x=left; x<w && x<x1; x+=dx) {
                float coverage=1;
                if (axisAligned) {
                    coverage=(std::min(x+1.f,x1)-std::max(float(x),x0))*
                             (std::min(y+1.f,y1)-std::max(float(y),y0));
                    if (coverage<=0) continue;
                }
                if(rotated) {
                    coverage=spans.coverage(x);
                    if(coverage<=0)continue;
                }
                unsigned exactAlpha=256;
                if (coverage!=1 && lf.sampling==DlLeaf::Sampling::VectorRect && lf.maskRaster &&
                    intersectSamples(*lf.maskRaster,lf.maskWorld,x,y,x0,y0,x1,y1,exactAlpha))
                    coverage=1;
                uint8_t sampled[4];
                const uint8_t* p=sampled;
                if (nearest) {
                    auto ix=col.sample(x,source.width);
                    if (coverage==1) p=source.row(iy)+ix*4;
                    else sampleRgba(source,(ix+.5f)/source.width,(iy+.5f)/source.height,
                                    false,coverage,sampled);
                } else if (!reduction.sx || !reduction.edge(source,x,y,coverage,sampled,false)) {
                    float lx=x+.5f-m.tx, ly=y+.5f-m.ty;
                    float u=((lx*m.d-ly*m.c)/det-box.xmin)/box.width();
                    float v=((ly*m.a-lx*m.b)/det-box.ymin)/box.height();
                    if (axisAligned || rotated) {
                        u=std::clamp(u,0.f,1.f); v=std::clamp(v,0.f,1.f);
                    } else if (!(u>=0 && u<1 && v>=0 && v<1)) continue;
                    const float su=lf.u0+(lf.u1-lf.u0)*u,sv=lf.v0+(lf.v1-lf.v0)*v;
                    if (lf.sampling==DlLeaf::Sampling::Linear || coverage!=1)
                        sampleRgba(source,su,sv,lf.sampling==DlLeaf::Sampling::Linear,coverage,sampled);
                    else {
                        auto ix=std::min(source.width-1,unsigned(std::max(0.f,su)*source.width));
                        auto index=std::min(source.height-1,unsigned(std::max(0.f,sv)*source.height));
                        p=source.row(index)+ix*4;
                    }
                }
                auto stencil=exactAlpha<256 ? exactAlpha :
                    lf.maskRaster ? maskAt(*lf.maskRaster,lf.maskWorld,x+.5f,y+.5f) : 255u;
                if (!stencil) continue;
                int mode=lf.blendMode;
                if constexpr (trackCoverage) {
                    // The first primitive touching a group pixel establishes
                    // that pixel. Later primitives blend with this backdrop.
                    auto& covered=touched[size_t(y)*w+x];
                    if (!covered) mode=Normal;
                    covered=1;
                }
                auto dst=&r->rgba[((y/dy)*r->width+(x/dx))*4];
                if (direct) {
                    copyOrBlend(dst,p,mode,channels);
                    continue;
                }
                if (!lf.colorMatrix && stencil==255 && (!channels || channels->opacityOnly)) {
                    composite(dst,p,mode,channels ? channels->mul[3] : 256);
                    continue;
                }
                uint8_t c[4];
                if (channels) channels->apply(p,c);
                else std::memcpy(c,p,4);
                if (lf.colorMatrix) matrixPixel(c,lf.colorMatrix->data());
                // Stencil opacity acts on the premultiplied layer. Delaying
                // premultiplication until after the mask changes getPixel32.
                composite(dst,c,mode,int(stencil)+1);
            }
        }
    }
    if (auto ms=bitmapCost.lap();ms>0.5)
        printf("[bitmap-compose] %dx%d layers=%zu reads=%.3f pixels=%.3f\n",w,h,s.layers.size(),readsMs,ms-readsMs);
    // Alpha is destination-in. A transparent source texel clears the
    // destination, but a gap between two primitives leaves it unchanged.
    if constexpr (trackCoverage) {
        if (preserveGaps) {
            // Apply the group's alpha only to its covered samples. A gap
            // is the identity mask even when the whole group is fading.
            const int mul=int(std::clamp(opacity,0.,1.)*256);
            for (size_t i=0;i<touched.size();++i) {
                auto& a=r->rgba[4*i+3];
                a=touched[i] ? uint8_t((a*mul)>>8) : 255;
            }
        }
    }
    for (;next!=filters.end();++next) {
        // Display filters operate on successive padded surfaces. For a
        // clamped convolution the border repeats the previous surface,
        // not the transparent space reserved for the remaining filters.
        if (next->type==RtFilter::Convolution && next->clamp && !sample) {
            FilterMargins outer;
            for (auto after=next+1;after!=filters.end();++after) outer.append(surfaceMargins(*after));
            const auto pad=filterMargins(*next);
            const int x0=outer.left+pad.left,x1=w-outer.right-pad.right;
            const int y0=outer.top+pad.top,y1=h-outer.bottom-pad.bottom;
            if (x1>x0 && y1>y0) {
                auto at=[&](int x,int y){ return r->rgba.data()+4*(y*w+x); };
                auto extend=[&]() {
                    for (int j=y0;j<y1;++j) {
                        for (int i=outer.left;i<x0;++i) std::memcpy(at(i,j),at(x0,j),4);
                        for (int i=x1;i<w-outer.right;++i) std::memcpy(at(i,j),at(x1-1,j),4);
                    }
                    const size_t bytes=size_t(w-outer.left-outer.right)*4;
                    for (int j=outer.top;j<y0;++j) std::memcpy(at(outer.left,j),at(outer.left,y0),bytes);
                    for (int j=y1;j<h-outer.bottom;++j) std::memcpy(at(outer.left,j),at(outer.left,y1-1),bytes);
                };
                extend();
                filterPixels(*r,*next);
                // Do not sharpen against the transparent reserve of a later filter.
                if (next+1!=filters.end()) extend();
                continue;
            }
        }
        filterPixels(*r,*next);
    }
    return r;
}
uint64_t applyFilter(uint64_t self, int argc, uint64_t* a) {
    RtFilter filter;
    if (argc<4 || !readFilter(a[3],filter)) return as3rt_undefined();
    auto& surfaces = FlashApi::active->display().surfaces;
    auto dest = surfaces.find(self), src = surfaces.find(a[0]);
    if (dest == surfaces.end() || src == surfaces.end()) return invalidBitmap();
    // Round the edges individually. Fractional origins affect the extent
    // even when the width and height alone would round down.
    auto pixels=[](double v) { return int(std::round(std::clamp(v,-65536.,65536.))); };
    double sx=value(a[1],"x"),sy=value(a[1],"y");
    int x=pixels(sx),y=pixels(sy);
    int w=pixels(sx+value(a[1],"width"))-x,h=pixels(sy+value(a[1],"height"))-y;
    int dx=pixels(value(a[2],"x")),dy=pixels(value(a[2],"y"));
    // BitmapText draws a supersampled TextField, then filters it in place.
    // Preserve subpixel coverage and the extra right/bottom padding.
    auto& layers = src->second.layers;
    const bool opaque=!dest->second.transparent;
    if (dest == src && !x && !y && !dx && !dy && w == src->second.width && h == src->second.height &&
        layers.size() == 1 && layers.front().raster && layers.front().raster->resolve()) {
        auto& lf = layers.front();
        auto& m = lf.world;
        auto& bitmap = *lf.raster;
        if (m.a == 1 && m.d == 1 && !m.b && !m.c && !m.tx && !m.ty && lf.alpha == 1 &&
            !lf.hasScrollRect && !lf.shapeMask && !lf.maskRaster && !lf.u0 && !lf.v0 && lf.u1 == 1 && lf.v1 == 1 &&
            std::all_of(lf.ctMul,lf.ctMul+4,[](float v){return v == 1;}) &&
            std::all_of(lf.ctAdd,lf.ctAdd+4,[](float v){return v == 0;}) &&
            bitmap.width == std::ceil(lf.imageWidth*2) && bitmap.height == std::ceil(lf.imageHeight*2)) {
            if (auto hi = allocate(w*2,h*2)) {
                for (unsigned row = 0; row < std::min(hi->height,bitmap.height); ++row)
                    std::memcpy(&hi->rgba[row*hi->width*4],&bitmap.rgba[row*bitmap.width*4], std::min(hi->width,bitmap.width)*4);
                filterPixels(*hi,filter,2);
                if (opaque) for (size_t i=3;i<hi->rgba.size();i+=4) hi->rgba[i]=255;
                replace(dest->second,hi);
                return as3rt_undefined();
            }
        }
    }
    if (filter.type==RtFilter::Displacement) {
        if (w<=0 || h<=0) return as3rt_undefined();
        displacementBounds(filter,int(src->second.width),int(src->second.height),x,y,w,h,dx,dy);
        if (w<=0 || h<=0) return as3rt_undefined();
    } else if (filter.inner) {
        boundedFilterRegion(bitmapFilterMargins(filter),int(src->second.width),int(src->second.height),
                            x,y,w,h,dx,dy);
        if (w<=0 || h<=0) return as3rt_undefined();
    }
    // Flash expands the source rectangle before sampling it. This includes
    // neighboring pixels outside sourceRect and also clears transparent padding.
    auto pad=filterMargins(filter);
    x-=pad.left; y-=pad.top; dx-=pad.left; dy-=pad.top;
    w+=pad.left+pad.right; h+=pad.top+pad.bottom;
    if (w<=0 || h<=0 || dx>=dest->second.width || dy>=dest->second.height || dx+w<=0 || dy+h<=0)
        return as3rt_undefined();
    auto source=flatten(src->second);
    if (!source) return as3rt_undefined();
    int writeX=std::max(0,dx), writeY=std::max(0,dy);
    int endX=std::min(int(dest->second.width),dx+w);
    int endY=std::min(int(dest->second.height),dy+h);
    if (filter.type==RtFilter::Blur) {
        // Clamp repeated passes at the destination boundary, not at the
        // requested source rectangle. Include neighbors for a sub-rectangle.
        int rx=std::max(0,writeX-pad.left), ry=std::max(0,writeY-pad.top);
        int ex=std::min(int(dest->second.width),endX+pad.right);
        int ey=std::min(int(dest->second.height),endY+pad.bottom);
        x+=rx-dx; y+=ry-dy; dx=rx; dy=ry; w=ex-rx; h=ey-ry;
    } else if (filter.type!=RtFilter::Convolution && filter.type!=RtFilter::ColorMatrix &&
               filter.type!=RtFilter::Displacement) {
        // Offset effects can read from the opposite side of the output bounds.
        int dist=std::min(4096,int(std::ceil(std::abs(filter.distance))));
        int rx=dist+int(std::ceil(filter.blurX*.5f))*filter.quality;
        int ry=dist+int(std::ceil(filter.blurY*.5f))*filter.quality;
        int left=std::clamp(x,0,rx), top=std::clamp(y,0,ry);
        w+=left+std::clamp(int(source->width)-x-w,0,rx);
        h+=top+std::clamp(int(source->height)-y-h,0,ry);
        x-=left; y-=top; dx-=left; dy-=top;
    }
    bool full=!x && !y && w==source->width && h==source->height;
    bool overwrite=!dx && !dy && !writeX && !writeY && endX==w && endY==h;
    auto region=full && (dest!=src || overwrite) ? source : allocate(w,h);
    if (!region) return as3rt_undefined();
    if (region!=source) {
        int start=std::max(-x,0),end=std::min(w,int(source->width)-x);
        if (end>start) for (int v=std::max(-y,0);v<h && v+y<int(source->height);++v)
            std::memcpy(&region->rgba[(v*w+start)*4],
                        &source->rgba[((v+y)*source->width+x+start)*4],(end-start)*4);
    }
    if (filter.type==RtFilter::Displacement) displaceRegion(*region,*source,x,y,filter);
    else if (filter.type==RtFilter::Convolution) convolveRegion(*region,*source,x,y,filter);
    else filterPixels(*region,filter);
    if (opaque) for (size_t i=3;i<region->rgba.size();i+=4) region->rgba[i]=255;
    if (overwrite && w==dest->second.width && h==dest->second.height) replace(dest->second,region);
    else {
        auto out = dest==src ? source : flatten(dest->second);
        if (!out) return as3rt_undefined();
        for (int v=writeY;v<endY;++v)
            std::memcpy(&out->rgba[(v*out->width+writeX)*4],
                        &region->rgba[((v-dy)*w+writeX-dx)*4],(endX-writeX)*4);
        replace(dest->second,out);
    }
    return as3rt_undefined();
}

static bool sameLayer(const DlLeaf& a, const DlLeaf& b) {
    const auto& m = a.world;
    const auto& n = b.world;
    return a.postFilterColor==b.postFilterColor && a.sampling==b.sampling &&
        a.projection==b.projection && a.masked==b.masked && a.image==b.image &&
        a.raster==b.raster && a.movieId==b.movieId && a.imageKey==b.imageKey &&
        (a.colorMatrix==b.colorMatrix || (a.colorMatrix && b.colorMatrix && *a.colorMatrix==*b.colorMatrix)) &&
        a.gfxpackId == b.gfxpackId && a.charId == b.charId && a.imageWidth == b.imageWidth &&
        a.imageHeight == b.imageHeight && a.u0 == b.u0 && a.u1 == b.u1 && a.v0 == b.v0 && a.v1 == b.v1 &&
        a.alpha == b.alpha && a.blendMode == b.blendMode && !a.shapeMask && !b.shapeMask &&
        !a.maskSymbol && !b.maskSymbol && a.maskRaster==b.maskRaster &&
        (!a.maskRaster || (a.maskWorld.a==b.maskWorld.a && a.maskWorld.b==b.maskWorld.b &&
            a.maskWorld.c==b.maskWorld.c && a.maskWorld.d==b.maskWorld.d &&
            a.maskWorld.tx==b.maskWorld.tx && a.maskWorld.ty==b.maskWorld.ty)) &&
        a.hasScrollRect == b.hasScrollRect && (!a.hasScrollRect ||
            (a.srX == b.srX && a.srY == b.srY && a.srW == b.srW && a.srH == b.srH)) &&
        m.a == n.a && m.b == n.b && m.c == n.c && m.d == n.d && m.tx == n.tx && m.ty == n.ty &&
        std::equal(a.ctMul,a.ctMul+4,b.ctMul) && std::equal(a.ctAdd,a.ctAdd+4,b.ctAdd);
}
Pixels difference(Pixels left,const Pixels& right) {
    if (!left || !right || left->rgba.size()!=right->rgba.size()) return {};
    for (size_t i=0; i<left->rgba.size(); i+=4) {
        auto p=&left->rgba[i],q=&right->rgba[i];
        if (!std::memcmp(p,q,3)) {
            int alpha=p[3]-q[3];
            put(p,alpha ? (uint32_t(uint8_t(alpha))<<24)|0xffffff : 0);
        } else {
            for (int k=0;k<3;++k) p[k]=uint8_t(p[k]-q[k]);
            p[3]=255;
        }
    }
    return left;
}
uint64_t compare(uint64_t self, int argc, uint64_t* args) {
    auto& surfaces = FlashApi::active->display().surfaces;
    auto a = surfaces.find(self), b = surfaces.find(argc ? args[0] : 0);
    if (a == surfaces.end() || b == surfaces.end()) return invalidBitmap();
    if (a == b) return as3rt_int(0);
    if (a->second.width != b->second.width) return as3rt_int(-3);
    if (a->second.height != b->second.height) return as3rt_int(-4);
    // Repeated MovieClip hold frames normally share every draw command.
    auto& lhs = a->second.layers;
    auto& rhs = b->second.layers;
    if (std::equal(lhs.begin(),lhs.end(),rhs.begin(),rhs.end(),sameLayer)) return as3rt_int(0);
    if (std::getenv("BVN_BITMAP_TRACE"))
        fprintf(stderr, "[pixels] compare %.0fx%.0f layers=%zu/%zu symbols=%d/%d\n", a->second.width,
            a->second.height,lhs.size(),rhs.size(),lhs.empty()?0:lhs.front().charId,rhs.empty()?0:rhs.front().charId);
    auto& dl = FlashApi::active->display();
    // Large, different effect frames usually differ in the first few hundred
    // sampled pixels. Flash returns a BitmapData, whose pixels can be consumed
    // later. Capture immutable draw lists, not mutable AS3 object references.
    auto makeResult=[&](Pixels pixels) {
        auto diff=as3rt_call_method(self,"clone",{});
        if (as3rt_tag_of(diff)==7) {
            replace(surfaces[diff],std::move(pixels));
            surfaces[diff].transparent=true;
        }
        return diff;
    };
    if (a->second.width*a->second.height>=512) {
        auto x=flatten<true>(a->second);
        auto y=flatten<true>(b->second);
        if (!x || !y) return as3rt_int(-1);
        if (x->rgba!=y->rgba) {
            auto image=std::make_shared<Raster>();
            image->width=unsigned(a->second.width);
            image->height=unsigned(a->second.height);
            image->deferred=[left=a->second,right=b->second]() {
                auto pixels=difference(flatten(left),flatten(right));
                return pixels?std::move(pixels->rgba):std::vector<uint8_t>{};
            };
            return makeResult(std::move(image));
        }
    }
    auto& prev = dl.lastCompared;
    auto left = prev.width == a->second.width && prev.height == a->second.height && dl.lastComparedPixels &&
        std::equal(prev.layers.begin(),prev.layers.end(),lhs.begin(),lhs.end(),sameLayer)
        ? std::make_shared<Raster>(*dl.lastComparedPixels) : flatten(a->second);
    auto right = flatten(b->second);
    if (!left || !right) return as3rt_int(-1);
    prev = b->second;
    dl.lastComparedPixels = right;
    if (left->rgba == right->rgba) return as3rt_int(0);
    return makeResult(difference(std::move(left),right));
}
const Raster* plainRaster(const Surface& s,bool acceptSolid=false) {
    if (s.layers.size()!=1) return nullptr;
    auto& lf=s.layers.front();
    auto& m=lf.world;
    if (!lf.raster || lf.imageWidth!=s.width || lf.imageHeight!=s.height ||
        ((lf.raster->width!=s.width || lf.raster->height!=s.height) &&
         !(acceptSolid && lf.raster->width==1 && lf.raster->height==1)) ||
        m.a!=1 || m.d!=1 || m.b || m.c || m.tx || m.ty || lf.alpha!=1 ||
        lf.shapeMask || lf.maskSymbol || lf.maskRaster || lf.colorMatrix || lf.blendMode || lf.hasScrollRect ||
        lf.u0 || lf.v0 || lf.u1!=1 || lf.v1!=1 || !lf.raster->resolve()) return nullptr;
    for (int k=0;k<4;++k) if (lf.ctMul[k]!=1 || lf.ctAdd[k]) return nullptr;
    return lf.raster.get();
}
std::shared_ptr<const Raster> snapshot(const Surface& s) {
    if (plainRaster(s)) return s.layers.front().raster;
    if (!s.readCache) s.readCache=flatten(s);
    return s.readCache;
}
// A raw read of an opaque BitmapData must retain all four stored bytes.
// Only materialize the opaque version when drawing or copying that source.
// plainRaster bypasses readCache for raw reads, and writes invalidate it.
std::shared_ptr<const Raster> visualSnapshot(const Surface& s) {
    if (!s.transparent && s.rawAlpha && plainRaster(s)) {
        if (!s.readCache) {
            auto image=std::make_shared<Raster>(*s.layers.front().raster);
            for (size_t i=3;i<image->rgba.size();i+=4) image->rgba[i]=255;
            image->partialRow.clear();
            s.readCache=std::move(image);
        }
        return s.readCache;
    }
    return snapshot(s);
}
Pixels writable(Surface& s,bool overwrite=false) {
    // A deferred compare result need not be materialized if every pixel
    // will be overwritten.
    if (overwrite && s.layers.size()==1 && s.layers.front().raster && s.layers.front().raster->deferred)
        return allocate(int(s.width),int(s.height),bitmapPixels);
    auto old=plainRaster(s);
    if (!old || s.layers.front().raster.use_count()!=1) {
        if (overwrite) return allocate(int(s.width),int(s.height),bitmapPixels);
        if (!old) return flatten(s);
        // An exact bitmap clone does not need a second layer composition.
        auto image=std::make_shared<Raster>();
        image->width=old->width; image->height=old->height;
        image->rgba=old->rgba;
        image->partialRow=old->partialRow;
        return image;
    }
    // A new identity invalidates weak GPU cache entries. Unshared storage can
    // be moved without copying an entire image on every setPixel call.
    auto image=std::make_shared<Raster>();
    image->width=old->width; image->height=old->height; image->rgba=std::move(old->rgba);
    if (!overwrite) image->partialRow=std::move(old->partialRow);
    return image;
}
void forgetPartial(const Raster& image,int x,int y,int w,int h) {
    auto& saved=image.partialRow;
    if (saved.empty()) return;
    saved.erase(std::remove_if(saved.begin(),saved.end(),[&](const auto& entry) {
        return (entry.first%image.width-unsigned(x))<unsigned(w) &&
               (entry.first/image.width-unsigned(y))<unsigned(h);
    }),saved.end());
}
void movePartial(Raster& dst,const Raster* src,int x,int y,int w,int h,int dx,int dy) {
    if (dst.partialRow.empty() && (!src || src->partialRow.empty())) return;
    std::vector<std::pair<uint32_t,uint32_t>> moved;
    if (src) for (const auto& entry:src->partialRow) {
        auto col=entry.first%src->width-unsigned(x),row=entry.first/src->width-unsigned(y);
        if (col<unsigned(w) && row<unsigned(h))
            moved.emplace_back((dy+row)*dst.width+dx+col,entry.second);
    }
    forgetPartial(dst,dx,dy,w,h);
    dst.partialRow.insert(dst.partialRow.end(),moved.begin(),moved.end());
    std::sort(dst.partialRow.begin(),dst.partialRow.end());
}
// AIR rounds the source rectangle endpoints and truncates the destination
// and alpha points. Intersect all three images in the same local coordinates.
uint64_t copyPixels(uint64_t self,int argc,uint64_t* a) {
    auto done=as3rt_undefined();
    if (argc<3) return done;
    auto& surfaces=FlashApi::active->display().surfaces;
    auto it=surfaces.find(a[0]),out=surfaces.find(self);
    if (it==surfaces.end() || out==surfaces.end()) return invalidBitmap();
    auto& src=it->second;
    auto& dst=out->second;
    auto mask=argc>3 ? surfaces.find(a[3]) : surfaces.end();
    auto rounded=[](float v){ return int(std::floor(std::clamp(v,-65536.f,65536.f)+.5f)); };
    float x=value(a[1],"x"),y=value(a[1],"y");
    int sx=rounded(x),sy=rounded(y);
    int w=rounded(x+value(a[1],"width"))-sx,h=rounded(y+value(a[1],"height"))-sy;
    int dx=coord(a[2],"x"),dy=coord(a[2],"y");
    int mx=argc>4 ? coord(a[4],"x") : 0,my=argc>4 ? coord(a[4],"y") : 0;
    int x0=std::max({0,-sx,-dx}),y0=std::max({0,-sy,-dy});
    int x1=std::min({w,int(src.width)-sx,int(dst.width)-dx});
    int y1=std::min({h,int(src.height)-sy,int(dst.height)-dy});
    if (mask!=surfaces.end()) {
        x0=std::max(x0,-mx); y0=std::max(y0,-my);
        x1=std::min(x1,int(mask->second.width)-mx);
        y1=std::min(y1,int(mask->second.height)-my);
    }
    if (x1<=x0 || y1<=y0) return done;
    bool merge=(argc>5 && as3rt_to_bool(a[5])) || !dst.transparent;
    if (!merge && !src.rawAlpha && mask==surfaces.end() && !sx && !sy && !dx && !dy &&
        x1==src.width && y1==src.height && x1==dst.width && y1==dst.height) {
        if (out!=it) {
            dst.layers=src.layers;
            dst.readCache=src.readCache;
        }
        return done;
    }
    // Glyphs from an immutable atlas can share a clipped view. Never
    // append a layer where a transparent pixel must erase the old one.
    if (mask==surfaces.end() && out!=it && src.layers.size()==1 &&
        (merge || dst.layers.empty())) {
        auto leaf=src.layers.front();
        auto& m=leaf.world;
        if (leaf.imageWidth==src.width && leaf.imageHeight==src.height &&
            !m.tx && !m.ty && !m.b && !m.c && m.a==1 && m.d==1 && !leaf.hasScrollRect &&
            !leaf.blendMode && !leaf.maskSymbol && !leaf.shapeMask && !leaf.maskRaster &&
            (leaf.image || leaf.charId)) {
            float du=(leaf.u1-leaf.u0)/src.width,dv=(leaf.v1-leaf.v0)/src.height;
            leaf.u0+=(sx+x0)*du; leaf.v0+=(sy+y0)*dv;
            leaf.imageWidth=float(x1-x0); leaf.imageHeight=float(y1-y0);
            leaf.u1=leaf.u0+leaf.imageWidth*du; leaf.v1=leaf.v0+leaf.imageHeight*dv;
            m.tx=float(dx+x0); m.ty=float(dy+y0);
            dst.readCache.reset();
            dst.layers.push_back(std::move(leaf));
            return done;
        }
    }
    // Take source and alpha snapshots before acquiring the writable buffer.
    // This covers both overlapping rects and destination-as-alpha cases.
    auto source=visualSnapshot(src);
    auto matte=mask!=surfaces.end() ? visualSnapshot(mask->second) : nullptr;
    if (!source || (!matte && mask!=surfaces.end())) return done;
    auto result=writable(dst);
    if (!result) return done;
    movePartial(*result,merge || matte ? nullptr : source.get(),sx+x0,sy+y0,x1-x0,y1-y0,dx+x0,dy+y0);
    for (int j=y0;j<y1;++j) {
        auto s=&source->rgba[4*((sy+j)*source->width+sx+x0)];
        auto d=&result->rgba[4*((dy+j)*result->width+dx+x0)];
        auto m=matte ? &matte->rgba[4*((my+j)*matte->width+mx+x0)] : nullptr;
        if (!m && !merge) {
            std::memcpy(d,s,4*(x1-x0));
            continue;
        }
        for (int i=x0;i<x1;++i,s+=4,d+=4) {
            unsigned factor=m ? unsigned(m[3])+1 : 256;
            if (m) m+=4;
            unsigned alpha=s[3]*factor>>8, inv=merge ? 256-alpha : 0;
            if (!alpha && merge) continue;
            unsigned combined=alpha+((d[3]*inv)>>8);
            for (int k=0;k<3;++k) {
                unsigned foreground=(s[k]*s[3]+127)/255;
                unsigned background=(d[k]*d[3]+127)/255;
                unsigned p=((foreground*factor)>>8)+((background*inv)>>8);
                d[k]=combined ? uint8_t(std::min(255u,(p*255+combined/2)/combined)) : 0;
            }
            d[3]=uint8_t(combined);
        }
    }
    replace(dst,std::move(result));
    return done;
}


extern "C" int32_t bvnrt_to_int(uint64_t);

// AIR masks the stored (premultiplied) pixel. The comparison color is
// premultiplied too, but is not masked. Opaque bitmaps ignore alpha entirely.
uint32_t premultiplied(unsigned r,unsigned g,unsigned b,unsigned a) {
    auto channel=[a](unsigned v){ return (v*a+127)/255; };
    return (a<<24)|(channel(r)<<16)|(channel(g)<<8)|channel(b);
}
uint64_t colorBoundsRect(uint64_t self,int argc,uint64_t* args) {
    if (argc<2 || argc>3) {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
        return as3rt_undefined();
    }
    uint32_t mask=uint32_t(bvnrt_to_int(args[0]));
    uint32_t color=uint32_t(bvnrt_to_int(args[1]));
    bool find=argc==2 || as3rt_to_bool(args[2]);
    bool transparent=as3rt_to_bool(as3rt_get_prop(self,"transparent"));
    if (as3rt_exception_pending()) return as3rt_undefined();
    auto& surfaces=FlashApi::active->display().surfaces;
    auto it=surfaces.find(self);
    if (it==surfaces.end() || it->second.width<=0 || it->second.height<=0) {
        as3rt_raise_error("ArgumentError","Error #2015: Invalid BitmapData.");
        return as3rt_undefined();
    }
    auto& s=it->second;
    int w=int(s.width), h=int(s.height);
    auto rect=[](int x=0,int y=0,int width=0,int height=0) {
        return as3rt_instance_new(as3rt_domain_get_definition(0,"Rectangle"),
            {as3rt_int(x),as3rt_int(y),as3rt_int(width),as3rt_int(height)});
    };
    auto uniform=[&](bool match){ return match==find ? rect(0,0,w,h) : rect(); };
    if (transparent) color=premultiplied(color>>16&255,color>>8&255,color&255,color>>24);
    else { mask&=0xffffff; color&=0xffffff; }
    // The AIR scan uses (0,0) as its empty bottom-right sentinel.
    if (w==1 && h==1) return rect();
    if (!mask || s.layers.empty()) return uniform(!color);
    if (color&~mask) return uniform(false);
    auto matches=[&](const uint8_t* p) {
        if (!(mask&0xffffff)) return (uint32_t(p[3])<<24 & mask)==color;
        return (premultiplied(p[0],p[1],p[2],transparent ? p[3] : 255)&mask)==color;
    };
    // fillSurface represents a full solid fill with a single texel. Reading
    // it does not require materializing a bitmap-sized CPU raster.
    if (auto solid=plainRaster(s,true); solid && solid->width==1 && solid->height==1)
        return uniform(matches(solid->rgba.data()));
    auto src=snapshot(s);
    if (!src) return rect();
    int left=w,top=h,right=-1,bottom=-1;
    for (int y=0;y<h;++y) {
        const auto* row=src->rgba.data()+size_t(y)*w*4;
        int first=0,last=w-1;
        while (first<w && matches(row+first*4)!=find) ++first;
        if (first==w) continue;
        while (last>first && matches(row+last*4)!=find) --last;
        left=std::min(left,first); top=std::min(top,y);
        right=std::max(right,last); bottom=y;
    }
    if (right<=0 && bottom<=0) return rect();
    return rect(left,top,right-left+1,bottom-top+1);
}

extern "C" uint64_t bvnrt_op_istype(uint64_t,uint64_t);

uint32_t packedPixel(const uint8_t* p) {
    return (uint32_t(p[3])<<24)|(uint32_t(p[0])<<16)|(uint32_t(p[1])<<8)|p[2];
}
uint32_t readPixel32(const Raster& image,const uint8_t* p,bool transparent) {
    if (!transparent) return packedPixel(p);
    if (!image.partialRow.empty()) {
        uint32_t index=uint32_t((p-image.rgba.data())/4);
        auto i=std::lower_bound(image.partialRow.begin(),image.partialRow.end(),index,
                                [](auto& pair,uint32_t i){ return pair.first<i; });
        if (i!=image.partialRow.end() && i->first==index) return i->second;
    }
    int alpha=p[3];
    if (!alpha) return 0;
    if (alpha==255) return 0xff000000u|(uint32_t(p[0])<<16)|(uint32_t(p[1])<<8)|p[2];
    // The Flash reader uses a truncated 8.8 reciprocal and rounds ties down.
    unsigned reciprocal=reciprocals[alpha];
    uint32_t color=alpha;
    for (int i=0;i<3;++i) {
        int c=(p[i]*alpha+127)/255;
        color=(color<<8)|uint32_t((c*reciprocal+127)>>8);
    }
    return color;
}

#include "flash_pixel_blocks.inl"
#include "flash_perlin.inl"
#include "flash_encode.inl"

// Both methods round the two endpoints independently, then clip to the
// destination. The first clipped pixel always corresponds to vector index 0.
template<bool write>
uint64_t pixelVector(uint64_t self,int argc,uint64_t* args) {
    auto fail=[](const char* name,const char* message) {
        as3rt_raise_error(name,message);
        return as3rt_undefined();
    };
    if (argc!=(write ? 2 : 1))
        return fail("ArgumentError","Error #1063: Argument count mismatch.");
    auto nullish=[](uint64_t a){ return as3rt_tag_of(a)==4 || as3rt_tag_of(a)==5; };
    auto rect=args[0];
    auto uintType=as3rt_domain_get_definition(0,"uint");
    if (!nullish(rect) && !as3rt_to_bool(bvnrt_op_istype(rect,as3rt_domain_get_definition(0,"Rectangle"))))
        return fail("TypeError","Error #1034: Type Coercion failed.");
    if constexpr (write) {
        uint64_t element=0;
        if (!nullish(args[1]) && (!as3rt_vector_element(args[1],element) || element!=uintType))
            return fail("TypeError","Error #1034: Type Coercion failed.");
    }
    if (nullish(rect) || (write && nullish(args[1])))
        return fail("TypeError","Error #2007: Parameter must be non-null.");
    double x=as3rt_get_number_prop(rect,"x"), y=as3rt_get_number_prop(rect,"y");
    double rw=as3rt_get_number_prop(rect,"width"), rh=as3rt_get_number_prop(rect,"height");
    bool opaque=write && !as3rt_to_bool(as3rt_get_prop(self,"transparent"));
    if (as3rt_exception_pending()) return as3rt_undefined();
    auto& surfaces=FlashApi::active->display().surfaces;
    auto it=surfaces.find(self);
    if (it==surfaces.end() || it->second.width<=0 || it->second.height<=0)
        return fail("ArgumentError","Error #2015: Invalid BitmapData.");
    auto& s=it->second;
    int w=int(s.width),h=int(s.height);
    const auto area=clippedRect(x,y,rw,rh,w,h);
    int x0=area.x, x1=x0+area.w, y0=area.y, y1=y0+area.h;
    int count=int(area.count());
    if constexpr (write) {
        if (!count) return as3rt_undefined();
        Pixels dst;
        bool ok=as3rt_with_uint_vector(args[1],count,[&](const uint64_t* input) {
            dst=writable(s,count==w*h);
            if (!dst) return;
            forgetPartial(*dst,x0,y0,x1-x0,y1-y0);
            for (int row=y0;row<y1;++row) {
                auto p=dst->rgba.data()+4*(size_t(row)*w+x0);
                for (int col=x0;col<x1;++col,p+=4) {
                    uint32_t argb=uint32_t(as3rt_payload(*input++));
                    if (opaque) argb|=0xff000000;
                    put(p,argb>>24 ? argb : 0);
                }
            }
        });
        if (!ok) return fail("RangeError","Error #2006: The supplied index is out of bounds.");
        if (!dst) return fail("ArgumentError","Error #2015: Invalid BitmapData.");
        replace(s,std::move(dst));
        return as3rt_undefined();
    } else {
        auto out=as3rt_instance_new(as3rt_vector_class(uintType),{as3rt_int(count)});
        // A freshly allocated uint vector is already filled with zeros.
        if (!count || as3rt_exception_pending() || s.layers.empty()) return out;
        auto direct=plainRaster(s,true);
        bool solid=direct && direct->width==1 && direct->height==1;
        auto src=direct ? s.layers.front().raster : snapshot(s);
        if (!src) return fail("ArgumentError","Error #2015: Invalid BitmapData.");
        bool ok=as3rt_with_uint_vector(out,count,[&](uint64_t* output) {
            if (solid) {
                std::fill_n(output,count,as3rt_pack(2,readPixel32(*src,src->rgba.data(),s.transparent)));
                return;
            }
            for (int row=y0;row<y1;++row) {
                auto p=src->rgba.data()+4*(size_t(row)*w+x0);
                for (int col=x0;col<x1;++col,p+=4)
                    *output++=as3rt_pack(2,readPixel32(*src,p,s.transparent));
            }
        });
        if (!ok) return fail("RangeError","Error #2006: The supplied index is out of bounds.");
        return out;
    }
}

template<bool write,bool argb>
uint64_t pixel(uint64_t self,int argc,uint64_t* a) {
    auto empty=write ? as3rt_undefined() : as3rt_int(0);
    if (argc<(write ? 3 : 2)) return empty;
    auto& surfaces=FlashApi::active->display().surfaces;
    auto* surface=surfaces.lookup(self);
    if (!surface) return invalidBitmap();
    auto& s=*surface;
    double x=std::trunc(as3rt_to_number(a[0])),y=std::trunc(as3rt_to_number(a[1]));
    if (!(x>=0 && x<s.width && y>=0 && y<s.height)) return empty;
    int index=4*(int(y)*int(s.width)+int(x));
    if constexpr (write) {
        // Consecutive writes to a private, materialized surface may edit
        // its bytes directly. Clone, draw, filters and GPU uploads keep the
        // old image identity until a copy-on-write or a storage transfer.
        const auto* base=plainRaster(s);
        Pixels out;
        if (!base || base->uploaded || s.layers.front().raster.use_count()!=1) {
            out=writable(s);
            if (!out) return empty;
            base=out.get();
        }
        auto p=base->rgba.data()+index;
        auto v=as3rt_to_number(a[2]);
        uint32_t color=v>=0 && v<4294967296. ? uint32_t(v) :
                       std::isfinite(v) ? uint32_t(int64_t(std::fmod(v,4294967296.))) : 0;
        if (!argb) color=(color&0xffffff)|(uint32_t(p[3])<<24);
        if (!s.transparent) color|=0xff000000;
        put(p,color>>24 ? color : 0);
        if (!base->partialRow.empty()) forgetPartial(*base,int(x),int(y),1,1);
        if (out) replace(s,std::move(out));
        else s.readCache.reset();
        return empty;
    } else {
        // No callbacks or mutations occur between this borrow and the read.
        auto src=plainRaster(s,true);
        if (!src) {
            if (!s.readCache) s.readCache=flatten(s);
            src=s.readCache.get();
        }
        if (!src) return empty;
        auto p=src->rgba.data()+(src->rgba.size()==4 ? 0 : index);
        uint32_t color=readPixel32(*src,p,s.transparent);
        if (!argb) color&=0xffffff;
        return as3rt_double(color);
    }
}
template<bool fill>
uint64_t changeRect(uint64_t self, int argc, uint64_t* a) {
    if (argc < 2) return as3rt_undefined();
    auto& surfaces = FlashApi::active->display().surfaces;
    auto it = surfaces.find(self);
    if (it == surfaces.end()) return invalidBitmap();
    auto& s = it->second;
    int x = coord(a[0],"x"), y = coord(a[0],"y");
    int endX = std::min(int(s.width),x + coord(a[0],"width"));
    int endY = std::min(int(s.height),y + coord(a[0],"height"));
    uint32_t color = 0;
    DlLeaf transform;
    if (fill) {
        color = uint32_t(int64_t(as3rt_to_number(a[1])));
        if (!s.transparent) color |= 0xff000000;
    } else applyLeafColor(transform,a[1]);
    if (x <= 0 && y <= 0 && endX == s.width && endY == s.height) {
        if (fill) { fillSurface(s,color); return as3rt_undefined(); }
        if (transform.ctAdd[3] == 0 && transform.ctMul[3] == 1) {
            s.readCache.reset();
            for (auto& lf : s.layers) applyLeafColor(lf,a[1]);
            return as3rt_undefined();
        }
    }
    auto image = flatten(s);
    if (!image) return as3rt_undefined();
    for (int v = std::max(y,0); v < endY; ++v) for (int u = std::max(x,0); u < endX; ++u) {
        auto p = &image->rgba[(v * image->width + u)*4];
        if (fill) put(p,color);
        else for (int k = 0; k < 4; ++k) p[k] = channel(p[k]*transform.ctMul[k]+transform.ctAdd[k]*255);
    }
    replace(s,image);
    return as3rt_undefined();
}
} // namespace

#include "flash_mask_overlap.inl"

std::shared_ptr<const std::vector<uint8_t>> decodeSwfTexture(unsigned tag,
    const std::vector<uint8_t>& bytes,unsigned width,unsigned height) {
    if (!width || !height || size_t(width)*height>maxPixels) return {};
    if (tag==6 || tag==21) {
        auto image=decode({},&bytes);
        if (!image || image->width!=width || image->height!=height) return {};
        return {image,&image->rgba};
    }
    auto pixels=decodeEmbedded(tag,bytes,width,height);
    if (pixels.size()!=size_t(width)*height*4) return {};
    return std::make_shared<const std::vector<uint8_t>>(std::move(pixels));
}

std::shared_ptr<const Raster> decodeTimelineBitmap(const std::vector<uint8_t>& body,
                                                     const RtBitmapRange& range,unsigned w,unsigned h) {
    if (!w || !h || size_t(w)*h>maxPixels || range.offset>body.size() ||
        range.length>body.size()-range.offset || range.length>(16u<<20)) return {};
    const auto* start=body.data()+range.offset;
    std::vector<uint8_t> bytes(start,start+range.length);
    if (range.tag==6 || range.tag==21) {
        auto p=decode({},&bytes);
        return p && p->width==w && p->height==h ? p : nullptr;
    }
    auto result=std::make_shared<Raster>();
    result->width=w;
    result->height=h;
    result->rgba=decodeEmbedded(range.tag,bytes,w,h);
    return result->rgba.size()==size_t(w)*h*4 ? result : nullptr;
}

void attachBitmapSource(DlLeaf& leaf,const RtSwfTimeline& tl) {
    auto i=tl.embeddedBitmaps.find(leaf.charId);
    if (i==tl.embeddedBitmaps.end()) return;
    auto& source=i->second;
    if (!source.pixels) {
        auto r=std::make_shared<Raster>();
        auto bounds=tl.bitmapBounds.find(leaf.charId);
        if (bounds==tl.bitmapBounds.end()) return;
        r->width=unsigned(bounds->second.width());
        r->height=unsigned(bounds->second.height());
        r->deferred=[tag=source.tag,bytes=source.bytes,w=r->width,h=r->height] {
            return decodeEmbedded(tag,*bytes,w,h);
        };
        source.pixels=std::move(r);
    }
    leaf.raster=source.pixels;
    leaf.imageWidth=float(leaf.raster->width);
    leaf.imageHeight=float(leaf.raster->height);
}

bool bindBitmapSymbol(DisplayList& dl,DisplayList::Surface& surface,int movieId,int symbolId) {
    auto* movie=dl.movie(movieId);
    if (!movie || !movie->timeline) return false;
    const auto& tl=*movie->timeline;
    auto b=tl.bitmapBounds.find(symbolId);
    if (b==tl.bitmapBounds.end()) return false;
    DlLeaf image;
    image.charId=symbolId;
    image.movieId=movieId;
    image.gfxpackId=movie->gfxpackId;
    image.imageWidth=surface.width=b->second.width();
    image.imageHeight=surface.height=b->second.height();
    auto alpha=tl.bitmapAlpha.find(symbolId);
    surface.transparent=alpha==tl.bitmapAlpha.end() || alpha->second;
    attachBitmapSource(image,tl);
    surface.layers.push_back(std::move(image));
    return true;
}

std::shared_ptr<const Raster> symbolPixels(int movie,int symbol) {
    auto* dl=DisplayList::g_active;
    auto* def=dl ? dl->movie(movie) : nullptr;
    if (!def) return {};
    DlLeaf leaf;
    leaf.movieId=movie; leaf.charId=symbol; leaf.gfxpackId=def->gfxpackId;
    if (def->timeline) attachBitmapSource(leaf,*def->timeline);
    if (leaf.raster) return leaf.raster;
    RtBounds box;
    auto src=sourceImage(leaf,box);
    if (!src.pixels) return {};
    auto r=allocate(src.width,src.height);
    if (!r) return {};
    for (unsigned y=0;y<src.height;++y)
        std::copy_n(src.row(y),src.width*4,&r->rgba[size_t(y)*src.width*4]);
    return r;
}

std::shared_ptr<const Raster> bitmapSnapshot(DisplayList::Surface& surface) {
    return visualSnapshot(surface);
}
struct DlNode::PlaneCache {
    DisplayList::Surface source;
    std::shared_ptr<const Raster> pixels;
};

bool composePlane(const DlNode& node,DisplayList::Surface& surface,DlLeaf& leaf,
                  const PlaneProjection& camera,bool snapshotDraw) {
    auto& cache=node.spatial->cache;
    std::shared_ptr<const Raster> pixels;
    if (cache && cache->source.width==surface.width && cache->source.height==surface.height &&
        cache->source.layers.size()==surface.layers.size() &&
        std::equal(cache->source.layers.begin(),cache->source.layers.end(),surface.layers.begin(),sameLayer)) {
        pixels=cache->pixels;
    } else {
        pixels=bitmapSnapshot(surface);
        if (!pixels) return false;
        cache.reset();
        if (surface.layers.size()<=32 && surface.width*surface.height<=256*1024)
            cache=std::make_shared<DlNode::PlaneCache>(DlNode::PlaneCache{std::move(surface),pixels});
    }
    if (!snapshotDraw) {
        leaf.raster=pixels;
        leaf.imageWidth=float(pixels->width);
        leaf.imageHeight=float(pixels->height);
        leaf.projection=std::make_shared<PlaneProjection>(camera);
        leaf.screenClip=true;
        leaf.sampling=DlLeaf::Sampling::Linear;
        return true;
    }
    // BitmapData.draw freezes its source. Resolve perspective here, so
    // subsequent reads, filters and draws all see the same clipped pixels.
    auto src=view(pixels);
    if (!src.pixels) return false;
    auto& m=leaf.world;
    const auto mapping=camera.compose({m.a,m.b,m.c,m.d,m.tx,m.ty});
    double l=1.e20,t=l,r=-l,b=r;
    for (double sx:{0.,double(src.width)}) for (double sy:{0.,double(src.height)}) {
        auto x=sx,y=sy;
        if (mapping.depth(x,y)<=1e-7 || !mapping.project(x,y)) return false;
        l=std::min(l,x); t=std::min(t,y); r=std::max(r,x); b=std::max(b,y);
    }
    if (leaf.hasScrollRect) {
        l=std::max(l,leaf.srX); t=std::max(t,leaf.srY);
        r=std::min(r,leaf.srX+leaf.srW); b=std::min(b,leaf.srY+leaf.srH);
    }
    if (r<=l || b<=t) return true;
    l=std::floor(l); t=std::floor(t);
    const double w=std::ceil(r)-l,h=std::ceil(b)-t;
    if (!(w>0 && h>0 && w<=4096 && h<=4096 && w*h<=1024*1024)) return false;
    auto result=std::make_shared<Raster>();
    result->width=unsigned(w);
    result->height=unsigned(h);
    result->rgba.resize(result->width*result->height*4);
    for (unsigned j=0;j<result->height;++j) for (unsigned i=0;i<result->width;++i) {
        double x=l+i+.5,y=t+j+.5;
        if (!mapping.unproject(x,y) || !(x>=0 && x<src.width && y>=0 && y<src.height)) continue;
        sampleRgba(src,float(x/src.width),float(y/src.height),true,1,
                   result->rgba.data()+4*(j*result->width+i));
    }
    leaf.raster=result;
    leaf.world=Movement{1,0,0,1,float(l),float(t)};
    leaf.imageWidth=float(w); leaf.imageHeight=float(h);
    leaf.sampling=DlLeaf::Sampling::Point;
    return true;
}

std::shared_ptr<const Raster> isolatedBitmap(const DisplayList::Surface& s, bool group) {
    if (s.layers.empty()) return {};
    if (s.rawAlpha && !s.transparent && plainRaster(s)) return visualSnapshot(s);
    // A lone offset layer still has an interior boundary in the original
    // bitmap. Resolve it before minification, as with multiple layers.
    bool needed=group && (s.layers.size()>1 || ((s.layers.front().world.tx || s.layers.front().world.ty) &&
        s.width*s.height<=1024*1024));
    for (const auto& leaf:s.layers) {
        // Keep the GPU mask sampler for unsupported CPU mask shapes.
        if (leaf.shapeMask || leaf.maskSymbol) return {};
        if (leaf.blendMode!=Normal) needed=true;
    }
    return needed ? snapshot(s) : nullptr;
}
static void prepareFilterLayer(DlLeaf& layer,bool stagePixels);

// BitmapData.draw clips the submitted source to its destination. A
// display-list group uses the union of its children, including negative
// coordinates. No blend is applied to an overlap until it has been drawn.
static bool outsideViewport(float l,float t,float r,float b) {
    // Keep one stage pixel for subpixel alignment and the bilinear fringe.
    // Offscreen group culling must conservatively cover the native arena
    // as well as the narrower 800-wide Flash document.
    return l>1401 || t>601 || r<-135 || b<-1;
}

static bool groupLayers(std::vector<DlLeaf>& layers,size_t first,int mode,
                        const Surface* dst,const DlNode* node,double opacity,bool viewport=false,
                        bool requireSurface=false) {
    if (first>=layers.size()) return true;
    const bool cached=node && node->cacheRequested;
    if (first+1==layers.size() && !(cached && layers[first].blendMode!=Normal)) {
        layers[first].blendMode=mode;
        layers[first].alpha*=opacity;
        return true;
    }
    if (!requireSurface && cached && mode==Normal && std::all_of(layers.begin()+first,layers.end(),
            [](const auto& layer){return layer.blendMode==Normal;})) return true;
    float left=INFINITY,top=INFINITY,right=-INFINITY,bottom=-INFINITY;
    bool coverage=mode==Alpha;
    for (size_t i=first;i<layers.size();++i) {
        const auto& leaf=layers[i];
        if (leaf.shapeMask || leaf.maskSymbol) return false;
        if (leaf.projection) viewport=false;
        coverage|=leaf.blendMode==Alpha || leaf.blendMode==Erase ||
                  leaf.blendMode==Subtract || leaf.blendMode==Invert;
        RtBounds box;
        sourceImage(leaf,box,true);
        if (!box.valid || box.width()<=0 || box.height()<=0) return false;
        auto [x0,x1,y0,y1]=layerBounds(leaf,box);
        if (x1<=x0 || y1<=y0) continue;
        left=std::min(left,x0);
        top=std::min(top,y0);
        right=std::max(right,x1);
        bottom=std::max(bottom,y1);
    }
    left=std::floor(left); top=std::floor(top);
    right=std::ceil(right); bottom=std::ceil(bottom);
    if (dst) {
        left=std::max(0.f,left);
        top=std::max(0.f,top);
        right=std::min(dst->width,right);
        bottom=std::min(dst->height,bottom);
    }
    if (right<=left || bottom<=top || (viewport && outsideViewport(left,top,right,bottom))) {
        layers.resize(first);
        return true;
    }
    // Only a final, non-nested viewport group can be deferred. A pixel
    // read, mask, projection, filter input or destination-sensitive operation
    // must still observe the fully composed CPU surface in Flash order.
    if (viewport && node && !cached && !coverage && (right-left)*(bottom-top)>=96*96 &&
        (mode==Normal || mode==Add || mode==Lighten || mode==Darken || mode==Screen) &&
        std::all_of(layers.begin()+first,layers.end(),[](const DlLeaf& leaf){
            return !leaf.maskRaster && !leaf.masked && !leaf.windowLayer.owner &&
                (leaf.blendMode==Normal || leaf.blendMode==Lighten ||
                 leaf.blendMode==Darken || leaf.blendMode==Screen);
        }) && !std::getenv("BVN_CPU_GROUPS")) {
        for (size_t i=first;i<layers.size();++i)
            layers[i].windowLayer={node->atom,mode,float(opacity)};
        return true;
    }
    DisplayList::Surface source;
    source.width=right-left;
    source.height=bottom-top;
    if (!(source.width<=32767 && source.height<=32767 &&
          source.width*source.height<=maxPixels)) return false;
    source.layers.assign(layers.begin()+first,layers.end());
    for (auto& leaf:source.layers) {
        if (node) prepareFilterLayer(leaf,true);
        leaf.world.tx-=left;
        leaf.world.ty-=top;
        if (leaf.maskRaster) {
            leaf.maskWorld.tx-=left;
            leaf.maskWorld.ty-=top;
        }
        if (leaf.hasScrollRect) {
            leaf.srX-=left;
            leaf.srY-=top;
        }
    }
    // A cache is initially transparent; a non-cached layer establishes
    // the background on the first touch (important for erase/alpha).
    LoadProfile groupCost;
    auto image=coverage && !cached ? flatten<false,true>(source,{},mode==Alpha,opacity) : flatten(source);
    if (const auto ms=groupCost.lap();ms>1.0) {
        std::printf("[layer-compose] movie=%d symbol=%d frame=%d mode=%d opacity=%.2f cached=%d "
                    "window=%d bounds=%.0f,%.0f,%.0fx%.0f n=%zu ms=%.3f children=",
                    node?node->movieId:-1,node?node->symbol:0,node?node->currentFrame:0,
                    mode,opacity,int(cached),int(viewport),left,top,source.width,source.height,
                    source.layers.size(),ms);
        for (size_t i=0;i<std::min<size_t>(source.layers.size(),16);++i) {
            const auto& lf=source.layers[i];
            std::printf(" %d/%d.%d%c%c",lf.movieId,lf.charId,lf.blendMode,
                        lf.hasScrollRect?'c':'-',lf.raster?'r':lf.image?'i':'s');
        }
        std::printf("\n");
    }
    if (!image) return false;
    DlLeaf group;
    group.raster=std::move(image);
    group.imageWidth=source.width;
    group.imageHeight=source.height;
    group.world=Movement::translate(left,top);
    group.sampling=DlLeaf::Sampling::Point;
    group.blendMode=mode;
    group.alpha=mode==Alpha && !cached ? 1. : opacity;
    if (node) {
        group.owner=node->atom;
        group.name=node->name;
        group.depth=layers[first].depth;
    }
    layers.resize(first+1);
    layers[first]=std::move(group);
    return true;
}
bool groupBitmapDraw(DisplayList::Surface& dst,size_t first,int mode) {
    return groupLayers(dst.layers,first,mode,&dst,nullptr,1);
}
void compositeMaskInput(const DlNode& node,std::vector<DlLeaf>& leaves,size_t first) {
    // A cacheAsBitmap alpha mask multiplies the combined color once. Per-leaf
    // masking would let the bottom child bleed through the overlapping one.
    // The caller applies this mask even if a GPU-only child or size limit
    // prevents flattening. Preserve any independent descendant stencils.
    if (leaves.size()<=first+1) return;
    for (size_t i=first;i<leaves.size();++i)
        if (leaves[i].shapeMask==node.maskAtom) leaves[i].shapeMask=0;
    groupLayers(leaves,first,Normal,nullptr,&node,1.,false,true);
}
void compositeContainer(const DlNode& node,std::vector<DlLeaf>& leaves,size_t first,
                        int mode,double alpha,bool viewport) {
    if (groupLayers(leaves,first,mode,nullptr,&node,alpha,viewport)) return;
    // Keep GPU-only mask geometry and excessively large groups renderable.
    for (size_t i=first;i<leaves.size();++i) {
        if (leaves[i].blendMode==Normal) leaves[i].blendMode=mode;
        leaves[i].alpha*=alpha;
    }
}
void resolveBitmapDraw(DisplayList::Surface& surface) {
    if (auto pixels=flatten(surface)) replace(surface,std::move(pixels));
}

struct DisplayFilters {
    std::vector<RtFilter> filters;
    std::shared_ptr<const RtColorMatrix> singleMatrix;
    FilterMargins pad;
    FilterMargins colorEdge;
    Surface snapshot;
    std::shared_ptr<const Raster> result;
    void updateColorEdge() {
        if (filters.size()!=1) return;
        const auto& f=filters.front();
        if (f.displacement && f.displacement->mode==DisplacementMap::Color && f.alpha>0)
            colorEdge=displacementMargins(f);
    }
};

void includeFilterMargins(const DlNode& node,RtBounds& bounds) {
    if (!node.filters || !bounds.valid) return;
    auto m=node.filters->pad;
    m.append(node.filters->colorEdge);
    bounds.xmin-=m.left;
    bounds.xmax+=m.right;
    bounds.ymin-=m.top;
    bounds.ymax+=m.bottom;
}

void filterReferences(const DlNode& node,std::vector<uint64_t>& edges) {
    for (const auto& f:node.filters->filters)
        if (f.displacement) edges.push_back(f.displacement->bitmap);
}

// AS3 returns fresh filter objects even when the visible parameters
// did not change. Only compare immutable filters. DisplacementMapFilter
// reads live BitmapData and must refresh its own snapshot on each draw.
static bool sameFilters(const std::vector<RtFilter>& a,const std::vector<RtFilter>& b) {
    auto same=[](const RtFilter& x,const RtFilter& y) {
        return x.type==y.type && !x.displacement && !y.displacement &&
            x.rgb==y.rgb && x.alpha==y.alpha && x.blurX==y.blurX && x.blurY==y.blurY &&
            x.strength==y.strength && x.angle==y.angle && x.distance==y.distance &&
            x.quality==y.quality && x.inner==y.inner && x.knockout==y.knockout &&
            x.hideObject==y.hideObject && x.full==y.full &&
            x.highlightColor==y.highlightColor && x.highlightAlpha==y.highlightAlpha &&
            x.matrixX==y.matrixX && x.matrixY==y.matrixY && x.divisor==y.divisor &&
            x.bias==y.bias && x.preserveAlpha==y.preserveAlpha && x.clamp==y.clamp &&
            x.matrix==y.matrix && x.kernel==y.kernel &&
            std::equal(x.stops.begin(),x.stops.end(),y.stops.begin(),y.stops.end(),
                [](const RtFilter::Stop& p,const RtFilter::Stop& q) {
                    return p.color==q.color && p.alpha==q.alpha && p.ratio==q.ratio;
                });
    };
    return std::equal(a.begin(),a.end(),b.begin(),b.end(),same);
}

static void assignFilters(DlNode& n,std::vector<RtFilter> values) {
    if (n.filters && sameFilters(n.filters->filters,values)) return;
    n.filterCount=int(values.size()); n.filterSummary.clear(); n.filters.reset();
    if (values.empty()) return;
    n.filters=std::make_shared<DisplayFilters>();
    auto& chain=*n.filters;
    chain.filters=std::move(values);
    chain.updateColorEdge();
    for (const auto& filter:chain.filters) {
        if (!n.filterSummary.empty()) n.filterSummary+="+";
        n.filterSummary+=filterShortName(filter.type);
        chain.pad.append(surfaceMargins(filter));
    }
    if (n.filterCount==1 && chain.filters.front().type==RtFilter::ColorMatrix)
        chain.singleMatrix=std::make_shared<RtColorMatrix>(chain.filters.front().matrix);
}
void setDisplayFilters(DlNode& n, uint64_t array) {
    std::vector<RtFilter> values;
    if (as3rt_tag_of(array)==9) {
        int len=int(std::clamp(as3rt_to_number(as3rt_get_prop(array,"length")),0.,255.));
        for (int i=0;i<len;++i) {
            RtFilter f;
            auto filter=as3rt_get_prop(array,std::to_string(i));
            if (as3rt_tag_of(filter)!=7) {
                as3rt_raise_error("ArgumentError","Error #2005: Invalid filter.");
                return;
            }
            if (readFilter(filter,f)) values.push_back(std::move(f));
        }
        n.scriptedAppearance=true;
    }
    assignFilters(n,std::move(values));
}
void setTimelineFilters(DlNode& n,const RtFilterList& filters) {
    assignFilters(n,filters ? *filters : std::vector<RtFilter>{});
}
uint64_t getDisplayFilters(uint64_t self,int,uint64_t*) {
    auto result=as3rt_new_array();
    auto node=DisplayList::g_active ? DisplayList::g_active->node(self) : nullptr;
    if (node && node->filters)
        for (const auto& f:node->filters->filters) as3rt_array_push(result,writeFilter(f));
    return result;
}

// A filtered group is flattened before render_cmd can resolve the sampler
// from the SWF fill. Respect explicit Bitmap.smoothing on the child first.
static void prepareFilterLayer(DlLeaf& layer, bool stagePixels) {
    using Sampling = DlLeaf::Sampling;
    const bool inherit = layer.sampling == Sampling::Inherit;
    if (inherit && !layer.image && !layer.raster && DisplayList::g_active) {
        auto* movie = DisplayList::g_active->movie(layer.movieId);
        if (movie && movie->timeline) {
            const auto& fills = movie->timeline->bitmapFills;
            auto it = fills.find(layer.charId);
            if (it != fills.end()) layer.sampling = it->second.smooth ? Sampling::Linear : Sampling::Point;
        }
    }
    // AIR's filtered bitmap spans start on a quarter-pixel grid. Preserve
    // precise transforms for rotated layers and explicitly smoothed Bitmaps.
    auto& m = layer.world;
    if (stagePixels && !m.b && !m.c && layer.sampling != Sampling::Inherit &&
        (inherit || layer.sampling == Sampling::Point)) {
        m.tx = std::floor(m.tx*4 + .5f)*.25f;
        m.ty = std::floor(m.ty*4 + .5f)*.25f;
    }
}

// DisplayObject.filters in COLOR mode also paints the sampling margins.
// The displacement map is still relative to the original image. Padding
// the input would shift the map and lose its transparent interior pixels.
static Pixels displaceDisplay(const Surface& surface,const RtFilter& f,int x,int y) {
    auto source=flatten(surface);
    if (!source) return {};
    int w=int(source->width),h=int(source->height);
    auto result=allocate(w+2*x,h+2*y);
    if (!result) return {};
    uint8_t tint[4];
    put(tint,(f.rgb&0xffffff) | (uint32_t(std::clamp(f.alpha,0.f,1.f)*255)<<24));
    for (int row=0;row<h+2*y;++row) {
        auto out=result->rgba.data()+size_t(row)*result->width*4;
        const bool inside=row>=y && row<y+h;
        if (inside)
            std::memcpy(out+4*x,source->rgba.data()+size_t(row-y)*w*4,size_t(w)*4);
        for (int i=0;i<(inside ? x : w+2*x);++i) std::memcpy(out+4*i,tint,4);
        if (inside && x) std::memcpy(out+4*(w+x),out,size_t(x)*4);
    }
    displaceRegion(*result,*source,-x,-y,f);
    return result;
}

void renderDisplayFilters(const DlNode& n, RtBounds b, const Movement& world, double alpha,
                          const RtBounds& clip, std::vector<DlLeaf>& leaves, size_t first,bool allowMatrix,bool viewport) {
    auto& cache = *n.filters;
    // Single-image color filters don't need a CPU surface or texture upload.
    // Group filters must operate after the children have been composited.
    if (allowMatrix && cache.singleMatrix && leaves.size() == first + 1 && !leaves[first].colorMatrix) {
        const auto& m = *cache.singleMatrix;
        if (alpha == 1 || (!m[3] && !m[8] && !m[13] && !m[15] && !m[16] && !m[17] && !m[19])) {
            leaves[first].colorMatrix = cache.singleMatrix;
            return;
        }
    }
    float det = world.a*world.d - world.b*world.c;
    if (!b.valid || !det || alpha <= 0) return;
    // AIR runs the filter kernel after transforming the source. In stage
    // pixels a 5x5 glow has a six-pixel margin at quality 3, even for a
    // nonuniformly scaled or rotated sprite. Integer translations reuse
    // the same cached raster, preserving fractional positions inside it.
    auto placement = Movement::translate(std::floor(world.tx + .5f), std::floor(world.ty + .5f));
    auto relative = world;
    relative.tx -= placement.tx;
    relative.ty -= placement.ty;
    RtBounds pixels;
    for (float x : {b.xmin,b.xmax}) for (float y : {b.ymin,b.ymax}) {
        float u,v;
        relative.apply(x,y,u,v);
        if (!pixels.valid) pixels={u,v,u,v,true};
        else {
            pixels.xmin=std::min(pixels.xmin,u); pixels.xmax=std::max(pixels.xmax,u);
            pixels.ymin=std::min(pixels.ymin,v); pixels.ymax=std::max(pixels.ymax,v);
        }
    }
    // Logical DisplayObject bounds omit the filters of its descendants.
    // Their already composited rasters carry the actual extents in stage
    // pixels, including directional offsets under a mirrored parent.
    // Expand only the paint surface, never getBounds or hit geometry.
    for (size_t i=first;i<leaves.size();++i) {
        const auto& leaf=leaves[i];
        if (!leaf.raster || leaf.projection) continue;
        auto [x0,x1,y0,y1]=layerBounds(leaf,{0,0,leaf.imageWidth,leaf.imageHeight,true});
        if (!(x1>x0 && y1>y0) || !std::isfinite(x0+x1+y0+y1)) continue;
        pixels.xmin=std::min(pixels.xmin,x0-placement.tx);
        pixels.xmax=std::max(pixels.xmax,x1-placement.tx);
        pixels.ymin=std::min(pixels.ymin,y0-placement.ty);
        pixels.ymax=std::max(pixels.ymax,y1-placement.ty);
    }
    for (auto& f:cache.filters) {
        if (f.displacement && refreshDisplacement(f)) {
            cache.result.reset();
            cache.updateColorEdge();
        }
    }
    auto padded=[&](RtBounds r) {
        r.xmin=std::floor(r.xmin)-cache.pad.left; r.ymin=std::floor(r.ymin)-cache.pad.top;
        r.xmax=std::ceil(r.xmax)+cache.pad.right; r.ymax=std::ceil(r.ymax)+cache.pad.bottom;
        return r;
    };
    auto fits=[](const RtBounds& r) {
        return r.width()>0 && r.height()>0 && r.width()<=32767 && r.height()<=32767 &&
               r.width()*r.height()<=maxPixels;
    };
    pixels=padded(pixels);
    const bool stagePixels=fits(pixels);
    Movement inv;
    if (stagePixels) {
        // Use the padded result, never the source bounds: glow, shadows and
        // displacement may still contribute at the edges of the stage.
        const auto& edge=cache.colorEdge;
        if (viewport && outsideViewport(pixels.xmin+placement.tx-edge.left,pixels.ymin+placement.ty-edge.top,
                                        pixels.xmax+placement.tx+edge.right,pixels.ymax+placement.ty+edge.bottom) &&
            std::none_of(leaves.begin()+first,leaves.end(),[](const auto& l) {
                return l.projection || l.shapeMask || l.maskSymbol;
            })) {
            leaves.resize(first);
            return;
        }
        b=pixels;
        inv=Movement::translate(-placement.tx-b.xmin,-placement.ty-b.ymin);
    } else {
        // Keep a bounded local representation for extreme zooms.
        b=padded(b);
        if (!fits(b)) return;
        placement=world;
        inv=Movement{world.d/det,-world.b/det,-world.c/det,world.a/det,-b.xmin,-b.ymin};
        inv=inv.mul(Movement::translate(-world.tx,-world.ty));
    }
    Surface surface;
    surface.width = b.width(); surface.height = b.height();
    surface.layers.reserve(leaves.size()-first);
    for (auto it = leaves.begin()+first; it != leaves.end(); ++it) {
        // Leave nested shape masks on the GPU where alpha coverage is available.
        if (it->shapeMask || it->maskSymbol) return;
        auto layer = *it;
        prepareFilterLayer(layer,stagePixels);
        layer.world = inv.mul(layer.world);
        if (layer.maskRaster) layer.maskWorld=inv.mul(layer.maskWorld);
        layer.alpha /= alpha;
        if (layer.hasScrollRect) {
            if (!stagePixels && (world.b || world.c)) return;
            float x0, y0, x1, y1;
            inv.apply(float(layer.srX), float(layer.srY), x0,y0);
            inv.apply(float(layer.srX+layer.srW), float(layer.srY+layer.srH), x1,y1);
            layer.srX = std::max(0.f,std::min(x0,x1)); layer.srY = std::max(0.f,std::min(y0,y1));
            layer.srW = std::min(surface.width,std::max(x0,x1)) - layer.srX;
            layer.srH = std::min(surface.height,std::max(y0,y1)) - layer.srY;
        }
        surface.layers.push_back(std::move(layer));
    }
    auto matches=[&](const DisplayFilters& other) {
        const auto& prior=other.snapshot;
        return other.result && prior.width==surface.width && prior.height==surface.height &&
            std::equal(prior.layers.begin(),prior.layers.end(),surface.layers.begin(),surface.layers.end(),sameLayer);
    };
    if (!matches(cache)) {
        LoadProfile timing;
        std::shared_ptr<const Raster> pixels;
        // The index is only a hint. Require the exact source, sampler,
        // subpixel phase, transforms, masks and complete filter chain.
        // Keep each node's independent filter state for future AS3 writes.
        if (auto dl=DisplayList::g_active; dl && !surface.layers.empty() && !cache.filters.empty()) {
            const auto& head=surface.layers.front();
            size_t hash=unsigned(head.charId)*31u+unsigned(head.movieId);
            hash=hash*131+unsigned(surface.width)*17u+unsigned(surface.height);
            hash=hash*31+cache.filters.front().type;
            // Interleaved phases, tints and glow colors once evicted
            // each other on every draw. Probe a bounded set of weak hints.
            // Only a complete comparison may reuse the previous pixels.
            hash^=reinterpret_cast<uintptr_t>(head.raster.get())>>5;
            hash^=reinterpret_cast<uintptr_t>(head.image.get())>>5;
            hash^=cache.filters.front().rgb*0x9e3779b1u;
            hash^=hash>>16;
            constexpr size_t ways=4;
            auto& hints=dl->filteredSprites;
            auto* group=hints.data()+(hash%(hints.size()/ways))*ways;
            size_t replaceAt=ways-1;
            for (size_t i=0;i<ways;++i) {
                auto other=group[i].lock();
                if (!other || other.get()==&cache) {
                    replaceAt=std::min(replaceAt,i);
                } else if (matches(*other) && sameFilters(cache.filters,other->filters)) {
                    pixels=other->result;
                    replaceAt=i;
                    break;
                }
            }
            for (size_t i=replaceAt;i>0;--i) group[i]=std::move(group[i-1]);
            group[0]=n.filters;
        }
        int x=cache.colorEdge.left,y=cache.colorEdge.top;
        if (!pixels && (x || y) && fits({b.xmin-x,b.ymin-y,b.xmax+x,b.ymax+y,true}))
            pixels=displaceDisplay(surface,cache.filters.front(),x,y);
        if (!pixels) pixels=flatten(surface,cache.filters);
        if (auto ms=timing.lap();ms>1.)
            printf("[filter] movie=%d symbol=%d frame=%d filters=%zu layers=%zu flatten=%.2f ms "
                   "type=%s size=%dx%d radius=%.2f,%.2f quality=%d sample=%d\n",
                   n.movieId,n.symbol,n.currentFrame,cache.filters.size(),surface.layers.size(),ms,
                   n.filterSummary.c_str(),int(surface.width),int(surface.height),
                   cache.filters.empty()?0.:cache.filters.front().blurX,
                   cache.filters.empty()?0.:cache.filters.front().blurY,
                   cache.filters.empty()?0:cache.filters.front().quality,
                   surface.layers.empty()?-1:int(surface.layers.front().sampling));
        if (!pixels) return;
        cache.snapshot = std::move(surface); cache.result = pixels;
    }
    DlLeaf output;
    output.owner = n.atom; output.name = n.name;
    output.world = placement; output.alpha = alpha;
    output.blendMode = n.blendMode;
    output.hasScrollRect = clip.valid;
    output.srX = clip.xmin; output.srY = clip.ymin; output.srW = clip.width(); output.srH = clip.height();
    if (cache.colorEdge.left || cache.colorEdge.top) {
        float x=(float(cache.result->width)-b.width())*.5f;
        float y=(float(cache.result->height)-b.height())*.5f;
        b.xmin-=x; b.ymin-=y; b.xmax+=x; b.ymax+=y;
    }
    placeRaster(output,b,cache.result);
    leaves.resize(first);
    leaves.push_back(std::move(output));
}

void fillSurface(Surface& s, uint32_t color) {
    if (!(color >> 24)) { s.readCache.reset(); s.layers.clear(); return; }
    // A uniform BitmapData is a single texel scaled by the layer. Keep
    // the backing identity stable so repeated flashes reuse the same SRV.
    // The extra reference triggers the normal copy-on-write path even for
    // an actual 1x1 bitmap. Collisions only replace the cache's reference.
    struct Entry { uint32_t color=0; Pixels pixel; };
    static thread_local std::array<Entry,32> colors{};
    auto& entry=colors[(color*0x9e3779b1u)>>27];
    if (entry.color!=color) {
        auto pixel=allocate(1,1);
        put(pixel->rgba.data(),color);
        entry={color,std::move(pixel)};
    }
    replace(s,entry.pixel);
}
void applyLeafColor(DlLeaf& lf, uint64_t ct) {
    const char* mult[] = {"redMultiplier","greenMultiplier","blueMultiplier","alphaMultiplier"};
    const char* add[] = {"redOffset","greenOffset","blueOffset","alphaOffset"};
    for (int k = 0; k < 4; ++k) {
        float m = value(ct,mult[k],1);
        lf.ctMul[k] *= m;
        lf.ctAdd[k] = lf.ctAdd[k]*m + value(ct,add[k])/255.f;
    }
}
void installPixelMethods(uint64_t data) {
    as3rt_class_add_method(data,"encode",as3rt_make_host_function("encode",encodePixels));
    as3rt_class_add_method(data,"pixelDissolve",as3rt_make_host_function("pixelDissolve",dissolvePixels));
    as3rt_class_add_method(data,"perlinNoise",as3rt_make_host_function("perlinNoise",perlinPixels));
    as3rt_class_add_method(data,"noise",as3rt_make_host_function("noise",noisePixels));
    as3rt_class_add_method(data,"histogram",as3rt_make_host_function("histogram",histogramPixels));
    as3rt_class_add_method(data,"paletteMap",as3rt_make_host_function("paletteMap",palettePixels));
    as3rt_class_add_method(data,"floodFill",as3rt_make_host_function("floodFill",floodPixels));
    as3rt_class_add_method(data,"copyChannel",as3rt_make_host_function("copyChannel",copyChannel));
    as3rt_class_add_method(data,"merge",as3rt_make_host_function("merge",mergePixels));
    as3rt_class_add_method(data,"threshold",as3rt_make_host_function("threshold",thresholdPixels));
    as3rt_class_add_method(data,"hitTest",as3rt_make_host_function("hitTest",hitPixels));
    as3rt_class_add_method(data,"getPixels",as3rt_make_host_function("getPixels",pixelBytes<Transfer::Get>));
    as3rt_class_add_method(data,"setPixels",as3rt_make_host_function("setPixels",pixelBytes<Transfer::Set>));
    as3rt_class_add_method(data,"copyPixelsToByteArray",as3rt_make_host_function("copyPixelsToByteArray",pixelBytes<Transfer::Copy>));
    as3rt_class_add_method(data,"scroll",as3rt_make_host_function("scroll",scrollPixels));
    as3rt_class_add_method(data,"getVector",as3rt_make_host_function("getVector",pixelVector<false>));
    as3rt_class_add_method(data,"setVector",as3rt_make_host_function("setVector",pixelVector<true>));
    as3rt_class_add_method(data,"getColorBoundsRect",as3rt_make_host_function("getColorBoundsRect",colorBoundsRect));
    as3rt_class_add_method(data,"copyPixels",as3rt_make_host_function("copyPixels",copyPixels));
    as3rt_class_add_method(data,"getPixel",as3rt_make_host_function("getPixel",pixel<false,false>));
    as3rt_class_add_method(data,"getPixel32",as3rt_make_host_function("getPixel32",pixel<false,true>));
    as3rt_class_add_method(data,"setPixel",as3rt_make_host_function("setPixel",pixel<true,false>));
    as3rt_class_add_method(data,"setPixel32",as3rt_make_host_function("setPixel32",pixel<true,true>));
    as3rt_class_add_method(data,"generateFilterRect",as3rt_make_host_function("generateFilterRect",generateFilterRect));
    as3rt_class_add_method(data, "compare", as3rt_make_host_function("compare", compare));
    as3rt_class_add_method(data, "fillRect", as3rt_make_host_function("fillRect", changeRect<true>));
    as3rt_class_add_method(data, "colorTransform", as3rt_make_host_function("colorTransform", changeRect<false>));
    as3rt_class_add_method(data, "applyFilter", as3rt_make_host_function("applyFilter", applyFilter));
}
}
