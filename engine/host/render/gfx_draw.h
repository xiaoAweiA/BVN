// BVN 原生显示树绘制辅助：gfxpack（SWF 烘焙）→ D3D11 纹理四边形。
#pragma once
#include <map>
#include <string>
#include <vector>

#include "bvn/gfx.hpp"
#include "d3d11_renderer.h"

namespace bnvgfx {

// 把一个 sprite 的指定帧（1-based）按世界矩阵展开并绘制。
inline void drawSprite(D3DRenderer& ren, const bvn::GfxPack& pack, int spriteId, int frame1,
                       const bvn::Movement& world, bvn::AnimState* st) {
    std::vector<bvn::RenderLeaf> leaves;
    bvn::collectLeaves(pack, spriteId, frame1, world, std::string(), st, 0, "", leaves);
    for (const auto& lf : leaves) {
        if (lf.sprite.empty()) continue;
        std::string path = pack.dir + "/" + lf.sprite;
        ID3D11ShaderResourceView* srv = ren.loadPng(path);
        if (!srv) continue;
        ren.drawQuadTex(srv, lf.x0, lf.y0, lf.x1, lf.y1, lf.x2, lf.y2, lf.x3, lf.y3,
                        1.0f, 1.0f, 1.0f, lf.alpha);
    }
}

// 绘制 SWF 顶层某帧（1-based）的放置（地图/面板背景等，按设计坐标 800x600 映射）。
inline void drawTopFrame(D3DRenderer& ren, const bvn::GfxPack& pack, int topFrame1,
                         const bvn::Movement& world) {
    if (topFrame1 < 1 || topFrame1 > (int)pack.topFrames.size()) return;
    const auto& fr = pack.topFrames[topFrame1 - 1];
    for (const auto& kv : fr) {
        const bvn::GfxPlacement& pl = kv.second;
        bvn::Movement m{pl.a, pl.b, pl.c, pl.d, pl.tx, pl.ty};
        bvn::Movement wm = world.mul(m);
        if (pack.sprite(pl.charId)) {
            drawSprite(ren, pack, pl.charId, 1, wm, nullptr);
        } else if (pack.shape(pl.charId)) {
            const bvn::GfxShape* sh = pack.shape(pl.charId);
            float x0, y0, x1, y1, x2, y2, x3, y3;
            wm.apply(sh->bx, sh->by, x0, y0);
            wm.apply(sh->bx + sh->bw, sh->by, x1, y1);
            wm.apply(sh->bx + sh->bw, sh->by + sh->bh, x2, y2);
            wm.apply(sh->bx, sh->by + sh->bh, x3, y3);
            ID3D11ShaderResourceView* srv = ren.loadPng(pack.dir + "/" + sh->tex);
            if (srv) ren.drawQuadTex(srv, x0, y0, x1, y1, x2, y2, x3, y3, 1, 1, 1, 1);
        }
    }
}

} // namespace bnvgfx

namespace bnvgfx {

// 用 MapDef 的分层绘制地图：bg(不随 offsetY)、map、front(0.1 视差+碰撞半透明)、front_fix。
// gameX/gameY 为相机 rect 左上角（官方 MapMain.render(gameX, gameY, zoom) 语义：调用方传 -rect.x/-rect.y）。
// 注意：本函数只负责 cpu 侧取世界坐标；屏幕映射由调用方对顶点施加相机变换（这里直接传世界坐标回调）。
template <typename EmitFn>
inline void drawMapLayers(const bvn::MapDef& map, float gameX, float gameY,
                          const bvn::GfxPack& pack, EmitFn&& emit, const bvn::Fighter* p1, const bvn::Fighter* p2) {
    // bg：固定不动（在 map 容器坐标中，bg 层没有 offsetY）
    if (map.hasBg && map.bgSprite) {
        bvn::AnimState st;
        bvn::Movement wm = map.bgLocal;
        emit(map.bgSprite, 1, wm, &st, 1.0f);
    }
    if (map.hasMap && map.mapSprite) {
        bvn::AnimState st;
        bvn::Movement wm = map.mapLocal;
        emit(map.mapSprite, 1, wm, &st, 1.0f);
    }
    // front：官方 render(): frontLayer.x = gameX*0.1 + default.x; y = max(default.y, (gameY+bottom)*0.1 + default.y)
    if (map.hasFront && map.frontSprite) {
        bvn::AnimState st;
        bvn::Movement wm = map.frontLocal;
        float yy = (gameY + (float)map.bottom) * 0.1f + (float)map.frontDefaultY;
        wm.tx = gameX * 0.1f + (float)map.frontDefaultX;
        wm.ty = yy < (float)map.frontDefaultY ? (float)map.frontDefaultY : yy;
        emit(map.frontSprite, 1, wm, &st, 1.0f);
    }
    if (map.hasFrontFix && map.frontFixSprite) {
        bvn::AnimState st;
        bvn::Movement wm = map.frontFixLocal;
        emit(map.frontFixSprite, 1, wm, &st, 1.0f);
    }
}

} // namespace bnvgfx
