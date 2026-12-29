// Native encoders for BitmapData.encode. All output stays in memory.
// PNG filtering needs only the current and previous scan lines.
struct ImageRegion {
    const Raster& raster;
    PixelRect r;
    bool transparent;
    const uint8_t* row(int y) const { return raster.rgba.data()+4*((r.y+y)*raster.width+r.x); }
};
void pngInt(std::vector<uint8_t>& out,uint32_t value) {
    for (int k:{24,16,8,0}) out.push_back(uint8_t(value>>k));
}
void pngBlock(std::vector<uint8_t>& out,const char* type,const uint8_t* data,size_t size) {
    pngInt(out,uint32_t(size));
    auto start=out.size();
    out.insert(out.end(),type,type+4);
    if (size) out.insert(out.end(),data,data+size);
    pngInt(out,uint32_t(crc32(0,out.data()+start,uInt(size+4))));
}
bool encodePng(const ImageRegion& area,bool fast,std::vector<uint8_t>& result) {
    auto [x,y,w,h]=area.r;
    bool alpha=area.transparent && fast;
    if (area.transparent && !alpha) {
        // For the standard encoder AIR's opacity scan visits one byte
        // width at a stride of four. Fast compression keeps RGBA.
        for (int j=0;j<h && !alpha;++j) {
            auto row=area.row(j);
            for (int i=0;i<w;i+=4) if (row[i+3]!=255) { alpha=true; break; }
        }
    }
    result={137,80,78,71,13,10,26,10};
    std::vector<uint8_t> header;
    pngInt(header,w); pngInt(header,h);
    header.insert(header.end(),{8,uint8_t(alpha?6:2),0,0,0});
    pngBlock(result,"IHDR",header.data(),header.size());
    z_stream z{};
    if (deflateInit2(&z,fast ? Z_BEST_SPEED : Z_DEFAULT_COMPRESSION,Z_DEFLATED,15,8,
                     Z_DEFAULT_STRATEGY)!=Z_OK) return false;
    struct End { z_stream& z; ~End() { deflateEnd(&z); } } finish{z};
    constexpr int chunk=8192;
    std::vector<uint8_t> compressed(chunk);
    z.next_out=compressed.data(); z.avail_out=chunk;
    int step=alpha ? 4 : 3, length=w*step;
    std::vector<uint8_t> current(length),prior(length),best(length+1),candidate(length+1);
    for (int j=0;j<h;++j) {
        auto row=area.row(j);
        auto dst=current.data();
        for (int i=0;i<w;++i,row+=4) {
            uint32_t v=alpha ? readPixel32(area.raster,row,true) :
                area.transparent ? premultiplied(row[0],row[1],row[2],row[3]) : packedPixel(row);
            *dst++=uint8_t(v>>16); *dst++=uint8_t(v>>8); *dst++=uint8_t(v);
            if (alpha) *dst++=uint8_t(v>>24);
        }
        int minimum=INT32_MAX;
        for (int filter=0;filter<=(fast ? 0 : 4);++filter) {
            int score=0;
            candidate[0]=uint8_t(filter);
            for (int i=0;i<length && score<minimum;++i) {
                int left=i>=step ? current[i-step] : 0, above=prior[i], corner=i>=step ? prior[i-step] : 0;
                int predicted=0;
                if (filter==1) predicted=left;
                else if (filter==2) predicted=above;
                else if (filter==3) predicted=(left+above)/2;
                else if (filter==4) {
                    const int a=std::abs(above-corner),b=std::abs(left-corner),c=std::abs(left+above-2*corner);
                    predicted=a<=b && a<=c ? left : b<=c ? above : corner;
                }
                auto v=uint8_t(current[i]-predicted);
                candidate[i+1]=v;
                score+=std::min(int(v),256-v);
            }
            if (score<minimum) { minimum=score; best.swap(candidate); }
        }
        bool final=j+1==h;
        z.next_in=best.data(); z.avail_in=uInt(best.size());
        do {
            int status=deflate(&z,final ? Z_FINISH : Z_NO_FLUSH);
            if (status!=Z_OK && status!=Z_STREAM_END) return false;
            if (!z.avail_out || status==Z_STREAM_END) {
                if (z.avail_out!=chunk) pngBlock(result,"IDAT",compressed.data(),chunk-z.avail_out);
                z.next_out=compressed.data(); z.avail_out=chunk;
            }
            if (status==Z_STREAM_END) break;
        } while (z.avail_in || final);
        current.swap(prior);
    }
    pngBlock(result,"IEND",nullptr,0);
    return true;
}
struct JpegOptions {
    bool xr=false;
    unsigned quality=80;
    std::string space;
    unsigned trim=0;
};
bool encodeJpeg(const ImageRegion& src,const JpegOptions& options,std::vector<uint8_t>& result) {
    auto& wic=drawingContext().wic;
    ComPtr<IStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> settings;
    const auto& codec=options.xr ? GUID_ContainerFormatWmp : GUID_ContainerFormatJpeg;
    if (!wic || FAILED(CreateStreamOnHGlobal(nullptr,TRUE,&stream)) ||
        FAILED(wic->CreateEncoder(codec,nullptr,&encoder)) ||
        FAILED(encoder->Initialize(stream.Get(),WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(&frame,&settings))) return false;
    auto set=[&](const wchar_t* name,VARIANT& value) {
        PROPBAG2 property{};
        property.pstrName=const_cast<wchar_t*>(name);
        return settings && SUCCEEDED(settings->Write(1,&property,&value));
    };
    VARIANT v{};
    if (!options.xr) {
        v.vt=VT_R4; v.fltVal=options.quality/100.f;
        if (!set(L"ImageQuality",v)) return false;
    } else if (!options.quality) {
        v.vt=VT_BOOL; v.boolVal=VARIANT_TRUE;
        if (!set(L"Lossless",v)) return false;
    } else {
        v.vt=VT_BOOL; v.boolVal=VARIANT_TRUE;
        if (!set(L"UseCodecOptions",v)) return false;
        v.vt=VT_UI1; v.bVal=uint8_t(options.quality);
        if (!set(L"Quality",v)) return false;
        if (options.space!="auto") {
            v.bVal=options.space=="4:4:4" ? 3 : options.space=="4:2:2" ? 2 : 1;
            if (!set(L"Subsampling",v)) return false;
        }
        // Some WIC versions expose no separate flexbits control.
        if (options.trim) {
            v.bVal=uint8_t(std::min(15u,options.trim));
            set(L"TrimFlexBits",v);
        }
    }
    auto w=UINT(src.r.w),h=UINT(src.r.h);
    auto format=options.xr && src.transparent ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR;
    if (FAILED(frame->Initialize(settings.Get())) || FAILED(frame->SetSize(w,h)) ||
        FAILED(frame->SetPixelFormat(&format))) return false;
    bool alpha=format==GUID_WICPixelFormat32bppBGRA;
    unsigned channels=alpha || format==GUID_WICPixelFormat32bppBGR ? 4 : 3;
    if (channels==3 && format!=GUID_WICPixelFormat24bppBGR) return false;
    // JPEG XR requires complete macroblock rows before the last write.
    UINT stride=w*channels;
    std::vector<uint8_t> lines(16*stride);
    for (UINT y=0;y<h;y+=16) {
        auto p=lines.data();
        auto count=std::min(16u,h-y);
        for (UINT j=0;j<count;++j) {
            auto row=src.row(y+j);
            for (UINT i=0;i<w;++i,row+=4) {
                auto pixel=alpha ? readPixel32(src.raster,row,src.transparent) :
                    src.transparent ? premultiplied(row[0],row[1],row[2],row[3]) : packedPixel(row);
                *p++=uint8_t(pixel); *p++=uint8_t(pixel>>8); *p++=uint8_t(pixel>>16);
                if (channels==4) *p++=alpha ? uint8_t(pixel>>24) : 255;
            }
        }
        if (FAILED(frame->WritePixels(count,stride,count*stride,lines.data()))) return false;
    }
    if (FAILED(frame->Commit()) || FAILED(encoder->Commit())) return false;
    STATSTG info{};
    ULONG bytes=0;
    if (FAILED(stream->Stat(&info,STATFLAG_NONAME)) || !info.cbSize.QuadPart ||
        info.cbSize.QuadPart>256u*1024*1024 || FAILED(stream->Seek({},STREAM_SEEK_SET,nullptr))) return false;
    result.resize(info.cbSize.LowPart);
    return SUCCEEDED(stream->Read(result.data(),info.cbSize.LowPart,&bytes)) && bytes==result.size();
}
uint64_t encodePixels(uint64_t self,int argc,uint64_t* a) {
    if (argc<2 || argc>3) return pixelArity();
    double x,y,w,h;
    if (!pixelBounds(a[0],x,y,w,h)) return as3rt_undefined();
    const auto options=a[1];
    if (nullPixelArg(options)) return pixelError("TypeError","Error #2007: Parameter must be non-null.");
    auto unsupported=[] { return pixelError("ArgumentError","Error #2004: Invalid image compressor."); };
    bool png=isPixelType(options,"PNGEncoderOptions"),fast=false;
    JpegOptions jpeg;
    if (png) fast=as3rt_to_bool(as3rt_get_prop(options,"fastCompression"));
    else {
        jpeg.xr=isPixelType(options,"JPEGXREncoderOptions");
        if (!jpeg.xr && !isPixelType(options,"JPEGEncoderOptions")) return unsupported();
        jpeg.quality=uint32_t(bvnrt_to_int(as3rt_get_prop(options,jpeg.xr ? "quantization" : "quality")));
        if (jpeg.quality>100) return pixelError("RangeError","Error #2006: Invalid image quality.");
        if (jpeg.xr) {
            jpeg.space=as3rt_to_string(as3rt_get_prop(options,"colorSpace"));
            if (jpeg.space!="auto" && jpeg.space!="4:2:0" && jpeg.space!="4:2:2" && jpeg.space!="4:4:4")
                return unsupported();
            jpeg.trim=uint32_t(bvnrt_to_int(as3rt_get_prop(options,"trimFlexBits")));
        }
    }
    bool provided=argc>2 && !nullPixelArg(a[2]);
    if (provided && !typedPixelArg(a[2],"ByteArray")) return as3rt_undefined();
    if (as3rt_exception_pending()) return as3rt_undefined();
    auto* s=FlashApi::active->display().surfaces.lookup(self);
    if (!s) return invalidBitmap();
    auto r=clippedRect(x,y,w,h,int(s->width),int(s->height));
    if (!r.count()) return pixelError("ArgumentError","Error #2006: Empty image rectangle.");
    auto source=snapshot(*s);
    if (!source) return invalidBitmap();
    const ImageRegion region{*source,r,s->transparent};
    std::vector<uint8_t> encoded;
    if (!(png ? encodePng(region,fast,encoded) : encodeJpeg(region,jpeg,encoded)))
        return pixelError("IOError","Error #2032: Image encoding failed.");
    auto output=provided ? a[2] : as3rt_instance_new(as3rt_domain_get_definition(0,"ByteArray"),{});
    if (as3rt_exception_pending() || !writeEncodedImage(output,encoded)) return as3rt_undefined();
    return output;
}
