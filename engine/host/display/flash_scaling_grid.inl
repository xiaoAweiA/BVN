// A grid changes the mapping of the vector artwork, not the display tree
// or the transform reported to ActionScript. Share each original texture.
struct GridAxis {
    float edge[4], scale[3], offset[3];

    GridAxis(float lo,float a,float b,float hi,float origin,float total,float parent) {
        const float src[]={lo,a,b,hi};
        const float borders=(a-lo)+(hi-b);
        const float unit=std::min(parent,(hi-lo)*total/borders);
        edge[0]=origin+total*lo;
        edge[3]=origin+total*hi;
        edge[1]=edge[0]+(a-lo)*unit;
        edge[2]=std::max(edge[1],edge[3]-(hi-b)*unit);
        for (int i=0;i<3;++i) {
            scale[i]=(edge[i+1]-edge[i])/((src[i+1]-src[i])*total);
            offset[i]=edge[i]-scale[i]*(origin+total*src[i]);
        }
    }
};

static void scaleVectorGrid(const DisplayList& dl,const DlNode& node,
                            const Movement& parent,const Movement& world,
                            std::vector<DlLeaf>& out,size_t first) {
    // A rotated or mirrored sprite, a bitmap or a nested Sprite retains
    // its normal transform. Direct Shape children belong to the artwork.
    if (node.spatial || node.isBitmap || node.textField ||
        world.b || world.c || parent.b || parent.c ||
        !(world.a>0 && world.d>0 && parent.a>0 && parent.d>0) ||
        (world.a==parent.a && world.d==parent.d)) return;
    for (auto id:node.children) {
        const auto* ch=dl.node(id);
        if (!ch || ch->kind || ch->isBitmap || ch->textField || ch->spatial ||
            ch->filters || ch->maskAtom || ch->scrollRectOn || ch->clipDepth) return;
    }
    const auto box=displayBounds(dl,&node,Movement{});
    const auto r=node.scalingGrid();
    if (!(box.valid && r.xmin>box.xmin && r.ymin>box.ymin &&
          r.xmax<box.xmax && r.ymax<box.ymax)) return;
    const GridAxis x(box.xmin,r.xmin,r.xmax,box.xmax,world.tx,world.a,parent.a);
    const GridAxis y(box.ymin,r.ymin,r.ymax,box.ymax,world.ty,world.d,parent.d);
    // A cap on the original layer count bounds command growth on arbitrary
    // imported artwork. Defer the parent's mask, cache and filters until
    // the slices are back in their common coordinate space.
    const size_t end=out.size();
    if (end-first>512) return;
    std::vector<DlLeaf> pieces;
    pieces.reserve(end-first+8);
    for (size_t i=first;i<end;++i) {
        const auto& src=out[i];
        if (src.projection || src.maskRaster || src.maskSymbol) return;
        RtBounds ink;
        if (src.imageWidth>0 && src.imageHeight>0)
            ink=transformedBounds({0,0,src.imageWidth,src.imageHeight,true},src.world);
        else if (const auto* ch=dl.node(src.owner))
            ink=transformedBounds(ownBounds(dl,*ch),src.world);
        const RtBounds clip{float(src.srX),float(src.srY),float(src.srX+src.srW),
                            float(src.srY+src.srH),src.hasScrollRect};
        for (int v=0;v<3;++v) for (int u=0;u<3;++u) {
            if (!(x.scale[u]>0 && y.scale[v]>0)) continue;
            RtBounds area{x.edge[u],y.edge[v],x.edge[u+1],y.edge[v+1],true};
            if (clip.valid && !intersectClip(area,clip)) continue;
            const Movement m{x.scale[u],0,0,y.scale[v],x.offset[u],y.offset[v]};
            if (ink.valid) {
                auto visible=area;
                if (!intersectClip(visible,transformedBounds(ink,m))) continue;
            }
            auto& piece=pieces.emplace_back(src);
            piece.world=m.mul(src.world);
            // Do not sample an adjacent slice across an expanded seam.
            if (src.raster && (x.scale[u]>1 || y.scale[v]>1) &&
                src.sampling==DlLeaf::Sampling::Inherit)
                piece.sampling=DlLeaf::Sampling::Point;
            piece.hasScrollRect=true;
            piece.srX=area.xmin;piece.srW=area.width();
            piece.srY=area.ymin;piece.srH=area.height();
        }
    }
    out.resize(first);
    for (auto& piece:pieces) out.push_back(std::move(piece));
}
