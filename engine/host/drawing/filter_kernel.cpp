#include "flash_filters.hpp"
#include "render/raster.hpp"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "flash_pixel_workers.hpp"
#include "render/premultiply_upload.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#if defined(__SSE2__) || (defined(_M_X64) && !defined(_M_ARM64EC))
#define BVN_BLUR_SSE2 1
#include <emmintrin.h>
#endif

namespace bvn {
namespace {
using Bytes=std::vector<uint8_t>;
using Color=std::array<uint8_t,4>;
uint8_t byte(float v) { return !(v>0) ? 0 : v>=255 ? 255 : uint8_t(v); }
uint8_t nearest(float v) {return byte(v+.5f);}
uint8_t premul(int c, int a) {return uint8_t((c*a+127)/255);}
// Convert a premultiplied byte to straight color, using the same nearest
// rounding as (c*255+a/2)/a. Every quotient is exact. The upward error
// from ceil(2^24/a) is below 1/a since (255*255+127)*255 < 2^24.
// Clamp before multiplying so the product fits in 32 bits. The zero
// reciprocal at alpha zero clears hidden colors.
uint8_t unmul(int c,int alpha) {
    static constexpr auto reciprocal=[] {
        std::array<uint32_t,256> table{};
        for (unsigned a=1;a<256;++a) table[a]=((1u<<24)+a-1)/a;
        return table;
    }();
    auto n=std::min(c,alpha)*255u+alpha/2;
    return uint8_t((n*reciprocal[alpha])>>24);
}
Color tint(uint32_t rgb,float alpha) {
    return {uint8_t(rgb>>16),uint8_t(rgb>>8),uint8_t(rgb),nearest(alpha*255)};
}
struct Shift {
    double x=0,y=0;
    explicit Shift(const RtFilter& f) {
        if (f.type==RtFilter::Blur || f.type==RtFilter::Glow) return;
        double r=f.angle*(3.141592653589793/180.);
        double d=std::clamp(f.distance,-65535.f,65535.f);
        x=d*std::cos(r); y=d*std::sin(r);
        if (std::abs(x-std::round(x))<.00001) x=std::round(x);
        if (std::abs(y-std::round(y))<.00001) y=std::round(y);
    }
};

int spread(float width,int q,bool shadow) {
    // Flash uses different half-pixel rules for blur and shadow surfaces.
    // Keep the single precision coefficients, but accumulate in double.
    static constexpr float factors[]={0,.5f,1.05f,1.35f,1.55f,1.75f,1.9f,2,2.1f,2.2f,
                                      2.3f,2.5f,3,3,3.5f,3.5f};
    double t=double(std::clamp(width,1.f,255.f))*factors[std::clamp(q,0,15)];
    return int(shadow ? std::nearbyint(t+.5) : std::floor(t+.75));
}

// A sliding sum costs the same per pixel for a 255px blur and a 3px blur.
// Fractional end taps matter even for integer, even-sized kernels.
// For glows and shadows only the alpha plane participates in the blur.
// After each pass the affected rectangle grows by at most the radius and
// one fractional tap. Both ping-pong buffers stay zero outside that area.
struct BlurBounds {
    int left,top,right,bottom;
};
template<int Channels>
BlurBounds visiblePixels(const Bytes& image,int width,int height) {
    BlurBounds area{width,height,0,0};
    const uint8_t clear[Channels]={};
    for (int y=0;y<height;++y) {
        auto row=image.data()+y*width*Channels;
        int i=0,j=width;
        while (i<j && std::memcmp(row+i*Channels,clear,Channels)==0) ++i;
        if (i==j) continue;
        while (j>i && std::memcmp(row+(j-1)*Channels,clear,Channels)==0) --j;
        area.left=std::min(area.left,i);
        area.right=std::max(area.right,j);
        area.top=std::min(area.top,y);
        area.bottom=y+1;
    }
    return area;
}

#if defined(BVN_BLUR_SSE2)
// Eight channels per register. Reduce common integer / half-pixel kernels
// to small integer weights, retaining the scalar path for arbitrary spans.
struct ShortBlur {
    __m128i center,edge,divisor,reciprocal;
    bool fits;
    explicit ShortBlur(int span,int end) {
        int common=512;
        while (end%common) common/=2;
        int d=2*span/common;
        fits=d>1 && d<=256;
        if (!fits) return;
        center=_mm_set1_epi16(short(512/common));
        edge=_mm_set1_epi16(short(end/common));
        divisor=_mm_set1_epi16(short(d));
        reciprocal=_mm_set1_epi16(short((65535+d)/d));
    }
    static __m128i load(const uint8_t* pixels) {
        return _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(pixels)),
                                  _mm_setzero_si128());
    }
    __m128i values(__m128i sum,__m128i ends) const {
        // n <= 255*d < 65536. The high product with ceil(65536/d)
        // can overshoot by one; subtract one exactly when q*d > n.
        auto n=_mm_add_epi16(_mm_mullo_epi16(sum,center),_mm_mullo_epi16(ends,edge));
        auto q=_mm_mulhi_epu16(n,reciprocal);
        auto excess=_mm_subs_epu16(_mm_mullo_epi16(q,divisor),n);
        q=_mm_add_epi16(q,_mm_cmpgt_epi16(excess,_mm_setzero_si128()));
        return _mm_packus_epi16(q,q);
    }
};
#endif

