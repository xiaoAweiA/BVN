// §9 原生渲染命令缓冲实现。
#include "render_cmd.hpp"
#include "sprite_visibility.hpp"
#include "display/flash_projection.hpp"
#include "blend.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <unordered_set>

#include "d3d11_renderer.h"

namespace bvn {

static const GfxPack* findPack(const std::map<std::string, GfxPack*>& packs, const std::string& gfxpackId) {
    if (gfxpackId.empty()) return nullptr;
    auto it = packs.find(gfxpackId);
    if (it != packs.end() && it->second) return it->second;
    // 兼容 movieId 直接作为 key 的调用方
    return nullptr;
}

// Clip in local image coordinates, before the world transform, so mirrored,
// rotated and subrect sprites retain their original registration and UVs.
static bool trimAxis(int length,int before,int after,float& u0,float& u1,float& x0,float& x1) {
    if ((!before && !after) || length<=0 || !(u1>u0) || u0<0 || u1>1) return true;
    const float lo=std::max(u0,float(before)/length);
    const float hi=std::min(u1,float(length-after)/length);
    if (!(hi>lo)) return false;
    const float scale=(x1-x0)/(u1-u0);
    x0+=scale*(lo-u0);
    x1-=scale*(u1-hi);
    u0=lo;
    u1=hi;
    return true;
}

static bool isNativeStage(const D3DRenderer& target) {
    return target.width() == target.canvasWidth && target.height() == 600;
}

static double quarterPixel(double value) {
    return std::floor(value*4 + .5) * .25;
}

// AIR rounds nested translations separately. For example, 215.05 + 294.6
// lands at 509.5, not at the 509.75 obtained by rounding the final sum.
// Only use this path for a 1:1 fill with a pure translation/reflection chain.
static void smoothFillOrigin(const DisplayList& dl, const DlLeaf& leaf, float& x, float& y) {
    double rawX = 0, rawY = 0, gridX = 0, gridY = 0;
    for (auto* n = dl.node(leaf.owner); n; n = dl.node(n->parentAtom)) {
        if (n->scrollRectOn || n->rot || n->skew || std::abs(n->sx) != 1 || std::abs(n->sy) != 1)
            break;
        rawX = n->sx*rawX + n->x;
        rawY = n->sy*rawY + n->y;
        gridX = n->sx*gridX + quarterPixel(n->x);
        gridY = n->sy*gridY + quarterPixel(n->y);
    }
    // Subtree and BitmapData draws may use a different coordinate system.
    if (std::abs(rawX-leaf.world.tx) < .001 && std::abs(rawY-leaf.world.ty) < .001) {
        x = float(gridX);
        y = float(gridY);
    }
}

static void moveQuad(RenderCommand& rc, float dx, float dy) {
    rc.x0 += dx; rc.x1 += dx; rc.x2 += dx; rc.x3 += dx;
    rc.y0 += dy; rc.y1 += dy; rc.y2 += dy; rc.y3 += dy;
}

// Direct SWF bitmap symbols default to smoothing=false and pixelSnapping=auto.
// AIR rounds each nested translation in output pixels, after its ancestor
// scale. Preserve the existing path for BitmapData snapshots and rotated art.
static bool alignBitmapOrigin(RenderCommand& rc, const DisplayList& dl, const DlLeaf& leaf, bool fill) {
    // Shape translations use ties-to-even like the SWF bitmap-fill path.
    // Placed bitmap symbols round half-steps toward positive infinity.
    auto grid = [fill](double t) { return fill ? std::nearbyint(t*4)*.25 : quarterPixel(t); };
    const auto* owner = dl.node(leaf.owner);
    const auto& w = leaf.world;
    if (!owner || owner->charId != leaf.charId || owner->bitmapData || owner->isBitmap ||
        owner->movieId != leaf.movieId || leaf.imageWidth || leaf.imageHeight ||
        w.b || w.c || !w.a || !w.d) return false;
    double x = w.tx, y = w.ty, a = w.a, d = w.d;
    for (auto* n = owner; n; n = dl.node(n->parentAtom)) {
        if (n->filters || n->rot || n->skew) return false;
        const auto basis = n->localBasis();
        if (!basis.a || !basis.d) return false;
        a /= basis.a;
        d /= basis.d;
        const double tx = a*n->x, ty = d*n->y;
        x += grid(tx)-tx;
        y += grid(ty)-ty;
    }
    if (!std::isfinite(x) || !std::isfinite(y)) return false;
    moveQuad(rc, float(grid(x)-w.tx), float(grid(y)-w.ty));
    return true;
}

// Keep the authored bounds, UVs and clip intact for other output scales.
static void nativeBitmapPhase(RenderCommand& rc, const DisplayList& dl, const DlLeaf& leaf,
                              bool pointBitmap) {
    // Reflections can leave tiny nonzero sin(pi) terms in the source matrix.
    // Check the actual quad so mirrored HUD elements use the same rule.
    if (rc.y0 != rc.y1 || rc.x0 != rc.x3 || rc.x2 != rc.x1 || rc.y2 != rc.y3) return;
    const float width = rc.x1-rc.x0, height = rc.y3-rc.y0;
    const bool scaledX = std::abs(std::abs(width)-rc.texWidth*std::abs(rc.u1-rc.u0)) > .001f;
    const bool scaledY = std::abs(std::abs(height)-rc.texHeight*std::abs(rc.v1-rc.v0)) > .001f;
    if (pointBitmap) {
        if ((!scaledX && !scaledY) || std::abs(width-std::round(width)) > .001f ||
            std::abs(height-std::round(height)) > .001f) return;
    } else if (scaledX || scaledY) return;
    const auto& w = leaf.world;
    float x = float(quarterPixel(w.tx)), y = float(quarterPixel(w.ty));
    if (!pointBitmap) smoothFillOrigin(dl,leaf,x,y);
    // A point sample on an exact texel boundary takes the preceding texel.
    // One D3D raster subpixel resolves that tie in either scale direction.
    const float dx = x-w.tx + (scaledX ? std::copysign(1.f/256,width) : 0);
    const float dy = y-w.ty + (scaledY ? std::copysign(1.f/256,height) : 0);
    moveQuad(rc,dx,dy);
}

// A source crop or a mosaic of bitmap fills keeps its original
// resolution and individual sampler. Group operations still use the baked
// texture, so overlapping transparent edges compose before any group effect.
static bool emitBitmapTiles(const DisplayList* native, const GfxPack& pack,
                            const DlLeaf& lf, const RenderCommand& rc,
                            std::vector<RenderCommand>& out) {
    const auto it = pack.bitmapTiles.find(lf.charId);
    const auto& w = lf.world;
    if (it == pack.bitmapTiles.end() || it->second.empty() || lf.imageWidth || lf.imageHeight ||
        lf.sampling != DlLeaf::Sampling::Inherit || w.b || w.c || !w.a || !w.d ||
        rc.masked || !rc.maskPath.empty() || rc.colorMatrix || rc.blendMode != Normal ||
        rc.alpha != 1 || rc.ma != 1 || rc.mr != 1 || rc.mg != 1 || rc.mb != 1 ||
        rc.aa || rc.ar || rc.ag || rc.ab) return false;
    const auto start = out.size();
    for (const auto& tile : it->second) {
        const auto tex = pack.bitmaps.find(tile.bitmapId);
        if (tex == pack.bitmaps.end() || tex->second.tex.empty()) {
            out.resize(start);
            return false;
        }
        const auto& image = tex->second;
        RenderCommand sub = rc;
        sub.texPath = pack.dir + "/" + image.tex;
        sub.region = image.region;
        sub.texWidth = image.w;
        sub.texHeight = image.h;
        sub.sampling = tile.smooth ? D3DRenderer::Sampling::Linear : D3DRenderer::Sampling::Point;
        sub.x0 = sub.x3 = w.a*tile.x0 + w.tx;
        sub.x1 = sub.x2 = w.a*tile.x1 + w.tx;
        sub.y0 = sub.y1 = w.d*tile.y0 + w.ty;
        sub.y2 = sub.y3 = w.d*tile.y1 + w.ty;
        sub.u0 = tile.u0;
        sub.v0 = tile.v0;
        sub.u1 = tile.u1;
        sub.v1 = tile.v1;
        // Atlas UVs must stay ordered even for reflected bitmap fills.
        if (sub.u1 < sub.u0) {
            std::swap(sub.u0,sub.u1);
            std::swap(sub.x0,sub.x1);
            std::swap(sub.x3,sub.x2);
        }
        if (sub.v1 < sub.v0) {
            std::swap(sub.v0,sub.v1);
            std::swap(sub.y0,sub.y3);
            std::swap(sub.y1,sub.y2);
        }
        // A bitmap tile bypasses the shape's baked texture. Reapply
        // the source bitmap's own margins after unmirroring its UVs, so
        // drawing a predicted tile cannot request the full page a second time.
        if (sub.region.coverage && sub.region.coverage->compact) {
            const auto& t=sub.region.trim;
            if (!trimAxis(sub.texWidth,t.left,t.right,sub.u0,sub.u1,sub.x0,sub.x1) ||
                !trimAxis(sub.texHeight,t.top,t.bottom,sub.v0,sub.v1,sub.y0,sub.y3)) continue;
            sub.x3=sub.x0; sub.x2=sub.x1;
            sub.y1=sub.y0; sub.y2=sub.y3;
            sub.region.useTrimmedPage();
        }
        if (native && !tile.smooth && it->second.size()==1)
            alignBitmapOrigin(sub,*native,lf,true);
        out.push_back(std::move(sub));
    }
    return true;
}

// Keep projected positions and homogeneous weights together. The GPU clips
// a quad that crosses the camera plane, and interpolates UVs using these W's.
static bool projectCommand(RenderCommand& rc,const PlaneProjection& m,bool screenClip) {
    auto corner=[&](int i,float& sx,float& sy) {
        const double x=sx,y=sy;
        double w=m.depth(x,y);
        if (!std::isfinite(w)) return false;
        if (std::abs(w)<1e-7) w=std::copysign(1e-7,w);
        rc.clipW[i]=float(w);
        sx=float((m.a*x+m.c*y+m.tx)/w);
        sy=float((m.b*x+m.d*y+m.ty)/w);
        return std::isfinite(sx) && std::isfinite(sy) && std::isfinite(rc.clipW[i]);
    };
    if (!corner(0,rc.x0,rc.y0) || !corner(1,rc.x1,rc.y1) ||
        !corner(2,rc.x2,rc.y2) || !corner(3,rc.x3,rc.y3) ||
        *std::max_element(rc.clipW.begin(),rc.clipW.end())<=0) return false;
    if (!screenClip && (rc.hasScrollRect || rc.masked)) {
        const double l=rc.srX,t=rc.srY,r=l+rc.srW,b=t+rc.srH;
        double x0=1e30,y0=1e30,x1=-1e30,y1=-1e30;
        for (double col:{l,r}) for (double row:{t,b}) {
            double x=col,y=row;
            if (m.depth(x,y)<=1e-7 || !m.project(x,y)) {
                // The near plane cuts the clip itself. The GPU still tests
                // the mask and clips the projected triangles to the viewport.
                rc.srX=rc.srY=0; rc.srW=800; rc.srH=600;
                return true;
            }
            x0=std::min(x0,x); x1=std::max(x1,x);
            y0=std::min(y0,y); y1=std::max(y1,y);
        }
        rc.srX=float(x0); rc.srY=float(y0);
        rc.srW=float(x1-x0); rc.srH=float(y1-y0);
    }
    return true;
}

void buildRenderCommands(const DisplayList& dl, const std::map<std::string, GfxPack*>& packs,
                         std::vector<RenderCommand>& out, uint64_t subtree,
                         const D3DRenderer* stageTarget) {
    std::vector<DlLeaf> leaves;
    // The stage keeps its command buffer between frames. Its capacity is
    // a useful size hint without retaining any previous display objects.
    if (!subtree && out.empty()) leaves.reserve(out.capacity());
    const bool trim=std::getenv("BVN_NO_TRIM")==nullptr;
    const char* mode=std::getenv("BVN_SAMPLING");
    const bool native = stageTarget && isNativeStage(*stageTarget) && !mode;
    if (subtree) dl.collectLeavesRec(subtree, Movement{}, 1, leaves, 0);
    else if (stageTarget && !std::getenv("BVN_NO_COVERAGE"))
        dl.collectLeavesRec(dl.stage(),Movement{},1,leaves,0,DisplayList::DrawOrigin::Viewport);
    else dl.collectLeaves(leaves);
    // Don't lose isolation if the driver cannot allocate the scratch texture.
    // Recollect using the normal non-viewport path before emitting commands.
    if (stageTarget && !subtree && std::any_of(leaves.begin(),leaves.end(),
          [](const auto& leaf){ return leaf.windowLayer.owner!=0; }) &&
        !stageTarget->ensureWindowLayer()) {
        leaves.clear();
        dl.collectLeaves(leaves);
    }
    // Repeated instances share their material lookup only. Geometry,
    // masks, filters and script-controlled colors still belong to each
    // placement. Entries live for this traversal only, so a Loader swap
    // or replacement of a pack cannot leave stale pointers next frame.
    struct Material {
        const GfxPack* pack=nullptr;
        const GfxShape* shape=nullptr;
        const DisplayList::MovieDef* movie=nullptr;
        int movieId=0,symbol=0;
        bool bitmap=false,canonical=false;
    };
    std::array<Material,64> materials{};
    for (auto& lf : leaves) {
        auto& m=materials[(unsigned(lf.charId)+unsigned(lf.movieId)*17u)%materials.size()];
        if (!m.canonical || m.movieId!=lf.movieId || m.symbol!=lf.charId || m.pack->id!=lf.gfxpackId) {
            m={findPack(packs,lf.gfxpackId),nullptr,dl.movie(lf.movieId),lf.movieId,lf.charId,false};
            if (m.pack) {
                m.canonical=m.pack->id==lf.gfxpackId;
                m.shape=m.pack->shape(lf.charId);
                if (!m.shape) {
                    auto bi=m.pack->bitmaps.find(lf.charId);
                    if (bi!=m.pack->bitmaps.end()) { m.shape=&bi->second; m.bitmap=true; }
                }
            }
        }
        const auto* pack=m.pack;
        const auto* movie=m.movie;
        const auto* tl=movie ? movie->timeline : nullptr;
        const auto* sh=m.shape;
        const bool bitmapSymbol=m.bitmap;
        RenderCommand rc;
        rc.windowLayer = lf.windowLayer;
        rc.charId = lf.charId;
        rc.movieId = lf.movieId;
        rc.name = std::move(lf.name);
        using Sample=D3DRenderer::Sampling;
        rc.sampling=lf.raster ? Sample::Linear : Sample::PixelArt;
        if (!mode || std::string_view(mode)!="legacy") {
            if (lf.sampling==DlLeaf::Sampling::Point) rc.sampling=Sample::Point;
            else if (lf.sampling==DlLeaf::Sampling::Linear) rc.sampling=Sample::Linear;
            else if (tl && sh) {
                auto fill=tl->bitmapFills.find(lf.charId);
                if (fill!=tl->bitmapFills.end()) rc.sampling=fill->second.smooth ? Sample::Linear : Sample::Point;
            }
            if (mode && std::string_view(mode)=="linear") rc.sampling=Sample::Linear;
            if (mode && std::string_view(mode)=="point") rc.sampling=Sample::Point;
        }
        float bx0, by0, bx1, by1;
        if (lf.image || lf.raster) {
            rc.raster = lf.raster;
            rc.texPath = std::move(lf.imageKey);
            rc.encodedImage = lf.image;
            bx0 = by0 = 0; bx1 = lf.imageWidth; by1 = lf.imageHeight;
        } else if (sh) {
            rc.texPath.reserve(pack->dir.size()+1+sh->tex.size());
            rc.texPath.append(pack->dir).append("/").append(sh->tex);
            rc.region = sh->region;
            rc.texWidth = sh->w;
            rc.texHeight = sh->h;
            bx0 = sh->bx; by0 = sh->by; bx1 = bx0 + sh->bw; by1 = by0 + sh->bh;
        } else if (tl && tl->jpegImages.count(lf.charId)) {
            rc.encodedImage = tl->jpegImages.at(lf.charId);
            rc.texPath = "swf:" + movie->swfSha + "/" + std::to_string(lf.charId);
            RtBounds b = tl->boundsOf(lf.charId);
            bx0 = b.xmin; by0 = b.ymin; bx1 = b.xmax; by1 = b.ymax;
        } else {
            if (lf.charId && !lf.gfxpackId.empty() && std::getenv("BVN_RT_MISSES")) {
                static std::set<std::pair<std::string, int>> reported;
                if (reported.emplace(lf.gfxpackId, lf.charId).second)
                    fprintf(stderr, "[graphics] missing symbol %s/%d\n", lf.gfxpackId.c_str(), lf.charId);
            }
            continue;
        }
        rc.gfxpackId=std::move(lf.gfxpackId);
        if (lf.imageWidth > 0 && lf.imageHeight > 0) {
            bx0 = by0 = 0; bx1 = lf.imageWidth; by1 = lf.imageHeight;
            rc.u0 = lf.u0; rc.v0 = lf.v0; rc.u1 = lf.u1; rc.v1 = lf.v1;
        }
        // A matrix or an additive alpha offset can reveal fully transparent
        // texels. Preserve the entire primitive in that case.
        // Transparent texels of a destination-in mask clear the backdrop.
        if (trim && rc.region.page && !lf.colorMatrix && lf.ctAdd[3]<=0 && lf.blendMode!=Alpha) {
            const auto& t=rc.region.trim;
            if (!trimAxis(rc.texWidth,t.left,t.right,rc.u0,rc.u1,bx0,bx1) ||
                !trimAxis(rc.texHeight,t.top,t.bottom,rc.v0,rc.v1,by0,by1)) continue;
            if (rc.u0>=0 && rc.u1<=1 && rc.u1>rc.u0 && rc.v0>=0 && rc.v1<=1 && rc.v1>rc.v0)
                rc.region.useTrimmedPage();
        }
        const Movement& w = lf.world;
        float tx0 = w.a * bx0 + w.c * by0 + w.tx, ty0 = w.b * bx0 + w.d * by0 + w.ty;
        float tx1 = w.a * bx1 + w.c * by0 + w.tx, ty1 = w.b * bx1 + w.d * by0 + w.ty;
        float tx2 = w.a * bx1 + w.c * by1 + w.tx, ty2 = w.b * bx1 + w.d * by1 + w.ty;
        float tx3 = w.a * bx0 + w.c * by1 + w.tx, ty3 = w.b * bx0 + w.d * by1 + w.ty;
        rc.x0 = tx0; rc.y0 = ty0; rc.x1 = tx1; rc.y1 = ty1;
        rc.x2 = tx2; rc.y2 = ty2; rc.x3 = tx3; rc.y3 = ty3;
        rc.alpha = (float)lf.alpha;
        rc.mr = lf.ctMul[0]; rc.mg = lf.ctMul[1]; rc.mb = lf.ctMul[2]; rc.ma = lf.ctMul[3];
        rc.ar = lf.ctAdd[0]; rc.ag = lf.ctAdd[1]; rc.ab = lf.ctAdd[2]; rc.aa = lf.ctAdd[3];
        rc.blendMode = lf.blendMode;
        rc.colorMatrix = lf.colorMatrix;
        rc.masked = lf.masked;
        if (lf.maskSymbol || (lf.shapeMask && !lf.maskRaster)) {
            int movieId = lf.maskMovieId, symbol = lf.maskSymbol;
            Movement maskWorld = lf.maskWorld;
            if (!symbol) {
                const auto* mask = dl.node(lf.shapeMask);
                while (mask && mask->children.size() == 1) mask = dl.node(mask->children.front());
                if (mask && !mask->timeline && mask->children.empty()) {
                    movieId = mask->movieId;
                    symbol = mask->charId;
                    maskWorld = dl.worldTransform(mask->atom);
                }
            }
            auto* mv = dl.movie(movieId);
            auto* mp = mv ? findPack(packs, mv->gfxpackId) : nullptr;
            auto* shape = mp ? mp->shape(symbol) : nullptr;
            if (shape) {
                rc.maskPath = mp->dir + "/" + shape->tex;
                rc.maskRegion = shape->region;
                rc.maskWidth = shape->w;
                rc.maskHeight = shape->h;
                // A frozen CPU stencil carries the complete unit-square
                // transform. Legacy symbol references carry only placement.
                rc.maskToWorld = lf.maskRaster ? maskWorld :
                    maskWorld.mul(Movement{shape->bw, 0, 0, shape->bh, shape->bx, shape->by});
            }
        }
        if (lf.maskRaster && rc.maskPath.empty()) {
            rc.maskRaster=lf.maskRaster;
            rc.maskToWorld=lf.maskWorld;
        }
        rc.hasScrollRect = lf.hasScrollRect;
        rc.srX = (float)lf.srX; rc.srY = (float)lf.srY; rc.srW = (float)lf.srW; rc.srH = (float)lf.srH;
        if (lf.projection) {
            rc.projection=lf.projection;
            if (projectCommand(rc,*lf.projection,lf.screenClip)) out.push_back(std::move(rc));
            continue;
        }
        if (stageTarget && !mode && !subtree && sh && !bitmapSymbol && !lf.image && !lf.raster &&
            !pack->bitmapTiles.empty() && emitBitmapTiles(native ? &dl : nullptr,*pack,lf,rc,out)) continue;
        if (native && sh && !lf.image && !lf.raster && !rc.masked &&
            rc.maskPath.empty() && !rc.colorMatrix) {
            const bool point = bitmapSymbol && lf.sampling == DlLeaf::Sampling::Point;
            const bool smooth = lf.sampling == DlLeaf::Sampling::Inherit && rc.sampling == Sample::Linear;
            if (!subtree && bitmapSymbol && lf.sampling == DlLeaf::Sampling::Inherit) {
                if (alignBitmapOrigin(rc,dl,lf,false)) rc.sampling=Sample::Point;
            } else if (point || smooth) {
                // A smooth shape fill keeps its sampler. AIR quantizes each
                // nested translation after the parent scale, including during
                // zoom. BitmapData layers retain their own pixel phase.
                if (!smooth || subtree || bitmapSymbol || !alignBitmapOrigin(rc,dl,lf,true))
                    nativeBitmapPhase(rc,dl,lf,point);
            }
        }
        out.push_back(std::move(rc));
    }
}

void drawRenderCommands(D3DRenderer& ren, const std::string& /*gfxDir*/, const std::vector<RenderCommand>& cmds,
                        float camX, float camY, float camZoom, bool applyCamera) {
    // 相机变换：逻辑屏幕坐标 = (world - cam) * zoom（与 host_main 的 worldToScreen 语义一致）
    auto toScreen = [&](float x, float y, float& ox, float& oy) {
        if (applyCamera) { ox = (x - camX) * camZoom; oy = (y - camY) * camZoom; }
        else { ox = x; oy = y; }
    };
    const bool native = !applyCamera && isNativeStage(ren);
    int curBlend = -1;
    bool scissorActive = false;
    const bool coverage=!std::getenv("BVN_NO_COVERAGE");
    static const bool tracePages=std::getenv("BVN_ATLAS_USAGE")!=nullptr;
    visibility::Pass pass;
    visibility::AtlasCursor atlas;
    if (coverage && ren.canvasWidth==800.f && !applyCamera && cmds.size()>1) pass.prepare(ren,cmds);
    WindowLayer layer;
    auto transition=[&](const WindowLayer& next) {
        if (layer.owner==next.owner) return;
        if (layer.owner) {
            // Clip the finished bitmap once. Its constituent draws may
            // already have their own independent masks.
            bool bound=false;
            if (layer.stencil) {
                const auto& area=layer.stencil->area;
                float x,y;
                toScreen(area.xmin,area.ymin,x,y);
                const float zoom=applyCamera ? camZoom : 1.f;
                bound=ren.setAlphaMask(ren.loadRaster(layer.stencil->pixels),
                    area.width()*zoom,0,0,area.height()*zoom,x,y,true);
            }
            if (bound) ren.endMaskedWindowLayer(layer.blend,layer.opacity);
            else ren.endWindowLayer(layer.blend,layer.opacity);
        }
        if (next.owner) ren.beginWindowLayer();
        layer=next;
        curBlend=-1;
        scissorActive=false;
    };
    for (size_t index=0;index<cmds.size();++index) {
        const auto& rc=cmds[index];
        const auto item=pass.items.empty() ? visibility::Pass::Item{} : pass.items[index];
        if (item.skip) continue;
        // Reject invisible quads before decoding, uploading, or changing GPU state.
        if (rc.alpha * rc.ma <= 0 && rc.aa <= 0 && !rc.colorMatrix && rc.blendMode!=Alpha) {
            ++ren.stats.culled;
            continue;
        }
        float p0x, p0y, p1x, p1y, p2x, p2y, p3x, p3y;
        toScreen(rc.x0, rc.y0, p0x, p0y);
        toScreen(rc.x1, rc.y1, p1x, p1y);
        toScreen(rc.x2, rc.y2, p2x, p2y);
        toScreen(rc.x3, rc.y3, p3x, p3y);
        const bool crosses=rc.projection && *std::min_element(rc.clipW.begin(),rc.clipW.end())<=0;
        if (!crosses && (std::max({p0x,p1x,p2x,p3x}) <= 0 || std::min({p0x,p1x,p2x,p3x}) >= ren.canvasWidth ||
            std::max({p0y,p1y,p2y,p3y}) <= 0 || std::min({p0y,p1y,p2y,p3y}) >= 600)) {
            ++ren.stats.culled;
            continue;
        }
        // Scissor is an intersection. Reject disjoint commands before a
        // mask lookup or an on-demand texture decode. Account for the
        // outward integer rounding of both scissor edges.
        visibility::Box clip{0,0,ren.canvasWidth,600};
        if (coverage && !crosses && (rc.masked || rc.hasScrollRect)) {
            float sx,sy;
            toScreen(rc.srX,rc.srY,sx,sy);
            const float zoom=applyCamera ? camZoom : 1.f;
            const float pad=2.f/std::max(.01f,std::min(ren.width()/ren.canvasWidth,ren.height()/600.f));
            clip={std::max(0.f,sx-pad),std::max(0.f,sy-pad),
                  std::min(ren.canvasWidth,sx+rc.srW*zoom+pad),std::min(600.f,sy+rc.srH*zoom+pad)};
            if (rc.srW<=0 || rc.srH<=0 || clip.right<=clip.left || clip.bottom<=clip.top ||
                std::max({p0x,p1x,p2x,p3x})<clip.left || std::max({p0y,p1y,p2y,p3y})<clip.top ||
                std::min({p0x,p1x,p2x,p3x})>clip.right || std::min({p0y,p1y,p2y,p3y})>clip.bottom) {
                ++ren.stats.culled;
                continue;
            }
        }
        visibility::SparseDraw sparse;
        if (coverage && rc.region.coverage) {
            sparse.plan(rc,clip,p0x,p0y,p1x,p3y);
            if (sparse.count==0) {
                ++ren.stats.culled;
                ren.stats.skippedArea+=sparse.saved;
                continue;
            }
        }
        transition(rc.windowLayer);
        if (rc.blendMode != curBlend) {
            curBlend = rc.blendMode;
            ren.setBlendMode(curBlend);
        }
        // mask/scrollRect：设置设备像素裁剪矩形（逻辑→设备：scale + letterbox）
        bool wantScissor = rc.masked || rc.hasScrollRect;
        if (wantScissor) {
            float sx, sy; toScreen(rc.srX, rc.srY, sx, sy);
            // letterbox 计算与 D3DRenderer 一致：800x600 → RT
            int rw = ren.width(), rh = ren.height();
            float sc = std::min(rw / ren.canvasWidth, rh / 600.0f);
            float offX = (rw - ren.canvasWidth * sc) * 0.5f, offY = (rh - 600.0f * sc) * 0.5f;
            int dx = (int)(offX + sx * sc), dy = (int)(offY + sy * sc);
            float zoom = applyCamera ? camZoom : 1.0f;
            int dw = int(std::ceil(rc.srW * zoom * sc)), dh = int(std::ceil(rc.srH * zoom * sc));
            ren.setScissor(dx, dy, dw > 0 ? dw : 0, dh > 0 ? dh : 0, true);
            scissorActive = true;
        } else if (scissorActive) {
            ren.setScissor(0, 0, 0, 0, false);
            scissorActive = false;
        }
        if (rc.maskPath.empty() && !rc.maskRaster) {
            ren.clearAlphaMask();
        } else {
            auto m = rc.maskToWorld;
            if (applyCamera && !rc.projection) m = Movement{camZoom, 0, 0, camZoom, -camX * camZoom, -camY * camZoom}.mul(m);
            auto* mask=rc.maskRaster ? ren.loadRaster(rc.maskRaster)
                                     : ren.loadMask(rc.maskPath,rc.maskRegion,rc.maskWidth,rc.maskHeight);
            if (rc.projection) {
                auto map=rc.projection->compose({m.a,m.b,m.c,m.d,m.tx,m.ty});
                if (applyCamera) map=PlaneProjection{camZoom,0,0,camZoom,-camX*camZoom,-camY*camZoom}.compose(map);
                if (!ren.setProjectedMask(mask,map,bool(rc.maskRaster))) continue;
            } else if (!ren.setAlphaMask(mask, m.a, m.b, m.c, m.d, m.tx, m.ty, bool(rc.maskRaster))) continue;
        }
        float opacity = rc.ma * rc.alpha;
        // AIR truncates the opacity of additive overlays before blending.
        if (native && rc.blendMode == Add && !rc.masked && rc.maskPath.empty() &&
            !rc.colorMatrix && !rc.aa && opacity > 0 && opacity < 1)
            opacity = std::floor(opacity*255+.0001f)/255;
        const auto tint = ren.setQuadTransform(rc.mr, rc.mg, rc.mb, opacity, rc.ar, rc.ag, rc.ab, rc.aa);
        ren.setColorMatrix(rc.colorMatrix ? rc.colorMatrix->data() : nullptr);
        float u0=rc.u0, u1=rc.u1, v0=rc.v0, v1=rc.v1;
        ID3D11ShaderResourceView* srv = nullptr;
        // Apply BitmapData.copyPixels cropping in image space first. Region
        // padding is deliberately excluded from the sampled rectangle.
        const auto& page = rc.region.page;
        if (page && u0>=0 && v0>=0 && u1<=1 && v1<=1 && u1>=u0 && v1>=v0)
            srv = coverage ? atlas.get(ren,rc.region,item.pinned) : ren.loadAtlas(page);
        if (srv) {
            if (tracePages) {
                // Trace actual samples separately from speculative jobs.
                // Only enabled for a diagnostic session on the render thread.
                static std::unordered_set<std::string> seen;
                if (seen.size()>=65536) seen.clear();
                if (seen.insert(page->key).second)
                    std::printf("[atlas-use] page=%s bytes=%u\n",page->key.c_str(),page->width*page->height*4);
            }
            if (sparse.count>0) {
                sparse.draw(ren,rc,srv,tint);
                continue;
            }
            u0 = (rc.region.x + u0*rc.texWidth)/page->width;
            u1 = (rc.region.x + u1*rc.texWidth)/page->width;
            v0 = (rc.region.y + v0*rc.texHeight)/page->height;
            v1 = (rc.region.y + v1*rc.texHeight)/page->height;
        } else {
            srv = rc.raster ? ren.loadRaster(rc.raster) : ren.loadImage(rc.texPath, rc.encodedImage.get());
        }
        if (!srv) continue;
        ren.setSampling(rc.sampling);
        ren.drawQuadTexUV(srv, p0x, p0y, p1x, p1y, p2x, p2y, p3x, p3y,
                          u0, v0, u1, v1, tint[0], tint[1], tint[2], tint[3], rc.projection ? rc.clipW.data() : nullptr);
    }
    transition({});
    // Release borrowed views only after the final batch has been submitted.
    if (atlas.view || !pass.pins.empty()) ren.flushAll();
    if (scissorActive) ren.setScissor(0, 0, 0, 0, false);
    ren.clearAlphaMask();
    ren.setSampling(D3DRenderer::Sampling::Point);
    ren.setBlendMode(0);
    ren.setColorMatrix(nullptr);
    ren.resetColorTransform();
}

} // namespace bvn
