// C++ SWF 时间轴逐帧操作解析实现。
#include "bvn/swf_timeline.hpp"
#include "bvn/swf_morph.hpp"
#include "bvn/swf_string.hpp"

#include <cstring>
#include <algorithm>

namespace bvn {
RtBounds RtSwfTimeline::boundsOf(int id,int ratio,bool includeStroke) const {
    if (!morphs.empty()) {
        auto it=morphs.find(id);
        if (it!=morphs.end()) return it->second->box(ratio,includeStroke);
    }
    if (!includeStroke) {
        auto it=edgeBounds.find(id);
        if (it!=edgeBounds.end()) return it->second;
    }
    auto si=spriteBounds.find(id);
    if (si!=spriteBounds.end()) return si->second;
    auto sh=shapeBounds.find(id);
    return sh!=shapeBounds.end() ? sh->second : RtBounds{};
}
namespace {

struct BitR {
    const uint8_t* d; size_t n; size_t bit = 0;
    BitR(const uint8_t* p, size_t len, size_t bytePos = 0) : d(p), n(len), bit(bytePos * 8) {}
    uint32_t bits(int c) {
        uint32_t v = 0;
        for (int i = 0; i < c; i++) {
            size_t bp = bit >> 3;
            uint8_t b = bp < n ? d[bp] : 0;
            v = (v << 1) | ((b >> (7 - (bit & 7))) & 1);
            bit++;
        }
        return v;
    }
    int32_t sbits(int c) {
        if (c == 0) return 0;
        uint32_t v = bits(c);
        if (c < 32 && (v & (1u << (c - 1)))) v |= ~((1u << c) - 1u);
        return (int32_t)v;
    }
    void align() { bit = (bit + 7) & ~(size_t)7; }
    size_t pos() const { return (bit + 7) >> 3; }
};

struct R {
    const uint8_t* d; size_t n, p = 0;
    R(const uint8_t* data, size_t len, size_t pos = 0) : d(data), n(len), p(pos) {}
    bool ok(size_t k) const { return p + k <= n; }
    uint8_t u8() { return p < n ? d[p++] : 0; }
    uint16_t u16() { uint16_t v = (p + 1 < n) ? (uint16_t)(d[p] | (d[p + 1] << 8)) : 0; p += 2; return v; }
    uint32_t u32() { uint32_t v = 0; if (p + 3 < n) memcpy(&v, d + p, 4); p += 4; return v; }
    std::string cstr() { return swfCString(d, n, p); }
    RtMatrix matrix() {
        if (p >= n) return {};
        BitR br(d + p, n - p, 0);
        RtMatrix m;
        if (br.bits(1)) {
            int nb = (int)br.bits(5);
            m.a = br.sbits(nb) / 65536.0f;
            m.d = br.sbits(nb) / 65536.0f;
        }
        if (br.bits(1)) {
            int nb = (int)br.bits(5);
            m.b = br.sbits(nb) / 65536.0f;
            m.c = br.sbits(nb) / 65536.0f;
        }
        int nb = (int)br.bits(5);
        m.tx = br.sbits(nb) / 20.0f;
        m.ty = br.sbits(nb) / 20.0f;
        br.align();
        p += br.pos();
        return m;
    }
    RtCxform cxform(bool withAlpha) {
        if (p >= n) return {};
        RtCxform c;
        BitR br(d + p, n - p, 0);
        bool hasAdd = br.bits(1) != 0;
        bool hasMul = br.bits(1) != 0;
        int nb = (int)br.bits(4);
        c.has = true;
        if (hasMul) {
            c.mr = br.sbits(nb) / 256.0f;
            c.mg = br.sbits(nb) / 256.0f;
            c.mb = br.sbits(nb) / 256.0f;
            if (withAlpha) c.ma = br.sbits(nb) / 256.0f;
        }
        if (hasAdd) {
            c.ar = br.sbits(nb) / 255.0f;
            c.ag = br.sbits(nb) / 255.0f;
            c.ab = br.sbits(nb) / 255.0f;
            if (withAlpha) c.aa = br.sbits(nb) / 255.0f;
        }
        br.align();
        p += br.pos();
        return c;
    }
    void skipRect() {
        BitR br(d + p, n - p, 0);
        int nb = (int)br.bits(5);
        br.sbits(nb); br.sbits(nb); br.sbits(nb); br.sbits(nb);
        br.align();
        p += br.pos();
    }
    // 读 SWF RECT（TWIPS）→ 像素边界；返回是否成功并推进 p
    RtBounds readRect() {
        RtBounds b;
        if (p >= n) return b;
        BitR br(d + p, n - p, 0);
        int nb = (int)br.bits(5);
        if (nb > 31) { p = n; return b; }
        b.xmin = br.sbits(nb) / 20.0f;
        b.xmax = br.sbits(nb) / 20.0f;
        b.ymin = br.sbits(nb) / 20.0f;
        b.ymax = br.sbits(nb) / 20.0f;
        br.align();
        p += br.pos();
        b.valid = true;
        return b;
    }
    RtFilterList readFilters() {
        if (p >= n) return {};
        auto filters = std::make_shared<std::vector<RtFilter>>();
        int cnt = u8();
        for (int i = 0; i < cnt; i++) {
            if (p >= n) return {};
            uint8_t fid = u8();
            auto fixed = [&] { return int32_t(u32()) / 65536.f; };
            auto rgba = [&](uint32_t& rgb,float& alpha) {
                uint32_t r=u8(),g=u8(),b=u8();
                rgb=(r<<16)|(g<<8)|b;
                alpha=u8()/255.f;
            };
            auto number = [&] {
                float value=0;
                memcpy(&value,d+p,sizeof(value));
                p+=sizeof(value);
                return value;
            };
            RtFilter f{};
            switch (fid) {
                case 0: case 2: {
                    if (n - p < (fid == 0 ? 23u : 15u)) { p = n; return {}; }
                    f.type = fid == 0 ? RtFilter::DropShadow : RtFilter::Glow;
                    rgba(f.rgb,f.alpha);
                    f.blurX = fixed(); f.blurY = fixed();
                    if (fid == 0) {
                        f.angle = fixed() * 57.295779513f;
                        f.distance = fixed();
                    }
                    f.strength = u16() / 256.f;
                    unsigned flags = u8();
                    f.inner = (flags & 128) != 0;
                    f.knockout = (flags & 64) != 0;
                    f.hideObject = (flags & 32) == 0;
                    f.quality = flags & 31;
                    filters->push_back(f);
                    break;
                }
                case 1:
                    if (n - p < 9) { p = n; return {}; }
                    f.type = RtFilter::Blur;
                    f.blurX = fixed(); f.blurY = fixed();
                    f.quality = u8() >> 3;
                    filters->push_back(f);
                    break;
                case 3: case 4: case 7: {
                    f.type=static_cast<RtFilter::Type>(fid);
                    if (fid==3) {
                        if (n-p<27) { p=n; return {}; }
                        rgba(f.rgb,f.alpha);
                        rgba(f.highlightColor,f.highlightAlpha);
                    } else {
                        if (p>=n) return {};
                        size_t count=u8();
                        if (n-p<19+5*count) { p=n; return {}; }
                        f.stops.resize(count);
                        for (auto& stop:f.stops) rgba(stop.color,stop.alpha);
                        for (auto& stop:f.stops) stop.ratio=u8();
                    }
                    f.blurX=fixed(); f.blurY=fixed();
                    f.angle=fixed()*57.295779513f;
                    f.distance=fixed();
                    f.strength=u16()/256.f;
                    auto flags=u8();
                    f.inner=(flags&128)!=0;
                    f.knockout=(flags&64)!=0;
                    f.hideObject=(flags&32)==0;
                    f.full=(flags&16)!=0;
                    f.quality=flags&15;
                    filters->push_back(std::move(f));
                    break;
                }
                case 5: {
                    if (n-p<2) { p=n; return {}; }
                    f.type=RtFilter::Convolution;
                    f.matrixX=u8(); f.matrixY=u8();
                    const size_t count=size_t(f.matrixX)*f.matrixY;
                    if (n-p<13+4*count) { p=n; return {}; }
                    f.divisor=number(); f.bias=number();
                    f.kernel.resize(count);
                    for (auto& k:f.kernel) k=number();
                    rgba(f.rgb,f.alpha);
                    auto flags=u8();
                    f.clamp=(flags&2)!=0;
                    f.preserveAlpha=(flags&1)!=0;
                    filters->push_back(std::move(f));
                    break;
                }
                case 6:
                    if (n - p < sizeof(f.matrix)) { p = n; return {}; }
                    f.type = RtFilter::ColorMatrix;
                    memcpy(f.matrix.data(), d+p, sizeof(f.matrix));
                    p += sizeof(f.matrix);
                    filters->push_back(f);
                    break;
                default: p = n; return {};
            }
            if (p > n) return {};
        }
        return filters;
    }
    void skipActionRecords() {
        while (p < n) {
            uint8_t code = u8();
            if (code == 0) return;
            uint16_t ln = u16();
            p += ln;
        }
    }
    void skipClipActions() {
        u16(); u32();
        while (p + 4 <= n) {
            uint32_t flags = u32();
            if (!flags) break;
            skipActionRecords();
        }
    }
    void skipCxformNoAlpha() { cxform(false); }
};

} // namespace

void applyPlacement(std::map<int, RtPlacement>& state, const RtFrameOp& op, int frame) {
    if (op.kind == RtOpKind::Place) {
        if (auto used=state.find(op.depth); used!=state.end() && used->second.hasChar) return;
        RtPlacement pl;
        pl.depth = op.depth;
        pl.charId = op.charId;
        pl.hasChar = op.hasChar;
        pl.image = op.image;
        pl.name = op.name;
        pl.hasName = op.hasName;
        pl.matrix = op.matrix;
        pl.hasMatrix = op.hasMatrix;
        pl.ct = op.ct;
        pl.hasVisible = op.hasVisible;
        pl.visible = op.visible;
        pl.hasCache = op.hasCache;
        pl.cacheAsBitmap = op.cacheAsBitmap;
        pl.opaqueRGB = op.opaqueRGB;
        pl.blendMode = op.blendMode;
        pl.clipDepth = op.clipDepth;
        pl.filters = op.filters;
        pl.ratio = op.ratio;
        pl.placedAt = frame;
        state[op.depth] = pl;
    } else {
        // Update / Replace：对已有 depth 合并字段（move）
        RtPlacement& pl = state[op.depth];
        pl.depth = op.depth;
        if (op.kind == RtOpKind::Replace && op.hasChar) {
            // PlaceObject2/3 with move+character = 替换 character（保留 depth）
            pl.charId = op.charId;
            pl.hasChar = true;
            pl.image = op.image;
            pl.placedAt = frame;
            pl.name.clear();
            pl.hasName = false;
        }
        if (op.hasName) {
            pl.name = op.name;
            pl.hasName = true;
        }
        if (op.hasMatrix) { pl.matrix = op.matrix; pl.hasMatrix = true; }
        if (op.ct.has) { pl.ct = op.ct; }
        if (op.hasVisible) { pl.visible = op.visible; pl.hasVisible = true; }
        if (op.hasCache) { pl.cacheAsBitmap=op.cacheAsBitmap; pl.hasCache=true; }
        if (op.hasBackground) pl.opaqueRGB=op.opaqueRGB;
        if (op.hasBlend || op.blendMode) pl.blendMode = op.blendMode;
        if (op.hasClip || op.clipDepth) pl.clipDepth = op.clipDepth;
        if (op.hasRatio) pl.ratio = op.ratio;
        if (op.filters) pl.filters = op.filters;
    }
}

namespace {
static void parsePlace2(const uint8_t* pay, size_t len, RtFrameOp& op) {
    R r(pay, len);
    uint8_t flags = r.u8();
    op.depth = r.u16();
    bool move = (flags & 0x01) != 0;
    bool hasCls = (flags & 0x02) != 0;
    bool hasM = (flags & 0x04) != 0;
    bool hasCx = (flags & 0x08) != 0;
    bool hasRatio = (flags & 0x10) != 0;
    bool hasName = (flags & 0x20) != 0;
    bool hasClip = (flags & 0x40) != 0;
    op.kind = move ? (hasCls ? RtOpKind::Replace : RtOpKind::Update) : RtOpKind::Place;
    if (hasCls) { op.charId = r.u16(); op.hasChar = true; }
    if (hasM) { op.matrix = r.matrix(); op.hasMatrix = true; }
    if (hasCx) { op.ct = r.cxform(true); }
    if (hasRatio) { op.hasRatio = true; op.ratio = r.u16(); }
    if (hasName) { op.name = r.cstr(); op.hasName = true; }
    if (hasClip) { op.hasClip = true; op.clipDepth = r.u16(); }
}

static void parsePlace3(const uint8_t* pay, size_t len, RtFrameOp& op) {
    if (len < 2) return;
    uint16_t flags = (uint16_t)((pay[0] << 8) | pay[1]);
    R r(pay, len, 2);
    bool hasClipActions = (flags & 0x8000) != 0;
    bool hasClip = (flags & 0x4000) != 0;
    bool hasName = (flags & 0x2000) != 0;
    bool hasRatio = (flags & 0x1000) != 0;
    bool hasCx = (flags & 0x0800) != 0;
    bool hasM = (flags & 0x0400) != 0;
    bool hasCls = (flags & 0x0200) != 0;
    bool hasOpaque = (flags & 0x0040) != 0;
    bool hasVisible = (flags & 0x0020) != 0;
    op.image = (flags & 0x0010) != 0;
    bool hasClassName = (flags & 0x0008) != 0;
    bool hasCacheBmp = (flags & 0x0004) != 0;
    bool hasBlend = (flags & 0x0002) != 0;
    bool hasFilter = (flags & 0x0001) != 0;
    op.depth = r.u16();
    bool move = (flags & 0x0100) != 0;
    op.kind = move ? (hasCls ? RtOpKind::Replace : RtOpKind::Update) : RtOpKind::Place;
    // Desktop AIR uses HasClassName for the optional string. HasImage
    // alone still starts with the binary character ID, even when its low
    // byte and a long MATRIX resemble a NUL-terminated string.
    if (hasClassName) r.cstr();
    if (hasCls) { op.charId = r.u16(); op.hasChar = true; }
    if (hasM) { op.matrix = r.matrix(); op.hasMatrix = true; }
    if (hasCx) { op.ct = r.cxform(true); }
    if (hasRatio) { op.hasRatio = true; op.ratio = r.u16(); }
    if (hasName) { op.name = r.cstr(); op.hasName = true; }
    if (hasClip) { op.hasClip = true; op.clipDepth = r.u16(); }
    if (hasFilter) op.filters = r.readFilters();
    if (hasBlend && r.p < r.n) { op.hasBlend = true; op.blendMode = r.u8(); }
    if (hasCacheBmp) { op.cacheAsBitmap = r.u8()!=0; op.hasCache = true; }
    if (hasVisible) { op.visible = r.u8() != 0; op.hasVisible = true; }
    if (hasOpaque) {
        // PlaceObject3 stores RGBA. AIR treats any nonzero alpha as opaque.
        const auto rgba=r.u32();
        op.hasBackground=true;
        op.opaqueRGB=rgba>>24 ? int(((rgba&255)<<16) | (rgba&0xff00) | ((rgba>>16)&255)) : -1;
    }
    if (hasClipActions) r.skipClipActions();
}

// Locate the JPEG frame header without decoding pixels on the AS3 thread.
static RtBounds jpegBounds(const uint8_t* p, size_t size) {
    // DefineBitsJPEG2/3/4 can also contain a complete PNG or GIF image.
    if (size>=24 && !std::memcmp(p,"\x89PNG\r\n\x1a\n",8) && !std::memcmp(p+12,"IHDR",4)) {
        auto be32=[](const uint8_t* q){return (uint32_t(q[0])<<24)|(q[1]<<16)|(q[2]<<8)|q[3];};
        auto w=be32(p+16),h=be32(p+20);
        return {0,0,float(w),float(h),w && h && w<=65535 && h<=65535};
    }
    if (size>=10 && (!std::memcmp(p,"GIF89a",6) || !std::memcmp(p,"GIF87a",6))) {
        auto w=p[6]|(p[7]<<8),h=p[8]|(p[9]<<8);
        return {0,0,float(w),float(h),w>0 && h>0};
    }
    if (size < 4 || p[0] != 0xff || p[1] != 0xd8) return {};
    size_t at = 2;
    while (at + 4 <= size && p[at] == 0xff) {
        while (at < size && p[at] == 0xff) ++at;
        if (at + 3 > size) break;
        int tag = p[at++];
        if (tag == 0xda || tag == 0xd9) break;
        size_t len = (p[at] << 8) | p[at + 1];
        if (len < 2 || len > size - at) break;
        if (tag >= 0xc0 && tag <= 0xc3 && len >= 8) {
            int h = (p[at + 3] << 8) | p[at + 4];
            int w = (p[at + 5] << 8) | p[at + 6];
            return {0, 0, float(w), float(h), w > 0 && h > 0};
        }
        at += len;
    }
    return {};
}

// Many tiled backgrounds use multiple bitmap styles, sometimes adding
// more via StateNewStyles. Use a shared sampler only for an unambiguous
// bitmap-only shape. Keep the fast path for ordinary single-image symbols.
static bool readBitmapStyles(R src, int code, RtBitmapFill& fill) {
    unsigned effective=0;
    while (src.ok(1)) {
        unsigned count=src.u8();
        if (count==255 && code!=2) count=src.u16();
        for (unsigned i=0; i<count; ++i) {
            if (!src.ok(4)) return false;
            const auto kind=src.u8();
            if (kind<0x40 || kind>0x43) return false;
            const auto id=src.u16();
            const auto matrix=src.matrix();
            if (!src.ok(0)) return false;
            if (id==0xffff) continue; // unused exporter placeholder
            if (!id || (effective && fill.smooth!=(kind<0x42))) return false;
            if (++effective==1) fill={id,kind<0x42,(kind&1)!=0,matrix};
        }
        if (effective<=1) return effective==1;
        if (!src.ok(2) || src.u8()!=0) return false; // no stroke styles
        BitR bits(src.d+src.p,src.n-src.p);
        const int fills=bits.bits(4), lines=bits.bits(4);
        for (;;) {
            if (bits.bit+6>bits.n*8) return false;
            if (bits.bits(1)) {
                const bool straight=bits.bits(1)!=0;
                const int n=bits.bits(4)+2;
                if (!straight) bits.bit+=4*n;
                else if (bits.bits(1)) bits.bit+=2*n;
                else bits.bit+=1+n; // vertical flag, then the single delta
                continue;
            }
            const auto flags=bits.bits(5);
            if (!flags) {
                fill={0,fill.smooth,false,{}}; // sampler metadata, no single source image
                return true;
            }
            if (flags&1) {
                const int n=bits.bits(5);
                bits.bit+=2*n;
            }
            if (flags&2) bits.bit+=fills;
            if (flags&4) bits.bit+=fills;
            if (flags&8) bits.bit+=lines;
            if (flags&16) {
                src.p+=bits.pos();
                break;
            }
        }
    }
    return false;
}

#include "swf_stencil.inl"

static std::vector<RtGlyphEdge> glyphOutline(const uint8_t* bytes, size_t length) {
    BitR bits(bytes, length);
    int fills = bits.bits(4), lines = bits.bits(4);
    std::vector<RtGlyphEdge> path;
    float x = 0, y = 0;
    while (bits.bit + 6 <= length * 8) {
        if (!bits.bits(1)) {
            int flags = bits.bits(5);
            if (!flags) return path;
            if (flags & 16) return {}; // Font SHAPE records cannot introduce new styles.
            if (flags & 1) {
                int n = bits.bits(5);
                x = float(bits.sbits(n)); y = float(bits.sbits(n));
                path.push_back({RtGlyphEdge::Move, x, y});
            }
            if (flags & 2) bits.bits(fills);
            if (flags & 4) bits.bits(fills);
            if (flags & 8) bits.bits(lines);
        } else {
            bool straight = bits.bits(1) != 0;
            int n = bits.bits(4) + 2;
            if (straight) {
                bool both = bits.bits(1) != 0;
                bool vertical = !both && bits.bits(1);
                if (!vertical) x += bits.sbits(n);
                if (both || vertical) y += bits.sbits(n);
                path.push_back({RtGlyphEdge::Line, x, y});
            } else {
                float cx = x + bits.sbits(n), cy = y + bits.sbits(n);
                x = cx + bits.sbits(n); y = cy + bits.sbits(n);
                path.push_back({RtGlyphEdge::Curve, x, y, cx, cy});
            }
        }
    }
    return {};
}

static void readFont(R r, int tag, RtSwfTimeline& out) {
    if (!r.ok(7)) return;
    int id = r.u16(), flags = r.u8();
    r.u8(); // language
    int len = r.u8();
    if (!r.ok(len + 2)) return;
    RtFont font;
    font.name.assign(reinterpret_cast<const char*>(r.d + r.p), len);
    if (!font.name.empty() && font.name.back() == '\0') font.name.pop_back();
    font.bold = (flags & 1) != 0; font.italic = (flags & 2) != 0;
    if (tag == 75) font.unitsPerEm *= 20;
    r.p += len;
    int count = r.u16();
    if (count) {
        bool wide = (flags & 8) != 0, unicode = (flags & 4) || tag == 75;
        size_t base = r.p;
        if (!r.ok((count + 1) * (wide ? 4 : 2))) return;
        auto offset = [&]() { return base + (wide ? r.u32() : r.u16()); };
        size_t start = offset();
        for (int i = 0; i < count; ++i) {
            size_t end = offset();
            if (end < start || end > r.n) return;
            font.outlines.push_back(glyphOutline(r.d + start, end - start));
            start = end;
        }
        r.p = start;
        if (!r.ok(count * (unicode ? 2 : 1))) return;
        for (int i = 0; i < count; ++i) font.codes.push_back(unicode ? r.u16() : r.u8());
    }
    out.fonts[id] = std::move(font);
}

static uint32_t readColor(R& r, bool alpha) {
    uint32_t red = r.u8(), green = r.u8(), blue = r.u8(), a = alpha ? r.u8() : 255;
    return (a << 24) | (red << 16) | (green << 8) | blue;
}

static void readText(R r, int tag, RtSwfTimeline& out) {
    if (!r.ok(5)) return;
    int id = r.u16();
    RtText t;
    t.bounds = r.readRect();
    if (!t.bounds.valid || !r.ok(2)) return;
    if (tag == 37) {
        int f = r.u8(), g = r.u8();
        t.editable = true;
        t.wordWrap = (f & 64) != 0; t.multiline = (f & 32) != 0;
        t.password = (f & 16) != 0; t.readOnly = (f & 8) != 0;
        t.autoSize = (g & 64) != 0; t.border = (g & 8) != 0; t.html = (g & 2) != 0;
        if (f & 1) t.font = r.u16();
        if (g & 128) t.fontClass = r.cstr();
        if (f & 1) t.size = r.u16() / 20.f;
        if (f & 4) t.argb = readColor(r, true);
        if (f & 2) t.maxChars = r.u16();
        if (g & 32) {
            t.align = r.u8();
            t.left = r.u16() / 20.f; t.right = r.u16() / 20.f;
            t.indent = r.u16() / 20.f; t.leading = int16_t(r.u16()) / 20.f;
        }
        r.cstr(); // variable name (AVM1)
        if (f & 128) t.initial = r.cstr();
    } else {
        t.matrix = r.matrix();
        if (!r.ok(2)) return;
        int glyphBits = r.u8(), advanceBits = r.u8();
        if (glyphBits > 32 || advanceBits > 32) return;
        RtTextGlyph glyph{0, 0, 0, 0, 12, 0xff000000};
        while (r.ok(1)) {
            auto flags = r.u8();
            if (!flags) break;
            if (!(flags & 128)) return;
            if (flags & 8) glyph.font = r.u16();
            if (flags & 4) glyph.argb = readColor(r, tag == 33);
            if (flags & 1) glyph.x = int16_t(r.u16()) / 20.f;
            if (flags & 2) glyph.y = int16_t(r.u16()) / 20.f;
            if (flags & 8) glyph.size = r.u16() / 20.f;
            int count = r.u8();
            if (!r.ok((count * (glyphBits + advanceBits) + 7) / 8) || t.glyphs.size() + count > 65536) return;
            BitR bits(r.d, r.n, r.p);
            for (int i = 0; i < count; ++i) {
                glyph.index = bits.bits(glyphBits);
                t.glyphs.push_back(glyph);
                glyph.x += bits.sbits(advanceBits) / 20.f;
            }
            r.p = bits.pos();
        }
    }
    if (r.p > r.n) return;
    out.shapeBounds[id] = t.bounds;
    out.texts[id] = std::move(t);
}

// 遍历标签流构建顶层帧和 sprite 时间轴
static void readSound(RtSwfTimeline& out, const uint8_t* data, size_t len) {
    R r(data,len);
    if (!r.ok(7)) return;
    int id = r.u16(), flags = r.u8();
    auto sound = std::make_shared<RtSoundData>();
    sound->format = flags >> 4;
    sound->rate = 44100 >> (3 - ((flags >> 2) & 3));
    sound->channels = 1 + (flags & 1);
    sound->bits = (flags & 2) ? 16 : 8;
    sound->sampleCount = r.u32();
    if (sound->format == 2) {
        if (!r.ok(2)) return;
        sound->seekSamples = int16_t(r.u16());
    }
    sound->bytes.assign(data + r.p, data + len);
    out.sounds[id] = std::move(sound);
}

static bool readSoundEvent(const uint8_t* data, size_t len, bool byClass, RtSoundEvent& e) {
    R r(data,len);
    if (byClass) e.className = r.cstr();
    else e.id = r.u16();
    if (!r.ok(1)) return false;
    auto flags = r.u8();
    e.stop = (flags & 32) != 0;
    e.noMultiple = (flags & 16) != 0;
    if (flags & 1) e.inPoint = r.u32();
    if (flags & 2) e.outPoint = r.u32();
    if (flags & 4) e.plays = std::max(1,int(r.u16()));
    if (flags & 8) {
        if (!r.ok(1)) return false;
        int count = r.u8();
        if (!r.ok(count*8)) return false;
        for (int i=0;i<count;++i) {
            RtSoundEnvelope point;
            point.position = r.u32();
            point.left = r.u16()/32768.f;
            point.right = r.u16()/32768.f;
            e.envelope.push_back(point);
        }
    }
    return r.p <= r.n;
}

static std::shared_ptr<RtSceneTable> sceneTable(R r) {
    // EncodedU32. A truncated or nonmonotone table cannot be used for
    // a scene search. Ordinary FrameLabel tags remain usable in that case.
    auto read=[&](uint32_t& value) {
        value=0;
        for (int shift=0;shift<=28;shift+=7) {
            if (!r.ok(1)) return false;
            uint32_t octet=r.u8();
            if (shift==28 && octet>15) return false;
            value|=(octet&127)<<shift;
            if (!(octet&128)) return true;
        }
        return false;
    };
    auto data=std::make_shared<RtSceneTable>();
    for (auto* entries:{&data->scenes,&data->labels}) {
        uint32_t count;
        if (!read(count) || count>(r.n-r.p)/2 || count>65535) return {};
        for (uint32_t i=0;i<count;++i) {
            uint32_t frame;
            if (!read(frame) || frame>=65535 || !r.ok(1)) return {};
            auto name=r.cstr();
            if (r.p>r.n) return {};
            int index=int(frame)+1;
            if (entries==&data->scenes &&
                ((!i && index!=1) || (i && index<=entries->back().frame))) return {};
            entries->push_back({index,std::move(name)});
        }
    }
    std::stable_sort(data->labels.begin(),data->labels.end(),[](const auto& a,const auto& b){
        return a.frame<b.frame;
    });
    return data;
}

struct PreviewBudget {
    size_t tags=440000, frames=98000, placements=260000;
    bool failed=false;
    static bool visual(int code) {
        switch (code) {
            case 0: case 1: case 43:                     // frames and labels
            case 4: case 5: case 26: case 28: case 70: case 94: // placement
            case 39: case 2: case 22: case 32: case 83: // sprite, shape
            case 6: case 20: case 21: case 35: case 36: case 90: // bitmap
                return true;
            default: return false;
        }
    }
};

struct Walker {
    PreviewBudget* preview=nullptr;
    RtSwfTimeline& out;
    int version = 0;
    // 按标签出现顺序排列的本帧待处理项（op 或 remove）。SWF 中 RemoveObject2 与 PlaceObject2 常常
    // 同帧、同 depth（先 remove 再 place 或反之），必须严格按标签顺序应用，否则新对象会被误删。
    struct PendingItem { int kind; RtFrameOp op; int depth; }; // kind: 0=op, 1=remove
    const std::vector<uint8_t>& body;
    RtBitmapIndex* deferredImages;
    Walker(RtSwfTimeline& o,int v,const std::vector<uint8_t>& b,RtBitmapIndex* images)
        : out(o), version(v), body(b), deferredImages(images) {}
    void embedded(int id,unsigned tag,const uint8_t* payload,size_t length) {
        RtBitmapRange range{tag,size_t(payload-body.data()),length};
        if (deferredImages) (*deferredImages)[id]=range;
        else out.retainBitmap(body,id,range);
    }

