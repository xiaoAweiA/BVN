// Included inside flash_pixels.cpp's anonymous namespace. BitmapData uses
// signed device coordinates. Round both edges before clipping the rectangle.
uint64_t pixelError(const char* type,const char* message) {
    as3rt_raise_error(type,message);
    return as3rt_undefined();
}
uint64_t pixelArity() { return pixelError("ArgumentError","Error #1063: Argument count mismatch."); }
bool nullPixelArg(uint64_t obj) {
    return as3rt_tag_of(obj)==4 || as3rt_tag_of(obj)==5;
}
bool typedPixelArg(uint64_t obj,const char* type) {
    if (nullPixelArg(obj)) {
        pixelError("TypeError","Error #2007: Parameter must be non-null.");
        return false;
    }
    if (as3rt_to_bool(bvnrt_op_istype(obj,as3rt_domain_get_definition(0,type)))) return true;
    pixelError("TypeError","Error #1034: Type Coercion failed.");
    return false;
}
struct PixelRect {
    int x=0,y=0,w=0,h=0;
    size_t count() const { return size_t(w)*h; }
};
int pixelEndpoint(double v,int limit) {
    double n=std::nearbyint(v);
    return (n>0 && n<=INT32_MAX) ? std::min(int(n),limit) : 0;
}
PixelRect clippedRect(double x,double y,double width,double height,int w,int h) {
    const int left=pixelEndpoint(x,w),top=pixelEndpoint(y,h);
    return {left,top,std::max(0,pixelEndpoint(x+width,w)-left),
                     std::max(0,pixelEndpoint(y+height,h)-top)};
}
bool pixelBounds(uint64_t obj,double& x,double& y,double& w,double& h) {
    if (!typedPixelArg(obj,"Rectangle")) return false;
    if (as3rt_read_rectangle(obj,x,y,w,h)) return true;
    x=as3rt_get_number_prop(obj,"x"); y=as3rt_get_number_prop(obj,"y");
    w=as3rt_get_number_prop(obj,"width"); h=as3rt_get_number_prop(obj,"height");
    return !as3rt_exception_pending();
}
uint32_t pixelSwap(uint32_t x) {
    return (x<<24) | ((x<<8)&0xff0000) | ((x>>8)&0xff00) | (x>>24);
}
// AIR commits one row at a time. On EOF it leaves the last partial row
// in its intermediate representation, before premultiplication.
void consumeShortRow(Raster& dst,size_t first,size_t n,const uint8_t* bytes,bool little,bool transparent) {
    for (size_t i=0;i<n;++i,bytes+=4) {
        uint32_t v;
        std::memcpy(&v,bytes,4);
        if (!little) v=pixelSwap(v);
        if (!transparent) v|=0xff000000;
        const auto alpha=v>>24;
        uint32_t raw=alpha, visible=alpha;
        for (int shift:{16,8,0}) {
            unsigned c=(((v>>shift)&255)*reciprocals[alpha]+127)>>8;
            raw=(raw<<8)|c;
            visible=(visible<<8)|std::min(c,255u);
        }
        auto p=dst.rgba.data()+(first+i)*4;
        put(p,visible);
        if (raw!=visible) dst.partialRow.emplace_back(uint32_t(first+i),raw);
    }
    if (!dst.partialRow.empty()) std::sort(dst.partialRow.begin(),dst.partialRow.end());
}
enum class Transfer { Get, Copy, Set };
template<Transfer op>
uint64_t pixelBytes(uint64_t self,int argc,uint64_t* args) {
    if (argc!=(op==Transfer::Get ? 1 : 2)) return pixelArity();
    double x,y,w,h;
    if (!pixelBounds(args[0],x,y,w,h)) return as3rt_undefined();
    if (op!=Transfer::Get && !typedPixelArg(args[1],"ByteArray")) return as3rt_undefined();
    auto* surface=FlashApi::active->display().surfaces.lookup(self);
    if (!surface) return invalidBitmap();
    const auto r=clippedRect(x,y,w,h,int(surface->width),int(surface->height));
    if constexpr (op==Transfer::Set) {
        consumePixelWords(args[1],r.count(),[&](const uint8_t* data,size_t count,bool little) {
            const int lines=int(count/r.w),tail=int(count%r.w);
            auto dst=writable(*surface,count==size_t(surface->width)*int(surface->height));
            if (!dst) { invalidBitmap(); return false; }
            forgetPartial(*dst,r.x,r.y,r.w,lines);
            pixelRows(lines,pixelWorkers(lines,size_t(lines)*r.w),[&](unsigned,int from,int to) {
                auto bytes=data+4*size_t(from)*r.w;
                for (int j=from;j<to;++j) {
                    auto p=dst->rgba.data()+4*((r.y+j)*dst->width+r.x);
                    for (int i=0;i<r.w;++i,p+=4,bytes+=4) {
                        uint32_t v;
                        std::memcpy(&v,bytes,4);
                        if (!little) v=pixelSwap(v);
                        if (!surface->transparent) v|=0xff000000;
                        put(p,v>>24 ? v : 0);
                    }
                }
            });
            if (tail) {
                forgetPartial(*dst,r.x,r.y+lines,tail,1);
                consumeShortRow(*dst,(r.y+lines)*dst->width+r.x,tail,data+4*size_t(lines)*r.w,little,surface->transparent);
            }
            replace(*surface,std::move(dst));
            return true;
        });
        return as3rt_undefined();
    } else {
        auto result=op==Transfer::Get ? as3rt_instance_new(as3rt_domain_get_definition(0,"ByteArray"),{}) : args[1];
        if (as3rt_exception_pending()) return as3rt_undefined();
        if (r.count()) {
            auto direct=plainRaster(*surface,true);
            auto src=direct ? surface->layers.front().raster : snapshot(*surface);
            if (!src) return invalidBitmap();
            appendPixelWords(result,r.count(),[&](uint8_t* data,bool little) {
                bool solid=src->width==1 && src->height==1;
                pixelRows(r.h,pixelWorkers(r.h,size_t(r.h)*r.w),[&](unsigned,int from,int to) {
                    auto bytes=data+4*size_t(from)*r.w;
                    for (int j=from;j<to;++j) {
                        auto p=src->rgba.data()+(solid ? 0 : 4*((r.y+j)*src->width+r.x));
                        for (int i=0;i<r.w;++i,bytes+=4) {
                            auto v=readPixel32(*src,p,surface->transparent);
                            if (!little) v=pixelSwap(v);
                            std::memcpy(bytes,&v,4);
                            if (!solid) p+=4;
                        }
                    }
                });
            });
        }
        return op==Transfer::Get ? result : as3rt_undefined();
    }
}
uint64_t scrollPixels(uint64_t self,int argc,uint64_t* args) {
    if (argc!=2) return pixelArity();
    int x=bvnrt_to_int(args[0]),y=bvnrt_to_int(args[1]);
    if (as3rt_exception_pending()) return as3rt_undefined();
    auto* surface=FlashApi::active->display().surfaces.lookup(self);
    if (!surface) return invalidBitmap();
    const int w=int(surface->width),h=int(surface->height);
    if ((!x && !y) || x<=-w || x>=w || y<=-h || y>=h || surface->layers.empty())
        return as3rt_undefined();
    if (auto src=plainRaster(*surface,true); src && src->width==1 && src->height==1)
        return as3rt_undefined();
    auto dst=writable(*surface);
    if (!dst) return invalidBitmap();
    const int sx=std::max(0,-x),sy=std::max(0,-y);
    const int width=w-std::abs(x),height=h-std::abs(y);
    movePartial(*dst,dst.get(),sx,sy,width,height,sx+x,sy+y);
    // Keep the uncovered strips unchanged. Traverse opposite to the move
    // so overlapping rows never require a full temporary bitmap.
    for (int row=0;row<height;++row) {
        const int j=sy+(y>0 ? height-row-1 : row);
        auto p=dst->rgba.data()+4*(j*w+sx);
        std::memmove(p+4*(y*w+x),p,4*width);
    }
    replace(*surface,std::move(dst));
    return as3rt_undefined();
}