// A fixed-point reciprocal gives the same truncated quotient as integer
// division for every channel. The numerator is at most 255*divisor,
// divisor <= 512*512, so the upward error is strictly below 1/divisor.
struct BlurWeights {
    int span;
    int edge;
    uint64_t reciprocal;
    BlurWeights(int span,int radius) : span(span), edge(span-(2*radius+1)*256),
        reciprocal(((uint64_t(1)<<48)+2*span-1)/(2*span)) {}
    uint8_t channel(int sum,int ends) const {
        return uint8_t((uint64_t(sum*512+edge*ends)*reciprocal)>>48);
    }
};

// Pad each source row once instead of checking the three sliding-window
// indices separately for each channel of every output pixel.
template<int Channels>
void horizontalBlur(const Bytes& src,Bytes& dst,int width,int radius,
                    const BlurWeights& weights,bool clamp,BlurBounds area,Bytes& row) {
    int stride=width*Channels, pad=(radius+1)*Channels;
#if defined(BVN_BLUR_SSE2)
    ShortBlur packed(weights.span,weights.edge);
#endif
    for (int y=area.top;y<area.bottom;++y) {
        auto in=src.data()+y*stride;
        auto out=dst.data()+y*stride;
        std::memcpy(row.data()+pad,in,stride);
        if (clamp) for (int i=0;i<pad;i+=Channels) {
            std::memcpy(row.data()+i,in,Channels);
            std::memcpy(row.data()+pad+stride+i,in+stride-Channels,Channels);
        }
#if defined(BVN_BLUR_SSE2)
        if (packed.fits && Channels==4 && area.right-area.left>=2) {
            // Two neighboring windows slide by two pixels together.
            auto sum=_mm_setzero_si128();
            int first=area.left*4,last=area.right*4;
            const auto* base=row.data();
            for (int i=first+4;i<first+2*pad;i+=4)
                sum=_mm_add_epi16(sum,ShortBlur::load(base+i));
            for (int i=first;i<last;i+=8) {
                auto hi=ShortBlur::load(base+i+2*pad);
                auto v=packed.values(sum,_mm_add_epi16(ShortBlur::load(base+i),hi));
                if (i+8<=last) _mm_storel_epi64(reinterpret_cast<__m128i*>(out+i),v);
                else {
                    int word=_mm_cvtsi128_si32(v);
                    std::memcpy(out+i,&word,4);
                }
                auto enter=_mm_add_epi16(hi,ShortBlur::load(base+i+2*pad+4));
                auto leave=_mm_add_epi16(ShortBlur::load(base+i+4),ShortBlur::load(base+i+8));
                sum=_mm_add_epi16(sum,_mm_sub_epi16(enter,leave));
            }
            continue;
        }
#endif
        int sum[Channels]{};
        for (int i=area.left*Channels+Channels;i<area.left*Channels+2*pad;i+=Channels)
            for (int k=0;k<Channels;++k) sum[k]+=row[i+k];
        for (int i=area.left*Channels;i<area.right*Channels;i+=Channels) {
            for (int k=0;k<Channels;++k) {
                int high=row[i+2*pad+k];
                out[i+k]=weights.channel(sum[k],row[i+k]+high);
                sum[k]+=high-row[i+Channels+k];
            }
        }
    }
}

