// A stencil describes where there is a fill, independent of the fill's
// colour, texture alpha or stroke. Keep tag bytes instead of tessellating
// every shape during movie loading. No bitmap bytes are referenced here.
static void retainStencil(R src,int code,int id,RtSwfTimeline& out) {
    if (!src.ok(4)) return;
    auto& bytes=out.stencilShapes[id];
    bytes.resize(1+src.n-src.p);
    bytes[0]=uint8_t(code);
    std::memcpy(bytes.data()+1,src.d+src.p,bytes.size()-1);
}

static bool stencilStyles(R& src,int code) {
    const size_t color=code>=32 ? 4 : 3;
    auto count=[&]() -> unsigned {
        unsigned n=src.u8();
        return n==255 && code>=22 ? src.u16() : n;
    };
    auto fill=[&]() {
        if (!src.ok(1)) return false;
        unsigned type=src.u8();
        if (!type) src.p+=color;
        else if (type>=0x40 && type<=0x43) {
            src.p+=2;
            src.matrix();
        } else if (type==0x10 || type==0x12 || type==0x13) {
            src.matrix();
            if (!src.ok(1)) return false;
            unsigned stops=src.u8()&15;
            src.p+=stops*(color+1)+(type==0x13 ? 2 : 0);
        } else return false;
        return src.ok(0);
    };
    for (unsigned i=count();i;--i) if (!fill()) return false;
    if (!src.ok(1)) return false;
    for (unsigned i=count();i;--i) {
        if (!src.ok(2)) return false;
        src.p+=2; // Width
        if (code==83) {
            if (!src.ok(2)) return false;
            unsigned flags=src.u8();
            ++src.p;
            if ((flags&0x30)==0x20) src.p+=2; // MiterLimitFactor
            if (flags&8) {
                if (!fill()) return false;
                continue;
            }
        }
        src.p+=color;
    }
    return src.ok(2);
}

static bool readStencil(const std::vector<uint8_t>& bytes,std::vector<RtGlyphEdge>& path,RtStencilInfo& info) {
    if (bytes.size()<5) return false;
    int code=bytes.front();
    // One solid fill, no line styles. Only these can use the painted atlas
    // as a clip in addition to the geometry captured by BitmapData.draw.
    const size_t colorBytes=code>=32 ? 4 : 3;
    info.singleOpaque=bytes.size()>3+colorBytes && bytes[1]==1 && bytes[2]==0 &&
                      (colorBytes==3 || bytes[6]==255) && bytes[3+colorBytes]==0;
    R src(bytes.data(),bytes.size(),1);
    if (!stencilStyles(src,code)) return false;
    BitR bits(src.d,src.n,src.p);
    int fills=bits.bits(4),lines=bits.bits(4);
    bool left=false,right=false;
    // Join in integer twips. An authoring tool can change style and move
    // the pen in the middle of a contour, or emit its far side in reverse.
    using Point=std::pair<int64_t,int64_t>;
    struct Edge { Point to,control; bool curved; };
    std::multimap<Point,Edge> edges;
    Point pen{};
    for (;;) {
        if (bits.bit+6>bits.n*8) return false;
        if (!bits.bits(1)) {
            const unsigned flags=bits.bits(5);
            if (!flags) break;
            if (flags&1) {
                int n=bits.bits(5);
                pen={bits.sbits(n),bits.sbits(n)};
            }
            if (flags&2) left=bits.bits(fills)!=0;
            if (flags&4) right=bits.bits(fills)!=0;
            if (flags&8) bits.bit+=lines;
            if (flags&16) {
                info.layered=true;
                info.singleOpaque=false;
                src.p=bits.pos();
                if (!src.ok(1) || !stencilStyles(src,code)) return false;
                bits.bit=src.p*8;
                fills=bits.bits(4);
                lines=bits.bits(4);
            }
            continue;
        }
        const bool straight=bits.bits(1)!=0;
        const int n=bits.bits(4)+2;
        Point from=pen,control{};
        if (straight) {
            bool both=bits.bits(1)!=0;
            bool vertical=!both && bits.bits(1);
            if (!vertical) pen.first+=bits.sbits(n);
            if (both || vertical) pen.second+=bits.sbits(n);
        } else {
            control={pen.first+bits.sbits(n),pen.second+bits.sbits(n)};
            pen={control.first+bits.sbits(n),control.second+bits.sbits(n)};
        }
        // Two painted sides are an internal colour seam. Two empty
        // sides are a naked stroke. Neither bounds the stencil.
        if (left==right) continue;
        if (edges.size()>=262144) return false;
        edges.emplace(left ? pen : from,Edge{left ? from : pen,control,!straight});
    }
    path.reserve(edges.size()+1);
    while (!edges.empty()) {
        if (!path.empty()) info.singleOpaque=false;
        auto it=edges.begin();
        auto start=it->first;
        path.push_back({RtGlyphEdge::Move,float(start.first),float(start.second)});
        while (it!=edges.end()) {
            auto edge=it->second;
            edges.erase(it);
            path.push_back({edge.curved ? RtGlyphEdge::Curve : RtGlyphEdge::Line,
                float(edge.to.first),float(edge.to.second),float(edge.control.first),float(edge.control.second)});
            if (edge.to==start) break;
            it=edges.find(edge.to);
        }
    }
    return true;
}