    void buildFrames(const uint8_t* data, size_t len, std::vector<RtFrame>& frames, RtSpriteTimeline* sprite,
                     std::vector<std::pair<int, int>>& symbolClassPairs) {
        R r(data, len);
        std::map<int, RtPlacement> state;
        int frameNo = 0;
        auto applyPending = [&](int frame) {
            for (auto& it : pending) {
                if (it.kind != 0) { state.erase(it.depth); continue; }
                auto& op=it.op;
                if (op.hasChar) {
                    auto placed=state.find(op.depth);
                    if (placed!=state.end() && placed->second.hasChar) {
                        // AIR DepthProbe: an occupied depth ignores a fresh
                        // Place. A move+character on a MovieClip preserves the
                        // object, name and playhead but applies its transform.
                        // Shape-to-shape replacements still change the drawing.
                        if (op.kind==RtOpKind::Place) { it.kind=2; continue; }
                        // The containing sprite is still being parsed, so it
                        // has not yet been inserted into out.sprites.
                        if (op.kind==RtOpKind::Replace && (out.sprites.count(placed->second.charId) ||
                            out.sprites.count(op.charId) || (sprite && op.charId==sprite->symbolId))) {
                            op.kind=RtOpKind::Update;
                            op.hasChar=op.hasName=false;
                            op.name.clear();
                        }
                    }
                }
                applyPlacement(state,op,frame);
            }
            pending.erase(std::remove_if(pending.begin(),pending.end(),
                          [](const PendingItem& item) {return item.kind==2;}), pending.end());
        };
        while (r.p + 2 <= r.n) {
            // Nested animation in a preview can advance at most 220 ticks.
            // Some effects pad the end with tens of thousands of blank cels.
            // Keep labelled body timelines seekable, bound anonymous loops.
            if (preview && sprite && frameNo>=240 && sprite->labels.empty()) return;
            uint16_t th = r.u16();
            int code = th >> 6;
            uint32_t ln = th & 0x3F;
            if (ln == 0x3F) { if (r.p + 4 > r.n) break; ln = r.u32(); }
            if (r.p + ln > r.n) break;
            const uint8_t* pay = r.d + r.p;
            size_t payLen = ln;
            r.p += ln;
            if (preview) {
                if (preview->failed || preview->tags==0 || pending.size()>4096 || state.size()>4096) {
                    preview->failed=true; return;
                }
                --preview->tags;
                if (!PreviewBudget::visual(code) || (code==39 && sprite)) continue;
                if (code==0 || code==1) {
                    const size_t copies=state.size()+pending.size();
                    if (!preview->frames || copies>preview->placements) {
                        preview->failed=true; return;
                    }
                    --preview->frames;
                    preview->placements-=copies;
                }
            }
            if (code == 0) {
                // End：若已有 pending 且尚未提交对应帧，先合并进当前帧
                if (!pending.empty() || !pendingLabels.empty() || !pendingSounds.empty()) {
                    applyPending(frameNo + 1);
                    if (frames.empty() || frames.back().index != frameNo + 1) {
                        frameNo++;
                        RtFrame fr; fr.index = frameNo; frames.push_back(std::move(fr));
                    }
                    RtFrame& fr = frames.back();
                    fr.sounds.swap(pendingSounds);
                    if (!preview) for (auto& it : pending) {
                        if (it.kind == 0) fr.ops.push_back(it.op);
                        else fr.removedDepths.push_back(it.depth);
                    }
                    for (auto& lb : pendingLabels) {
                        fr.labels.push_back(lb);
                        if (sprite != nullptr) sprite->labels[lb] = fr.index;
                        else out.topLabelScratch[lb] = fr.index;
                    }
                    fr.state = state;
                    fr.hasSnapshot = true;
                    pending.clear(); pendingLabels.clear();
                }
                break;
            }
            if (code == 1) { // ShowFrame
                if (sprite) ++sprite->shownFrames;
                else ++out.shownFrames;
                frameNo++;
                // 把本帧 pending 按标签顺序合并进持久 state（跨帧累积）→ 快照 state 才包含此前所有帧的放置
                applyPending(frameNo);
                RtFrame fr;
                fr.index = frameNo;
                fr.sounds.swap(pendingSounds);
                fr.state = state;
                fr.hasSnapshot = true;
                if (!preview) for (auto& it : pending) {
                    if (it.kind == 0) fr.ops.push_back(it.op);
                    else fr.removedDepths.push_back(it.depth);
                }
                for (auto& lb : pendingLabels) {
                    fr.labels.push_back(lb);
                    if (sprite != nullptr) sprite->labels[lb] = frameNo;
                    else out.topLabelScratch[lb] = frameNo;
                }
                frames.push_back(std::move(fr));
                pending.clear(); pendingLabels.clear();
            } else if (code == 14) { // DefineSound
                readSound(out, pay, payLen);
            } else if (code == 15 || code == 89) { // StartSound / StartSound2
                RtSoundEvent e;
                if (readSoundEvent(pay,payLen,code==89,e)) pendingSounds.push_back(std::move(e));
            } else if (code == 4 && payLen >= 5) {
                R sr(pay, payLen);
                RtFrameOp op;
                op.charId = sr.u16(); op.hasChar = true;
                op.depth = sr.u16();
                op.matrix = sr.matrix(); op.hasMatrix = true;
                if (sr.p < sr.n) op.ct = sr.cxform(false);
                pending.push_back(PendingItem{0, op, op.depth});
            } else if (code == 26 || code == 70 || code == 94) {
                RtFrameOp op;
                if (code == 26) parsePlace2(pay, payLen, op); else parsePlace3(pay, payLen, op);
                pending.push_back(PendingItem{0, op, op.depth});
            } else if (code == 28) { // RemoveObject2
                int depth = (payLen >= 2) ? (pay[0] | (pay[1] << 8)) : 0;
                pending.push_back(PendingItem{1, RtFrameOp{}, depth});
            } else if (code == 5) { // RemoveObject (v1)
                int depth = (payLen >= 4) ? (pay[2] | (pay[3] << 8)) : 0;
                pending.push_back(PendingItem{1, RtFrameOp{}, depth});
            } else if (code == 43) { // FrameLabel
                size_t labelAt = 0;
                pendingLabels.push_back(swfCString(pay, payLen, labelAt));
            } else if (code==78 && payLen>=3) { // DefineScalingGrid follows its sprite.
                R sr(pay,payLen);
                auto it=out.sprites.find(sr.u16());
                const auto grid=sr.readRect();
                if (it!=out.sprites.end() && sr.p<=sr.n && grid.width()>0 && grid.height()>0)
                    it->second.scalingGrid=grid;
            } else if (code==46 || code==84) {
                if (auto shape=readMorph(pay,payLen,code==84))
                    out.morphs[shape->id]=std::move(shape);
            } else if (code == 2 || code == 22 || code == 32 || code == 83) {
                // DefineShape/DefineShape2/3/4：payload = charId(u16) + RECT + ...
                if (payLen >= 3) {
                    int cid = pay[0] | (pay[1] << 8);
                    R sr(pay + 2, payLen - 2);
                    RtBounds b = sr.readRect();
                    if (b.valid) out.shapeBounds[cid] = b;
                    if (code==83) {
                        auto edge=sr.readRect();
                        if (edge.valid && (b.xmin!=edge.xmin || b.ymin!=edge.ymin ||
                            b.xmax!=edge.xmax || b.ymax!=edge.ymax)) out.edgeBounds[cid]=edge;
                        sr.u8();
                    }
                    RtBitmapFill fill;
                    if (readBitmapStyles(sr,code,fill)) out.bitmapFills[cid]=fill;
                    if (!preview) retainStencil(sr,code,cid,out);
                }
            } else if (code == 48 || code == 75) {
                readFont(R(pay, payLen), code, out);
            } else if (code == 11 || code == 33 || code == 37) {
                readText(R(pay, payLen), code, out);
            } else if ((code == 20 || code == 36) && payLen >= 7) {
                R sr(pay, payLen);
                int cid = sr.u16();
                sr.u8();
                float w = float(sr.u16()), h = float(sr.u16());
                if (w && h) {
                    out.bitmapBounds[cid] = out.shapeBounds[cid] = {0, 0, w, h, true};
                    out.bitmapAlpha[cid]=code==36;
                    embedded(cid,code,pay+2,payLen-2);
                }
            } else if ((code == 6 || code == 21 || code == 35 || code == 90) && payLen > 2) {
                // Some BVN libraries use tag 6 with empty JPEGTables and a full JPEG per symbol.
                const int cid = pay[0] | (pay[1] << 8);
                size_t offset = code == 35 ? 6 : code == 90 ? 8 : 2;
                if (payLen < offset + 4) continue;
                const uint8_t* start = pay + offset;
                if (start[0] == 0xff && start[1] == 0xd9) start += 2;
                RtBounds b = jpegBounds(start, pay + payLen - start);
                if (b.valid) {
                    out.bitmapBounds[cid] = out.shapeBounds[cid] = b;
                    out.bitmapAlpha[cid]=offset!=2 || start[0]!=0xff;
                    // Keep the alpha offset and the JPEG4 deblocking field.
                    if (offset==2) embedded(cid,code,start,size_t(pay+payLen-start));
                    else embedded(cid,code,pay+2,payLen-2);
                }
            } else if (code == 39) { // DefineSprite
                if (payLen >= 4) {
                    int cid = pay[0] | (pay[1] << 8);
                    uint16_t count = (uint16_t)(pay[2] | (pay[3] << 8));
                    RtSpriteTimeline sp;
                    sp.symbolId = cid;
                    sp.declaredFrames=count;
                    sp.shownFrames=0;
                    Walker sub(out, version,body,deferredImages);
                    sub.preview=preview;
                    sub.buildFrames(pay + 4, payLen - 4, sp.frames, &sp, symbolClassPairs);
                    if (sp.frames.empty()) { RtFrame fr; fr.index = 1; sp.frames.push_back(fr); }
                    out.sprites[cid] = std::move(sp);
                }
            } else if (code==86 && !sprite) { // DefineSceneAndFrameLabelData
                out.sceneData=sceneTable(R(pay,payLen));
            } else if (code == 76) { // SymbolClass
                R sr(pay, payLen);
                int n = sr.u16();
                for (int i = 0; i < n && sr.p + 2 <= sr.n; i++) {
                    int cid = sr.u16();
                    std::string nm = sr.cstr();
                    if (cid != 0 && !nm.empty()) symbolClassPairs.emplace_back(cid, 0), out.symbolClasses[cid] = nm;
                }
            } else if (code == 82) { // DoABC
                // 不在此处理
            }
            // 每次 ShowFrame 的 pending 已在上面 code==1 分支按序合并进 state 并提交帧。
        }
        // 剩余 pending（无 ShowFrame 结尾）
        if (!pending.empty() || !pendingLabels.empty() || !pendingSounds.empty()) {
            applyPending(std::max(1, frameNo));
            if (frames.empty()) {
                frameNo = 1;
                RtFrame fr; fr.index = 1; frames.push_back(std::move(fr));
            }
            RtFrame& fr = frames.back();
            fr.sounds.insert(fr.sounds.end(),pendingSounds.begin(),pendingSounds.end());
            if (!preview) for (auto& it : pending) {
                if (it.kind == 0) fr.ops.push_back(it.op);
                else fr.removedDepths.push_back(it.depth);
            }
            for (auto& lb : pendingLabels) {
                fr.labels.push_back(lb);
                if (sprite) sprite->labels[lb]=frameNo;
                else out.topLabelScratch[lb]=frameNo;
            }
            fr.state = state;
            fr.hasSnapshot = true;
        }
    }
    std::vector<PendingItem> pending;
    std::vector<std::string> pendingLabels;
    std::vector<RtSoundEvent> pendingSounds;
};

} // namespace

bool RtSwfTimeline::stencilPath(int symbol,std::vector<RtGlyphEdge>& path,RtStencilInfo& info) const {
    path.clear();
    info={};
    auto it=stencilShapes.find(symbol);
    return it!=stencilShapes.end() && readStencil(it->second,path,info);
}

std::vector<RtGlyphEdge> RtSwfTimeline::stencilPath(int symbol) const {
    std::vector<RtGlyphEdge> path;
    RtStencilInfo info;
    if (!stencilPath(symbol,path,info)) return {};
    return path;
}

RtBounds jpegImageBounds(const uint8_t* bytes, size_t size) {
    return jpegBounds(bytes, size);
}

void RtSwfTimeline::retainBitmap(const std::vector<uint8_t>& body,int id,const RtBitmapRange& range) {
    if (range.offset>body.size() || range.length>body.size()-range.offset) return;
    const auto* p=body.data()+range.offset;
    auto bytes=std::make_shared<std::vector<uint8_t>>(p,p+range.length);
    if (range.tag==6 || range.tag==21) jpegImages[id]=std::move(bytes);
    else embeddedBitmaps[id]={range.tag,std::move(bytes),{}};
}

static bool readTimeline(const std::vector<uint8_t>& body,RtSwfTimeline& out,std::string* err,
                         RtBitmapIndex* deferredImages,PreviewBudget* preview) {
    if (deferredImages) deferredImages->clear();
    out = RtSwfTimeline{};
    if (body.size() < 8) { if (err) *err = "body too small"; return false; }
    BitR br(body.data(), body.size());
    int nb = (int)br.bits(5);
    if (nb > 31) { if (err) *err = "bad rect"; return false; }
    float xmin = br.sbits(nb) / 20.0f, xmax = br.sbits(nb) / 20.0f;
    float ymin = br.sbits(nb) / 20.0f, ymax = br.sbits(nb) / 20.0f;
    br.align();
    out.stageW = (int)(xmax - xmin + 0.5f);
    out.stageH = (int)(ymax - ymin + 0.5f);
    size_t p = br.pos();
    if (p + 4 > body.size()) { if (err) *err = "header truncated"; return false; }
    uint16_t fr = (uint16_t)(body[p] | (body[p + 1] << 8));
    out.frameRate = (fr >> 8) + (fr & 0xFF) / 256.0;
    out.declaredFrames=int(body[p+2]) | (int(body[p+3])<<8);
    out.shownFrames=0;
    Walker w(out, 0,body,deferredImages);
    w.preview=preview;
    std::vector<std::pair<int, int>> symPairs;
    w.buildFrames(body.data() + p + 4, body.size() - p - 4, out.topFrames, nullptr, symPairs);
    if (preview && preview->failed) return false;
    out.frameCount = (int)out.topFrames.size();
    out.topLabels = out.topLabelScratch;
    if (out.sceneData) {
        const auto& entries=out.sceneData->scenes;
        if (!entries.empty() && entries.back().frame>out.frameCount) out.sceneData.reset();
        else {
            for (const auto& label:out.sceneData->labels)
                if (label.frame<=out.frameCount) out.topLabels.try_emplace(label.name,label.frame);
        }
    }
    for (const auto& [id, name] : out.symbolClasses) out.classToSymbol[name] = id;
    for (auto& kv : out.sprites) {
        auto ci = out.symbolClasses.find(kv.first);
        if (ci != out.symbolClasses.end()) kv.second.cls = ci->second;
    }
    // 精灵首帧 AABB：按帧 1 的 placement 合并（含矩阵平移/缩放，子精灵递归；用迭代上限防环）
    {
        // 先算形状级，再对精灵反复松弛直到稳定（深度有限）
        for (int pass = 0; pass < 8; pass++) {
            bool changed = false;
            for (auto& kv : out.sprites) {
                int cid = kv.first;
                RtSpriteTimeline& sp = kv.second;
                if (sp.frames.empty()) continue;
                RtBounds acc;
                for (auto& dkv : sp.frames[0].state) {
                    const RtPlacement& pl = dkv.second;
                    if (!pl.hasChar || !pl.visible) continue;
                    RtBounds cb = out.boundsOf(pl.charId,pl.ratio);
                    if (!cb.valid) continue;
                    // 应用 2x3 矩阵（a,b,c,d,tx,ty）到 4 角取 AABB
                    float xs[4] = {cb.xmin, cb.xmax, cb.xmin, cb.xmax};
                    float ys[4] = {cb.ymin, cb.ymin, cb.ymax, cb.ymax};
                    for (int k = 0; k < 4; k++) {
                        float x = (pl.hasMatrix ? (pl.matrix.a * xs[k] + pl.matrix.c * ys[k] + pl.matrix.tx) : xs[k]);
                        float y = (pl.hasMatrix ? (pl.matrix.b * xs[k] + pl.matrix.d * ys[k] + pl.matrix.ty) : ys[k]);
                        if (!acc.valid) { acc = RtBounds{x, y, x, y, true}; }
                        else {
                            if (x < acc.xmin) acc.xmin = x;
                            if (x > acc.xmax) acc.xmax = x;
                            if (y < acc.ymin) acc.ymin = y;
                            if (y > acc.ymax) acc.ymax = y;
                        }
                    }
                }
                if (acc.valid) {
                    auto it = out.spriteBounds.find(cid);
                    if (it == out.spriteBounds.end() || it->second.xmin != acc.xmin || it->second.xmax != acc.xmax ||
                        it->second.ymin != acc.ymin || it->second.ymax != acc.ymax) {
                        out.spriteBounds[cid] = acc;
                        changed = true;
                    }
                }
            }
            if (!changed) break;
        }
        // 顶层首帧 bounds（供无文档类/资源 SWF 根 MovieClip）
        if (!out.topFrames.empty()) {
            RtBounds acc;
            for (auto& dkv : out.topFrames[0].state) {
                const RtPlacement& pl = dkv.second;
                if (!pl.hasChar || !pl.visible) continue;
                RtBounds cb = out.boundsOf(pl.charId,pl.ratio);
                if (!cb.valid) continue;
                for (int k = 0; k < 4; k++) {
                    float xs[4] = {cb.xmin, cb.xmax, cb.xmin, cb.xmax};
                    float ys[4] = {cb.ymin, cb.ymin, cb.ymax, cb.ymax};
                    float x = (pl.hasMatrix ? (pl.matrix.a * xs[k] + pl.matrix.c * ys[k] + pl.matrix.tx) : xs[k]);
                    float y = (pl.hasMatrix ? (pl.matrix.b * xs[k] + pl.matrix.d * ys[k] + pl.matrix.ty) : ys[k]);
                    if (!acc.valid) acc = RtBounds{x, y, x, y, true};
                    else { if (x < acc.xmin) acc.xmin = x; if (x > acc.xmax) acc.xmax = x; if (y < acc.ymin) acc.ymin = y; if (y > acc.ymax) acc.ymax = y; }
                }
            }
            if (acc.valid) out.spriteBounds[0] = acc;
        }
    }
    out.ok = true;
    return true;
}
bool parseSwfTimeline(const std::vector<uint8_t>& body,RtSwfTimeline& out,std::string* err,
                      RtBitmapIndex* deferredImages) {
    return readTimeline(body,out,err,deferredImages,nullptr);
}
bool parsePreviewFrames(const std::vector<uint8_t>& body,RtSwfTimeline& out,RtBitmapIndex& images) {
    PreviewBudget budget;
    return readTimeline(body,out,nullptr,&images,&budget);
}


} // namespace bvn
