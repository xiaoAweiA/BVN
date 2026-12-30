// Optional in-process decoder and SWF bitmap span sampler for the importer.
// The AS3 runtime and the display driver do not load this DLL.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace {
using Microsoft::WRL::ComPtr;
struct Images {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> factory;
    Images() {
        if (SUCCEEDED(hr) || hr==RPC_E_CHANGED_MODE)
            CoCreateInstance(CLSID_WICImagingFactory,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&factory));
    }
    ~Images() {
        factory.Reset();
        if (SUCCEEDED(hr)) CoUninitialize();
    }
};
int wrap(int64_t x, int limit) {
    const auto rem = int(x%limit);
    return rem<0 ? rem+limit : rem;
}
int channel(int a, int b, int c, int d, int fx, int fy) {
    const int left=a+(((c-a)*fy)>>8), right=b+(((d-b)*fy)>>8);
    return left+(((right-left)*fx)>>8);
}
// Match the straight RGBA convention and the order of operations in
// build_gfx_pack._fill_edges, including the two separate divisions.
void over(uint8_t* dst,const uint8_t* color) {
    if (color[3]==255 || !dst[3]) {
        std::memcpy(dst,color,4);
    } else if (color[3]) {
        const double sa=color[3]/255.,da=dst[3]/255.;
        const double coverage=sa+da*(1.-sa);
        for (int j=0;j<3;++j)
            dst[j]=uint8_t(int(color[j]*sa/coverage + dst[j]*da*(1.-sa)/coverage));
        dst[3]=uint8_t(int(coverage*255));
    }
}
void decodeColor(uint32_t argb,uint8_t* rgba) {
    rgba[0]=uint8_t(argb>>16);
    rgba[1]=uint8_t(argb>>8);
    rgba[2]=uint8_t(argb);
    rgba[3]=uint8_t(argb>>24);
}
bool validSpan(uint8_t* dst,size_t cap,int stride,int l,int r,int y) {
    return dst && stride>0 && stride<=65535 && l>=0 && l<r && r<=stride && y>=0 && y<65535 &&
        (size_t(stride)*y+r)*4<=cap;
}
} // namespace

extern "C" __declspec(dllexport) int bvn_image_rgba(const uint8_t* data, unsigned length,
        unsigned* width, unsigned* height, uint8_t* dst, unsigned capacity) {
    if (!data || !length || !width || !height) return 0;
    thread_local Images images;
    auto& wic=images.factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> rgba;
    UINT w=0,h=0;
    if (!wic || FAILED(wic->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromMemory(const_cast<uint8_t*>(data),length)) ||
        FAILED(wic->CreateDecoderFromStream(stream.Get(),nullptr,WICDecodeMetadataCacheOnDemand,&decoder)) ||
        FAILED(decoder->GetFrame(0,&frame)) || FAILED(frame->GetSize(&w,&h)) ||
        !w || !h || w>16384 || h>16384 || uint64_t(w)*h>64000000) return 0;
    *width=w; *height=h;
    if (!dst || w*h*4>capacity) return -1;
    if (FAILED(wic->CreateFormatConverter(&rgba)) ||
        FAILED(rgba->Initialize(frame.Get(),GUID_WICPixelFormat32bppRGBA,WICBitmapDitherTypeNone,
                                nullptr,0,WICBitmapPaletteTypeCustom))) return 0;
    return SUCCEEDED(rgba->CopyPixels(nullptr,w*4,w*h*4,dst)) ? 1 : 0;
}

// Coordinates have 16 fractional bits. Match the software sampler's two
// truncations, premultiplication and straight-alpha conversion exactly.
extern "C" __declspec(dllexport) int bvn_bitmap_span(const uint8_t* src, size_t bytes, int w, int h,
        const int64_t* grid, int flags, uint8_t* dst, size_t cap, int stride, int l, int r, int y) {
    if (!src || !grid || w<=0 || h<=0 || w>65535 || h>65535 || size_t(w)*h*4!=bytes ||
        !validSpan(dst,cap,stride,l,r,y)) return 0;
    for (int i=0;i<6;++i) if (std::abs(double(grid[i]))>double(1ull<<44)) return 0;
    auto out=dst+(size_t(y)*stride+l)*4;
    const bool clip=flags&1, smooth=flags&2;
    auto u=grid[0]*l+grid[2]*y+grid[4], v=grid[1]*l+grid[3]*y+grid[5];
    for (int i=l;i<r;++i,u+=grid[0],v+=grid[1],out+=4) {
        const int64_t x0=u>>16, y0=v>>16;
        if (clip && (x0<0 || y0<0 || x0>=w || y0>=h)) {
            if (!out[3]) std::memset(out,0,4);
            continue;
        }
        if (!smooth) {
            auto x=clip ? int(x0) : wrap(x0,w), row=clip ? int(y0) : wrap(y0,h);
            over(out,src+(size_t(row)*w+x)*4);
            continue;
        }
        const int64_t a=(u>>8)-128,b=(v>>8)-128;
        const int fx=int(a&255),fy=int(b&255);
        auto at=[&](int64_t x,int64_t row) {
            int sy=clip ? std::clamp(int(row),0,h-1) : wrap(row,h);
            int sx=clip ? std::clamp(int(x),0,w-1) : wrap(x,w);
            return src+(size_t(sy)*w+sx)*4;
        };
        const auto tl=at(a>>8,b>>8),tr=at((a>>8)+1,b>>8);
        const auto bl=at(a>>8,(b>>8)+1),br=at((a>>8)+1,(b>>8)+1);
        const auto alpha=channel(tl[3],tr[3],bl[3],br[3],fx,fy);
        uint8_t color[4]={0,0,0,uint8_t(alpha)};
        for (int c=0;c<3;++c) {
            auto pm=[c](const uint8_t* p){ return (p[c]*p[3]+127)/255; };
            int val=channel(pm(tl),pm(tr),pm(bl),pm(br),fx,fy);
            color[c]=alpha ? uint8_t((val*255+alpha/2)/alpha) : 0;
        }
        over(out,color);
    }
    return 1;
}

