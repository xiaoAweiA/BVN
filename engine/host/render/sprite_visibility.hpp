#pragma once
#include "bvn/texture_coverage.hpp"
#include "render_cmd.hpp"
#include "blend.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace bvn::visibility {
struct Box { float left,top,right,bottom; };

// Axis-aligned placements (including mirrors) can use the preprocessed
// source grid. Projective and rotated cases retain their original primitive.
inline bool aligned(const RenderCommand& r) {
    return !r.projection && r.x0==r.x3 && r.x1==r.x2 && r.y0==r.y1 && r.y2==r.y3;
}
inline bool mapped(const RenderCommand& r) {
    return r.region.page && r.region.coverage && r.u0>=0 && r.v0>=0 &&
           r.u1<=1 && r.v1<=1 && r.u1>r.u0 && r.v1>r.v0;
}

struct Mapping {
    float x,y,dx,dy,u,v,right,bottom;
    Mapping(const RenderCommand& r,float x0,float y0,float x1,float y1)
        : x(x0),y(y0),dx((x1-x0)/(r.u1-r.u0)),dy((y1-y0)/(r.v1-r.v0)),
          u(r.u0),v(r.v0),right(r.u1),bottom(r.v1) {}
    bool project(SpriteCoverage::Rect cell,Box& uv,Box& target) const {
        constexpr float unit=1.f/TextureCoverage::side;
        uv={std::max(u,cell.left*unit),std::max(v,cell.top*unit),
            std::min(right,cell.right*unit),std::min(bottom,cell.bottom*unit)};
        if (!(uv.right>uv.left && uv.bottom>uv.top)) return false;
        target={x+(uv.left-u)*dx,y+(uv.top-v)*dy,x+(uv.right-u)*dx,y+(uv.bottom-v)*dy};
        return true;
    }
};

inline Box ordered(Box b) {
    if (b.left>b.right) std::swap(b.left,b.right);
    if (b.top>b.bottom) std::swap(b.top,b.bottom);
    return b;
}

// Screen tiles are strictly conservative. Round inward when covering,
// outward when testing. A cell straddling an edge is always drawn.
class Cover {
    static constexpr int columns=64,rows=48;
    static constexpr float scale=columns/800.f;
    uint64_t row[rows]{};
    bool any=false;
    static uint64_t span(int x0,int x1) {
        return (~uint64_t(0)<<x0)&(~uint64_t(0)>>(columns-x1));
    }
    static bool bounds(Box& b) {
        if (!(b.left<b.right && b.top<b.bottom)) return false;
        b.left=std::max(b.left,0.f); b.top=std::max(b.top,0.f);
        b.right=std::min(b.right,800.f); b.bottom=std::min(b.bottom,600.f);
        return b.left<b.right && b.top<b.bottom;
    }
public:
    bool hides(Box b) const {
        if (!any || !bounds(b)) return false;
        const int l=std::min(columns-1,int(b.left*scale)),t=std::min(rows-1,int(b.top*scale));
        const int r=std::min(columns,int(std::ceil(b.right*scale)));
        const int end=std::min(rows,int(std::ceil(b.bottom*scale)));
        if (r<=l || end<=t) return false;
        auto bits=span(l,r);
        for (int y=t;y<end;++y) if ((row[y]&bits)!=bits) return false;
        return true;
    }
    bool add(Box b) {
        if (!bounds(b)) return false;
        const int l=int(std::ceil(b.left*scale)),t=int(std::ceil(b.top*scale));
        const int r=int(b.right*scale),end=int(b.bottom*scale);
        if (r<=l || end<=t) return false;
        auto bits=span(l,r);
        for (int y=t;y<end;++y) row[y]|=bits;
        any=true;
        return true;
    }
};

// Only already-resident atlas pages may hide earlier commands. Keep each
// such view alive through submission even if an intervening cache miss
// evicts the page. A failed or pending upload can never erase a background.
struct Pass {
    struct Item { bool skip=false; ID3D11ShaderResourceView* pinned=nullptr; };
    std::vector<Item> items;
    std::vector<ComPtr<ID3D11ShaderResourceView>> pins;

