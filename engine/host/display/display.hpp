// 完整 DisplayList / MovieClip 运行时（P0 #3）。
//   - 对象树：DisplayObject/Container 的 addChild/removeChild/addChildAt/getChildByName/getChildAt/numChildren/
//     setChildIndex/swapChildren；parent/root/stage 传播；ADDED_TO_STAGE / REMOVED_FROM_STAGE。
//   - MovieClip 时间轴：逐帧 PlaceObject2/3 语义（retain/create/update/replace/remove）、
//     currentFrame/totalFrames/currentLabel、play/stop/gotoAndStop/gotoAndPlay、addFrameScript（0-based 帧号）。
//   - 事件：addEventListener/removeEventListener（支持捕获+冒泡）、dispatchEvent、
//     ENTER_FRAME/FRAME_CONSTRUCTED/EXIT_FRAME 顺序（ENTER_FRAME → FRAME_CONSTRUCTED → 帧脚本 → EXIT_FRAME）。
//   - 渲染：collectLeaves 按父子矩阵/alpha 展开叶子，供 D3D11 渲染（与 GfxPack 纹理 charId 对应）。
//   - 每个实例独立时间轴；子对象保留实例（retain）而非重建。
#pragma once
#include <algorithm>
#include <array>
#include <optional>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <tuple>
#include <unordered_map>
#include <string>
#include <vector>

#include "bvn/as3rt.hpp"
#include "bvn/swf_timeline.hpp"
#include "bvn/swf_reader.hpp"
#include "bvn/gfx.hpp"
#include "render/raster.hpp"