// Keep one running sum per column and scan contiguous rows. This avoids
// rereading a tall image in cache-unfriendly column order.
template<int Channels>
void verticalBlur(const Bytes& src,Bytes& dst,int width,int height,int radius,
                  const BlurWeights& weights,bool clamp,BlurBounds area,const Bytes& zero,
                  std::vector<uint16_t>& shortSums,std::vector<int>& wideSums) {
    int stride=width*Channels;
    auto row=[&](int y) {
        if (!clamp && unsigned(y)>=unsigned(height)) return static_cast<const uint8_t*>(zero.data());
        return src.data()+std::clamp(y,0,height-1)*stride;
    };
#if defined(BVN_BLUR_SSE2)
    ShortBlur packed(weights.span,weights.edge);
    if (packed.fits) {
        int first=area.left*Channels,last=area.right*Channels;
        auto& sums=shortSums;
        for (int y=area.top-radius;y<=area.top+radius;++y) {
            auto p=row(y);
            for (int i=first;i<last;++i) sums[i]+=p[i];
        }
        for (int y=area.top;y<area.bottom;++y) {
            auto lo=row(y-radius-1),hi=row(y+radius+1),leave=row(y-radius);
            auto out=dst.data()+y*stride;
            int i=first;
            for (;i+8<=last;i+=8) {
                auto* ptr=reinterpret_cast<__m128i*>(sums.data()+i);
                auto sum=_mm_loadu_si128(ptr);
                auto high=ShortBlur::load(hi+i);
                auto v=packed.values(sum,_mm_add_epi16(ShortBlur::load(lo+i),high));
                _mm_storel_epi64(reinterpret_cast<__m128i*>(out+i),v);
                _mm_storeu_si128(ptr,_mm_add_epi16(sum,_mm_sub_epi16(high,ShortBlur::load(leave+i))));
            }
            for (;i<last;++i) {
                out[i]=weights.channel(sums[i],lo[i]+hi[i]);
                sums[i]=uint16_t(sums[i]+hi[i]-leave[i]);
            }
        }
        return;
    }
#endif
    auto& sums=wideSums;
    for (int y=area.top-radius;y<=area.top+radius;++y) {
        auto p=row(y);
        for (int i=area.left*Channels;i<area.right*Channels;++i) sums[i]+=p[i];
    }
    for (int y=area.top;y<area.bottom;++y) {
        auto lo=row(y-radius-1),hi=row(y+radius+1),leave=row(y-radius);
        auto out=dst.data()+y*stride;
        for (int i=area.left*Channels;i<area.right*Channels;++i) {
            out[i]=weights.channel(sums[i],lo[i]+hi[i]);
            sums[i]+=hi[i]-leave[i];
        }
    }
}