// Flash truncates Point coordinates before subtracting the origins. A
// Rectangle instead rounds its two endpoints independently, ties to even.
bool isPixelType(uint64_t v,const char* name) {
    return as3rt_tag_of(v)==7 && as3rt_to_bool(bvnrt_op_istype(v,as3rt_domain_get_definition(0,name)));
}
int pointCoord(double n) {
    return n>=INT32_MIN && n<=INT32_MAX ? int(n) : INT32_MIN;
}
bool pixelPoint(uint64_t v,int& x,int& y) {
    if (!typedPixelArg(v,"Point")) return false;
    double fx,fy;
    if (!as3rt_read_point(v,fx,fy)) {
        fx=as3rt_get_number_prop(v,"x"); fy=as3rt_get_number_prop(v,"y");
    }
    x=pointCoord(fx); y=pointCoord(fy);
    return !as3rt_exception_pending();
}
struct HitPlane {
    const Raster* image=nullptr;
    int constant=255,threshold=0;
    bool setup(const Surface& s,int minimum) {
        threshold=minimum;
        if (!s.transparent || !minimum) return true;
        if (s.layers.empty()) return false;
        image=plainRaster(s,true);
        if (!image) image=snapshot(s).get();
        if (!image) return false;
        if (image->width==1 && image->height==1) {
            constant=image->rgba[3]; image=nullptr;
            return constant>=minimum;
        }
        return true;
    }
    bool solid(int x,int y) const {
        return !image || image->rgba[4*(size_t(y)*image->width+x)+3]>=threshold;
    }
};
uint64_t hitPixels(uint64_t self,int argc,uint64_t* a) {
    if (argc<3 || argc>5) return pixelArity();
    auto fail=[]() {return pixelError("ArgumentError","Error #2005: Invalid BitmapData hit test object.");};
    int fx,fy;
    if (!pixelPoint(a[0],fx,fy)) return as3rt_undefined();
    const int threshold=int(std::min(255u,uint32_t(bvnrt_to_int(a[1]))));
    int second=argc>4 ? int(std::min(255u,uint32_t(bvnrt_to_int(a[4])))) : 1;
    if (as3rt_exception_pending()) return as3rt_undefined();
    const auto other=a[2];
    bool point=isPixelType(other,"Point"),rect=isPixelType(other,"Rectangle");
    int sx=0,sy=0;
    double x=0,y=0,w=0,h=0;
    uint64_t bitmap=other;
    if (point) {
        if (!pixelPoint(other,sx,sy)) return as3rt_undefined();
    } else if (rect) {
        if (!pixelBounds(other,x,y,w,h)) return as3rt_undefined();
    } else if (isPixelType(other,"Bitmap")) {
        bitmap=as3rt_get_prop(other,"bitmapData");
    }
    auto& surfaces=FlashApi::active->display().surfaces;
    auto src=surfaces.lookup(self);
    if (!src) return invalidBitmap();
    auto dst=point || rect ? nullptr : surfaces.lookup(bitmap);
    if (!point && !rect) {
        if (!dst) return fail();
        if (!pixelPoint(argc>3 ? a[3] : as3rt_null(),sx,sy)) return as3rt_undefined();
        src=surfaces.lookup(self);
        dst=surfaces.lookup(bitmap);
        if (!src) return invalidBitmap();
        if (!dst) return fail();
    }
    const int width=int(src->width),height=int(src->height);
    int64_t dx=int64_t(sx)-fx,dy=int64_t(sy)-fy;
    HitPlane lhs,rhs;
    if (point) {
        if (dx<0 || dy<0 || dx>=width || dy>=height) return as3rt_boolv(false);
        // A Point uses strict greater-than. Image/rectangle tests use >=.
        if (!src->transparent) return as3rt_boolv(true);
        return as3rt_boolv(threshold<255 && lhs.setup(*src,threshold+1) && lhs.solid(int(dx),int(dy)));
    }
    PixelRect area;
    if (rect) {
        auto edge=[](double v,int origin,int limit) {
            const double k=std::nearbyint(v)-origin;
            return k>0 ? int(std::min(k,double(limit))) : 0;
        };
        area.x=edge(x,fx,width); area.y=edge(y,fy,height);
        area.w=edge(x+w,fx,width)-area.x; area.h=edge(y+h,fy,height)-area.y;
    } else {
        if (dx>=width || dy>=height || dx<=-int(dst->width) || dy<=-int(dst->height))
            return as3rt_boolv(false);
        area.x=std::max(0,int(dx)); area.y=std::max(0,int(dy));
        area.w=std::min(width,int(dx)+int(dst->width))-area.x;
        area.h=std::min(height,int(dy)+int(dst->height))-area.y;
    }
    if (area.w<=0 || area.h<=0 || !lhs.setup(*src,threshold) || (dst && !rhs.setup(*dst,second)))
        return as3rt_boolv(false);
    if (!lhs.image && !rhs.image) return as3rt_boolv(true);
    for (int j=area.y;j<area.y+area.h;++j) for (int i=area.x;i<area.x+area.w;++i)
        if (lhs.solid(i,j) && (!rhs.image || rhs.solid(i-int(dx),j-int(dy)))) return as3rt_boolv(true);
    return as3rt_boolv(false);
}

