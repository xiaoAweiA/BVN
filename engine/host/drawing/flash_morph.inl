// Included by flash_graphics.cpp so timeline morphs and AS3 Graphics
// share one path, mask, hit-test and raster implementation.
void initMorph(DlNode& node,std::shared_ptr<const RtMorph> morph) {
    node.graphics=std::make_shared<GraphicsState>();
    node.graphics->morph=std::move(morph);
}

namespace {
struct MorphTween {
    double t;
    float mix(double x,double y) const { return float(x+(y-x)*t); }
    uint32_t argb(const uint32_t (&c)[2]) const {
        uint32_t result=0;
        for (unsigned i=0;i<32;i+=8)
            result|=uint32_t(mix((c[0]>>i)&255,(c[1]>>i)&255)+.5f)<<i;
        return result;
    }
    void brush(Paint& p,const RtMorph::Paint& src,GraphicsState& g,int movie) const {
        if (!src.type) { p.fill=argb(src.argb); return; }
        const auto& a=src.matrix[0];
        const auto& b=src.matrix[1];
        // Bitmap coordinates are pixels mapped to twips. The shared
        // gradient brush already works in local pixels (-819.2..819.2).
        const float k=src.bitmap ? .05f : 1;
        p.transform=D2D1::Matrix3x2F(mix(a.a,b.a)*k,mix(a.b,b.b)*k,
            mix(a.c,b.c)*k,mix(a.d,b.d)*k,mix(a.tx,b.tx),mix(a.ty,b.ty));
        if (src.bitmap) {
            p.bitmap=src.bitmap;
            p.repeat=!(src.type&1); p.smooth=!(src.type&2);
            auto& image=g.images[p.bitmap];
            if (!image) image=symbolPixels(movie,src.bitmap);
        } else {
            p.radial=src.type!=0x10;
            p.focus=std::clamp(mix(src.focus[0],src.focus[1]),-1.f,1.f);
            if (src.spread==1) p.spread=D2D1_EXTEND_MODE_MIRROR;
            if (src.spread==2) p.spread=D2D1_EXTEND_MODE_WRAP;
            if (src.interpolation==1) p.gamma=D2D1_GAMMA_1_0;
            for (auto& stop:src.stops)
                p.gradient.push_back({mix(stop.position[0],stop.position[1])/255.f,argbColor(argb(stop.argb))});
        }
    }
    // AIR first projects both endpoints onto the raster grid, then
    // interpolates between them. Rounding once after interpolation
    // can put the middle frame on the wrong side of a pixel boundary.
    float coord(double a,double b) const {
        double x=std::floor(a/5+.5),y=std::floor(b/5+.5);
        return float(std::floor(x+(y-x)*t+.5)*.25);
    }
    D2D1_POINT_2F point(RtMorph::Point a,RtMorph::Point b) const {
        return {coord(a.x,b.x),coord(a.y,b.y)};
    }
    void append(Primitive& obj,const RtMorph::Edge& e,bool reverse,bool move) const {
        const auto& a=e.shape[0];
        const auto& b=e.shape[1];
        auto start=point(a.from,b.from),end=point(a.to,b.to);
        if (reverse) std::swap(start,end);
        if (move) obj.edges.push_back({Segment::Move,start});
        if (a.curve || b.curve) {
            // Promote the straight endpoint of a line-to-curve tween
            // without rounding a half-twip control point.
            auto control=[](const RtMorph::Segment& s,int RtMorph::Point::*coord) {
                return s.curve ? double(s.control.*coord) : (double(s.from.*coord)+s.to.*coord)*.5;
            };
            auto at=[&](int RtMorph::Point::*coord) {
                return this->coord(control(a,coord),control(b,coord));
            };
            obj.edges.push_back({Segment::Quad,end,{at(&RtMorph::Point::x),at(&RtMorph::Point::y)}});
        } else obj.edges.push_back({Segment::Line,end});
    }
};

// A contour can alternate left and right fills or cross style boundaries.
// Join on both keyframes so a collapsed endpoint cannot connect two loops.
using MorphKey=std::array<int,4>;
struct DirectedEdge {
    const RtMorph::Edge* edge;
    bool reverse;
    MorphKey key(bool end) const {
        auto& a=edge->shape[0]; auto& b=edge->shape[1];
        auto p=(end!=reverse) ? a.to : a.from;
        auto q=(end!=reverse) ? b.to : b.from;
        return {p.x,p.y,q.x,q.y};
    }
};
// Axis-aligned, solid rectangle tweens are common full-screen wipes.
// A one-texel fill avoids a new large texture on every ratio change.
// Project each keyframe before interpolation, just as for vector masks.
static bool morphRectangle(const DlNode& node,DlLeaf& leaf) {
    const auto& g=*node.graphics;
    const auto& m=*g.morph;
    auto basis=leaf.world;
    if (basis.b || basis.c || !basis.a || !basis.d || m.edges.size()!=4 ||
        m.fills.size()!=1 || m.fills[0].type) return false;
    for (auto& s:m.strokes)
        if (s.paint.type || (s.paint.argb[0]>>24) || (s.paint.argb[1]>>24)) return false;
    MorphTween tween{std::clamp(node.placementRatio,0,65535)/65536.};
    auto project=[&](RtMorph::Point a,RtMorph::Point b) {
        return D2D1::Point2F(tween.coord(a.x*double(basis.a)+20.*basis.tx,b.x*double(basis.a)+20.*basis.tx),
                             tween.coord(a.y*double(basis.d)+20.*basis.ty,b.y*double(basis.d)+20.*basis.ty));
    };
    D2D1_POINT_2F start{},last{};
    bool horizontal=false;
    float l=0,r=0,t=0,b=0;
    for (size_t i=0;i<4;++i) {
        auto& e=m.edges[i];
        if (e.shape[0].curve || e.shape[1].curve || e.left==e.right) return false;
        auto from=project(e.shape[0].from,e.shape[1].from);
        auto to=project(e.shape[0].to,e.shape[1].to);
        if ((from.y==to.y)==(from.x==to.x)) return false;
        bool h=from.y==to.y;
        if (!i) {
            l=r=from.x; t=b=from.y; start=from;
        } else if (last.x!=from.x || last.y!=from.y || h==horizontal) return false;
        l=std::min(l,to.x); r=std::max(r,to.x);
        t=std::min(t,to.y); b=std::max(b,to.y);
        last=to; horizontal=h;
    }
    if (last.x!=start.x || last.y!=start.y || !(l<r && t<b)) return false;
    uint32_t color=tween.argb(m.fills.front().argb);
    auto& state=*node.graphics;
    if (!state.solid || state.solidColor!=color) {
        auto pixel=std::make_shared<Raster>();
        pixel->width=pixel->height=1;
        pixel->rgba={uint8_t(color>>16),uint8_t(color>>8),uint8_t(color),uint8_t(color>>24)};
        state.solid=std::move(pixel);
        state.solidColor=color;
    }
    leaf.world=Movement::translate(l,t);
    leaf.imageWidth=r-l; leaf.imageHeight=b-t;
    leaf.sampling=DlLeaf::Sampling::VectorRect;
    leaf.raster=state.solid;
    return true;
}

static void ensureMorph(const DlNode& node) {
    auto& g=*node.graphics;
    if (!g.morph || g.ratio==node.placementRatio) return;
    g.invalidate();
    g.shapes.clear();
    g.ratio=node.placementRatio;
    const auto& m=*g.morph;
    const MorphTween tween{std::clamp(g.ratio,0,65535)/65536.};
    using Outgoing=std::multimap<MorphKey,DirectedEdge>;
    std::map<unsigned,Outgoing> contours;
    for (auto& e:m.edges) {
        if (e.left==e.right) continue;
        auto push=[&](unsigned index,bool reverse) {
            if (!index) return;
            DirectedEdge d{&e,reverse};
            contours[index].emplace(d.key(false),d);
        };
        push(e.left,false); push(e.right,true);
    }
    for (auto& [index,edges]:contours) {
        auto& obj=g.shapes.emplace_back();
        obj.kind=Primitive::Path;
        obj.paint.filled=true;
        tween.brush(obj.paint,m.fills[index-1],g,node.movieId);
        while (!edges.empty()) {
            auto it=edges.begin();
            auto start=it->first;
            bool move=true;
            do {
                const auto d=it->second;
                edges.erase(it);
                tween.append(obj,*d.edge,d.reverse,move);
                auto end=d.key(true);
                if (end==start) break;
                move=false;
                it=edges.find(end);
            } while (it!=edges.end());
        }
    }
    unsigned line=0;
    for (auto& e:m.edges) {
        bool start=e.line!=line;
        line=e.line;
        if (!line) continue;
        if (start) {
            auto& obj=g.shapes.emplace_back();
            obj.kind=Primitive::Path;
            auto& p=obj.paint;
            const auto& s=m.strokes[line-1];
            p.stroke=tween.mix(s.width[0],s.width[1]);
            if (!p.stroke) p.stroke=1; // hairline
            p.strokeFill=s.paint.type!=0;
            p.closeStroke=!s.noClose;
            tween.brush(p,s.paint,g,node.movieId);
            p.line=p.fill;
            auto cap=[](unsigned mode) {
                return mode==1 ? D2D1_CAP_STYLE_FLAT : mode==2 ? D2D1_CAP_STYLE_SQUARE : D2D1_CAP_STYLE_ROUND;
            };
            auto join=s.join==1 ? D2D1_LINE_JOIN_BEVEL :
                      s.join==2 ? D2D1_LINE_JOIN_MITER_OR_BEVEL : D2D1_LINE_JOIN_ROUND;
            auto props=D2D1::StrokeStyleProperties(cap(s.startCap),cap(s.endCap),
                D2D1_CAP_STYLE_FLAT,join,std::max(1.f,s.miter));
            if (auto& factory=drawingContext().d2d)
                factory->CreateStrokeStyle(props,nullptr,0,&p.strokeStyle);
        }
        tween.append(g.shapes.back(),e,false,start || e.move);
    }
}
}
