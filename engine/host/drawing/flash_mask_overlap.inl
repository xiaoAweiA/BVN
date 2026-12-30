// A draw command accepts one projected mask. A masked descendant already
// carries one, so intersect both here, including on BitmapData.draw. Keep
// one result on the mask owner, never mutate either frozen input texture.
struct MaskOverlap {
    std::weak_ptr<const Raster> inner,outer;
    Movement a,b,map;
    std::shared_ptr<const Raster> pixels;
    // A common cached mask is a single bitmap. A write gives it a new
    // immutable identity, so a weak key detects edits as well as disposal.
    std::weak_ptr<const Raster> paint;
    std::shared_ptr<const Raster> alpha;
};

static bool sameStencilMap(const Movement& a,const Movement& b) {
    return a.a==b.a && a.b==b.b && a.c==b.c && a.d==b.d && a.tx==b.tx && a.ty==b.ty;
}

static std::shared_ptr<const Raster> overlapPixels(const Raster& inner,const Movement& a,
        const Raster& outer,const Movement& b,Movement& map) {
    auto bounds=[](const Movement& m) {
        return RtBounds{m.tx+std::min(0.f,m.a)+std::min(0.f,m.c),m.ty+std::min(0.f,m.b)+std::min(0.f,m.d),
                        m.tx+std::max(0.f,m.a)+std::max(0.f,m.c),m.ty+std::max(0.f,m.b)+std::max(0.f,m.d),true};
    };
    auto r=bounds(a),s=bounds(b);
    float x=std::floor(std::max(r.xmin,s.xmin)),y=std::floor(std::max(r.ymin,s.ymin));
    float w=std::ceil(std::min(r.xmax,s.xmax))-x,h=std::ceil(std::min(r.ymax,s.ymax))-y;
    auto dst=std::make_shared<Raster>();
    if (!(w>0 && h>0) || !std::isfinite(w+h) || !inner.resolve() || !outer.resolve()) {
        dst->width=dst->height=1;
        dst->rgba.resize(4);
        map=Movement{};
        return dst;
    }
    map={w,0,0,h,x,y};
    float scale=std::min(1.f,2048.f/std::max(w,h));
    dst->width=std::max(1u,unsigned(std::ceil(w*scale)));
    dst->height=std::max(1u,unsigned(std::ceil(h*scale)));
    dst->rgba.resize(size_t(dst->width)*dst->height*4,255);
    auto grid=[](const Raster& p,const Movement& m) {
        return !p.coverage4x4.empty() && !m.b && !m.c && m.a==p.width && m.d==p.height &&
               m.tx==std::floor(m.tx) && m.ty==std::floor(m.ty);
    };
    const bool exact=scale==1 && grid(inner,a) && grid(outer,b);
    if (exact) dst->coverage4x4.resize(size_t(dst->width)*dst->height);
    for (unsigned j=0;j<dst->height;++j) for (unsigned i=0;i<dst->width;++i) {
        auto index=size_t(j)*dst->width+i;
        if (exact) {
            auto maskBits=[&](const Raster& p,const Movement& m) -> uint16_t {
                float u=x-m.tx+i,v=y-m.ty+j;
                if (u<0 || u>=p.width || v<0 || v>=p.height) return 0;
                return p.coverage4x4[size_t(v)*p.width+size_t(u)];
            };
            uint16_t bits=maskBits(inner,a)&maskBits(outer,b);
            dst->coverage4x4[index]=bits;
            unsigned count=0;
            while (bits) {bits&=bits-1; ++count;}
            dst->rgba[4*index+3]=uint8_t(count*255/16);
        } else {
            float px=x+(i+.5f)*w/dst->width,py=y+(j+.5f)*h/dst->height;
            unsigned value=maskAt(inner,a,px,py)*maskAt(outer,b,px,py);
            dst->rgba[4*index+3]=uint8_t((value+127)/255);
        }
    }
    return dst;
}

std::shared_ptr<const Raster> alphaCoverage(const DlNode& owner,const DisplayList::Surface& surface) {
    if (surface.layers.empty()) return {};
    auto source=snapshot(surface);
    if (!source || !source->resolve()) return {};
    auto& state=owner.maskOverlap;
    if (!state) state=std::make_shared<MaskOverlap>();
    if (state->paint.lock()==source) return state->alpha;
    auto mask=std::make_shared<Raster>();
    mask->width=source->width;
    mask->height=source->height;
    mask->rgba.resize(source->rgba.size(),255);
    for (size_t i=3;i<mask->rgba.size();i+=4) {
        unsigned a=source->rgba[i];
        mask->rgba[i]=a==255 ? 255 : uint8_t((a*255)>>8);
    }
    state->paint=source;
    state->alpha=mask;
    return mask;
}

void applyStencil(const DlNode& owner,DlLeaf& leaf,const std::shared_ptr<const Raster>& pixels,
                  const Movement& map,const DlNode* atlas) {
    if (!pixels) return;
    if (leaf.shapeMask==owner.atom) leaf.shapeMask=0;
    if (!leaf.maskRaster) {
        leaf.maskRaster=pixels;
        leaf.maskWorld=map;
        leaf.maskMovieId=atlas ? atlas->movieId : 0;
        leaf.maskSymbol=atlas ? atlas->charId : 0;
        return;
    }
    if (leaf.maskRaster==pixels && sameStencilMap(leaf.maskWorld,map)) return;
    auto& pair=owner.maskOverlap;
    if (!pair || pair->inner.lock()!=leaf.maskRaster || pair->outer.lock()!=pixels ||
        !sameStencilMap(pair->a,leaf.maskWorld) || !sameStencilMap(pair->b,map)) {
        if (!pair) pair=std::make_shared<MaskOverlap>();
        pair->inner=leaf.maskRaster;
        pair->outer=pixels;
        pair->a=leaf.maskWorld;
        pair->b=map;
        pair->pixels=overlapPixels(*leaf.maskRaster,leaf.maskWorld,*pixels,map,pair->map);
    }
    leaf.maskRaster=pair->pixels;
    leaf.maskWorld=pair->map;
    leaf.maskMovieId=leaf.maskSymbol=0;
}