// For these operations AIR visits the destination left-to-right, top-to-
// bottom, including on self copies. Two different clones still detach.
struct PixelBlit {
    Surface* from=nullptr;
    Surface* to=nullptr;
    int sx=0,sy=0,dx=0,dy=0,w=0,h=0;
    bool setup(uint64_t self,uint64_t* args) {
        if (!typedPixelArg(args[0],"BitmapData")) return false;
        double x,y,rw,rh;
        int tx,ty;
        if (!pixelBounds(args[1],x,y,rw,rh) || !pixelPoint(args[2],tx,ty)) return false;
        auto& surfaces=FlashApi::active->display().surfaces;
        from=surfaces.lookup(args[0]);
        to=surfaces.lookup(self);
        if (!from || !to) { invalidBitmap(); return false; }
        auto fit=[](double start,double length,int dest,int srcLimit,int dstLimit,int& s,int& d) {
            int64_t left=pointCoord(std::nearbyint(start));
            int64_t right=pointCoord(std::nearbyint(start+length));
            int64_t lo=std::max({int64_t(0),-left,-int64_t(dest)});
            int64_t hi=std::min({right-left,srcLimit-left,int64_t(dstLimit)-dest});
            if (lo>=hi) return 0;
            s=int(left+lo); d=int(dest+lo);
            return int(hi-lo);
        };
        w=fit(x,rw,tx,int(from->width),int(to->width),sx,dx);
        h=fit(y,rh,ty,int(from->height),int(to->height),sy,dy);
        return true;
    }
    template<class F> bool apply(F visit) const {
        if (!w || !h) return true;
        std::shared_ptr<const Raster> source;
        if (from!=to) {
            source=plainRaster(*from,true) ? from->layers.front().raster : snapshot(*from);
            if (!source) { invalidBitmap(); return false; }
        }
        auto dest=writable(*to);
        if (!dest) { invalidBitmap(); return false; }
        if (!source) source=dest;
        bool solid=source->width==1 && source->height==1;
        forgetPartial(*dest,dx,dy,w,h);
        unsigned workers=from==to ? 1 : pixelWorkers(h,uint64_t(w)*h);
        pixelRows(h,workers,[&](unsigned lane,int first,int last) {
            for (int y=first;y<last;++y) {
                auto s=source->rgba.data()+(solid ? 0 : 4*((sy+y)*source->width+sx));
                auto d=dest->rgba.data()+4*((dy+y)*dest->width+dx);
                for (int x=0;x<w;++x,d+=4) {
                    visit(*source,s,*dest,d,lane);
                    if (!solid) s+=4;
                }
            }
        });
        replace(*to,std::move(dest));
        return true;
    }
};
uint64_t copyChannel(uint64_t self,int argc,uint64_t* a) {
    if (argc!=5) return pixelArity();
    auto shift=[](int k){return k==1 ? 16 : k==2 ? 8 : k==4 ? 0 : k==8 ? 24 : -1;};
    int src=shift(bvnrt_to_int(a[3])),dst=shift(bvnrt_to_int(a[4]));
    PixelBlit b;
    if (as3rt_exception_pending() || !b.setup(self,a) || dst<0 || (dst==24 && !b.to->transparent))
        return as3rt_undefined();
    b.apply([&](const Raster& r,const uint8_t* s,const Raster& target,uint8_t* d,unsigned) {
        unsigned c=src<0 ? 0 : ((readPixel32(r,s,b.from->transparent)>>src)&255u);
        auto v=(readPixel32(target,d,b.to->transparent)&~(255u<<dst))|(c<<dst);
        put(d,v>>24 ? v : 0);
    });
    return as3rt_undefined();
}
uint64_t mergePixels(uint64_t self,int argc,uint64_t* a) {
    if (argc!=7) return pixelArity();
    uint32_t factors[4];
    for (int i=0;i<4;++i) factors[i]=uint32_t(bvnrt_to_int(a[3+i]));
    PixelBlit b;
    if (as3rt_exception_pending() || !b.setup(self,a)) return as3rt_undefined();
    b.apply([&](const Raster& r,const uint8_t* s,const Raster& target,uint8_t* d,unsigned) {
        const auto v=readPixel32(r,s,b.from->transparent),q=readPixel32(target,d,b.to->transparent);
        for (int k=0;k<4;++k) {
            constexpr int offsets[]={16,8,0,24};
            const auto src=(v>>offsets[k])&255u, dst=(q>>offsets[k])&255u;
            d[k]=uint8_t((src*factors[k]+dst*(256-factors[k]))>>8);
        }
        if (!b.to->transparent) d[3]=255;
        if (!d[3]) put(d,0);
    });
    return as3rt_undefined();
}
uint64_t thresholdPixels(uint64_t self,int argc,uint64_t* a) {
    if (argc<5 || argc>8) return pixelArity();
    if (nullPixelArg(a[3])) return pixelError("TypeError","Error #2007: Parameter must be non-null.");
    auto op=as3rt_to_string(a[3]);
    uint32_t test=uint32_t(bvnrt_to_int(a[4]));
    uint32_t color=argc>5 ? uint32_t(bvnrt_to_int(a[5])) : 0;
    uint32_t mask=argc>6 ? uint32_t(bvnrt_to_int(a[6])) : 0xffffffffu;
    bool copy=argc>7 && as3rt_to_bool(a[7]);
    PixelBlit b;
    if (as3rt_exception_pending() || !b.setup(self,a)) return as3rt_undefined();
    // Each bit selects one comparison outcome: less, equal, greater.
    unsigned rule=op=="<" ? 1 : op=="==" ? 2 : op=="<=" ? 3 :
                  op==">" ? 4 : op=="!=" ? 5 : op==">=" ? 6 : 0;
    if (!rule) return pixelError("ArgumentError","Error #2005: Invalid threshold operation.");
    test&=mask;
    if (!b.to->transparent) color=premultiplied(color>>16&255,color>>8&255,color&255,color>>24);
    if (!(color>>24)) color=0;
    struct alignas(64) Counter { int value=0; };
    std::array<Counter,8> counts{};
    b.apply([&](const Raster&,const uint8_t* s,const Raster&,uint8_t* d,unsigned lane) {
        auto stored=b.from->transparent ? premultiplied(s[0],s[1],s[2],s[3]) : packedPixel(s);
        uint32_t v=stored&mask;
        if (rule&(v<test ? 1u : v==test ? 2u : 4u)) { put(d,color); ++counts[lane].value; }
        else if (copy) {
            if (b.to->transparent && b.from->transparent) {
                if (s!=d) std::memcpy(d,s,4);
            } else put(d,stored);
        }
    });
    int hits=0;
    for (const auto& counter:counts) hits+=counter.value;
    if (!b.to->transparent && (copy || (hits && (color>>24)!=255))) b.to->rawAlpha=true;
    return as3rt_int(hits);
}