namespace bvn {

struct TextFieldState;
struct GraphicsState;
struct ClipStencilCache;
struct MaskOverlap;
struct DisplayFilters;
enum class PointerAction { Move, Down, Up, Wheel, Leave, Cancel };

struct DlEvent {
    std::string type;
    uint64_t object = 0; // Preserve custom AS3 Event subclasses and their payload.
    uint64_t target = 0;
    uint64_t currentTarget = 0;
    int keyCode = 0;
    bool bubbles = false;
    bool stopped = false;
    bool stopImmediate = false;
    std::string text;
    int phase = 2;
    bool explicitDispatch = false;
    // Synthetic LoaderInfo error path, valid only during synchronous dispatch.
    const std::vector<uint64_t>* loaderPath = nullptr;
    int charCode=0;
    unsigned char keyLocation=0,keyModifiers=0;
};

struct DlListener {
    uint64_t id = 0;
    std::string type;                    // 事件类型（enterFrame/addedToStage/...）
    uint64_t fnAtom = 0;                 // AS3 函数 atom（0=host only）
    std::function<void(DlEvent&)> host;
    bool capture = false;
    bool removed = false;
    int ownerDomain = 0;                 // registering script, even on the shared Stage
    int priority = 0;                    // AS3 addEventListener(..., priority): 高优先级先触发，同优先级按注册顺序
};

// Most display objects have no frame callbacks. Store only registered
// entries, in frame order. A seek or a script may edit this list during
// delivery, so callers always pass the atom by value to runFrameScript.
class FrameScripts {
    using Entry=std::pair<int,uint64_t>;
    std::vector<Entry> entries_;
    static bool before(const Entry& e,int frame) { return e.first<frame; }
public:
    auto begin() const { return entries_.begin(); }
    auto end() const { return entries_.end(); }
    bool empty() const { return entries_.empty(); }
    size_t size() const { return entries_.size(); }
    auto find(int frame) const {
        auto it=std::lower_bound(begin(),end(),frame,before);
        return it!=end() && it->first==frame ? it : end();
    }
    void set(int frame,uint64_t fn) {
        if (empty() || entries_.back().first<frame) {
            if (fn) entries_.emplace_back(frame,fn);
            return;
        }
        auto it=std::lower_bound(entries_.begin(),entries_.end(),frame,before);
        if (it->first!=frame) {
            if (fn) entries_.emplace(it,frame,fn);
        } else if (fn) it->second=fn;
        else entries_.erase(it);
    }
};

struct DlNode {
    uint64_t atom = 0;                   // AS3 object atom (tag 7)
    std::string name;
    int kind = 0;                        // 0=DisplayObject,1=Sprite,2=MovieClip,3=Stage
    uint64_t parentAtom = 0;
    uint64_t bitmapData = 0;
    float bitmapWidth=0, bitmapHeight=0;
    bool isBitmap = false, bitmapSmooth = false;
    bool contactPlaceholder = false;
    // Raw bitmap placements still contribute to rendering and child indexes.
    enum class Leaf : uint8_t { None, Shape, Bitmap, RawBitmap };
    Leaf leaf = Leaf::None;
    bool originalBitmap = false; // No script has accessed/replaced bitmapData.
    bool originalShape = false;  // Reading Graphics alone keeps the SWF outline.
    bool drawn() const { return graphics && !originalShape; }
    enum class Snap : uint8_t { Auto, Always, Never } pixelSnap = Snap::Auto;
    // scaleX/Y and rotation setters rebuild the display matrix, while
    // transform.matrix, Matrix3D and SWF placements supply coefficients.
    enum class BasisSource : uint8_t { Matrix, Properties, Matrix3D, TimelineLeaf };
    BasisSource basisSource = BasisSource::Matrix;
    // Allocated only after a 3D property is assigned. Keep the live basis
    // apart from Euler angles: setting x must preserve arbitrary matrix data.
    struct PlaneCache;
    struct Spatial {
        mutable std::shared_ptr<PlaneCache> cache;
        std::array<double,16> local{};
        double z=0,scaleZ=1,rotationX=0,rotationY=0;
    };
    std::shared_ptr<Spatial> spatial;
    struct Lens { double cx=0,cy=0,focal=0; };
    std::shared_ptr<Lens> lens;
    bool actsAsMask = false;             // Both endpoints expose maskAtom, only one is the stencil.
    struct Basis { double a, b, c, d; };
    Basis localBasis() const;
    uint64_t transformAtom = 0;
    uint64_t stageAtom = 0;
    uint64_t rootAtom = 0;
    bool documentRoot = false;
    bool stageBestQuality = false;
    bool removing = false;
    bool visible = true;
    bool mouseEnabled = true, mouseChildren = true;
    bool buttonMode = false, useHandCursor = true;
    bool enabled = true, trackAsMenu = false;
    bool cacheRequested = false;
    int opaqueRGB = -1;
    // A script may take over the appearance of a placed instance. Its own
    // playhead and its parent's depth/removal tags still advance normally.
    bool scriptedAppearance = false;
    int8_t tabEnabled = -1;
    // Keep optional interactive properties out of the common per-frame data.
    struct OptionalFields {
        std::unordered_map<std::string,uint64_t> values;
        bool overridesGrid=false;
        RtBounds grid;
    };
    std::shared_ptr<OptionalFields> options;
    RtBounds scalingGrid() const {
        if (options && options->overridesGrid) return options->grid;
        return timeline ? timeline->scalingGrid : RtBounds{};
    }
    uint64_t hitArea = 0;
    double alpha = 1.0;
    double x = 0, y = 0, rot = 0, sx = 1, sy = 1;
    double skew = 0; // Y-axis rotation relative to the perpendicular to X, radians
    int placedAt = 0;
    int placementRatio = 0; // PlaceObject ratio is part of the identity on rewind
    int timelineDepth = 0;
    int clipDepth = 0;
    mutable std::shared_ptr<ClipStencilCache> clipStencil;
    mutable std::shared_ptr<MaskOverlap> maskOverlap;
    bool addedToStage = false;
    bool pendingPlacement = false;
    bool waitingForScript = false;
    bool unlistedChild = false; // parentAtom visible before insertion or during REMOVED
    // AS3-created symbols and loaded documents own a player clock even
    // while off stage. A timeline RemoveObject permanently ends that instance.
    bool playerClock = false;
    bool placementEnded = false;
    std::vector<DlListener> listeners;
    // 容器（Sprite/MovieClip/Stage）：按 AS3 child index（从 0）排序
    std::vector<uint64_t> children;
    // MovieClip：timeline + 帧状态
    const RtSpriteTimeline* timeline = nullptr;
    int symbol = 0;
    bool playing = true;
    // Automatic advancement starts before AS3 calls play(). The public
    // isPlaying flag reports an explicit play / gotoAndPlay request.
    bool explicitPlay = false;
    int currentFrame = 1;                // 1-based
    int displayedFrame = 0;
    std::shared_ptr<std::map<int,RtPlacement>> replayDepths; // off-stage rewind can diverge from the authored snapshot
    bool frameDirty = true;
    bool initialScriptDone = false;
    uint64_t seekTick = 0;
    uint64_t autoplayAfter = 0;
    bool frameChangedThisTick = false;   // 本 tick 是否切换到新帧（用于帧脚本只在新帧执行）
    bool scriptBranch = false;           // temporary mark used only while ordering callbacks
    // Eligibility for optional between-tick off-stage reachability checks.
    bool clockMissing = false;
    bool clockDormant = false;
    uint32_t clockCheck = 0;
    FrameScripts frameScripts; // frame (0-based per AS3 addFrameScript) -> fnAtom
    // 时间轴子对象：swfDepth -> child atom（保留已有对象，更新/替换/删除）
    std::optional<std::map<int, uint64_t>> tlChildren;   // SWF depth -> atom, zero once AS3 takes ownership
    // 图形资源（叶子 charId；0 = 容器）
    int charId = 0;
    int stageOwnerDomain = 0;             // direct Stage attachment, including new Sprite()
    uint64_t stageAttachment = 0;         // identifies this attachment, not the AS3 object
    int movieId = 0;                      // 所属已加载电影（多 SWF 资源字典隔离）
    std::string gfxpackId;                // 资源包 id（对应 data/gfxpack/gfxpack_<id>.json）
    // 文本字段
    std::string text;
    std::shared_ptr<TextFieldState> textField;
    std::shared_ptr<GraphicsState> graphics;
    // §9 渲染属性：ColorTransform（乘数/偏移）、混合模式、mask、scrollRect
    float ctMr = 1, ctMg = 1, ctMb = 1, ctMa = 1;
    float ctAr = 0, ctAg = 0, ctAb = 0, ctAa = 0;
    int blendMode = 0;                    // bvn::Blend
    uint64_t maskAtom = 0;               // Reciprocal DisplayObject.mask link, traced by the collector.
    uint64_t blendName = 0;
    // The property exposes whole pixels immediately. AS3 coordinate queries
    // see the scroll applied by the last render, expressed in local twips.
    bool scrollRectOn = false;
    mutable bool scrollApplied = false;
    bool scrollBranch = false;
    int32_t srX = 0, srY = 0, srW = 0, srH = 0;
    struct Viewport { int32_t dx=0, dy=0, width=0, height=0; };
    mutable Viewport viewport;
    int filterCount = 0;                  // filters 数组长度（渲染层可读）
    std::shared_ptr<DisplayFilters> filters;
    std::string filterSummary;           // 例如 "glow:0x00ff00:6" / "dropShadow" / "blur"
};

// 当前帧要展开的叶子（用于 D3D11 渲染/测试）
struct PlaneProjection;
struct WindowStencil {
    RtBounds area;
    std::shared_ptr<const Raster> pixels;
    // A single opaque unstroked contour can still use the movie's atlas.
    bool atlasCompatible=false;
    bool layered=false;
};
// Only carried from a final viewport traversal to the window renderer.
// Never stored on a Flash display object or in BitmapData.draw snapshots.
struct WindowLayer {
    uint64_t owner=0;
    int blend=0;
    float opacity=1;
    std::shared_ptr<const WindowStencil> stencil;
};

struct DlLeaf {
    std::shared_ptr<const PlaneProjection> projection;
    bool screenClip = false;
    enum class Sampling : uint8_t { Inherit, Point, Linear, VectorRect } sampling = Sampling::Inherit;
    std::shared_ptr<const RtColorMatrix> colorMatrix;
    std::shared_ptr<const Raster> raster;
    std::shared_ptr<const std::vector<uint8_t>> image;
    std::string imageKey;
    float imageWidth = 0, imageHeight = 0;
    float u0 = 0, v0 = 0, u1 = 1, v1 = 1;
    uint64_t shapeMask = 0;              // nearest single-shape mask for alpha sampling
    int maskMovieId = 0, maskSymbol = 0; // BitmapData snapshots no longer follow the source display object.
    // Immutable vector fill coverage. maskWorld maps its unit square
    // into the same space as world, including after BitmapData.draw.
    std::shared_ptr<const Raster> maskRaster;
    Movement maskWorld;
    int charId = 0;
    int movieId = 0;
    std::string gfxpackId;
    uint64_t owner = 0;
    Movement world;
    double alpha = 1.0;
    std::string name;
    int depth = 0;
    float ctMul[4] = {1, 1, 1, 1};
    float ctAdd[4] = {0, 0, 0, 0};
    int blendMode = 0;
    bool hasScrollRect = false;
    double srX = 0, srY = 0, srW = 0, srH = 0;
    bool postFilterColor = false;
    WindowLayer windowLayer;
    bool masked = false;                 // 位于某个 mask 之内（已按 mask 裁剪标记）
};

// DisplayList 引擎：Stage + 对象树 + 事件 + 时间轴推进。
class DisplayList {
    friend struct ObvnDisplayLifetime;
    unsigned dispatchDepth_ = 0;
public:
    DisplayList();
    ~DisplayList();
    // A single AIR application determines the playback rules of its
    // entire load graph. SWF header versions can vary within that graph.
    void setAirRuntime(const std::string& version);

