#include "bvn/gfx.hpp"

#include <cmath>
#include <cstdlib>
#include <algorithm>
#include <filesystem>
#include <stdexcept>

#include "bvn/json.hpp"

namespace bvn {

static Movement parseMatrix(const Json& arr) {
    Movement m;
    if (arr.isArray() && arr.array.size() >= 8) {
        // [charId, name, a, b, c, d, tx, ty]
        const auto& a = arr.array;
        m.a = (float)a[2].number;
        m.b = (float)a[3].number;
        m.c = (float)a[4].number;
        m.d = (float)a[5].number;
        m.tx = (float)a[6].number;
        m.ty = (float)a[7].number;
    }
    return m;
}

// Optional source rectangles for shapes that cannot fit a single texture.
// The ordinary baked shape remains valid on any malformed or missing tile.
static std::vector<GfxBitmapTile> parseTiles(const Json& list, const GfxShape& s) {
    if (!list.isArray() || list.array.size() > 128) return {};
    std::vector<GfxBitmapTile> result;
    for (const auto& item : list.array) {
        const auto& a = item.array;
        if (!item.isArray() || a.size() != 10) return {};
        for (const auto& n : a)
            if (n.type != Json::Type::Number || !std::isfinite(n.number) ||
                std::abs(n.number) > 1e8) return {};
        if (!(a[0].number >= 1 && a[0].number <= 65535 && std::floor(a[0].number) == a[0].number) ||
            !(a[1].number < a[3].number && a[2].number < a[4].number) ||
            a[1].number < s.bx-.025 || a[2].number < s.by-.025 ||
            a[3].number > s.bx+s.bw+.025 || a[4].number > s.by+s.bh+.025 ||
            a[5].number == a[7].number || a[6].number == a[8].number ||
            (a[9].number != 0 && a[9].number != 1)) return {};
        for (int i=5; i<=8; ++i)
            if (a[i].number < 0 || a[i].number > 1) return {};
        result.push_back({int(a[0].number),float(a[1].number),float(a[2].number),
            float(a[3].number),float(a[4].number),float(a[5].number),float(a[6].number),
            float(a[7].number),float(a[8].number),a[9].number != 0});
    }
    return result;
}

bool GfxPack::load(const std::string& requestedPath, bool texturesOnly,const std::string& expectedSha) {
    return load(requestedPath,texturesOnly,expectedSha,nullptr);
}
bool GfxPack::load(const std::string& requestedPath,bool texturesOnly,const std::string& expectedSha,
                   const RtSwfTimeline* timeline) {
    try {
        auto jsonPath=requestedPath;
        // A partial set of locally rebuilt packs can be checked with the same
        // replay, without touching the installed game data or the AIR assets.
        if (const auto* root=std::getenv("BVN_GFX_PATH"); root && *root &&
            (requestedPath.rfind("data/gfxpack/gfxpack_",0)==0 ||
             requestedPath.rfind("data/mod_cache/gfxpack/gfxpack_",0)==0)) {
            auto file=std::filesystem::path(root)/std::filesystem::path(requestedPath).filename();
            if (std::filesystem::is_regular_file(file)) jsonPath=file.generic_string();
        }
        // The AS3 host already has authoritative timelines from the SWF.
        // Tools can also request the full baked frame tables.
        auto text = readTextFile(jsonPath);
        Json root = texturesOnly ? parseJsonThrough(text, "shapes", "bitmaps") : parseJson(text);
        if (!expectedSha.empty() && root.str("swf_sha256")!=expectedSha) return false;
        id = root.str("id");
        swf = root.str("swf");
        size_t sl = jsonPath.find_last_of("/\\");
        std::string dir = (sl == std::string::npos) ? "." : jsonPath.substr(0, sl);
        this->dir = dir + "/gfxpack_" + id;
        const Json& st = root.at("stage");
        if (st.isArray() && st.array.size() >= 4) {
            for (int i = 0; i < 4; i++) stage[i] = (float)st.array[i].number;
        }
        frameRate = (float)root.num("frame_rate", 30.0);
        frameCount = (int)root.num("frame_count", 1);

        const Json& sh = root.at("shapes");
        if (sh.isObject()) {
            for (const auto& kv : sh.object) {
                GfxShape s;
                s.tex = kv.second.str("tex");
                s.w = (int)kv.second.num("w", 0);
                s.h = (int)kv.second.num("h", 0);
                const Json& b = kv.second.at("bounds");
                if (b.isArray() && b.array.size() >= 4) {
                    s.bx = (float)b.array[0].number;
                    s.by = (float)b.array[1].number;
                    s.bw = (float)b.array[2].number;
                    s.bh = (float)b.array[3].number;
                }
                int symbol = std::stoi(kv.first);
                shapes[symbol] = s;
                auto tiles = parseTiles(kv.second.at("tiles"),s);
                if (!tiles.empty()) bitmapTiles[symbol] = std::move(tiles);
            }
        }
        const Json& bm = root.at("bitmaps");
        if (bm.isObject()) {
            for (const auto& kv : bm.object) {
                GfxShape bs;
                bs.tex = kv.second.str("tex");
                bs.w = (int)kv.second.num("w", 0);
                bs.h = (int)kv.second.num("h", 0);
                bs.bx = 0; bs.by = 0; bs.bw = (float)bs.w; bs.bh = (float)bs.h;
                bitmaps[std::stoi(kv.first)] = bs;
            }
        }
        if (texturesOnly) {
            atlas::open(*this,text,timeline);
            return !id.empty();
        }
        const Json& sp = root.at("sprites");
        if (sp.isObject()) {
            for (const auto& kv : sp.object) {
                GfxSprite s;
                s.symbol = (int)kv.second.num("symbol", 0);
                s.cls = kv.second.str("cls");
                s.frameCount = (int)kv.second.num("frame_count", 0);
                const Json& frs = kv.second.at("frames");
                if (frs.isArray()) {
                    for (const auto& fr : frs.array) {
                        std::map<int, GfxPlacement> d;
                        if (fr.isObject()) {
                            for (const auto& e : fr.object) {
                                const Json& v = e.second;
                                if (!v.isArray() || v.array.size() < 8) continue;
                                GfxPlacement p;
                                p.charId = (int)v.array[0].number;
                                p.name = v.array[1].string;
                                p.a = (float)v.array[2].number;
                                p.b = (float)v.array[3].number;
                                p.c = (float)v.array[4].number;
                                p.d = (float)v.array[5].number;
                                p.tx = (float)v.array[6].number;
                                p.ty = (float)v.array[7].number;
                                if (v.array.size() >= 12) {
                                    p.alpha = (float)v.array[8].number;
                                    p.mr = p.mg = p.mb = p.alpha >= 0.999f ? 1.0f : 1.0f;
                                    p.visible = v.array[9].number != 0;
                                    p.blendMode = (int)v.array[10].number;
                                    p.clipDepth = (int)v.array[11].number;
                                }
                                p.depth = std::stoi(e.first);
                                d[p.depth] = p;
                            }
                        }
                        s.frames.push_back(std::move(d));
                    }
                }
                const Json& bnd = kv.second.at("bounds");
                if (bnd.isArray() && bnd.array.size() >= 4) {
                    s.boundsX = (float)bnd.array[0].number;
                    s.boundsY = (float)bnd.array[1].number;
                    s.boundsW = (float)bnd.array[2].number;
                    s.boundsH = (float)bnd.array[3].number;
                }
                const Json& lb = kv.second.at("labels");
                if (lb.isObject()) {
                    for (const auto& e : lb.object) s.labels[e.first] = (int)e.second.number;
                }
                sprites[std::stoi(kv.first)] = std::move(s);
            }
        }
        const Json& tf = root.at("topFrames");
        if (tf.isArray()) {
            for (const auto& fr : tf.array) {
                std::map<int, GfxPlacement> d;
                if (fr.isObject()) {
                    for (const auto& e : fr.object) {
                        const Json& v = e.second;
                        if (!v.isArray() || v.array.size() < 8) continue;
                        GfxPlacement p;
                        p.charId = (int)v.array[0].number;
                        p.name = v.array[1].string;
                        p.a = (float)v.array[2].number;
                        p.b = (float)v.array[3].number;
                        p.c = (float)v.array[4].number;
                        p.d = (float)v.array[5].number;
                        p.tx = (float)v.array[6].number;
                        p.ty = (float)v.array[7].number;
                        if (v.array.size() >= 12) {
                            p.alpha = (float)v.array[8].number;
                            p.visible = v.array[9].number != 0;
                            p.blendMode = (int)v.array[10].number;
                            p.clipDepth = (int)v.array[11].number;
                        }
                        p.depth = std::stoi(e.first);
                        d[p.depth] = p;
                    }
                }
                topFrames.push_back(std::move(d));
            }
        }
        const Json& vs = root.at("variants");
        if (vs.isArray()) {
            for (const auto& v : vs.array) {
                GfxVariant gv;
                gv.topFrame = (int)v.num("topFrame", 0);
                gv.sprite = (int)v.num("sprite", 0);
                gv.cls = v.str("cls");
                const Json& m = v.at("m");
                if (m.isArray() && m.array.size() >= 6) {
                    for (int i = 0; i < 6; i++) gv.m[i] = (float)m.array[i].number;
                }
                variants.push_back(gv);
            }
        }
        const Json& tl = root.at("topLabels");
        if (tl.isObject()) {
            for (const auto& e : tl.object) topLabels[e.first] = (int)e.second.number;
        }
        rootSpriteId = (int)root.num("rootSprite", 0.0);
        docClass = root.str("docClass");
        return !id.empty();
    } catch (...) {
        return false;
    }
}

const GfxShape* GfxPack::shape(int id) const {
    auto it = shapes.find(id);
    return it == shapes.end() ? nullptr : &it->second;
}

const GfxSprite* GfxPack::sprite(int id) const {
    auto it = sprites.find(id);
    return it == sprites.end() ? nullptr : &it->second;
}

int GfxPack::spriteByClassSuffix(const std::string& suffix) const {
    for (const auto& kv : sprites) {
        if (kv.second.cls.find(suffix) != std::string::npos) return kv.first;
    }
    return 0;
}

int GfxPack::rootSpriteForTopFrame(int topFrame1) const {
    if (topFrame1 < 1 || topFrame1 > (int)topFrames.size()) return 0;
    const auto& fr = topFrames[topFrame1 - 1];
    for (const auto& kv : fr) {
        if (kv.second.name == "mc") return kv.second.charId;
    }
    // 若没有名为 mc 的放置：取第一个 sprite 放置
    for (const auto& kv : fr) {
        if (sprite(kv.second.charId)) return kv.second.charId;
    }
    return 0;
}

void AnimState::beginTick() {
    for (auto& kv : nestedFrames) kv.second++;
}

static void emitPlacement(const GfxPack& pack, const GfxPlacement& pl, const Movement& world,
                          const std::string& path, AnimState* st, int depth,
                          const std::string& parentName, std::vector<RenderLeaf>& out,
                          int recursion, int ownDepth) {
    if (!pl.visible) return;
    Movement child{pl.a, pl.b, pl.c, pl.d, pl.tx, pl.ty};
    Movement wm = world.mul(child);
    // 跳过判定伪装元件（bdmn/atm/chkm 等）：其本身不显示（原始 SWF 里通常是 span> (bbox) 不可见标记）
    // 实际判定框在战斗中由 C++ 内核的 hitAreas/bodyAreas 独立绘制调试层。
    if (!pl.name.empty()) {
        // 名字保留（用于面板 getChildByName 查找/调试）
    }
    const GfxShape* sh = pack.shape(pl.charId);
    if (sh) {
        // 四角世界坐标：以 shape bounds 计算 AABB 映射到屏幕（用线性矩阵四点变换，处理旋转）
        float tlx, tly, trx, try_, brx, bry, blx, bly;
        wm.apply(sh->bx, sh->by, tlx, tly);
        wm.apply(sh->bx + sh->bw, sh->by, trx, try_);
        wm.apply(sh->bx + sh->bw, sh->by + sh->bh, brx, bry);
        wm.apply(sh->bx, sh->by + sh->bh, blx, bly);
        RenderLeaf lf;
        lf.sprite = sh->tex;
        lf.charId = pl.charId;
        lf.x0 = tlx; lf.y0 = tly; lf.x1 = trx; lf.y1 = try_;
        lf.x2 = brx; lf.y2 = bry; lf.x3 = blx; lf.y3 = bly;
        lf.name = pl.name;
        lf.depth = pl.depth;
        lf.alpha = pl.alpha;
        lf.mr = pl.mr; lf.mg = pl.mg; lf.mb = pl.mb;
        // 由世界矩阵确定是否水平翻转：x 轴向量 (a,b) 的 x 分量符号
        float xAxisX = wm.a;
        float det = wm.a * wm.d - wm.b * wm.c;
        lf.scaleX = (wm.a < -1e-6f || det < 0) ? -1.0f : 1.0f;
        if (st) {
            // 若该放置是带父名的容器（如面板里 getChildByName 用），记录其世界位置
        }
        out.push_back(lf);
        return;
    }
    auto it = pack.bitmaps.find(pl.charId);
    if (it != pack.bitmaps.end()) {
        RenderLeaf lf;
        lf.sprite = it->second.tex;
        lf.charId = pl.charId;
        const GfxShape& bm = it->second;
        float x0, y0, x1, y1, x2, y2, x3, y3;
        wm.apply(bm.bx, bm.by, x0, y0);
        wm.apply(bm.bx + bm.bw, bm.by, x1, y1);
        wm.apply(bm.bx + bm.bw, bm.by + bm.bh, x2, y2);
        wm.apply(bm.bx, bm.by + bm.bh, x3, y3);
        lf.x0 = x0; lf.y0 = y0; lf.x1 = x1; lf.y1 = y1;
        lf.x2 = x2; lf.y2 = y2; lf.x3 = x3; lf.y3 = y3;
        lf.name = pl.name;
        lf.depth = pl.depth;
        lf.alpha = 1.0f;
        lf.scaleX = wm.a < 0 ? -1.0f : 1.0f;
        out.push_back(lf);
        return;
    }
    const GfxSprite* sp = pack.sprite(pl.charId);
    if (!sp) return;
    if (recursion > 10) return;
    std::string childPath = path + "/" + std::to_string(ownDepth) + "|" + std::to_string(pl.charId);
    int fr = 1;
    if (st) {
        auto f = st->nestedFrames.find(childPath);
        if (f != st->nestedFrames.end()) {
            fr = f->second;
            if (fr < 1 || fr > sp->frameCount) fr = 1;
            f->second = fr;
        } else {
            st->nestedFrames[childPath] = 1;  // 新出现的实例从第 1 帧开始
        }
    }
    int idx = fr - 1;
    if (idx < 0) idx = 0;
    if (idx >= (int)sp->frames.size()) idx = (int)sp->frames.size() - 1;
    if (idx < 0) return;
    const auto& disp = sp->frames[idx];
    // 深度升序（由底到顶）
    for (const auto& kv : disp) {
        emitPlacement(pack, kv.second, wm, childPath, st, kv.second.depth, pl.name, out, recursion + 1, kv.first);
    }
}

void collectLeaves(const GfxPack& pack, int charId, int frame1, const Movement& world,
                   const std::string& path, AnimState* st, int depth,
                   const std::string& parentName, std::vector<RenderLeaf>& out, int recursion) {
    const GfxSprite* sp = pack.sprite(charId);
    if (!sp) return;
    int idx = frame1 - 1;
    if (idx < 0) idx = 0;
    if (idx >= (int)sp->frames.size()) idx = (int)sp->frames.size() - 1;
    if (idx < 0) return;
    const auto& disp = sp->frames[idx];
    // 根深度遍历：也能处理 sprite 内直接包含 sprite/shape
    for (const auto& kv : disp) {
        // 只有根路径需要跟踪（顶层 mc 的放置以 depth 顺序）
        emitPlacement(pack, kv.second, world, path, st, depth, parentName, out, recursion, kv.first);
    }
}


std::vector<std::string> discoverMapPacks(const std::string& swfDirectory, const std::string& packDirectory) {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::vector<std::string> result;
    for (auto& entry : fs::directory_iterator(swfDirectory, ec)) {
        if (entry.path().extension() != ".swf") continue;
        auto pack = fs::path(packDirectory) / ("gfxpack_" + entry.path().stem().string() + ".json");
        if (fs::is_regular_file(pack, ec)) result.push_back(pack.generic_string());
    }
    std::sort(result.begin(), result.end());
    return result;
}

bool MapDef::build(const std::string& mapId, const std::string& mapName, const GfxPack* pack, MapDef& out) {
    out = MapDef{};
    out.id = mapId;
    out.name = mapName;
    out.gfx = pack;
    if (!pack || pack->topFrames.empty()) return false;
    const auto& fr = pack->topFrames[0];
    std::string bgName, mapNameS, frontName, frontFixName, floorName;
    int bgId = 0, mapId2 = 0, frontId = 0, frontFixId = 0, floorId = 0;
    Movement bgM, mapM, frontM, frontFixM, floorM;
    // 官方 MapMain.initlize：从 mapMc 的命名子对象读取标记，然后把这些标记从显示树移除
    for (const auto& kv : fr) {
        const GfxPlacement& pl = kv.second;
        Movement m{pl.a, pl.b, pl.c, pl.d, pl.tx, pl.ty};
        if (pl.name == "line_left") { out.rawLeft = pl.tx; out.hasMarkers = true; }
        else if (pl.name == "line_right") { out.rawRight = pl.tx; out.hasMarkers = true; }
        else if (pl.name == "line_bottom") { out.rawBottom = pl.ty; out.hasMarkers = true; }
        else if (pl.name == "line_player_bottom") { out.rawPlayerBottom = pl.ty; out.hasMarkers = true; }
        else if (pl.name == "p1") { out.rawP1x = pl.tx; out.rawP1y = pl.ty; }
        else if (pl.name == "p2") { out.rawP2x = pl.tx; out.rawP2y = pl.ty; }
        else if (pl.name == "floor") { floorId = pl.charId; floorM = m; }
        else if (pl.name == "bg") { bgId = pl.charId; bgM = m; out.hasBg = true; }
        else if (pl.name == "map") { mapId2 = pl.charId; mapM = m; out.hasMap = true; }
        else if (pl.name == "front") { frontId = pl.charId; frontM = m; out.hasFront = true; }
        else if (pl.name == "front_fix") { frontFixId = pl.charId; frontFixM = m; out.hasFrontFix = true; }
    }
    const double gameH = 600.0;
    // 官方 MapMain.initlize：bgLayer 不移动；map/front/front_fix y += offsetY；playerBottom/bottom/p1/p2 也 +offsetY
    out.offsetY = gameH - out.rawBottom;
    out.left = out.rawLeft;
    out.right = out.rawRight;
    out.bottom = out.rawBottom + out.offsetY;
    out.playerBottom = out.rawPlayerBottom + out.offsetY;
    out.p1x = out.rawP1x; out.p1y = out.rawP1y + out.offsetY;
    out.p2x = out.rawP2x; out.p2y = out.rawP2y + out.offsetY;
    out.bgSprite = bgId; out.bgLocal = bgM;
    out.mapSprite = mapId2; out.mapLocal = mapM;
    out.frontSprite = frontId; out.frontLocal = frontM;
    out.frontFixSprite = frontFixId; out.frontFixLocal = frontFixM;
    // offsetY 应用到图层：map/front/front_fix 的 local.ty += offsetY（bg 不变）
    out.mapLocal.ty += (float)out.offsetY;
    out.frontLocal.ty += (float)out.offsetY;
    out.frontFixLocal.ty += (float)out.offsetY;
    out.frontDefaultX = out.frontLocal.tx;
    out.frontDefaultY = out.frontLocal.ty;
    // 舞台宽度：mapLayer.width = sprite 首帧 bounds.w * |scaleX|（官方 getStageSize）
    if (const GfxSprite* ms = pack->sprite(mapId2)) {
        out.totalWidth = ms->boundsW * std::fabs(mapM.a);
    } else {
        out.totalWidth = out.right - out.left;
    }
    out.height = gameH;
    // 平台：官方 initFloor：遍历 floor 精灵的直接子元件，fv.xFrom=floormc.x+f.x, xTo=xFrom+f.width, y=floormc.y+f.y+offsetY
    if (floorId) {
        if (const GfxSprite* fs = pack->sprite(floorId)) {
            if (!fs->frames.empty()) {
                for (const auto& ckv : fs->frames[0]) {
                    const GfxPlacement& cp = ckv.second;
                    const GfxSprite* cs = pack->sprite(cp.charId);
                    double fw = 0;
                    if (cs) fw = cs->boundsW * std::fabs(cp.a);
                    else if (const GfxShape* sh = pack->shape(cp.charId)) fw = sh->bw * std::fabs(cp.a);
                    FloorDef fv;
                    fv.xFrom = floorM.tx + cp.tx;
                    fv.xTo = fv.xFrom + fw;
                    fv.y = floorM.ty + cp.ty + out.offsetY;
                    out.floors.push_back(fv);
                }
            }
        }
    }
    return out.hasMarkers || out.hasMap;
}

} // namespace bvn
