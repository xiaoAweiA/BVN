// Windows device fonts use whole-pixel advances and a quantized coverage
// mask. Keep DirectWrite for layout and for runs that require shaping.
struct GlyphSurface {
    HDC dc=CreateCompatibleDC(nullptr);
    HBITMAP bitmap=nullptr;
    HGDIOBJ previous=nullptr;
    uint32_t* pixels=nullptr;
    int width=0,height=0;
    ~GlyphSurface() {
        if (previous) SelectObject(dc,previous);
        if (bitmap) DeleteObject(bitmap);
        if (dc) DeleteDC(dc);
    }
    bool prepare(int w,int h) {
        if (!dc) return false;
        if (width<w || height<h) {
            int newWidth=(w+63)&~63, newHeight=(h+15)&~15;
            BITMAPINFO info{};
            auto& hdr=info.bmiHeader;
            hdr.biSize=sizeof(hdr);
            hdr.biWidth=newWidth;
            hdr.biHeight=-newHeight;
            hdr.biPlanes=1;
            hdr.biBitCount=32;
            void* bits=nullptr;
            auto next=CreateDIBSection(dc,&info,DIB_RGB_COLORS,&bits,nullptr,0);
            if (!next) return false;
            auto old=SelectObject(dc,next);
            if (!old) { DeleteObject(next); return false; }
            if (!previous) previous=old;
            if (bitmap) DeleteObject(bitmap);
            bitmap=next;
            pixels=static_cast<uint32_t*>(bits);
            width=newWidth;
            height=newHeight;
        }
        SetTextAlign(dc,TA_LEFT|TA_BASELINE);
        SetBkMode(dc,TRANSPARENT);
        SetTextColor(dc,RGB(255,255,255));
        for (int y=0;y<h;++y) std::fill_n(pixels+y*width,w,0u);
        return true;
    }
};
static int deviceLineX(const TextFieldState& f,const LineBox& line,UINT32 offset,float horizontal) {
    const auto& style=f.style;
    const float margin=style.left+style.indent;
    const float factor=style.align=="right"?1.f:style.align=="center"?.5f:0.f;
    float x=2+margin+line.x+(horizontal-1)*(margin+(f.bounds.width()-4-margin-style.right)*factor);
    // indent applies at paragraph starts, not at soft line breaks.
    if (offset && offset<=f.value.size() && f.value[offset-1]!='\r' && f.value[offset-1]!='\n')
        x-=style.indent*(1-factor)*horizontal;
    if (style.align=="center" && offset && (f.wrap || horizontal!=1))
        return int(std::floor(x));
    return int(std::round(x))-(style.align=="right" && line.x+style.indent>=1);
}
static std::shared_ptr<const Raster> drawDevice(const TextFieldState& f,const RtBounds& box,float horizontal) {
    const auto& style=f.style;
    if (!f.layout || f.fixed || !f.spans.empty() || f.password || style.align=="justify" ||
        (!f.multiline && f.value.find_first_of(L"\r\n")!=std::wstring::npos) ||
        !(std::abs(style.letterSpacing)<=4096 && std::abs(style.indent)<=65536 &&
          std::abs(style.left)<=65536 && std::abs(style.leading)<=65536) ||
        f.value.empty() || f.value.size()>8192 || style.size<1 || style.size>512 ||
        std::floor(style.size)!=style.size || (style.argb>>24)!=255 ||
        !(box.width()>0 && box.height()>0 && box.width()<=2048 && box.height()<=512)) return {};
    for (auto c:f.value)
        if (c=='\t' || (c>=0x300 && c<0x3000) || (c>=0xd800 && c<0xf900)) return {};
    const int w=int(std::ceil(box.width())),h=int(std::ceil(box.height()));
    auto rows=lineRows(f);
    if (rows.empty()) return {};
    static thread_local GlyphSurface scratch;
    if (!scratch.prepare(w,h)) return {};
    HFONT font=CreateFontW(-int(style.size),0,0,0,style.bold?FW_BOLD:FW_NORMAL,
        style.italic,FALSE,FALSE,DEFAULT_CHARSET,OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY,DEFAULT_PITCH,family(style));
    if (!font) return {};
    HGDIOBJ old=SelectObject(scratch.dc,font);
    if (!old) {DeleteObject(font); return {};}
    // Device fonts retain the glyph aspect ratio. A horizontal stretch
    // changes the layout rectangle, margins and alignment, not the glyphs.
    UINT32 start=0;
    float y=2;
    bool ok=true;
    SetTextCharacterExtra(scratch.dc,int(std::nearbyint(style.letterSpacing)));
    for (auto& row:rows) {
        if (start && y+row.height-style.leading>h-2) break;
        auto line=lineBox(f,start,row);
        const int x=deviceLineX(f,line,start,horizontal);
        const int baseline=int(std::round(y+row.baseline));
        UINT32 length=row.length-row.newlineLength;
        if (start+length>f.value.size()) {ok=false;break;}
        if (length && !TextOutW(scratch.dc,x,baseline,f.value.data()+start,length)) {ok=false;break;}
        y+=row.height;
        start+=row.length;
    }
    GdiFlush();
    SelectObject(scratch.dc,old);
    DeleteObject(font);
    if (!ok) return {};
    if (style.underline) {
        start=0; y=2;
        for (auto& row:rows) {
            if (start && y+row.height-style.leading>h-2) break;
            auto line=lineBox(f,start,row);
            int x=deviceLineX(f,line,start,horizontal);
            int bottom=int(y+row.baseline+std::floor((row.height-row.baseline-style.leading)*.5f));
            if (bottom>=0 && bottom<h)
                for (int j=std::max(0,x);j<std::min(w,x+int(line.width));++j)
                    scratch.pixels[bottom*scratch.width+j]=0xffffff;
            y+=row.height;
            start+=row.length;
        }
    }
    auto result=std::make_shared<Raster>();
    result->width=w;result->height=h;
    result->rgba.resize(w*h*4);
    for (int j=0;j<h;++j) for (int x=0;x<w;++x) {
        // Sample the middle component to avoid coloured fringes.
        unsigned cov=(scratch.pixels[j*scratch.width+x]>>8)&255;
        const int a=cov<29?0:cov<80?61:cov<123?128:cov<163?194:255;
        bool edge=f.border && (x==0 || j==0 || x==w-1 || j==h-1);
        uint32_t bg=edge?f.borderColor:f.backgroundColor;
        auto pixel=result->rgba.data()+4*(j*w+x);
        for (int k=0;k<3;++k) {
            int shift=16-8*k;
            int fg=(style.argb>>shift)&255;
            pixel[k]=f.background || edge ? (fg*a+((bg>>shift)&255)*(255-a)+127)/255 : fg;
        }
        pixel[3]=f.background || edge?255:a;
    }
    return result;
}