    // 已加载电影注册（资源字典）：每个 Loader 加载的 SWF 一个 movieId
    struct MovieDef {
        int id = 0;
        int domainId = 0;
        std::string idStr, gfxpackId, swfSha;
        const RtSwfTimeline* timeline = nullptr;
        // An immutable texture/timeline cache may be shared by Loaders.
        // Active exports and progress through their tags belong to a load.
        std::vector<SwfSymbolClass> exports;
        size_t nextExport=0;
        std::unordered_map<int,uint64_t> activeSymbols;
        mutable std::unique_ptr<RtSpriteTimeline> rootTl;   // 顶层时间轴的根 SpriteTimeline（懒构造）
    };
    int addMovie(const std::string& idStr, const std::string& gfxpackId, const std::string& swfSha,
                 const RtSwfTimeline* timeline, int domainId = 0);
    // 顶层时间轴 → 根 SpriteTimeline（缓存于 MovieDef，供 doc-less / 纯资源 SWF 的根 MovieClip）
    const RtSpriteTimeline* rootTimeline(int movieId) const;
    const MovieDef* movie(int movieId) const;
    void registerExports(int id,const std::vector<SwfSymbolClass>& symbols);
    std::function<void(int,int,uint64_t)> onSymbolLink;
    std::function<void(const DlNode&,const RtSoundEvent&)> soundEvent;
    const std::vector<MovieDef>& movies() const { return movies_; }
    GfxPack* graphicsPack(const std::string& id);
    void cacheGraphics(GfxPack&& pack) {
        if (!pack.id.empty()) graphicsPacks_.try_emplace(pack.id,std::move(pack));
    }
    // BitmapData stores a snapshot of drawing commands in bitmap-local space.
    // Loaded images and copyPixels regions share the encoded texture.
    struct Surface {
        float width = 0, height = 0;
        std::vector<DlLeaf> layers;
        // Reading a pixel must not replace the resolution-independent layers
        // (in particular, supersampled TextFields) with a 1x raster.
        mutable std::shared_ptr<const Raster> readCache;
        bool transparent=true;
        // AIR exposes threshold's stored alpha to getPixel32 on an opaque
        // bitmap, while the composited image is fully opaque.
        bool rawAlpha=false;
    };
    // Some Flash APIs (such as DisplacementMapFilter.mapBitmap) return
    // distinct BitmapData objects sharing the original writable surface.
    // Keep those aliases separate from an ordinary BitmapData.clone().
    class SurfaceTable {
        std::map<uint64_t,Surface> entries;
        std::map<uint64_t,uint64_t> aliases;
        uint64_t owner(uint64_t key) const {
            auto i=aliases.find(key);
            return i==aliases.end() ? key : i->second;
        }
        // std::map keeps entry addresses stable on insertion. Pixel loops
        // normally alternate a small number of source and destination
        // bitmaps. Disposing an alias, sweep or erase can invalidate a hit.
        struct CachedSurface { uint64_t key=0; Surface* ptr=nullptr; };
        std::array<CachedSurface,8> recent{};
    public:
        Surface* lookup(uint64_t key) {
            auto& hit=recent[(key>>4)&7];
            if (hit.key==key && hit.ptr) return hit.ptr;
            auto i=entries.find(owner(key));
            if (i==entries.end()) return nullptr;
            hit={key,&i->second};
            return hit.ptr;
        }
        void alias(uint64_t key,uint64_t target) { recent={}; aliases[key]=owner(target); }
        template<typename Visit> void keys(Visit visit) const {
            for (const auto& item:entries) visit(item.first);
            for (const auto& item:aliases) visit(item.first);
        }
        template<typename Live> void sweep(Live live) {
            recent={};
            for (auto i=aliases.begin();i!=aliases.end();) {
                if (!live(i->first) || !entries.count(i->second)) i=aliases.erase(i);
                else ++i;
            }
        }
        auto begin() { return entries.begin(); }
        auto end() { return entries.end(); }
        auto begin() const { return entries.begin(); }
        auto end() const { return entries.end(); }
        auto find(uint64_t key) { return entries.find(owner(key)); }
        auto find(uint64_t key) const { return entries.find(owner(key)); }
        auto count(uint64_t key) const { return entries.count(owner(key)); }
        auto size() const { return entries.size(); }
        auto empty() const { return entries.empty(); }
        auto& operator[](uint64_t key) { return entries[owner(key)]; }
        auto& at(uint64_t key) { return entries.at(owner(key)); }
        const auto& at(uint64_t key) const { return entries.at(owner(key)); }
        auto erase(uint64_t key) { recent={}; return entries.erase(owner(key)); }
        auto erase(std::map<uint64_t,Surface>::iterator i) { recent={}; return entries.erase(i); }
        void clear() { recent={}; entries.clear(); aliases.clear(); }
    } surfaces;
    // Only retain the most recent right-hand operand of BitmapData.compare.
    Surface lastCompared;
    std::shared_ptr<const Raster> lastComparedPixels;
    // Non-owning hints. A display list never keeps a filtered sprite or
    // its input bitmap alive solely because it was seen in another clone.
    std::array<std::weak_ptr<DisplayFilters>,128> filteredSprites;
    void drawToSurface(uint64_t target, uint64_t source, const Movement& matrix);

