// C++ SWF 时间轴逐帧操作解析（PlaceObject2/3、RemoveObject/RemoveObject2、ShowFrame、FrameLabel）。
// 与 compiler/assets/swf_model.py 的解析语义一致，用于 DisplayList/MovieClip 运行时的逐帧 retain/create/update/replace/remove。
#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace bvn {

struct RtMatrix {
    float a = 1, b = 0, c = 0, d = 1, tx = 0, ty = 0;
};

struct RtBitmapFill {
    uint16_t bitmapId = 0; // zero when multiple styles share only the sampler
    bool smooth = false, clipped = false;
    RtMatrix matrix;
};

struct RtCxform {
    bool has = false;
    float mr = 1, mg = 1, mb = 1, ma = 1;      // multiply terms
    float ar = 0, ag = 0, ab = 0, aa = 0;      // add terms
};

using RtColorMatrix = std::array<float, 20>;
struct Raster;
// Runtime-only payload. A displacement map is an AS3 BitmapData, never
// an on-disk PlaceObject filter tag. The immutable view is shared until
// the source bitmap is modified.
struct DisplacementMap {
    enum Mode { Wrap, Clamp, Ignore, Color } mode=Wrap;
    uint64_t bitmap=0;
    std::shared_ptr<const Raster> image;
    int x=0,y=0;
    unsigned componentX=0,componentY=0;
    double scaleX=0,scaleY=0;
};
struct RtFilter {
    enum Type { DropShadow = 0, Blur = 1, Glow = 2, Bevel = 3, GradientGlow = 4,
                Convolution = 5, ColorMatrix = 6, GradientBevel = 7, Displacement = 8 } type = Blur;
    uint32_t rgb = 0;
    float alpha = 1, blurX = 0, blurY = 0, strength = 1, angle = 0, distance = 0;
    int quality = 1;
    bool inner = false, knockout = false, hideObject = false, full = false;
    RtColorMatrix matrix{};
    struct Stop { uint32_t color=0; float alpha=1; uint8_t ratio=0; };
    std::vector<Stop> stops;
    uint32_t highlightColor=0xffffff;
    float highlightAlpha=1;
    int matrixX=0, matrixY=0;
    float divisor=1, bias=0;
    bool preserveAlpha=true, clamp=true;
    std::vector<float> kernel;
    std::shared_ptr<DisplacementMap> displacement;
};
// Null means omitted. An explicit empty list clears the preceding keyframe.
using RtFilterList = std::shared_ptr<const std::vector<RtFilter>>;

// 一帧内对某个 depth 的最终状态（快照形式；同时保留移动/替换/删除的语义标记）
struct RtPlacement {
    int depth = 0;
    int charId = 0;
    bool hasChar = false;
    std::string name;
    bool hasName = false;
    RtMatrix matrix;
    bool hasMatrix = false;
    RtCxform ct;
    bool hasVisible = false;
    bool visible = true;
    bool hasCache = false, cacheAsBitmap = false;
    int blendMode = 0;
    int clipDepth = 0;
    int ratio = 0;
    int placedAt = 0; // start frame of this instance, even if the symbol is reused
    RtFilterList filters;
    bool image = false; // PlaceObject3 HasImage creates a script-visible Bitmap.
    int opaqueRGB = -1; // -1 is a transparent background, zero is opaque black.
};

enum class RtOpKind { Place, Update, Replace };

struct RtFrameOp {
    RtOpKind kind = RtOpKind::Place;
    int depth = 0;
    int charId = 0;
    bool hasChar = false;
    std::string name;
    bool hasName = false;
    RtMatrix matrix;
    bool hasMatrix = false;
    RtCxform ct;
    bool hasVisible = false;
    bool visible = true;
    bool hasCache = false, cacheAsBitmap = false;
    int blendMode = 0;
    int clipDepth = 0;
    int ratio = 0;
    bool hasBlend = false, hasClip = false, hasRatio = false;
    RtFilterList filters;
    bool image = false; // PlaceObject3 HasImage creates a script-visible Bitmap.
    bool hasBackground = false;
    int opaqueRGB = -1;
};