template<int Channels>
void blur(Bytes& image,int width,int height,const RtFilter& f,int scale) {
    if ((f.blurX*scale<=1 && f.blurY*scale<=1) || f.quality<=0) return;
    auto area=visiblePixels<Channels>(image,width,height);
    if (area.bottom==0) return;
    Bytes temp(image.size());
    auto axis=[&](float amount,bool horizontal) {
        int count=horizontal ? width : height;
        bool clamp=Channels==4 && (f.quality>1 || amount<=count);
        if (clamp) amount=std::min(amount,count*.5f);
        if (amount<=1) return;
        int span=std::clamp(int(amount*256+.5f),256,512*256);
        int radius=(span-256)/512;
        BlurWeights weights(span,radius);
        const int pad=radius+int(weights.edge!=0);
        if (horizontal) {
            area.left=std::max(0,area.left-pad);
            area.right=std::min(width,area.right+pad);
            // Each worker gets the entire source row including its halo.
            // Allocate on the caller so no exception escapes a pool callback.
            int rows=area.bottom-area.top;
            auto lanes=pixelWorkers(rows,uint64_t(rows)*(area.right-area.left)*Channels/2);
            std::vector<Bytes> scratch(lanes);
            for (auto& row:scratch) row.resize((width+2*(radius+1))*Channels+8);
            pixelRows(rows,lanes,[&](unsigned lane,int first,int end) {
                auto band=area;
                band.top+=first; band.bottom=area.top+end;
                horizontalBlur<Channels>(image,temp,width,radius,weights,clamp,band,scratch[lane]);
            });
        } else {
            area.top=std::max(0,area.top-pad);
            area.bottom=std::min(height,area.bottom+pad);
            // Split by columns so a running sum is initialized only once,
            // even for very wide radii. No two tasks write the same entry.
            const int stride=width*Channels;
            Bytes zero(clamp ? 0 : stride);
            bool useShort=false;
#if defined(BVN_BLUR_SSE2)
            useShort=ShortBlur(weights.span,weights.edge).fits;
#endif
            std::vector<uint16_t> shortSums(useShort ? stride : 0);
            std::vector<int> wideSums(useShort ? 0 : stride);
            const int columns=area.right-area.left;
            const int blocks=(columns+31)/32;
            auto lanes=pixelWorkers(blocks,uint64_t(columns)*(area.bottom-area.top)*Channels/2);
            pixelRows(blocks,lanes,[&](unsigned,int first,int end) {
                auto band=area;
                band.left+=32*first;
                band.right=std::min(area.right,area.left+32*end);
                verticalBlur<Channels>(image,temp,width,height,radius,weights,clamp,band,zero,shortSums,wideSums);
            });
        }
        temp.swap(image);
    };
    // Horizontal passes precede vertical passes. Interleaving axes changes
    // the result because intermediate channels are truncated to bytes.
    int passes=std::min(15,f.quality);
    for (int i=0;i<passes;++i) axis(f.blurX*scale,true);
    for (int i=0;i<passes;++i) axis(f.blurY*scale,false);
}
void blurRgba(Raster& r,const RtFilter& f,int scale) {
    auto& pixels=r.rgba;
    premultiplyUpload(pixels.data(),pixels.data(),pixels.size()/4);
    blurPremultiplied(r,f,scale);
}
void convolve(Raster& r,const Raster& src,int sx,int sy,const RtFilter& f) {
    int kw=f.matrixX,kh=f.matrixY,w=int(src.width),h=int(src.height);
    if (kw<1 || kh<1 || kw>15 || kh>15 || int(f.kernel.size())<kw*kh) return;
    struct Tap {int x,y; float factor;};
    std::vector<Tap> taps;
    for (int j=0;j<kh;++j) for (int i=0;i<kw;++i)
        if (auto weight=f.kernel[j*kw+i]) taps.push_back({i-kw/2,j-kh/2,weight});
    float scale=f.divisor==0 ? 1 : 1/f.divisor;
    Color edge=tint(f.rgb,f.alpha);
    Bytes out(r.rgba.size());
    const auto cost=uint64_t(r.width)*r.height*std::max<size_t>(1,taps.size());
    pixelRows(r.height,pixelWorkers(r.height,cost),[&](unsigned,int first,int end) {
        for (int y=first;y<end;++y) for (int x=0;x<int(r.width);++x) {
            float sum[4]{};
            for (const auto& tap:taps) {
                int xx=sx+x+tap.x, yy=sy+y+tap.y;
                bool outside=unsigned(xx)>=unsigned(w) || unsigned(yy)>=unsigned(h);
                const uint8_t* p=edge.data();
                if (!outside) p=&src.rgba[(yy*w+xx)*4];
                else if (f.clamp) p=&src.rgba[(std::clamp(yy,0,h-1)*w+std::clamp(xx,0,w-1))*4];
                for (int k=0;k<4;++k) sum[k]+=tap.factor*p[k];
            }
            int index=(y*int(r.width)+x)*4;
            out[index+3]=f.preserveAlpha ? r.rgba[index+3] : byte(sum[3]*scale+f.bias);
            if (out[index+3]) for (int k=0;k<3;++k) out[index+k]=byte(sum[k]*scale+f.bias);
        }
    });
    r.rgba.swap(out);
}
void transform(Raster& r,const RtFilter& f) {
    pixelRows(r.height,pixelWorkers(r.height,r.rgba.size()/2),[&](unsigned,int first,int end) {
        for (size_t i=size_t(first)*r.width*4;i<size_t(end)*r.width*4;i+=4) {
            auto p=&r.rgba[i];
            const float rr=p[0],gg=p[1],bb=p[2],aa=p[3];
            for (int k=0;k<4;++k) {
                auto m=&f.matrix[5*k];
                p[k]=byte(m[0]*rr+m[1]*gg+m[2]*bb+m[3]*aa+m[4]);
            }
            if (!p[3]) p[0]=p[1]=p[2]=0;
        }
    });
}
using Ramp=std::array<Color,256>;
void gradient(const RtFilter& f,Ramp& ramp) {
    if (f.stops.empty()) return;
    size_t hi=0;
    for (int i=0;i<256;++i) {
        while (hi+1<f.stops.size() && i>f.stops[hi].ratio) ++hi;
        auto& low=f.stops[hi ? hi-1 : 0];
        auto& high=f.stops[hi];
        auto a=tint(low.color,low.alpha), b=tint(high.color,high.alpha);
        float t=high.ratio>low.ratio ? std::clamp((i-low.ratio)/float(high.ratio-low.ratio),0.f,1.f) : 1;
        for (int k=0;k<4;++k) ramp[i][k]=byte(a[k]+t*(b[k]-a[k]));
    }
}