    // 建立 Stage（AS3 Stage 对象 + host 方法）
    uint64_t initStage(int stageW = 1000, int stageH = 600);

    uint64_t makeSprite(const std::string& name = "");
    uint64_t makeMovieClip(const RtSpriteTimeline* tl, int symbol = 0, const std::string& name = "",
                           int movieId = 0);
    // 把已有 AS3 对象注册为显示对象（用于构造器已创建实例的绑定）
    uint64_t attachObject(uint64_t atom, int kind, const RtSpriteTimeline* tl = nullptr, int symbol = 0,
                          int movieId = 0);

    DlNode* node(uint64_t atom);
    const DlNode* node(uint64_t atom) const;

    // 容器操作
    bool addChild(uint64_t parentAtom, uint64_t childAtom);
    bool addChildAt(uint64_t parentAtom, uint64_t childAtom, int index);
    bool removeChild(uint64_t parentAtom, uint64_t childAtom);
    uint64_t removeChildAt(uint64_t parentAtom, int index);
    int childIndex(uint64_t parentAtom, uint64_t childAtom) const;
    int numChildren(uint64_t parentAtom) const;
    uint64_t getChildAt(uint64_t parentAtom, int index) const;
    uint64_t getChildByName(uint64_t parentAtom, const std::string& name) const;
    bool setChildIndex(uint64_t parentAtom, uint64_t childAtom, int index);
    bool swapChildren(uint64_t parentAtom, uint64_t a, uint64_t b);