struct RtSoundData {
    int format = 2; // 0/3 = PCM, 2 = MP3
    int rate = 44100, channels = 2, bits = 16;
    uint32_t sampleCount = 0;
    int seekSamples = 0;
    std::vector<uint8_t> bytes;
};

struct RtSoundEnvelope {
    uint32_t position = 0; // 44.1 kHz units, independent of source rate
    float left = 1, right = 1;
};

struct RtSoundEvent {
    int id = 0;
    std::string className; // StartSound2
    bool stop = false, noMultiple = false;
    uint32_t inPoint = 0, outPoint = UINT32_MAX;
    uint32_t plays = 1;
    std::vector<RtSoundEnvelope> envelope;
};

struct RtFrame {
    int index = 0;                        // 1-based
    std::vector<RtFrameOp> ops;           // in order of appearance
    std::vector<int> removedDepths;       // RemoveObject2 / RemoveObject in this frame
    std::vector<std::string> labels;      // FrameLabel(s) on this frame
    std::vector<RtSoundEvent> sounds;      // one-shot events, never part of a snapshot
    std::map<int, RtPlacement> state;     // merged display list snapshot at end of frame (depth -> placement)
    bool hasSnapshot = false;             // empty snapshots are meaningful (all depths removed)
};

void applyPlacement(std::map<int, RtPlacement>& state, const RtFrameOp& op, int frame);

// Scene offsets and label table entries are zero-based in tag 86, but
// internally use the same absolute one-based indices as RtFrame. A tag 43
// on the frame is separate and drives MovieClip.currentFrameLabel.
struct RtSceneTable {
    struct Entry {int frame; std::string name;};
    std::vector<Entry> scenes;
    std::vector<Entry> labels;
};
// Pixel coordinates, decoded from twips in a SWF RECT.
struct RtBounds {
    float xmin = 0, ymin = 0, xmax = 0, ymax = 0;
    bool valid = false;
    float width() const { return xmax - xmin; }
    float height() const { return ymax - ymin; }
};

struct RtSpriteTimeline {
    int symbolId = 0;
    std::string cls;
    std::vector<RtFrame> frames;          // 1-based frame[0]
    std::map<std::string, int> labels;    // label -> frame (1-based)
    std::shared_ptr<const RtSceneTable> sceneData;
    // AIR reports the declared UI16 count to scripts even when there
    // are fewer or more ShowFrame records. Only seek by the latter.
    int declaredFrames = -1;
    int shownFrames = -1;
    RtBounds scalingGrid;
    int frameCount() const { return (int)frames.size(); }
    int reportedFrames() const { return declaredFrames<0 ? frameCount() : declaredFrames; }
    // End can carry a final display-list delta without committing a frame.
    // A seek may visit it but currentFrame never includes that extra slot.
    int committedFrames() const { return shownFrames<0 ? frameCount() : shownFrames; }
    int visibleFrame(int n) const { return shownFrames>=0 && n>shownFrames ? shownFrames : n; }
};

// Font glyph indices are local to their SWF. Static text stores advances and
// baselines explicitly, so it does not need the original font installed.
struct RtGlyphEdge {
    enum Kind { Move, Line, Curve } kind;
    float x, y, cx = 0, cy = 0;
};
struct RtStencilInfo {
    bool layered=false;       // StateNewStyles split the authored paints
    bool singleOpaque=false;  // a cached texture has the same coverage
};
struct RtFont {
    std::string name;
    bool bold = false, italic = false;
    float unitsPerEm = 1024;
    std::vector<std::vector<RtGlyphEdge>> outlines;
    std::vector<uint16_t> codes;
};
struct RtTextGlyph {
    unsigned index;
    int font;
    float x, y, size;
    uint32_t argb;
};
struct RtText {
    RtBounds bounds;
    RtMatrix matrix;
    std::vector<RtTextGlyph> glyphs;
    bool editable = false, html = false, multiline = false, wordWrap = false;
    bool autoSize = false, border = false, readOnly = false, password = false;
    std::string initial, fontClass;
    int font = 0, align = 0, maxChars = 0;
    float size = 12, left = 0, right = 0, indent = 0, leading = 0;
    uint32_t argb = 0xff000000;
};