extern "C" uint64_t bvnrt_get_property_dyn(uint64_t,uint64_t);
uint64_t palettePixels(uint64_t self,int argc,uint64_t* a) {
    if (argc<3 || argc>7) return pixelArity();
    uint32_t table[4][256];
    for (int ch=0;ch<4;++ch) {
        constexpr int shift[]={16,8,0,24};
        if (argc<=ch+3 || nullPixelArg(a[ch+3])) {
            for (unsigned i=0;i<256;++i) table[ch][i]=i<<shift[ch];
            continue;
        }
        auto array=a[ch+3];
        uint64_t element;
        if (as3rt_tag_of(array)!=9 || as3rt_vector_element(array,element))
            return pixelError("TypeError","Error #1034: Cannot convert value to Array.");
        // An array entry can invoke script during conversion. Complete all
        // these reads before borrowing any retained pixel storage.
        for (int i=0;i<256;++i) {
            auto v=bvnrt_get_property_dyn(array,as3rt_int(i));
            if (as3rt_exception_pending()) return as3rt_undefined();
            table[ch][i]=uint32_t(bvnrt_to_int(v));
            if (as3rt_exception_pending()) return as3rt_undefined();
        }
    }
    PixelBlit b;
    if (!b.setup(self,a)) return as3rt_undefined();
    b.apply([&](const Raster& r,const uint8_t* s,const Raster&,uint8_t* d,unsigned) {
        uint32_t v=readPixel32(r,s,b.from->transparent);
        uint32_t out=table[0][v>>16&255]+table[1][v>>8&255]+table[2][v&255]+table[3][v>>24];
        if (!b.to->transparent) out|=0xff000000;
        put(d,out>>24 ? out : 0);
    });
    return as3rt_undefined();
}