void effect(Raster& r,const RtFilter& f,int scale) {
    int w=int(r.width),h=int(r.height);
    Bytes mask(size_t(w)*h);
    for (size_t i=0;i<mask.size();++i) mask[i]=r.rgba[4*i+3];
    blur<1>(mask,w,h,f,scale);
    bool bevel=f.type==RtFilter::Bevel || f.type==RtFilter::GradientBevel;
    bool graded=f.type==RtFilter::GradientGlow || f.type==RtFilter::GradientBevel;
    Ramp ramp{};
    if (graded) gradient(f,ramp);
    auto shadow=tint(f.rgb,f.alpha), light=tint(f.highlightColor,f.highlightAlpha);
    Shift shift(f);
    int dx=int(std::floor(shift.x*scale)),dy=int(std::floor(shift.y*scale));
    double tx=shift.x*scale-dx,ty=shift.y*scale-dy;
    auto at=[&](int x,int y) {return unsigned(x)<r.width && unsigned(y)<r.height ? int(mask[y*w+x]) : 0;};
    auto sample=[&](int x,int y,int step) {
        if (!tx && !ty) return at(x,y);
        auto row=[&](int v){ return at(x,v)*(1-tx)+at(x+step,v)*tx; };
        return int(row(y)*(1-ty)+row(y+step)*ty);
    };
    // The complete alpha plane is immutable at this point. Off-center
    // shadows and bevels can therefore pull samples from neighboring bands.
    pixelRows(h,pixelWorkers(h,uint64_t(w)*h*2),[&](unsigned,int first,int end) {
        for (int y=first;y<end;++y) for (int x=0;x<w;++x) {
            auto p=&r.rgba[4*(y*w+x)];
            int original=p[3];
            int m=sample(x-dx,y-dy,-1);
            int delta=bevel ? sample(x+dx,y+dy,1)-m : m;
            Color fx=shadow;
            if (graded) {
                int index=bevel ? int(byte(128+delta*f.strength*.5f)) : int(byte(m*f.strength));
                fx=ramp[index];
            } else {
                if (bevel && delta>0) fx=light;
                int amount=bevel ? std::abs(delta) : f.inner ? 255-m : m;
                fx[3]=premul(fx[3],byte(amount*f.strength));
            }
            // Flash clips inner effects to the source alpha; outer effects sit
            // below the object. Full bevels also tint its opaque interior.
            int a=fx[3],b=original;
            if (f.inner) {
                a=premul(a,original);
                b=original-a;
            } else if (f.full) b=premul(original,255-a);
            else if (!f.hideObject) a=premul(a,255-original);
            if (f.knockout || f.hideObject) b=0;
            if (a+b==0) { std::memset(p,0,4); continue; }
            if (!a) { p[3]=uint8_t(b); continue; }
            if (!b) { p[0]=fx[0]; p[1]=fx[1]; p[2]=fx[2]; p[3]=uint8_t(a); continue; }
            for (int k=0;k<3;++k)
                p[k]=uint8_t((int(p[k])*b+int(fx[k])*a+(a+b)/2)/(a+b));
            p[3]=uint8_t(a+b);
        }
    });
}
} // namespace

