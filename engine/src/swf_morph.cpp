#include "bvn/swf_morph.hpp"
#include <algorithm>
#include <limits>

namespace bvn {
namespace {
// Read the two SHAPE streams with independent limits. A truncated edge
// must not turn into an implicit EndShape or consume the following tag.
struct InvalidMorph {};
struct Reader {
    const uint8_t* data;
    size_t length,bit=0;
    unsigned bits(unsigned n) {
        if (n>32 || bit+n>length*8) throw InvalidMorph{};
        unsigned result=0;
        while (n) {
            unsigned avail=8-unsigned(bit&7);
            unsigned take=std::min(n,avail);
            result=(result<<take)|((data[bit/8]>>(avail-take))&((1u<<take)-1));
            bit+=take;
            n-=take;
        }
        return result;
    }
    int sign(unsigned n) {
        if (!n) return 0;
        unsigned k=bits(n);
        return int(int64_t(k)-((k>>(n-1)) ? int64_t(1)<<n : 0));
    }
    void align() { bit=(bit+7)&~size_t(7); }
    unsigned u8() { return bits(8); }
    unsigned u16() { unsigned low=u8(); return low|(u8()<<8); }
    unsigned u32() { unsigned low=u16(); return low|(u16()<<16); }
    unsigned count() { unsigned n=u8(); return n==255 ? u16() : n; }
    uint32_t rgba() { unsigned rgb=bits(24); return rgb|(u8()<<24); }
    RtBounds rect() {
        auto n=bits(5);
        float x=sign(n)/20.f,r=sign(n)/20.f,y=sign(n)/20.f,b=sign(n)/20.f;
        if (r<x || b<y) throw InvalidMorph{};
        align();
        return {x,y,r,b,true};
    }
    RtMatrix matrix() {
        RtMatrix m;
        if (bits(1)) { auto n=bits(5); m.a=sign(n)/65536.f; m.d=sign(n)/65536.f; }
        if (bits(1)) { auto n=bits(5); m.b=sign(n)/65536.f; m.c=sign(n)/65536.f; }
        auto n=bits(5); m.tx=sign(n)/20.f; m.ty=sign(n)/20.f;
        align();
        return m;
    }
    void paint(RtMorph::Paint& p) {
        p.type=u8();
        switch (p.type) {
        case 0:
            for (auto& color:p.argb) color=rgba();
            break;
        case 0x10: case 0x12: case 0x13: {
            for (auto& m:p.matrix) m=matrix();
            p.spread=bits(2); p.interpolation=bits(2);
            unsigned n=bits(4);
            if (!n) throw InvalidMorph{};
            p.stops.resize(n);
            for (auto& s:p.stops) for (int i=0;i<2;++i) {
                s.position[i]=uint8_t(u8()); s.argb[i]=rgba();
            }
            if (p.type==0x13)
                for (auto& v:p.focus) v=int16_t(u16())/256.f;
            break;
        }
        case 0x40: case 0x41: case 0x42: case 0x43:
            p.bitmap=u16();
            for (auto& m:p.matrix) m=matrix();
            break;
        default: throw InvalidMorph{};
        }
    }
    void stroke(RtMorph::Stroke& s,bool extended) {
        for (auto& width:s.width) width=u16()/20.f;
        bool fill=false;
        if (extended) {
            s.startCap=bits(2); s.join=bits(2); fill=bits(1)!=0;
            s.noScaleX=bits(1)!=0; s.noScaleY=bits(1)!=0; s.pixelHint=bits(1)!=0;
            bits(5); s.noClose=bits(1)!=0; s.endCap=bits(2);
            if (s.join==2) s.miter=u16()/256.f;
        }
        if (fill) paint(s.paint);
        else for (auto& color:s.paint.argb) color=rgba();
    }
    static void add(int& value,int delta) {
        auto sum=int64_t(value)+delta;
        if (sum<std::numeric_limits<int>::min() || sum>std::numeric_limits<int>::max())
            throw InvalidMorph{};
        value=int(sum);
    }
    void shape(RtMorph& m,int side) {
        unsigned nf=bits(4),nl=bits(4),left=0,right=0,line=0;
        RtMorph::Point point;
        size_t index=0;
        bool move=true;
        for (;;) {
            if (!bits(1)) {
                unsigned flags=bits(5);
                if (!flags) break;
                // NewStyles is forbidden in morph streams.
                if (flags&16) throw InvalidMorph{};
                if (flags&1) {
                    auto n=bits(5);
                    point={sign(n),sign(n)};
                    move=true;
                }
                if (flags&2) left=bits(nf);
                if (flags&4) right=bits(nf);
                if (flags&8) line=bits(nl);
                if (left>m.fills.size() || right>m.fills.size() || line>m.strokes.size())
                    throw InvalidMorph{};
                continue;
            }
            if (!side) {
                if (m.edges.size()>=(1u<<20)) throw InvalidMorph{};
                auto& e=m.edges.emplace_back();
                e.left=left; e.right=right; e.line=line;
            }
            if (index>=m.edges.size()) throw InvalidMorph{};
            auto& edge=m.edges[index++];
            edge.move|=move;
            move=false;
            auto& seg=edge.shape[side];
            seg.from=point;
            seg.curve=!bits(1);
            unsigned n=bits(4)+2;
            auto delta=[&] { add(point.x,sign(n)); add(point.y,sign(n)); };
            if (seg.curve) {
                delta(); seg.control=point; delta();
            } else if (bits(1)) delta();
            else if (bits(1)) add(point.y,sign(n));
            else add(point.x,sign(n));
            seg.to=point;
        }
        align();
        if (bit!=length*8 || index!=m.edges.size()) throw InvalidMorph{};
    }
};
}
std::shared_ptr<const RtMorph> readMorph(const uint8_t* data,size_t size,bool extended) {
    if (!data || size<16 || size>UINT32_MAX) return {};
    try {
        Reader r{data,size};
        auto m=std::make_shared<RtMorph>();
        m->id=r.u16();
        if (!m->id) return {};
        for (auto& box:m->bounds) box=r.rect();
        for (int i=0;i<2;++i) m->edgeBounds[i]=extended ? r.rect() : m->bounds[i];
        if (extended) r.u8();
        auto offset=r.u32();
        if (offset>=size-r.bit/8) return {};
        r.length=r.bit/8+offset;
        for (unsigned n=r.count();n;--n) r.paint(m->fills.emplace_back());
        for (unsigned n=r.count();n;--n) r.stroke(m->strokes.emplace_back(),extended);
        r.shape(*m,0);
        r.length=size;
        r.shape(*m,1);
        return m;
    } catch (const InvalidMorph&) {
        return {};
    }
}

RtBounds RtMorph::box(int ratio,bool includeStroke) const {
    const auto* boxes=includeStroke ? bounds : edgeBounds;
    if (ratio<=0) return boxes[0];
    if (ratio>=65535) return boxes[1];
    const auto& a=boxes[0];
    const auto& b=boxes[1];
    auto mix=[t=ratio/65536.](double x,double y){return float(x+(y-x)*t);};
    return {mix(a.xmin,b.xmin),mix(a.ymin,b.ymin),mix(a.xmax,b.xmax),mix(a.ymax,b.ymax),true};
}
}