uint64_t histogramPixels(uint64_t self,int argc,uint64_t* a) {
    if (argc>1) return pixelArity();
    const bool whole=!argc || nullPixelArg(a[0]);
    double x=0,y=0,rw=0,rh=0;
    if (!whole && !pixelBounds(a[0],x,y,rw,rh)) return as3rt_undefined();
    auto* surface=FlashApi::active->display().surfaces.lookup(self);
    if (!surface) return invalidBitmap();
    const int w=int(surface->width),h=int(surface->height);
    auto r=whole ? PixelRect{0,0,w,h} : clippedRect(x,y,rw,rh,w,h);
    uint32_t bins[4][256]{};
    if (r.count()) {
        auto direct=plainRaster(*surface,true);
        auto src=direct ? surface->layers.front().raster : snapshot(*surface);
        if (!src) return invalidBitmap();
        auto add=[&](uint32_t v,uint32_t n) {
            bins[0][v>>16&255]+=n; bins[1][v>>8&255]+=n;
            bins[2][v&255]+=n; bins[3][v>>24]+=n;
        };
        if (src->width==1 && src->height==1)
            add(readPixel32(*src,src->rgba.data(),surface->transparent),uint32_t(r.count()));
        else for (int j=0;j<r.h;++j) {
            auto p=src->rgba.data()+4*((r.y+j)*src->width+r.x);
            for (int i=0;i<r.w;++i,p+=4) add(readPixel32(*src,p,surface->transparent),1);
        }
    }
    auto channel=as3rt_vector_class(as3rt_domain_get_definition(0,"Number"));
    auto result=as3rt_instance_new(as3rt_vector_class(channel),{});
    for (const auto& bin:bins) {
        auto counts=as3rt_instance_new(channel,{});
        for (auto n:bin) as3rt_array_push(counts,as3rt_double(n));
        as3rt_array_push(result,counts);
    }
    return result;
}