// The Python scanner owns winding rules and segment intersections. Only
// accelerate the hot pixel loop, leaving every contour unchanged.
extern "C" __declspec(dllexport) int bvn_color_span(uint32_t color, uint8_t* dst,
        size_t cap, int stride, int l, int r, int y) {
    if (!validSpan(dst,cap,stride,l,r,y)) return 0;
    auto out=dst+(size_t(y)*stride+l)*4;
    uint8_t rgba[4];
    decodeColor(color,rgba);
    for (int i=l;i<r;++i,out+=4) over(out,rgba);
    return 1;
}

extern "C" __declspec(dllexport) int bvn_gradient_span_ex(const double* m,
        const uint32_t* stops, int n, int radial, int spread, int linearRGB,
        double focal, uint8_t* dst, size_t cap,
        int stride, int l, int r, int y) {
    if (!validSpan(dst,cap,stride,l,r,y) || !m || !stops || n<1 || n>15 ||
        m[6]<=0 || m[7]<=0 || !std::isfinite(focal) || spread<0 || spread>2) return 0;
    for (int k=0;k<10;++k) if (!std::isfinite(m[k])) return 0;
    focal=std::clamp(focal,-.999,.999);
    const auto disk=1.-focal*focal;
    static const auto linear=[]() {
        std::array<double,256> ramp{};
        for (int i=0;i<256;++i) ramp[i]=std::pow(i/255.,2.2);
        return ramp;
    }();
    const double det=m[0]*m[3]-m[1]*m[2];
    auto out=dst+(size_t(y)*stride+l)*4;
    const double dy=(y+.5)/m[7]+m[9]-m[5];
    for (int x=l;x<r;++x,out+=4) {
        double t=0;
        if (std::abs(det)>=1e-9) {
            const double dx=(x+.5)/m[6]+m[8]-m[4];
            const double gx=(m[3]*dx-m[2]*dy)/det*20.;
            if (radial) {
                const double gy=(-m[1]*dx+m[0]*dy)/det*20.;
                if (focal) {
                    const double u=gx/16384.-focal, v=gy/16384.;
                    t=(std::sqrt(u*u+disk*v*v)+focal*u)/disk;
                } else t=std::pow(gx*gx+gy*gy,.5)/16384.;
            } else t=(gx+16384.)/32768.;
        }
        if (!std::isfinite(t)) t=0.;
        if (spread==1) t=1.-std::abs((t-2.*std::floor(t*.5))-1.);
        else if (spread==2) t-=std::floor(t);
        const double ratio=t*255.;
        int j=0;
        while (j<n && ratio>stops[j*2]) ++j;
        uint8_t rgba[4];
        if (!j || j==n) {
            decodeColor(stops[2*std::min(j,n-1)+1],rgba);
        } else {
            uint8_t next[4];
            decodeColor(stops[j*2-1],rgba);
            decodeColor(stops[j*2+1],next);
            const double u=(ratio-stops[2*j-2])/(stops[2*j]-stops[2*j-2]);
            for (int k=0;k<4;++k) {
                if (linearRGB && k<3) {
                    const double a=linear[rgba[k]], b=linear[next[k]];
                    rgba[k]=uint8_t(std::pow(a+(b-a)*u,1./2.2)*255.+.5);
                } else rgba[k]=uint8_t(int(rgba[k]+(next[k]-rgba[k])*u));
            }
        }
        over(out,rgba);
    }
    return 1;
}

// Older importers retain their original entry point and argument layout.
extern "C" __declspec(dllexport) int bvn_gradient_span(const double* m,
        const uint32_t* stops, int n, int radial, uint8_t* dst, size_t cap,
        int stride, int l, int r, int y) {
    return bvn_gradient_span_ex(m,stops,n,radial,0,0,0.,dst,cap,stride,l,r,y);
}

// Expand the premultiplied RGB bytes used by DefineBitsLossless2 and
// DefineBitsJPEG3. A separately supplied alpha plane uses the same JPEG
// outlier test as the reference decoder, including its strict threshold.
extern "C" __declspec(dllexport) int bvn_unpremultiply(uint8_t* pixels, size_t size,
                                                    const uint8_t* alpha, size_t n) {
    if (!pixels || size%4 || (alpha && n!=size/4)) return 0;
    if (alpha) {
        size_t soft=0, outside=0;
        for (size_t i=0; i<n; ++i) {
            auto* p=pixels+4*i;
            int a=p[3]=alpha[i];
            if (a>0 && a<255) {
                ++soft;
                if (a<191 && std::max({p[0],p[1],p[2]})>a+64) ++outside;
            }
        }
        if (!soft || outside*8>soft) return 1;
    }
    for (size_t i=0; i<size; i+=4) {
        int a=pixels[i+3];
        if (a>0 && a<255) for (int j=0;j<3;++j)
            pixels[i+j]=uint8_t(std::min(255,(pixels[i+j]*255+a/2)/a));
    }
    return 1;
}
