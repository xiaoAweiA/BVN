// Integral single-rectangle Graphics.beginBitmapFill. The reference is
// BitmapSamplingProbe.as, run on desktop AIR with the CPU renderer.
#include "flash_canvas.hpp"
#include "render/premultiply_upload.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <unordered_map>
#if defined(__SSE2__) || (defined(_M_X64) && !defined(_M_ARM64EC))
#define BVN_FILL_SSE2 1
#include <emmintrin.h>
#endif

namespace bvn {
namespace {
// Rectangular BitmapData fills sample at destination pixel centres, even
// with smoothing disabled. A 2x WIC surface followed by a nearest sample
// instead samples at .75 and can move an entire column across a tile edge.
struct FillAxis {
    int64_t first,dx,dy;
    bool init(double a,double b,double x,double y,bool smooth) {
        if (!(std::abs(a)<=32768 && std::abs(b)<=32768)) return false;
        dx=std::llround(a*65536);
        dy=std::llround(b*65536);
        // A sheared sample uses half the length of the inverse axis, not
        // half its axis-aligned bounding box. Keep scanline steps in 16.16.
        double offset=std::nearbyint(((x-.5)*a+(y-.5)*b)*65536);
        double radius=std::nearbyint(.5*std::hypot(double(dx),double(dy)));
        double origin=offset+std::min<int64_t>(0,dx)+std::min<int64_t>(0,dy)+radius-
                      (smooth ? 32768 : 0);
        if (!(std::abs(origin)<double(INT64_MAX)/2)) return false;
        first=int64_t(origin);
        return true;
    }
};
struct FillTap { int lo,hi,fraction; };
static FillTap fillTap(int64_t position,int size,bool repeat,bool reverseVertical=false) {
    if (repeat) {
        // AIR wraps at the last representable 16.16 coordinate. One
        // unit per tile is visible on long strips and at negative edges.
        int64_t period=int64_t(size)*65536-1;
        if (position<0 || position>=period) {
            position%=period;
            if (position<0) position+=period;
        }
        if (!position && reverseVertical) position=period-1;
        int start=int(position>>16);
        return {start,start+1==size ? 0 : start+1,int((position>>8)&255)};
    }
    int64_t start=position>>16;
    int fraction=int((position>>8)&255);
    if (start<0) return {0,0,fraction};
    if (start>=size-1) return {size-1,size-1,fraction};
    return {int(start),int(start+1),fraction};
}

static int premulChannel(const uint8_t* p,int k) {
    return k==3 ? p[3] : (p[k]*p[3]+127)/255;
}
static void storeColor(uint8_t* dst,int k,int value) {
    // The 24-bit reciprocal gives the exact nearest unpremultiply for
    // 0<=value<=alpha<=255 without a divide per channel.
    static constexpr auto reciprocal=[] {
        std::array<uint32_t,256> table{};
        for (unsigned a=1;a<256;++a) table[a]=((1u<<24)+a-1)/a;
        return table;
    }();
    unsigned a=dst[3];
    dst[k]=uint8_t(k==3 || a==255 ? value : ((value*255+a/2)*reciprocal[a])>>24);
}
// A twofold reduction averages premultiplied channels, including for
// nearest sampling. Only complete blocks are eligible at each level.
static std::shared_ptr<Raster> reduceFill(const Raster& src) {
    auto out=std::make_shared<Raster>();
    out->width=src.width/2;
    out->height=src.height/2;
    out->rgba.resize(size_t(out->width)*out->height*4);
    auto dst=out->rgba.data();
    for (unsigned y=0;y<out->height;++y) {
        auto a=src.rgba.data()+size_t(y)*src.width*8;
        auto b=a+4*src.width;
        for (unsigned x=0;x<out->width;++x,a+=8,b+=8,dst+=4)
            for (int k=3;k>=0;--k)
                storeColor(dst,k,(premulChannel(a,k)+premulChannel(a+4,k)+
                                  premulChannel(b,k)+premulChannel(b+4,k))>>2);
    }
    return out;
}

// For a non-repeating reduced image the footprint can cover more than
// four source pixels. Clip its edges before normalizing, so pixels at
// the border are not repeated inside the filter.
struct FillSpan {
    int64_t start,end;
    int lo,hi;
    FillSpan(int64_t pos,int64_t length,int size)
        :start(pos>>8),end((pos+length)>>8),
         lo(int(std::clamp<int64_t>(start>>8,0,size))),
         hi(int(std::clamp<int64_t>((end>>8)+1,0,size))) {}
    unsigned weight(int i) const {
        if (i==(start>>8)) return 255-(start&255);
        if (i==(end>>8)) return end&255;
        return 256;
    }
};
static void areaFill(uint8_t* dst,const Raster& src,const uint8_t* edge,FillSpan x,FillSpan y) {
    unsigned sums[4]{},total=0;
    for (int j=y.lo;j<y.hi;++j) {
        auto row=src.rgba.data()+size_t(j)*src.width*4;
        auto wy=y.weight(j);
        for (int i=x.lo;i<x.hi;++i) {
            unsigned weight=(x.weight(i)*wy)>>8;
            total+=weight;
            for (int k=0;k<4;++k) sums[k]+=weight*premulChannel(row+4*i,k);
        }
    }
    if (!total) {
        std::memcpy(dst,edge,4);
        return;
    }
    uint64_t reciprocal=(1u<<24)/total;
    for (int k=3;k>=0;--k) storeColor(dst,k,int((sums[k]*reciprocal)>>24));
}

enum class FillFilter { Bilinear8, Bilinear7, Separable8 };
#if defined(BVN_FILL_SSE2)
// Two texels fit in the low and high halves of a register. Replicate
// their alpha within each half. The 257 multiplier gives exact division
// by 255 with nearest rounding over the entire byte input domain.
static __m128i loadFillPair(const uint8_t* a,const uint8_t* b,bool converted) {
    int x,y;
    std::memcpy(&x,a,4);
    std::memcpy(&y,b,4);
    auto pair=_mm_unpacklo_epi32(_mm_cvtsi32_si128(x),_mm_cvtsi32_si128(y));
    auto p=_mm_unpacklo_epi8(pair,_mm_setzero_si128());
    if (converted) return p;
    auto alpha=_mm_shufflehi_epi16(_mm_shufflelo_epi16(p,255),255);
    alpha=_mm_or_si128(alpha,_mm_set_epi16(255,0,0,0,255,0,0,0));
    auto product=_mm_add_epi16(_mm_mullo_epi16(p,alpha),_mm_set1_epi16(128));
    return _mm_mulhi_epu16(product,_mm_set1_epi16(257));
}
static __m128i fillWeights(int a,int b) {
    return _mm_unpacklo_epi64(_mm_set1_epi16(short(a)),_mm_set1_epi16(short(b)));
}
#endif

static void filterFill(uint8_t* dst,const uint8_t* top,const uint8_t* bottom,
                       FillTap x,int v,FillFilter filter,bool converted) {
    auto a=top+4*x.lo,b=top+4*x.hi,c=bottom+4*x.lo,d=bottom+4*x.hi;
    int u=x.fraction;
    int wa,wb,wc,wd;
    if (filter==FillFilter::Bilinear7) {
        // AIR uses seven fractional bits at seams, truncating each
        // expanded (8 -> 16 bit) channel independently before summing.
        u>>=1; v>>=1;
        wa=(128-u)*(128-v); wb=u*(128-v); wc=(128-u)*v; wd=u*v;
    } else {
        wa=((256-u)*(256-v))>>8; wb=(u*(256-v))>>8;
        wc=((256-u)*v)>>8; wd=256-wa-wb-wc;
    }
#if defined(BVN_FILL_SSE2)
    auto upper=loadFillPair(a,b,converted),lower=loadFillPair(c,d,converted);
    __m128i parts;
    if (filter==FillFilter::Bilinear7) {
        auto topWeights=fillWeights(wa,wb),bottomWeights=fillWeights(wc,wd);
        upper=_mm_or_si128(upper,_mm_slli_epi16(upper,8));
        lower=_mm_or_si128(lower,_mm_slli_epi16(lower,8));
        parts=_mm_add_epi16(_mm_mulhi_epu16(upper,topWeights),_mm_mulhi_epu16(lower,bottomWeights));
    } else if (filter==FillFilter::Separable8) {
        auto delta=_mm_mullo_epi16(_mm_sub_epi16(lower,upper),_mm_set1_epi16(short(v)));
        auto vertical=_mm_srli_epi16(_mm_add_epi16(_mm_slli_epi16(upper,8),delta),8);
        parts=_mm_mullo_epi16(vertical,fillWeights(256-u,u));
    } else {
        parts=_mm_add_epi16(_mm_mullo_epi16(upper,fillWeights(wa,wb)),
                            _mm_mullo_epi16(lower,fillWeights(wc,wd)));
    }
    auto sum=_mm_add_epi16(parts,_mm_srli_si128(parts,8));
    auto value=filter==FillFilter::Bilinear7 ? _mm_srli_epi16(sum,6) : _mm_srli_epi16(sum,8);
    auto rgba=uint32_t(_mm_cvtsi128_si32(_mm_packus_epi16(value,value)));
    if (rgba>=0xff000000 || !rgba) std::memcpy(dst,&rgba,4);
    else for (int k=3;k>=0;--k) storeColor(dst,k,(rgba>>(8*k))&255);
#else
    for (int k=3;k>=0;--k) {
        auto get=[&](const uint8_t* texel) {return converted ? int(texel[k]) : premulChannel(texel,k);};
        int p=get(a),q=get(b),r=get(c),s=get(d);
        int value;
        if (filter==FillFilter::Bilinear7) {
            value=((p*wa*257>>16)+(q*wb*257>>16)+(r*wc*257>>16)+(s*wd*257>>16))>>6;
        } else if (filter==FillFilter::Separable8) {
            // Complete groups of four samples in a contiguous span
            // truncate the vertical interpolation first.
            int left=(p*(256-v)+r*v)>>8,right=(q*(256-v)+s*v)>>8;
            value=(left*(256-u)+right*u)>>8;
        } else {
            value=(p*wa+q*wb+r*wc+s*wd)>>8;
        }
        storeColor(dst,k,value);
    }
#endif
}

// Repeated or clamped rows can address exactly the same taps. Share
// them within this rasterization only. Fractions and the rounding path
// are part of the key, so wide tiles never accumulate phase error.
struct FillReuse {
    std::unordered_map<uint64_t,int> seen;
    int match(int pos,FillTap tap,FillFilter filter,bool smooth) {
        auto key=uint64_t(tap.lo);
        if (smooth)
            key|=uint64_t(tap.hi)<<16 | uint64_t(tap.fraction)<<32 | uint64_t(filter)<<40;
        return seen.try_emplace(key,pos).first->second;
    }
};

} // namespace

std::shared_ptr<const Raster> rasterizeBitmapFill(const Raster& image,const RtBounds& bounds,
                                                   const D2D1::Matrix3x2F& matrix,bool repeat,bool smoothing) {
    float w=bounds.width(),h=bounds.height();
    if (!(w>0 && h>0 && w<=8192 && h<=8192 && w*h<=4*1024*1024) ||
        std::floor(w)!=w || std::floor(h)!=h ||
        std::floor(bounds.xmin)!=bounds.xmin || std::floor(bounds.ymin)!=bounds.ymin ||
        !image.resolve() || image.width>32767 || image.height>32767) return {};
    const auto& m=matrix;
    // Fill transforms map texels to twips. Truncate their 16.16
    // coefficients before inversion, and the translations to whole twips.
    auto basis=[](float v) {return std::trunc(v*20.f*65536.f)/(20.*65536.);};
    double a=basis(m._11),b=basis(m._12),c=basis(m._21),d=basis(m._22);
    double tx=std::trunc(m._31*20.f)/20.,ty=std::trunc(m._32*20.f)/20.;
    const bool aligned=!b && !c;
    const Raster* source=&image;
    std::shared_ptr<Raster> level;
    double det=a*d-b*c;
    if (!det || !std::isfinite(det)) return {};
    while (std::max(std::abs(c),std::abs(d))>=2*std::abs(det) &&
           std::max(std::abs(a),std::abs(b))>=2*std::abs(det) &&
           !(source->width%2) && !(source->height%2) &&
           size_t(source->width)*source->height<=16*1024*1024) {
        level=reduceFill(*source);
        source=level.get();
        a*=2; b*=2; c*=2; d*=2; det*=4;
    }
    bool smooth=smoothing && !(aligned && std::abs(a)==1 &&
                                  tx==std::floor(tx) && ty==std::floor(ty));
    double ox=bounds.xmin+.5-tx,oy=bounds.ymin+.5-ty;
    FillAxis u,v;
    if (!u.init(d/det,-c/det,ox,oy,smooth) ||
        !v.init(-b/det,a/det,ox,oy,smooth)) return {};
    int64_t spanX=std::max(std::abs(u.dx),std::abs(u.dy));
    int64_t spanY=std::max(std::abs(v.dx),std::abs(v.dy));
    // Cap per-pixel work on near-singular matrices. Larger footprints
    // keep the bilinear fallback if they cannot use another mip level.
    bool area=smooth && !repeat && std::max(spanX,spanY)>65536 &&
              std::max(spanX,spanY)<=16*65536;
    int width=int(w),height=int(h),sw=int(source->width),sh=int(source->height);
    auto out=std::make_shared<Raster>();
    out->width=width; out->height=height;
    out->rgba.resize(size_t(width)*height*4);
    auto dst=out->rgba.data();
    // Magnification revisits the same texels. Convert at most one source
    // buffer, and never expand a large atlas for a small cutout.
    const uint8_t* data=source->rgba.data();
    std::vector<uint8_t> premultiplied;
    bool converted=smooth && !area && source->rgba.size()<=out->rgba.size()/2;
    if (converted) {
        premultiplied.resize(source->rgba.size());
        premultiplyUpload(data,premultiplied.data(),premultiplied.size()/4);
        data=premultiplied.data();
    }
    // A local paint matrix is immutable. Compute the horizontal taps
    // and span boundaries just once for axis-aligned fills.
    struct Column { FillTap tap; FillFilter filter; int prior; };
    std::vector<Column> columns(aligned ? width : 0);
    constexpr auto basic=FillFilter::Bilinear7;
    bool reuseCols=aligned && !area && smooth && width>=64 && sw<width;
    bool reuseRows=aligned && !area && (smooth || repeat) && height>=64 && sh<height;
    FillReuse xCache,yCache;
    for (int x=0;aligned && x<width;++x) {
        auto tap=fillTap(u.first+x*u.dx,sw,repeat);
        columns[x]={tap,basic,x};
    }
    if (aligned && smooth && std::abs(u.dx)<int64_t(sw)*65536-1) {
        // Work within one wrap at a time. The contiguous four-pixel
        // kernel reads two neighbours beyond its largest base texel.
        auto active=[&](int i) {
            return repeat || (columns[i].tap.lo>0 && columns[i].tap.lo<sw-1);
        };
        for (int start=0;start<width;) {
            if (!active(start)) { ++start; continue; }
            int end=start+1;
            while (end<width && active(end)) {
                int step=columns[end].tap.lo-columns[end-1].tap.lo;
                if (u.dx<0 ? step>0 : step<0) break;
                ++end;
            }
            int stop=start+((end-start)&~3);
            if (stop>start && std::max(columns[start].tap.lo,columns[stop-1].tap.lo)<sw-2) {
                for (int i=start;i<stop;++i) columns[i].filter=FillFilter::Separable8;
                for (int i=stop;i<end;++i) columns[i].filter=FillFilter::Bilinear8;
            }
            start=end;
        }
    }
    if (reuseCols) for (int i=0;i<width;++i)
        columns[i].prior=xCache.match(i,columns[i].tap,columns[i].filter,true);
    for (int y=0;y<height;++y) {
        int64_t px=u.first+y*u.dy,py=v.first+y*v.dy;
        auto row=fillTap(py,sh,repeat,smooth && v.dx<0);
        if (reuseRows) {
            int prior=yCache.match(y,row,basic,smooth);
            if (prior!=y) {
                std::memcpy(dst,out->rgba.data()+4*width*prior,4*width);
                dst+=4*width;
                continue;
            }
        }
        for (int x=0;x<width;++x,dst+=4,px+=u.dx,py+=v.dx) {
            if (!aligned) row=fillTap(py,sh,repeat,smooth && v.dx<0);
            auto col=aligned ? columns[x] : Column{fillTap(px,sw,repeat),basic,x};
            if (col.prior!=x) {
                std::memcpy(dst,dst-4*(x-col.prior),4);
                continue;
            }
            auto top=data+4*size_t(sw)*row.lo;
            if (!smooth) {
                // In-bounds horizontal runs share the wrapped copy loop,
                // even in clamp mode. At its final 16.16 unit the run
                // restarts on the first texel. Clamped rows do not wrap.
                bool restart=!repeat && px==int64_t(sw)*65536-1 &&
                             py>=0 && py<int64_t(sh)*65536;
                std::memcpy(dst,top+(restart ? 0 : 4*col.tap.lo),4);
            } else {
                bool interior=!repeat && col.tap.lo>0 && col.tap.lo!=col.tap.hi &&
                              row.lo>0 && row.lo!=row.hi;
                if (area && !interior) areaFill(dst,*source,top+4*col.tap.lo,
                                               FillSpan(px,spanX,sw),FillSpan(py,spanY,sh));
                else filterFill(dst,top,data+4*size_t(sw)*row.hi,col.tap,row.fraction,
                                interior || repeat ? col.filter : FillFilter::Bilinear8,converted);
            }
        }
    }
    return out;
}
} // namespace bvn