// Scanline flood fill needs a seed per connected horizontal run rather
// than a call-stack entry (or full-sized visit mask) for every pixel.
uint64_t floodPixels(uint64_t self,int argc,uint64_t* a) {
    if (argc!=3) return pixelArity();
    auto x=bvnrt_to_int(a[0]),y=bvnrt_to_int(a[1]);
    auto color=uint32_t(bvnrt_to_int(a[2]));
    if (as3rt_exception_pending()) return as3rt_undefined();
    auto* surface=FlashApi::active->display().surfaces.lookup(self);
    if (!surface) return invalidBitmap();
    int w=int(surface->width),h=int(surface->height);
    if (x<0 || y<0 || x>=w || y>=h) return as3rt_undefined();
    if (!surface->transparent) color|=0xff000000;
    if (!(color>>24)) color=0;
    if (auto src=plainRaster(*surface,true); src && src->width==1 && src->height==1) {
        fillSurface(*surface,color);
        return as3rt_undefined();
    }
    auto dest=writable(*surface);
    if (!dest) return invalidBitmap();
    auto data=dest->rgba.data();
    auto stored=[&](const uint8_t* p) {
        return surface->transparent && p[3]!=255 ?
            premultiplied(p[0],p[1],p[2],p[3]) : packedPixel(p);
    };
    int start=y*w+x;
    uint32_t original=stored(data+4*start);
    uint8_t paint[4];
    put(paint,color);
    if (stored(paint)!=original) {
        std::vector<int> work{start};
        auto match=[&](int index){ return stored(data+4*index)==original; };
        while (!work.empty()) {
            int index=work.back(); work.pop_back();
            if (!match(index)) continue;
            int begin=index-index%w,end=begin+w;
            int left=index,right=index+1;
            while (left>begin && match(left-1)) --left;
            while (right<end && match(right)) ++right;
            for (int j=left;j<right;++j) put(data+4*j,color);
            if (!dest->partialRow.empty()) forgetPartial(*dest,left-begin,begin/w,right-left,1);
            for (int step:{-w,w}) {
                if (begin+step<0 || begin+step>=w*h) continue;
                bool run=false;
                for (int j=left;j<right;++j) {
                    bool same=match(j+step);
                    if (!run && same) work.push_back(j+step);
                    run=same;
                }
            }
        }
    }
    replace(*surface,std::move(dest));
    return as3rt_undefined();
}