void blurPremultiplied(Raster& r,const RtFilter& f,int scale) {
    auto& pixels=r.rgba;
    blur<4>(pixels,r.width,r.height,f,scale);
    pixelRows(int(r.height),pixelWorkers(int(r.height),pixels.size()/4),[&](unsigned,int first,int end) {
        size_t limit=size_t(end)*r.width*4;
        for (size_t i=size_t(first)*r.width*4;i<limit;i+=4) {
            int a=pixels[i+3];
            if (a && a!=255)
                for (int k=0;k<3;++k) pixels[i+k]=unmul(pixels[i+k],a);
        }
    });
}

void FilterMargins::append(FilterMargins v) {
    left=std::min(4096,left+v.left); right=std::min(4096,right+v.right);
    top=std::min(4096,top+v.top); bottom=std::min(4096,bottom+v.bottom);
}
void convolveRegion(Raster& dest,const Raster& src,int sx,int sy,const RtFilter& f) {
    convolve(dest,src,sx,sy,f);
}
static int mapSample(const uint8_t* pixel,int c) {
    if (c<0) return 128;
    auto a=pixel[3];
    if (c==3 || a==255) return int(pixel[c]);
    return a ? (premul(pixel[c],a)*((255<<8)/a)+127)>>8 : 0;
}

FilterMargins displacementMargins(const RtFilter& f) {
    if (!f.displacement) return {};
    int rx=0,ry=0;
    const auto& d=*f.displacement;
    if (d.image && d.image->resolve()) {
        auto range=[&](unsigned mask,double scale) {
            if (!scale || !(mask==1 || mask==2 || mask==4 || mask==8)) return 0;
            int c=mask==1 ? 0 : mask==2 ? 1 : mask==4 ? 2 : 3;
            int extent=0;
            for (size_t i=0;i<d.image->rgba.size() && extent<128;i+=4) {
                auto p=d.image->rgba.data()+i;
                extent=std::max(extent,std::abs(mapSample(p,c)-128));
            }
            return int(std::min(32767.,extent*std::abs(scale)/256));
        };
        rx=range(d.componentX,d.scaleX);
        ry=range(d.componentY,d.scaleY);
    }
    return {rx,ry,rx,ry};
}