    // MovieClip 操作
    void gotoAndStop(uint64_t atom, int frame, bool stop = true);
    void gotoAndPlay(uint64_t atom, int frame) { gotoAndStop(atom, frame, false); }
    void play(uint64_t atom);
    void stop(uint64_t atom);
    int currentFrame(uint64_t atom) const;
    int totalFrames(uint64_t atom) const;
    std::string currentLabel(uint64_t atom) const;
    void addFrameScript(uint64_t atom, int frame0, uint64_t fnAtom);
    void applyFirstFrame(uint64_t atom);
    void runInitialScript(uint64_t atom);
    int frameForLabel(const DlNode& n, const std::string& label) const;

    // 事件
    uint64_t addEventListener(uint64_t atom, const std::string& type, uint64_t fnAtom,
                              std::function<void(DlEvent&)> host = nullptr, bool capture = false,
                              int priority = 0);
    void removeEventListener(uint64_t atom, const std::string& type, uint64_t fnAtom, int capture=-1);
    bool hasEventListener(uint64_t atom, const std::string& type, bool includeAncestors = false) const;
    void dispatchEvent(uint64_t atom, DlEvent& ev);
    bool callAs3Listener(uint64_t fnAtom, DlEvent& ev, bool observe=false, int ownerDomain=0);
    void pointer(PointerAction action,double x,double y,int delta=0,unsigned modifiers=0);
    uint64_t pointerTarget(double x,double y) const;
    bool pointerLocal(uint64_t atom,double& x,double& y) const;
    bool handCursor() const;
    uint64_t objectsUnderPoint(uint64_t root,double stageX,double stageY);