// Flash's procedural bitmap noise uses the Park-Miller sequence. Each
// requested component advances the stream once. Opaque destinations skip
// alpha entirely, so the next pixel must start at a different position.
struct PixelNoise {
    uint32_t state;
    explicit PixelNoise(int32_t seed) {
        state=uint32_t(seed<=0 ? 1-int64_t(seed)%2147483646 : std::min(seed,2147483646));
    }
    // Start a band exactly where the serial bitmap stream would reach it.
    void skipComponents(uint64_t n) {
        uint64_t advance=16807;
        while (n) {
            if (n&1) state=uint32_t(state*advance%2147483647u);
            advance=advance*advance%2147483647u;
            n>>=1;
        }
    }
    uint32_t next() {
        state=uint32_t(uint64_t(state)*16807u%2147483647u);
        return state;
    }
};
uint64_t noisePixels(uint64_t self,int argc,uint64_t* a) {
    if (argc<1 || argc>5) return pixelArity();
    PixelNoise rng(bvnrt_to_int(a[0]));
    auto low=argc>1 ? std::min(255u,uint32_t(bvnrt_to_int(a[1]))) : 0;
    auto high=argc>2 ? std::clamp(uint32_t(bvnrt_to_int(a[2])),low,255u) : 255;
    unsigned channels=argc>3 ? unsigned(bvnrt_to_int(a[3])) : 7;
    bool mono=argc>4 && as3rt_to_bool(a[4]);
    if (as3rt_exception_pending()) return as3rt_undefined();
    auto* surface=FlashApi::active->display().surfaces.lookup(self);
    if (!surface) return invalidBitmap();
    auto out=writable(*surface,true);
    if (!out) return invalidBitmap();
    bool alpha=surface->transparent && (channels&8);
    auto components=(mono ? 1 : int(bool(channels&1))+int(bool(channels&2))+int(bool(channels&4)))+int(alpha);
    auto workers=pixelWorkers(out->height,uint64_t(out->width)*out->height*components);
    pixelRows(out->height,workers,[&](unsigned,int first,int last) {
        auto stream=rng;
        stream.skipComponents(uint64_t(first)*out->width*components);
        auto pick=[&]() { return uint8_t(low+stream.next()%(high-low+1)); };
        auto start=out->rgba.data()+4*size_t(first)*out->width;
        auto end=out->rgba.data()+4*size_t(last)*out->width;
        for (auto p=start;p<end;p+=4) {
            if (mono) p[0]=p[1]=p[2]=pick();
            else {
                p[0]=(channels&1) ? pick() : 0;
                p[1]=(channels&2) ? pick() : 0;
                p[2]=(channels&4) ? pick() : 0;
            }
            p[3]=alpha ? pick() : 255;
            if (!p[3]) put(p,0);
        }
    });
    replace(*surface,std::move(out));
    return as3rt_undefined();
}