// Inner effects and displacement sample an expanded area clipped to the
// bitmap. AIR offsets the output both for the extra samples and for the
// shift in source origin. Offset shadows can have asymmetric margins.
void boundedFilterRegion(FilterMargins pad,int sw,int sh,int& x,int& y,int& w,int& h,int& dx,int& dy) {
    auto adjust=[](int& origin,int& size,int& dest,int limit,int before,int after) {
        int start=std::clamp(origin-before,0,limit);
        int end=std::clamp(origin+size+after,0,limit);
        dest+=start-origin-std::min(before,origin);
        origin=start; size=end-start;
    };
    adjust(x,w,dx,sw,pad.left,pad.right);
    adjust(y,h,dy,sh,pad.top,pad.bottom);
}
void displacementBounds(const RtFilter& f,int sw,int sh,int& x,int& y,int& w,int& h,int& dx,int& dy) {
    const auto pad=(x || y || w<sw || h<sh) ? displacementMargins(f) : FilterMargins{};
    boundedFilterRegion(pad,sw,sh,x,y,w,h,dx,dy);
}

// Flash displaces in bitmap coordinates, then interpolates the four
// premultiplied source pixels. Ignore keeps the unaffected axis moving.
// Self-application must sample the unmodified source for every destination.
void displaceRegion(Raster& dest,const Raster& source,int sx,int sy,const RtFilter& f) {
    if (!f.displacement || !source.resolve()) return;
    const auto& d=*f.displacement;
    if (!d.image || !d.image->resolve()) return;
    const auto& map=*d.image;
    const int w=int(source.width),h=int(source.height);
    auto channel=[](unsigned mask) {
        switch (mask) {
        case 1:return 0;
        case 2:return 1;
        case 4:return 2;
        case 8:return 3;
        default:return -1;
        }
    };
    // Straight map samples are read through Flash's premultiplied
    // 8-bit store. In particular half-way colors round down on readback.
    int cx=channel(d.componentX),cy=channel(d.componentY);
    if ((cx<0 || !d.scaleX) && (cy<0 || !d.scaleY)) return;
    auto fill=tint(f.rgb,f.alpha);
    for (int c=0;c<3;++c) fill[c]=premul(fill[c],fill[3]);
    Bytes saved;
    if (&source==&dest) saved=source.rgba;
    const auto* input=saved.empty() ? source.rgba.data() : saved.data();
    auto axis=[&](int a,int original,int limit) {
        if (unsigned(a)<unsigned(limit)) return a;
        if (d.mode==DisplacementMap::Wrap) return ((a%limit)+limit)%limit;
        if (d.mode==DisplacementMap::Clamp) return a<0 ? 0 : limit-1;
        if (d.mode==DisplacementMap::Ignore) return original;
        return -1;
    };
    auto pixel=[&](int x,int y) {
        if (x<0 || y<0) return fill;
        auto p=input+(size_t(y)*w+x)*4;
        if (p[3]==255) return Color{p[0],p[1],p[2],255};
        return Color{premul(p[0],p[3]),premul(p[1],p[3]),premul(p[2],p[3]),p[3]};
    };
    const int left=int(std::clamp<int64_t>(d.x,0,w));
    const int top=int(std::clamp<int64_t>(d.y,0,h));
    const int right=int(std::min<int64_t>(int64_t(d.x)+map.width,w));
    const int bottom=int(std::min<int64_t>(int64_t(d.y)+map.height,h));
    const int y0=std::max(sy,top), rows=std::min(sy+int(dest.height),bottom)-y0;
    if (rows<=0 || right<=left) return;
    // A displacement map may itself be the destination BitmapData.
    // Map samples must see the same snapshot regardless of traversal order.
    Bytes priorMap;
    if (&map==&dest && &map!=&source) priorMap=map.rgba;
    const auto* mapData=&map==&source ? input : priorMap.empty() ? map.rgba.data() : priorMap.data();
    auto workers=pixelWorkers(rows,uint64_t(rows)*std::min<int>(right-left,dest.width)*4);
    pixelRows(rows,workers,[&](unsigned,int first,int end) {
        for (int y=y0+first;y<y0+end;++y) {
            for (int x=std::max(sx,left);x<std::min(sx+int(dest.width),right);++x) {
                auto m=mapData+(size_t(y-d.y)*map.width+size_t(x-d.x))*4;
                int fx=int(std::floor((mapSample(m,cx)-128)*d.scaleX));
                int fy=int(std::floor((mapSample(m,cy)-128)*d.scaleY));
                int dx=fx>>8,dy=fy>>8;
                fx&=255; fy&=255;
                int x0=axis(x+dx,x,w), y0=axis(y+dy,y,h);
                int x1=axis(x+dx+1,x,w), y1=axis(y+dy+1,y,h);
                if (d.mode==DisplacementMap::Ignore) {
                    x1=std::min(x0+1,w-1);
                    y1=std::min(y0+1,h-1);
                }
                Color p00=pixel(x0,y0),p10=pixel(x1,y0),p01=pixel(x0,y1),p11=pixel(x1,y1);
                auto out=dest.rgba.data()+(size_t(y-sy)*dest.width+size_t(x-sx))*4;
                // Each bilinear weight is truncated separately to 8.8,
                // including for alpha. Their sum can be slightly below 256.
                int w00=((256-fx)*(256-fy))>>8, w10=(fx*(256-fy))>>8;
                int w01=((256-fx)*fy)>>8, w11=(fx*fy)>>8;
                for (int k=0;k<4;++k)
                    out[k]=uint8_t((p00[k]*w00+p10[k]*w10+p01[k]*w01+p11[k]*w11)>>8);
                if (out[3]!=255)
                    for (int k=0;k<3;++k) out[k]=unmul(out[k],out[3]);
            }
        }
    });
}