struct RtMorph;
// The host can defer copying compressed bytes until its atlas has loaded.
// These ranges are relative to the supplied SWF body and never retain it.
struct RtBitmapRange {
    unsigned tag;
    size_t offset, length;
};
using RtBitmapIndex = std::map<int,RtBitmapRange>;
struct RtBitmapBytes {
    unsigned tag;
    std::shared_ptr<const std::vector<uint8_t>> bytes;
    mutable std::shared_ptr<const Raster> pixels;
};

struct RtSwfTimeline {
    int stageW = 0, stageH = 0;
    double frameRate = 30.0;
    int frameCount = 0;
    int declaredFrames = -1;
    int shownFrames = -1;
    std::vector<RtFrame> topFrames;       // top-level frames
    std::map<int, RtSpriteTimeline> sprites;
    std::map<int, RtFont> fonts;
    std::map<int, RtText> texts;
    std::map<int, std::shared_ptr<const RtMorph>> morphs;
    std::map<int, std::shared_ptr<const RtSoundData>> sounds;
    std::map<int, RtBounds> bitmapBounds;
    std::map<int,RtBitmapBytes> embeddedBitmaps;
    std::map<int,bool> bitmapAlpha;
    void retainBitmap(const std::vector<uint8_t>& body,int id,const RtBitmapRange& range);
    std::map<int, std::string> symbolClasses;
    // Standalone JPEG images exported as BitmapData symbols (DefineBits/DefineBitsJPEG2).
    std::map<int, std::shared_ptr<const std::vector<uint8_t>>> jpegImages;
    std::map<std::string, int> classToSymbol;
    std::map<std::string, int> topLabels;
    std::shared_ptr<const RtSceneTable> sceneData;
    std::map<std::string, int> topLabelScratch;
    // DefineShape4 supplies separate edge bounds for getRect. Store only
    // the exceptions so fill-only shapes share getBounds' ordinary entry.
    std::map<int, RtBounds> edgeBounds;
    std::map<int, RtBounds> shapeBounds;   // charId -> local bounds（DefineShape*）
    // Decode SHAPEWITHSTYLE only on demand. A valid stroke-only shape
    // returns an empty path, distinct from an unavailable mask.
    std::map<int, std::vector<uint8_t>> stencilShapes;
    bool stencilPath(int symbol, std::vector<RtGlyphEdge>& path, RtStencilInfo& info) const;
    std::vector<RtGlyphEdge> stencilPath(int symbol) const;
    std::map<int, RtBitmapFill> bitmapFills; // sampler for uniform bitmap fills
    std::map<int, RtBounds> spriteBounds;  // charId -> 首帧 AABB（DefineSprite 递归合并）
    bool ok = false;
    std::string error;
    // 取任意 charId（形状或精灵）的本地边界
    RtBounds boundsOf(int charId,int ratio=0,bool includeStroke=true) const;

    const RtSpriteTimeline* sprite(int id) const {
        auto it = sprites.find(id);
        return it == sprites.end() ? nullptr : &it->second;
    }
};

// 传入已解压的 SWF body（不含 8 字节头，同 compiler/assets/swf_model.py 的 walk 输入）。
bool parseSwfTimeline(const std::vector<uint8_t>& body, RtSwfTimeline& out, std::string* err = nullptr,
                      RtBitmapIndex* deferredImages = nullptr);
// Data-only SWF reader for the roster. Discards all executable tags,
// class linkage, audio and embedded files, also inside DefineSprite.
bool parsePreviewFrames(const std::vector<uint8_t>& body,RtSwfTimeline& out,RtBitmapIndex& images);
RtBounds jpegImageBounds(const uint8_t* bytes, size_t size);

} // namespace bvn