// The returned seed resumes AIR's digital dissolve on a power-of-two
// rectangle. A missing row/column is skipped, not counted as a pixel.
// The table entries are the observed next seeds from state 1 at each
// image size (PixelDissolveProbe), indexed by the two dimension bit counts.
uint64_t dissolvePixels(uint64_t self,int argc,uint64_t* a) {
    if (argc<3 || argc>6) return pixelArity();
    uint32_t seed=argc>3 ? uint32_t(bvnrt_to_int(a[3])) : 0;
    int count=argc>4 ? bvnrt_to_int(a[4]) : 0;
    uint32_t fill=argc>5 ? uint32_t(bvnrt_to_int(a[5])) : 0;
    PixelBlit b;
    if (as3rt_exception_pending() || !b.setup(self,a)) return as3rt_undefined();
    if (count<0) return pixelError("RangeError","Error #2027: Parameter must be non-negative.");
    if (b.w<2 || b.h<2) return as3rt_int(int32_t(seed));
    auto bits=[](int n) { unsigned width=0; while ((1u<<width)<unsigned(n)) ++width; return width; };
    constexpr uint32_t resume[]={0,0,3,6,12,20,48,96,184,272,576,1280,3232,6912,
        13568,24576,46080,73728,132096,466944,589824,1310720,3145728,4325376,14155776,18874368};
    auto shift=bits(b.w),total=shift+bits(b.h);
    if (total>=std::size(resume)) return invalidBitmap();
    const uint32_t mask=resume[total];
    const bool same=b.from==b.to;
    std::shared_ptr<const Raster> src;
    if (!same) {
        src=plainRaster(*b.from,true) ? b.from->layers.front().raster : snapshot(*b.from);
        if (!src) return invalidBitmap();
    }
    auto output=writable(*b.to);
    if (!output) return invalidBitmap();
    if (!b.to->transparent) fill=0xff000000u|premultiplied(fill>>16&255,fill>>8&255,fill&255,fill>>24);
    if (!(fill>>24)) fill=0;
    const int x0=same ? b.sx : b.dx,y0=same ? b.sy : b.dy;
    auto draw=[&](int x,int y) {
        auto p=output->rgba.data()+4*((y+y0)*output->width+x+x0);
        if (!output->partialRow.empty()) forgetPartial(*output,x+x0,y+y0,1,1);
        if (same) put(p,fill);
        else {
            const auto* q=src->rgba.data();
            if (src->width!=1 || src->height!=1) q+=4*((y+b.sy)*src->width+x+b.sx);
            if (!b.to->transparent && b.from->transparent) put(p,premultiplied(q[0],q[1],q[2],q[3]));
            else std::memcpy(p,q,4);
        }
    };
    draw(0,0);
    if (!seed) seed=mask;
    const int period=b.w*b.h-1;
    if (count>period) count=period+count%period;
    while (count>0 && seed) {
        const uint32_t x=seed&((1u<<shift)-1),y=seed>>shift;
        if (x<unsigned(b.w) && y<unsigned(b.h)) {
            draw(int(x),int(y));
            --count;
        }
        seed=(seed>>1)^((seed&1u) ? mask : 0);
    }
    replace(*b.to,std::move(output));
    return as3rt_int(int32_t(seed));
}