FilterMargins filterMargins(const RtFilter& f) {
    // Inner filters never enlarge the on-stage object.
    return f.inner ? FilterMargins{} : bitmapFilterMargins(f);
}
FilterMargins bitmapFilterMargins(const RtFilter& f) {
    if (f.type==RtFilter::ColorMatrix || f.type==RtFilter::Displacement) return {};
    if (f.type==RtFilter::Convolution)
        return {f.matrixX/2,f.matrixY/2,f.matrixX/2,f.matrixY/2};
    int bx=spread(f.blurX,f.quality,f.type!=RtFilter::Blur);
    int by=spread(f.blurY,f.quality,f.type!=RtFilter::Blur);
    Shift shift(f);
    int dx=int(std::floor(shift.x)),dy=int(std::floor(shift.y));
    if (f.type==RtFilter::Bevel || f.type==RtFilter::GradientBevel) {
        bx+=std::abs(dx); by+=std::abs(dy);
        return {bx,by,bx,by};
    }
    return {std::max(0,bx-dx),std::max(0,by-dy),std::max(0,bx+dx),std::max(0,by+dy)};
}
void filterPixels(Raster& r,const RtFilter& f,int scale) {
    if (!r.resolve()) return;
    switch (f.type) {
    case RtFilter::ColorMatrix: transform(r,f); break;
    case RtFilter::Blur: blurRgba(r,f,scale); break;
    case RtFilter::Convolution: convolve(r,r,0,0,f); break;
    case RtFilter::Displacement: displaceRegion(r,r,0,0,f); break;
    default: effect(r,f,scale); break;
    }
}
} // namespace bvn