    // 每帧推进：所有 MovieClip 子时间轴 → 应用时间轴帧 → ENTER_FRAME/FRAME_CONSTRUCTED/帧脚本/EXIT_FRAME。
    // 返回本帧执行的帧脚本数量。
    void beginFrame();
    // The startup and seek phases do not advance time or send ENTER_FRAME.
    int finishFrameScripts();
    void initializeScriptSymbol(uint64_t atom);
    void markDocument(uint64_t atom);
    // Stage.invalidate broadcasts RENDER once, after EXIT_FRAME. A redraw
    // request from updateAfterEvent is separate, with no timeline step.
    void invalidateStage() { if (!dispatchingRender_) invalidated_=true; }
    void requestRedraw() { redrawRequested_=true; }
    bool takeRedrawRequest() { bool value=redrawRequested_; redrawRequested_=false; return value; }
    int advanceFrame();
    int advanceFrame(const std::function<void()>& afterEnter);

    // 收集绘制叶子（遍历整个树，按父子顺序 + depth 顺序）
    void collectLeaves(std::vector<DlLeaf>& out) const;
    // Viewport is reserved for direct stage rendering. BitmapData.draw,
    // reusable command buffers and camera-space snapshots can see offstage.
    enum class DrawOrigin { Stage, BitmapData, Viewport, AlphaMask, LocalPlane };
    // Optional projection used for one on-screen pass. Script transforms,
    // scrollRect, BitmapData.draw and normal SWF playback remain independent.
    struct Presentation {
        uint64_t excluded=0,rootClip=0,cameraClip=0,backdrop=0,terrain=0;
        float left=0,right=800,terrainWidth=0;
        // Additional scroll in stage pixels for this window's fight layer.
        // Keep the movie's viewport and committed AS3 transforms intact.
        float closeUpScrollY=0;

        // Per-window overrides never change AS3 visibility, local bounds
        // or offscreen rendering. Reset the short lists on every tick.
        struct Inset {
            uint64_t atom=0;
            float x=0,y=0,w=0,h=0;
        };
        std::array<Inset,2> insets{};
        struct GroundShadow {float x,y,w,h,alpha;};
        std::array<GroundShadow,12> shadows{};
        unsigned shadowCount=0;
        bool nativeContacts=false;
        std::array<uint64_t,144> omit{}; // up to 128 legacy bitmap HUD fragments
        std::array<uint64_t,12> screenFills{};
        unsigned omitCount=0,fillCount=0;
        void beginFrame() { omitCount=fillCount=shadowCount=0; insets={}; nativeContacts=false; }
        void suppress(uint64_t id) { if (id && omitCount<omit.size()) omit[omitCount++]=id; }
        void cover(uint64_t id) { if (id && fillCount<screenFills.size()) screenFills[fillCount++]=id; }
        bool hidden(uint64_t id) const {
            for (unsigned i=0;i<omitCount;++i) if (id==omit[i]) return true;
            return false;
        }
        bool screenFill(uint64_t id) const {
            for (unsigned i=0;i<fillCount;++i) if (id==screenFills[i]) return true;
            return false;
        }
    };
    void collectForWindow(std::vector<DlLeaf>& out,const Presentation& view,bool cull) const;
    // Window input follows the presented controls. Movie geometry queries,
    // including hitTestPoint and offscreen copies, still see the whole tree.
    uint64_t windowTarget(double x,double y,const Presentation* view) const;
    void windowPointer(PointerAction action,double x,double y,int delta,unsigned modifiers,
                       const Presentation* view);
    void discardHiddenPress(const Presentation& view);
    Movement windowTransform(uint64_t atom,const Presentation& view) const;
    void collectLeavesRec(uint64_t atom, const Movement& parentWorld, double parentAlpha,
                          std::vector<DlLeaf>& out, int depthGuard, DrawOrigin origin = DrawOrigin::Stage,
                          bool parentMasked = false,
                          bool parentSR = false, double parentSrX = 0, double parentSrY = 0,
                          double parentSrW = 0, double parentSrH = 0,
                          float pctMr = 1, float pctMg = 1, float pctMb = 1, float pctMa = 1,
                          float pctAr = 0, float pctAg = 0, float pctAb = 0, float pctAa = 0,
                          int parentBlend = 0, uint64_t parentMask = 0) const;
    Movement worldTransform(uint64_t atom) const;
    RtBounds worldBounds(uint64_t atom) const;

