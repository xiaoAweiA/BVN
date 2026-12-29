// §9 原生渲染命令缓冲：DisplayList 叶子 → RenderCommand（charId 在所属 SWF 的 gfxpack 内解析为纹理）。
// 关键点：每个 DisplayObject 的 movieId → MovieDef.gfxpackId，使 A.swf 的 charId 7 与 B.swf 的 charId 7
// 指向各自 SWF 的纹理，互不混淆（跨 SWF charId 隔离）。
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "bvn/gfx.hpp"
#include "display/display.hpp"
#include "d3d11_renderer.h"

namespace bvn {

struct RenderCommand {
    WindowLayer windowLayer;
    std::shared_ptr<const RtColorMatrix> colorMatrix;
    std::shared_ptr<const PlaneProjection> projection;
    std::array<float,4> clipW{1,1,1,1};
    std::shared_ptr<const Raster> raster;
    std::shared_ptr<const std::vector<uint8_t>> encodedImage;
    TextureRegion region;
    D3DRenderer::Sampling sampling = D3DRenderer::Sampling::PixelArt;
    int texWidth = 0, texHeight = 0;
    std::string maskPath;
    std::shared_ptr<const Raster> maskRaster;
    TextureRegion maskRegion;
    int maskWidth=0, maskHeight=0;
    Movement maskToWorld;
    std::string texPath;          // 纹理路径（来自所属 gfxpack 的 shapes/bitmaps）
    int charId = 0;
    int movieId = 0;
    std::string gfxpackId;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0, x2 = 0, y2 = 0, x3 = 0, y3 = 0;
    float u0 = 0, v0 = 0, u1 = 1, v1 = 1;
    float mr = 1, mg = 1, mb = 1, ma = 1;
    float ar = 0, ag = 0, ab = 0, aa = 0;
    float alpha = 1.0f;
    int blendMode = 0;
    bool masked = false;
    bool hasScrollRect = false;
    float srX = 0, srY = 0, srW = 0, srH = 0;
    std::string name;
};

// 把 DisplayList 当前帧的全部叶子展开为渲染命令（按树遍历顺序 = 由底到顶）
// Pass the target only for direct stage draws. Reusable and camera-space
// command lists keep their original subpixel positions.
void buildRenderCommands(const DisplayList& dl, const std::map<std::string, GfxPack*>& packs,
                         std::vector<RenderCommand>& out, uint64_t subtree = 0,
                         const D3DRenderer* stageTarget = nullptr);

// 用 D3DRenderer（全局命名空间，见 d3d11_renderer.h）绘制命令：
// 含 blend 模式 / ColorTransform / scissor(mask+scrollRect) 切换。
void drawRenderCommands(D3DRenderer& ren, const std::string& gfxDir, const std::vector<RenderCommand>& cmds,
                        float camX = 0, float camY = 0, float camZoom = 1.0f, bool applyCamera = false);

} // namespace bvn
