#pragma once
// SWF 静态图形资源包（gfxpack_<id>.json）与运行时显示树快照。
// 由 compiler/assets/build_gfx_pack.py 从原始 SWF 生成：形状/位图烘焙成 RGBA 纹理，
// 精灵保存逐帧显示列表（PlaceObject 快照），不含任何 AS3 逻辑。

#include "texture_cache.hpp"
#include <cmath>
#include <map>
#include <string>
#include <vector>

namespace bvn {

struct GfxPlacement {
    int charId = 0;
    std::string name;
    float a = 1, b = 0, c = 0, d = 1, tx = 0, ty = 0;
    int clipDepth = 0;
    int depth = 0;
    float alpha = 1.0f;      // 颜色变换 alpha（PlaceObject CXFORMWITHALPHA）
    float mr = 1, mg = 1, mb = 1;  // 颜色变换乘法（RGB 乘数）
    bool visible = true;
    int blendMode = 0;
};

struct GfxShape {
    std::string tex;       // 相对于包目录的纹理文件名（PNG，由 Host 的 WIC 加载）
    int w = 0, h = 0;
    float bx = 0, by = 0, bw = 0, bh = 0;   // 形状局部 bounds（像素）
    TextureRegion region;
};

struct GfxSprite {
    int symbol = 0;
    std::string cls;
    int frameCount = 0;
    std::vector<std::map<int, GfxPlacement>> frames;  // 1-based frame -> depth -> placement
    std::map<std::string, int> labels;
    float boundsX = 0, boundsY = 0, boundsW = 0, boundsH = 0;  // 首帧 AABB（swf_model.sprite_bounds）
};

struct GfxVariant {
    int topFrame = 0;
    int sprite = 0;
    std::string cls;
    float m[6] = {1, 0, 0, 1, 0, 0};
};

struct GfxBitmapTile {
    int bitmapId;
    float x0, y0, x1, y1, u0, v0, u1, v1;
    bool smooth;
};

struct GfxPack {
    std::string id;
    std::string swf;
    std::string dir;             // 包目录（纹理所在）
    float stage[4] = {0, 0, 0, 0};
    float frameRate = 30.0f;
    int frameCount = 0;
    std::map<int, GfxShape> shapes;
    std::map<int, std::vector<GfxBitmapTile>> bitmapTiles;
    std::map<int, GfxShape> bitmaps;         // bitmap id -> tex (bounds 0,0,w,h)
    std::map<int, GfxSprite> sprites;
    std::vector<std::map<int, GfxPlacement>> topFrames;  // 1-based index 0
    std::vector<GfxVariant> variants;
    std::map<std::string, int> topLabels;
    int rootSpriteId = 0;
    std::string docClass;
    int rootSprite() const { return rootSpriteId; }
    // 按类名后缀查找 sprite（如 stg_title / stg_select）
    int spriteByClassSuffix(const std::string& suffix) const;

    bool load(const std::string& jsonPath, bool texturesOnly = false, const std::string& expectedSha = {});
    bool load(const std::string& jsonPath, bool texturesOnly, const std::string& expectedSha,
              const RtSwfTimeline* timeline);
    const GfxShape* shape(int id) const;
    const GfxSprite* sprite(int id) const;
    // 寻找顶层帧上名为 "mc" 的放置对应的 sprite id
    int rootSpriteForTopFrame(int topFrame1) const;
};

// 显示树节点（烘焙快照，用于绘制）
struct RenderLeaf {
    std::string sprite;      // 纹理相对包目录的文件名
    int charId = 0;
    float x0, y0, x1, y1, x2, y2, x3, y3;   // 世界坐标 4 角（左上/右上/右下/左下）
    std::string name;
    int depth = 0;
    float alpha = 1.0f;
    float mr = 1.0f, mg = 1.0f, mb = 1.0f;
    float scaleX = 1.0f;     // 世界矩阵的 x 轴缩放（用于水平翻转符号）
};

struct Movement {
    float a = 1, b = 0, c = 0, d = 1, tx = 0, ty = 0;
    static Movement translate(float x, float y) { return Movement{1, 0, 0, 1, x, y}; }
    static Movement scale(float sx, float sy) { return Movement{sx, 0, 0, sy, 0, 0}; }
    Movement mul(const Movement& o) const {
        return Movement{
            a * o.a + c * o.b, b * o.a + d * o.b,
            a * o.c + c * o.d, b * o.c + d * o.d,
            a * o.tx + c * o.ty + tx, b * o.tx + d * o.ty + ty
        };
    }
    void apply(float x, float y, float& ox, float& oy) const {
        ox = a * x + c * y + tx;
        oy = b * x + d * y + ty;
    }
};

// 角色/面板实例的嵌套 sprite 当前帧状态（每个实例独立）。
struct AnimState {
    // key = 父路径 + "|" + 深度 + "|" + charId -> 嵌套 sprite 的 1-based 当前帧
    std::map<std::string, int> nestedFrames;
    int rootFrame = 1;
    // 每个主时间轴帧开始时调用：所有存活嵌套实例帧号 +1；收集时登记新实例/清理消失实例
    void beginTick();
    void advanceNested(const GfxPack& pack) { (void)pack; beginTick(); }
};

// 把一个 sprite/形状集合展开成绘制叶子（按绘制顺序）。rootMatrix 为实例世界矩阵。
void collectLeaves(const GfxPack& pack, int charId, int frame1, const Movement& world,
                   const std::string& path, AnimState* st, int depth,
                   const std::string& parentName, std::vector<RenderLeaf>& out, int recursion = 0);

// 地图实例：按官方 MapMain 规则从 gfxpack 顶层标记提取边界/出生点/平台/分层
struct FloorDef {
    double xFrom = 0, xTo = 0, y = 0;
    bool hitTest(double x, double y, double speed) const {
        return y > this->y - speed && y < this->y + speed && x > xFrom && x < xTo;
    }
};
struct MapLayerDraw {
    int spriteId = 0;        // 要绘制的 sprite（bg/map/front）
    Movement local;          // 在 map 容器内的放置矩阵（topFrame 中的矩阵）
    Movement offset;         // 归一化后的附加平移（offsetY 等）
    bool parallax = false;   // front 层 0.1 视差
};
std::vector<std::string> discoverMapPacks(const std::string& swfDirectory, const std::string& packDirectory);

struct MapDef {
    std::string id;
    std::string name;
    const GfxPack* gfx = nullptr;
    // 原始标记值（SWF 设计坐标，offsetY 之前）
    double rawLeft = 0, rawRight = 0, rawBottom = 0, rawPlayerBottom = 0;
    double rawP1x = 0, rawP1y = 0, rawP2x = 0, rawP2y = 0;
    bool hasMarkers = false;
    // 归一化（offsetY 已应用）
    double left = 0, right = 800, bottom = 600, playerBottom = 520;
    double p1x = 0, p1y = 0, p2x = 0, p2y = 0;
    double offsetY = 0;
    double totalWidth = 800, height = 600;
    std::vector<FloorDef> floors;
    // 分层（从顶层帧提取；不含定位标记）
    bool hasBg = false, hasMap = false, hasFront = false, hasFrontFix = false;
    Movement bgLocal, mapLocal, frontLocal, frontFixLocal;
    int bgSprite = 0, mapSprite = 0, frontSprite = 0, frontFixSprite = 0;
    // 地图精灵的默认前层位置（MapMain._defaultFrontPos）
    double frontDefaultX = 0, frontDefaultY = 0;
    static bool build(const std::string& id, const std::string& name, const GfxPack* pack, MapDef& out);
};

} // namespace bvn