    void bindHostMethods(uint64_t atom);
    void bindStageMethods(uint64_t stageAtom);
    void installPropHooks(uint64_t atom);

    // §八 #7：未捕获异常不得被吞掉 —— 记录 phase/对象/描述并通知宿主（onException 可设为致命错误处理器）
    struct RuntimeException {
        std::string phase;
        uint64_t value=0;
        std::string text;
        int movie=-1,symbol=-1,frame=-1,code=0;
        uint64_t occurrences=1;
    };
    std::vector<RuntimeException> exceptions;
    // Uncaught missing frame/scene errors abort that script only. AIR
    // continues the next player tick with the previous playhead intact.
    std::vector<RuntimeException> navigationErrors, scriptErrors;
    uint64_t navigationErrorCount=0, scriptErrorCount=0;
    std::function<void(const RuntimeException&)> onException;
    // Probes can capture one-frame script jumps that would disappear in
    // an end-of-tick sample. The arguments are the clip and 1-based frame.
    std::function<void(uint64_t,int)> onTimelineSeek;
    // Test observers may count uncaught callbacks before repeated messages
    // are coalesced. The node is valid only for the duration of this call.
    std::function<void(const char*,int,const DlNode*,int)> onCallbackError;
    void reportException(const char* phase, uint64_t e);
    uint64_t stage() const { return stage_; }
    int nodeCount() const { return (int)nodes_.size(); }
    int eventLog = 0;

