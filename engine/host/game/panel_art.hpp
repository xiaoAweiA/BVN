// Optional menu artwork. The stage remains at 800x600. Display typography is
// rasterized at 2x on state changes only, then composited by the game renderer.
#pragma once
#include "render/d3d11_renderer.h"
#include <algorithm>
#include <cmath>
#include <fstream>
#include <gdiplus.h>
#pragma comment(lib,"gdiplus.lib")

namespace bvn::panel {
using Image=std::shared_ptr<Raster>;
namespace gd=Gdiplus;
constexpr unsigned ink=0xff08080e, paper=0xfffffdf7, yellow=0xffedff27,
                   pink=0xffff1466, mint=0xff49e7ff;
inline std::wstring wide(const std::string& s) {
    auto n=MultiByteToWideChar(CP_UTF8,0,s.data(),int(s.size()),nullptr,0);
    std::wstring text(n,0);
    if (n) MultiByteToWideChar(CP_UTF8,0,s.data(),int(s.size()),text.data(),n);
    return text;
}
inline std::wstring number(size_t i) {
    return (i<10 ? L"0" : L"")+std::to_wstring(i);
}
inline float progress(double ms,double span) {
    return float(std::clamp(ms/span,0.,1.));
}
inline float outCubic(float t) {
    float u=1-t;
    return 1-u*u*u;
}

struct Typeface {
    gd::PrivateFontCollection files;
    gd::FontFamily family;
    bool loaded=false;
    explicit Typeface(const wchar_t* name) {
        int n=0;
        loaded=files.AddFontFile(name)==gd::Ok &&
               files.GetFamilies(1,&family,&n)==gd::Ok && n==1;
    }
};
struct Press {
    Typeface latin{L"engine/ui/Anton-Regular.ttf"};
    Typeface chinese{L"engine/ui/SmileySans-Oblique.ttf"};
    Typeface brush{L"engine/ui/MaShanZheng-Regular.ttf"};
    gd::Bitmap stroke{L"engine/ui/stroke.png"};
    gd::Bitmap dry{L"engine/ui/dry-ink.png"};
};

class Canvas {
    Image pixels=std::make_shared<Raster>();
    gd::Bitmap bitmap;
    std::vector<unsigned char>& buffer(int w,int h) {
        pixels->width=w*2;
        pixels->height=h*2;
        pixels->rgba.resize(w*h*16);
        return pixels->rgba;
    }
public:
    gd::Graphics g;
    Canvas(int w,int h):bitmap(w*2,h*2,w*8,PixelFormat32bppARGB,buffer(w,h).data()),g(&bitmap) {
        g.ScaleTransform(2,2);
        g.SetSmoothingMode(gd::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(gd::TextRenderingHintAntiAliasGridFit);
        g.SetInterpolationMode(gd::InterpolationModeBilinear);
    }
    void box(unsigned c,float x,float y,float w,float h) {
        gd::SolidBrush b{gd::Color(c)};
        g.FillRectangle(&b,x,y,w,h);
    }
    // Use Windows font fallback for player content (including rare CJK).
    void text(const std::wstring& s,float x,float y,float w,float h,float sz,unsigned color,
              bool center=false) {
        gd::Font f(L"Microsoft YaHei UI",sz,gd::FontStyleBold,gd::UnitPixel);
        gd::SolidBrush b{gd::Color(color)};
        gd::StringFormat fmt;
        fmt.SetAlignment(center ? gd::StringAlignmentCenter : gd::StringAlignmentNear);
        fmt.SetLineAlignment(gd::StringAlignmentCenter);
        fmt.SetFormatFlags(gd::StringFormatFlagsNoWrap);
        fmt.SetTrimming(gd::StringTrimmingEllipsisCharacter);
        g.DrawString(s.c_str(),int(s.size()),&f,gd::RectF(x,y,w,h),&fmt,&b);
    }
    // Lay out by the actual glyph bounds. Rotate about the centre of the
    // requested area, so visual selection and hit centres stay aligned.
    void type(const Typeface& face,const std::wstring& s,float x,float y,float w,float h,
              unsigned fill,float angle=0,float weight=0,unsigned edge=ink,float shear=0) {
        if (s.empty()) return;
        if (!face.loaded) { text(s,x,y,w,h,h*.8f,fill,true); return; }
        gd::GraphicsPath path;
        path.AddString(s.c_str(),int(s.size()),&face.family,gd::FontStyleRegular,100.f,
                       gd::PointF(0,0),gd::StringFormat::GenericTypographic());
        gd::RectF bounds;
        if (path.GetBounds(&bounds)!=gd::Ok || bounds.Width<=0 || bounds.Height<=0) return;
        gd::Matrix m;
        m.Translate(x+w*.5f,y+h*.5f);
        m.Rotate(angle);
        m.Shear(shear,0);
        m.Scale(w/bounds.Width,h/bounds.Height);
        m.Translate(-bounds.X-bounds.Width*.5f,-bounds.Y-bounds.Height*.5f);
        path.Transform(&m);
        if (weight>0) {
            gd::Pen pen(gd::Color(edge),weight);
            pen.SetLineJoin(gd::LineJoinRound);
            g.DrawPath(&pen,&path);
        }
        gd::SolidBrush brush{gd::Color(fill)};
        if (fill>>24) g.FillPath(&brush,&path);
    }
    void print(gd::Bitmap& img,unsigned tint,float x,float y,float w,float h,float angle=0) {
        auto sw=img.GetWidth(),sh=img.GetHeight();
        if (!sw || !sh) return;
        gd::Color c(tint);
        gd::ColorMatrix cm{};
        cm.m[3][3]=float(c.GetA())/255;
        cm.m[4][0]=float(c.GetR())/255; cm.m[4][1]=float(c.GetG())/255;
        cm.m[4][2]=float(c.GetB())/255; cm.m[4][4]=1;
        gd::ImageAttributes colors;
        colors.SetColorMatrix(&cm);
        auto state=g.Save();
        g.TranslateTransform(x+w*.5f,y+h*.5f);
        g.RotateTransform(angle);
        g.DrawImage(&img,gd::RectF(-w*.5f,-h*.5f,w,h),0.f,0.f,float(sw),float(sh),gd::UnitPixel,&colors);
        g.Restore(state);
    }
    Image finish() {
        g.Flush(gd::FlushIntentionSync);
        auto& data=pixels->rgba;
        for (size_t i=0;i<data.size();i+=4) std::swap(data[i],data[i+2]);
        return pixels;
    }
};

inline void blit(D3DRenderer& r,const Image& img,float x,float y,float scale=1,float alpha=1) {
    if (!img || alpha<=0 || scale<=0) return;
    if (auto view=r.loadRaster(img))
        r.drawTex(view,x,y,img->width*.5f*scale,img->height*.5f*scale,1,1,1,alpha);
}

// Files stay in the local library. Compressed bytes are cheap to retain.
// Decoding/uploading uses the same worker, limits and LRU as SWF bitmaps.
class Covers {
    struct Cover {
        std::string key;
        std::shared_ptr<std::vector<uint8_t>> bytes;
        float ratio=0;
        float width,fx,fy;
        explicit Cover(const char* name,float w,float x,float y):width(w),fx(x),fy(y) {
            for (auto ext:{".png",".jpg",".jpeg"}) {
                key=std::string("data/menu/")+name+ext;
                std::ifstream f(key,std::ios::binary|std::ios::ate);
                if (!f) continue;
                std::streamoff n=f.tellg();
                if (n<=0 || n>(16<<20)) continue;
                auto data=std::make_shared<std::vector<uint8_t>>(size_t(n));
                f.seekg(0);
                if (!f.read(reinterpret_cast<char*>(data->data()),n)) continue;
                bytes=std::move(data);
                break;
            }
        }
        ID3D11ShaderResourceView* get(D3DRenderer& r) {
            if (!bytes) return nullptr;
            auto view=r.loadImage(key,bytes.get());
            if (!view) { bytes.reset(); return nullptr; }
            if (!ratio) {
                ComPtr<ID3D11Resource> resource;
                ComPtr<ID3D11Texture2D> tex;
                view->GetResource(&resource);
                if (!resource || FAILED(resource.As(&tex))) return nullptr;
                D3D11_TEXTURE2D_DESC d{};
                tex->GetDesc(&d);
                ratio=float(d.Width)/d.Height;
            }
            return view;
        }
    };
    Cover covers_[6]={
        Cover("team",1250,.5f,.266f),Cover("single",1125,.47f,.387f),
        Cover("option",1080,.5f,.379f),Cover("training",1250,.385f,.55f),
        Cover("credits",864,.76f,.4f),Cover("more",1230,.46f,.29f)
    };
    void paint(D3DRenderer& r,int page,double ms,float zoom,float lead) {
        auto& c=covers_[page];
        auto view=c.get(r);
        if (!view) {
            if (page!=0) paint(r,0,ms,zoom,lead);
            return;
        }
        float beat=float(std::sin(ms*.00053));
        float w=std::max({c.width,802.f,602.f*c.ratio})*(1.016f+zoom+.013f*beat);
        float h=w/c.ratio;
        float x=std::clamp(557.f-w*c.fx+lead+6.f*beat,801.f-w,-1.f);
        float y=std::clamp(214.f-h*c.fy+float(std::cos(ms*.00044)*5),601.f-h,-1.f);
        r.drawTex(view,x,y,w,h);
    }
public:
    explicit Covers(D3DRenderer& r) {
        for (auto& c:covers_) if (c.bytes)
            r.prefetchImage(c.key,c.bytes,8u<<20);
    }
    void show(D3DRenderer& r,int page,double ms,float zoom=0,float lead=0) {
        r.drawRect(0,0,800,600,.07f,.06f,.09f,1);
        paint(r,page,ms,zoom,lead);
    }
    void reveal(D3DRenderer& r,int page,int before,double ms,float t,float zoom) {
        if (t<1 && before!=page) {
            show(r,before,ms,0,-38*t);
            // The same real ink alpha used for the labels forms the leading
            // edge of a diagonal wipe. UVs remain locked to the illustration.
            if (auto mask=r.loadPng("engine/ui/stroke.png")) {
                float x=-1460+1410*outCubic(t);
                if (r.setAlphaMask(mask,1450,0,-256,1120,x+38,-244)) {
                    r.drawRect(0,0,800,600,.94f,1,.14f,1);
                    r.clearAlphaMask();
                }
                if (r.setAlphaMask(mask,1450,0,-256,1120,x,-244)) {
                    show(r,page,ms,zoom,65*(1-t));
                    r.clearAlphaMask();
                    return;
                }
            }
        }
        show(r,page,ms,zoom);
    }
};
} // namespace bvn::panel