    void prepare(D3DRenderer& ren,const std::vector<RenderCommand>& commands) {
        Cover cover;
        const TexturePage* recent=nullptr;
        ID3D11ShaderResourceView* view=nullptr;
        // A subpixel guard for vertex snapping and the stage viewport.
        const float pad=.05f+4.f/std::max(.01f,std::min(ren.width()/800.f,ren.height()/600.f))/256;
        items.resize(commands.size());
        for (size_t i=commands.size();i--;) {
            const auto& r=commands[i];
            if (!aligned(r)) continue;
            auto b=ordered({r.x0,r.y0,r.x1,r.y3});
            if (cover.hides({b.left-pad,b.top-pad,b.right+pad,b.bottom+pad})) {
                ++ren.stats.occluded;
                items[i].skip=true;
                continue;
            }
            if (!i || r.windowLayer.owner || !mapped(r) || r.blendMode!=Normal || r.ma!=1 || r.alpha!=1 || r.aa!=0 ||
                r.colorMatrix || r.masked || r.maskRaster || !r.maskPath.empty()) continue;
            const auto& c=*r.region.coverage;
            Box uv,out;
            if (!c.solid.right || !Mapping(r,r.x0,r.y0,r.x1,r.y3).project(c.solid,uv,out)) continue;
            out=ordered(out);
            if (r.hasScrollRect) {
                // The scissor origin is rounded in device pixels. Shrink
                // the trusted area by an extra pixel on both axes.
                const float margin=1.f/std::max(.01f,std::min(ren.width()/800.f,ren.height()/600.f));
                if (!(r.srW>0 && r.srH>0 && std::isfinite(r.srX) && std::isfinite(r.srY))) continue;
                out.left=std::max(out.left,r.srX+margin);
                out.right=std::min(out.right,r.srX+r.srW-margin);
                out.top=std::max(out.top,r.srY+margin);
                out.bottom=std::min(out.bottom,r.srY+r.srH-margin);
            }
            if (out.right-out.left<12.5f || out.bottom-out.top<12.5f) continue;
            if (recent!=r.region.page.get()) {
                recent=r.region.page.get();
                auto pinned=ren.residentAtlas(*recent);
                view=pinned.Get();
                if (pinned) pins.push_back(std::move(pinned));
            }
            if (view && cover.add({out.left+pad,out.top+pad,out.right-pad,out.bottom-pad}))
                items[i].pinned=view;
        }
    }
};

// A contiguous group keeps the atlas alive. References are local to the
// draw call and cannot cross a Loader replacement, frame or device reset.
struct AtlasCursor {
    const TexturePage* page=nullptr;
    ComPtr<ID3D11ShaderResourceView> view;
    ID3D11ShaderResourceView* get(D3DRenderer& ren,const TextureRegion& region,
                                 ID3D11ShaderResourceView* pinned) {
        const auto& source=region.page;
        if (page==source.get() && view) ++ren.stats.atlasReuse;
        else {
            page=source.get();
            view=pinned ? pinned : ren.loadRegion(region);
        }
        return view.Get();
    }
};

// Plan before a GPU lookup or a blend-state change. A partly visible
// sprite may intersect the viewport only in its empty regions.
struct SparseDraw {
    Box regions[SpriteCoverage::limit],positions[SpriteCoverage::limit];
    int count=-1; // -1 draws the original quad, zero needs no texture
    float saved=0;

    void plan(const RenderCommand& r,Box clip,float x0,float y0,float x1,float y1) {
        if (!mapped(r) || !aligned(r) || r.colorMatrix || r.aa!=0 || r.blendMode==Alpha ||
            r.masked || r.maskRaster || !r.maskPath.empty() || r.blendMode>=Subtract) return;
        const auto& c=*r.region.coverage;
        if (!c.count) { count=0; return; }
        if (c.cells>=256) return;
        const float area=std::abs((x1-x0)*(y1-y0));
        if (!r.hasScrollRect && area<24576) return;
        const auto visibleArea=[clip](Box rect) {
            auto b=ordered(rect);
            float w=std::min(b.right,clip.right)-std::max(b.left,clip.left);
            float h=std::min(b.bottom,clip.bottom)-std::max(b.top,clip.top);
            return w>0 && h>0 ? w*h : 0.f;
        };
        const float initial=visibleArea({x0,y0,x1,y1});
        if (!(initial>0 && std::isfinite(area))) return;
        const float fraction=(r.u1-r.u0)*(r.v1-r.v0);
        const float saving=1.f-c.cells/(256.f*fraction);
        // A narrow scrollRect can miss the entire sprite. Test it even
        // when the unclipped area alone would not justify extra quads.
        if (initial>=area*.6f && !(saving>=.25f && saving*area>=c.count*3000.f)) return;
        const Mapping map(r,x0,y0,x1,y1);
        if (!std::isfinite(map.dx) || !std::isfinite(map.dy)) return;
        saved=initial;
        count=0;
        for (int i=0;i<c.count;++i) {
            if (!map.project(c.parts[i],regions[count],positions[count])) continue;
            const float visible=visibleArea(positions[count]);
            if (!visible) continue;
            saved-=visible;
            ++count;
        }
        if (count && (initial<16384 || saved<initial*.2f || saved<count*3000.f)) count=-1;
    }

    void draw(D3DRenderer& ren,const RenderCommand& r,ID3D11ShaderResourceView* srv,
              const std::array<float,4>& tint) const {
        const auto& page=*r.region.page;
        ren.setSampling(r.sampling);
        ++ren.stats.sparse;
        ren.stats.skippedArea+=saved;
        ren.stats.fragments+=count;
        for (int i=0;i<count;++i) {
            const auto& pos=positions[i];
            const auto& uv=regions[i];
            ren.drawQuadTexUV(srv,pos.left,pos.top,pos.right,pos.top,pos.right,pos.bottom,pos.left,pos.bottom,
                (r.region.x+uv.left*r.texWidth)/page.width,(r.region.y+uv.top*r.texHeight)/page.height,
                (r.region.x+uv.right*r.texWidth)/page.width,(r.region.y+uv.bottom*r.texHeight)/page.height,
                tint[0],tint[1],tint[2],tint[3]);
        }
    }
};
} // namespace bvn::visibility