    static DisplayList* g_active;
    static uint64_t hostAddChild(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostRemoveChild(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostGetChildByName(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostGetChildAt(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostNumChildren(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostGotoAndStop(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostGotoAndPlay(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostPlay(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostStop(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostNextFrame(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostPrevFrame(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostGetCurrentFrame(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostGetTotalFrames(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostGetCurrentFrameLabel(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostGetCurrentLabels(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostGetScenes(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostGetCurrentScene(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostNextScene(uint64_t self,int argc,uint64_t* argv);
    static uint64_t hostPrevScene(uint64_t self,int argc,uint64_t* argv);
    static bool hasCurrentLabel(uint64_t atom,const std::string& name);
    static uint64_t hostGetCurrentLabel(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostGetFramesLoaded(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostGetWidth(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostGetHeight(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostSetWidth(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostSetHeight(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostGetBounds(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostGetRect(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostHitTestObject(uint64_t self,int argc,uint64_t* argv);
    static uint64_t hostGetTransform(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostAddFrameScript(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostAddEventListener(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostRemoveEventListener(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostHasEventListener(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostWillTrigger(uint64_t self, int argc, uint64_t* argv);
    static uint64_t hostDispatchEvent(uint64_t self, int argc, uint64_t* argv);

private:
    struct BitmapPath;
    void collectNode(const BitmapPath* path, uint64_t atom,
                     const Movement& parentWorld, double parentAlpha,
                     std::vector<DlLeaf>& out, int depthGuard, DrawOrigin origin, bool parentMasked,
                     bool parentSR, double parentSrX, double parentSrY,
                     double parentSrW, double parentSrH,
                     float pctMr, float pctMg, float pctMb, float pctMa,
                     float pctAr, float pctAg, float pctAb, float pctAa, int parentBlend,
                     uint64_t parentMask,const Presentation* view) const;
    void applyTimelineFrame(DlNode& n, bool deferConstruction=false);
    // The visual depth exists during ENTER_FRAME, but the DisplayObject
    // becomes accessible to AS3 only when its placement is constructed.
    struct Placement { DlNode *parent, *child; uint64_t cls; bool bindName; };
    uint64_t nextInstance_=1;
    std::string instanceName() { return "instance"+std::to_string(nextInstance_++); }
    std::vector<Placement> placements_;
    std::vector<DlNode*> pendingScripts_;
    void queueFrameScript(DlNode& n);
    int runPendingScripts();
    std::vector<uint64_t> createdScripts_;
    void runCreatedScripts();
    void constructPlacements();
    void resumeClock(DlNode& n);
    void updateClock(DlNode& n);
    void ownClock(DlNode& n);
    void retirePlacement(DlNode& n);
    std::map<uint64_t,DlNode*> detached_;
    void broadcastFrame(const std::set<uint64_t>& targets,const char* type);
    bool dispatchingError_=false;
    bool notifyUncaughtError(uint64_t target,uint64_t error);
    void reportCallbackException(const char* context,uint64_t target,uint64_t error,int ownerDomain=0,int diagnosticCode=0);
    void linkExports(int id,int frame,uint64_t root);
    void runFrameScript(DlNode& n,uint64_t fn,const char* context);
    struct Seek { uint64_t atom; int frame; bool stop; };
    std::vector<Seek> activeScripts_;
    unsigned navigationDepth_=0;
    uint64_t makeChildForChar(DlNode& parent, const RtPlacement& placement, bool deferConstruction);
    void propagateAddedToStage(uint64_t atom, bool added);
    void dispatchSimple(uint64_t atom, const std::string& type);
    void updateContext(DlNode& n,uint64_t stage,uint64_t root);
    void dispatchLink(uint64_t atom,bool added);
    bool watchLinks_=false;

    uint64_t stage_ = 0;
    double pointerX_=0, pointerY_=0;
    uint64_t hover_=0, pressed_=0;
    uint64_t hostMethods_=0, leafMethods_=0;
    void bindDisplayMethods(uint64_t atom);
    void bindContainerMethods(uint64_t atom);
    uint64_t sceneLabels(const DlNode* n,int index);
    uint64_t sceneObject(const DlNode* n,int index);
    std::map<std::tuple<int,const RtSpriteTimeline*,int>,std::vector<uint64_t>> labelPrototypes_;
    // Rehashing nodes_ preserves element addresses. Keep only a bounded
    // subset of successful lookups, independent of the VM's handle high-water mark.
    static constexpr size_t nodeSlots = 4096;
    struct NodeIndex {
        const DlNode* recent[nodeSlots]{};
        // Stable addresses in insertion order avoid walking hash chains
        // across every old subtree when checking native owners.
        std::vector<DlNode*> all;
    };
    std::unique_ptr<NodeIndex> nodeCache_=std::make_unique<NodeIndex>();
    DlNode& ensureNode(uint64_t atom,bool reset=false);
    // Lazily populated by getObjectsUnderPoint. Keys are weak display IDs,
    // values are immutable placements from the current render interval.
    std::unordered_map<uint64_t, Movement> queryPlacements_;
    std::unordered_map<uint64_t, DlNode> nodes_;     // key = payload(atom)
    struct ListenerIndex {
        std::multimap<std::tuple<uint64_t,std::string,bool>,size_t> active;
        std::unordered_map<std::string,size_t> byType;
        void add(const DlListener& l,size_t i) {
            active.emplace(std::make_tuple(l.fnAtom,l.type,l.capture),i);
            ++byType[l.type];
        }
    };
    std::unordered_map<uint64_t,ListenerIndex> listenerIndexes_;
    ListenerIndex* listenerIndex(uint64_t atom,const std::vector<DlListener>& list);
    std::map<uint64_t, std::vector<DlListener>> extraListeners_;   // 非 DisplayObject 的 EventDispatcher 监听表（按 atom）
    std::set<uint64_t> frameTargets_, constructTargets_, exitTargets_;
    std::vector<uint64_t> renderTargets_;
    void renderTarget(uint64_t atom,bool enabled);
    bool invalidated_=false, dispatchingRender_=false, redrawRequested_=false;
    std::vector<DlNode*> timelines_; // stable addresses in nodes_
    uint64_t playbackVersion_ = UINT64_MAX;
    // Movie ids are one-based indices. Registration is append-only.
    std::vector<MovieDef> movies_;
    std::map<std::string, GfxPack> graphicsPacks_;
    uint64_t nextListenerId_ = 1;
    uint64_t frameCount_ = 0;
    bool framePrepared_ = false;
    bool advancing_ = false;
    uint64_t treeVersion_ = 0;
};

} // namespace bvn
