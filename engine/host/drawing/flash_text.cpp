#include "flash_canvas.hpp"
#include <dwrite_1.h>
#include "io/load_profile.hpp"
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <limits>

namespace bvn {
namespace {
std::wstring wide(const std::string& value) {
    if (value.empty() || value.size() > INT_MAX) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, value.data(), int(value.size()), nullptr, 0);
    std::wstring s(len, 0);
    MultiByteToWideChar(CP_UTF8, 0, value.data(), int(value.size()), s.data(), len);
    return s;
}
std::string utf8(const std::wstring& value) {
    if (value.empty() || value.size() > INT_MAX) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, value.data(), int(value.size()), nullptr, 0, nullptr, nullptr);
    std::string s(len, 0);
    WideCharToMultiByte(CP_UTF8, 0, value.data(), int(value.size()), s.data(), len, nullptr, nullptr);
    return s;
}
struct Format {
    std::wstring font = L"Microsoft YaHei";
    float size = 12, left = 0, right = 0, leading = 0, indent = 0, letterSpacing = 0;
    uint32_t argb = 0xff000000;
    bool bold = false, italic = false, underline = false, kerning = false;
    std::string align = "left";
    bool operator==(const Format& o) const {
        return font==o.font && size==o.size && left==o.left && right==o.right &&
               leading==o.leading && letterSpacing==o.letterSpacing && indent==o.indent && argb==o.argb && bold==o.bold &&
            italic==o.italic && underline==o.underline && kerning==o.kerning && align==o.align;
    }
};
struct Span { DWRITE_TEXT_RANGE range; Format style; };
bool present(uint64_t v) { return as3rt_tag_of(v) != 4 && as3rt_tag_of(v) != 5; }
void applyFormat(Format& f, uint64_t obj) {
    if (as3rt_tag_of(obj) != 7) return;
    auto property = [&](const char* name) { return as3rt_get_prop(obj, name); };
    auto number = [&](const char* name, float& field) {
        auto v = property(name);
        if (present(v) && std::isfinite(as3rt_to_number(v))) field = float(as3rt_to_number(v));
    };
    auto boolean = [&](const char* name, bool& field) {
        auto v = property(name);
        if (present(v)) field = as3rt_to_bool(v) != 0;
    };
    if (auto v = property("font"); present(v)) f.font = wide(as3rt_to_string(v));
    if (auto v = property("align"); present(v)) f.align = as3rt_to_string(v);
    if (auto v = property("color"); present(v)) f.argb = 0xff000000 | (uint32_t(as3rt_to_number(v)) & 0xffffff);
    number("size", f.size); number("leftMargin", f.left); number("rightMargin", f.right);
    number("leading", f.leading); number("indent", f.indent);
    number("letterSpacing", f.letterSpacing);
    f.size = std::clamp(f.size, 1.f, 1024.f);
    boolean("bold", f.bold); boolean("italic", f.italic); boolean("underline", f.underline);
    boolean("kerning", f.kerning);
}
uint64_t makeFormat(const Format& f) {
    uint64_t obj = as3rt_new_object("TextFormat");
    as3rt_set_prop(obj, "font", as3rt_make_string(utf8(f.font)));
    as3rt_set_prop(obj, "size", as3rt_double(f.size));
    as3rt_set_prop(obj, "color", as3rt_int(f.argb & 0xffffff));
    as3rt_set_prop(obj, "align", as3rt_make_string(f.align));
    as3rt_set_prop(obj, "bold", as3rt_boolv(f.bold));
    as3rt_set_prop(obj, "italic", as3rt_boolv(f.italic));
    as3rt_set_prop(obj, "underline", as3rt_boolv(f.underline));
    as3rt_set_prop(obj, "kerning", as3rt_boolv(f.kerning));
    as3rt_set_prop(obj, "leftMargin", as3rt_double(f.left));
    as3rt_set_prop(obj, "rightMargin", as3rt_double(f.right));
    as3rt_set_prop(obj, "leading", as3rt_double(f.leading));
    as3rt_set_prop(obj, "letterSpacing", as3rt_double(f.letterSpacing));
    as3rt_set_prop(obj, "indent", as3rt_double(f.indent));
    return obj;
}
std::wstring lower(std::wstring s) {
    for (auto& c : s) c = wchar_t(std::towlower(c));
    return s;
}
std::wstring attribute(const std::wstring& tag, const std::wstring& name) {
    auto s = lower(tag);
    auto i = s.find(L" " + name);
    if (i == s.npos) return {};
    i = s.find_first_not_of(L" \t", i + name.size() + 1);
    if (i == s.npos || s[i] != '=') return {};
    i = s.find_first_not_of(L" \t", i + 1);
    if (i == s.npos) return {};
    wchar_t quote = s[i];
    if (quote == '"' || quote == '\'') return tag.substr(i + 1, tag.find(quote, i + 1) - i - 1);
    return tag.substr(i, tag.find_first_of(L" \t", i) - i);
}
}

struct TextFieldState {
    const RtSwfTimeline* movie = nullptr;
    const RtText* fixed = nullptr;
    Format base, style;
    std::wstring value;
    std::string html;
    std::vector<Span> spans;
    bool multiline = false, wrap = false, border = false, background = false, password = false;
    uint32_t backgroundColor = 0xffffff, borderColor = 0;
    std::string autoSize = "none";
    RtBounds box{0, 0, 100, 100, true}, bounds;
    float width = 0, height = 0;
    unsigned lines = 1;
    ComPtr<IDWriteTextLayout> layout;
    std::shared_ptr<const Raster> cache;
    float deviceWidthScale=1;
    bool deviceInk=false;
    void invalidate() { bounds.valid = false; layout.Reset(); cache.reset(); }
    template<class T> void update(T& field, T next, bool paintOnly=false) {
        if (field==next) return;
        field=std::move(next);
        if (paintOnly) cache.reset();
        else invalidate();
    }
    void measure();
    void setHTML(DlNode& n, const std::string& text);
};

// Keep style boundaries in UTF-16 units, the index convention of both AS3 and DirectWrite.
void TextFieldState::setHTML(DlNode& n, const std::string& text) {
    invalidate();
    html = text; value.clear(); spans.clear(); style = base;
    std::wstring input = wide(text);
    std::vector<Format> stack;
    Format current = style;
    unsigned start = 0;
    auto flush = [&] {
        if (value.size() > start && !stack.empty()) spans.push_back({{start, UINT32(value.size() - start)}, current});
        start = UINT32(value.size());
    };
    for (size_t i = 0; i < input.size();) {
        if (input[i] == '<') {
            size_t end = input.find('>', i + 1);
            if (end == input.npos) { value.push_back(input[i++]); continue; }
            auto tag = input.substr(i + 1, end - i - 1);
            i = end + 1;
            bool close = !tag.empty() && tag.front() == '/';
            if (close) tag.erase(0, 1);
            auto name = lower(tag.substr(0, tag.find_first_of(L"/ \t")));
            if (name == L"br") value += L'\r';
            if (name == L"p" && !close) {
                if (!value.empty() && value.back() != '\r') value += L'\r';
                auto align = attribute(tag, L"align");
                if (!align.empty()) style.align = utf8(lower(align));
            }
            if (name != L"font" && name != L"b" && name != L"i" && name != L"u") continue;
            flush();
            if (close) {
                if (!stack.empty()) { current = stack.back(); stack.pop_back(); }
            } else {
                stack.push_back(current);
                if (name == L"font") {
                    auto face = attribute(tag, L"face"), color = attribute(tag, L"color"), size = attribute(tag, L"size");
                    if (!face.empty()) current.font = face;
                    if (!color.empty()) current.argb = 0xff000000 | wcstoul(color.c_str() + (color[0] == '#'), nullptr, 16);
                    if (!size.empty()) current.size = std::clamp(float(_wtoi(size.c_str())), 1.f, 1024.f);
                } else if (name == L"b") current.bold = true;
                else if (name == L"i") current.italic = true;
                else current.underline = true;
            }
        } else if (input[i] == '&') {
            auto end = input.find(';', i + 1);
            if (end == input.npos || end - i > 12) { value.push_back(input[i++]); continue; }
            auto e = input.substr(i + 1, end - i - 1);
            if (e == L"amp") value += L'&';
            else if (e == L"lt") value += L'<';
            else if (e == L"gt") value += L'>';
            else if (e == L"quot") value += L'"';
            else if (e == L"apos") value += L'\'';
            else if (e == L"nbsp") value += L'\xa0';
            else if (e.size() > 1 && e[0] == '#') {
                bool hex = e[1] == 'x' || e[1] == 'X';
                auto code = wcstoul(e.c_str() + (hex ? 2 : 1), nullptr, hex ? 16 : 10);
                if (code > 0xffff && code <= 0x10ffff) {
                    code -= 0x10000;
                    value += wchar_t(0xd800 + (code >> 10)); value += wchar_t(0xdc00 + (code & 1023));
                } else value += wchar_t(code <= 0xffff ? code : 0xfffd);
            } else value.append(input, i, end + 1 - i);
            i = end + 1;
        } else value += input[i++];
    }
    flush();
    n.text = utf8(value);
}

static const wchar_t* family(const Format& f) {
    if (f.font == L"_serif") return L"Times New Roman";
    if (f.font == L"_typewriter") return L"Courier New";
    if (f.font == L"_sans") return L"Arial";
    if (f.font.empty() || f.font[0] == '_') return L"Microsoft YaHei";
    return f.font.c_str();
}
void TextFieldState::measure() {
    if (bounds.valid) return;
    bounds = box;
    if (fixed) return;
    auto& ctx = drawingContext();
    width = height = 0; lines = 1;
    if (!ctx.write) return;
    ComPtr<IDWriteTextFormat> fmt;
    if (FAILED(ctx.write->CreateTextFormat(family(style), nullptr,
        style.bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
        style.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, style.size, L"zh-CN", &fmt))) return;
    fmt->SetWordWrapping(wrap && multiline ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    std::wstring s = value;
    if (password) s.assign(s.size(), L'*');
    // Each CR and LF advances one line in an AS3 device TextField.
    for (auto& c:s) if (c=='\r' || c=='\n') c=multiline ? '\n' : ' ';
    float margin = 4 + style.left + style.right + style.indent;
    float available = std::max(1.f, box.width() - margin);
    // Flash measures device fonts in logical pixels, independent of the
    // offscreen raster's supersampling. Natural DirectWrite line spacing adds
    // the font's external leading above the baseline, shifting CJK labels.
    if (FAILED(ctx.write->CreateGdiCompatibleTextLayout(s.data(), UINT32(s.size()), fmt.Get(),
            available, 1e6f, 1.f, nullptr, FALSE, &layout)) &&
        FAILED(ctx.write->CreateTextLayout(s.data(), UINT32(s.size()), fmt.Get(), available, 1e6f, &layout))) return;
    // Device fonts round advances in logical pixels. AS3 still reads
    // the original fractional spacing back from the TextFormat.
    ComPtr<IDWriteTextLayout1> spacing;
    auto advance=[&](const Format& f, DWRITE_TEXT_RANGE range) {
        if (!spacing && FAILED(layout.As(&spacing))) return;
        const float width=std::nearbyint(f.letterSpacing);
        spacing->SetCharacterSpacing(0,width<=-f.size ? 0 : width,0,range);
    };
    // The kerning flag round-trips even though the Windows AIR device
    // font path uses the same integer advances for both settings.
    if (ctx.deviceText) layout->SetTypography(ctx.deviceText.Get(),{0,UINT32(s.size())});
    if (style.letterSpacing) advance(style,{0,UINT32(s.size())});
    // Mixed HTML runs retain their individual DirectWrite decorations.
    // Plain device text uses the measured descent below.
    if (!spans.empty()) layout->SetUnderline(style.underline, {0, UINT32(s.size())});
    for (const auto& span : spans) {
        auto& f = span.style;
        layout->SetFontFamilyName(family(f), span.range);
        layout->SetFontSize(f.size, span.range);
        layout->SetFontStyle(f.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, span.range);
        layout->SetFontWeight(f.bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL, span.range);
        layout->SetUnderline(f.underline, span.range);
        if (style.letterSpacing || f.letterSpacing || spacing) advance(f,span.range);
    }
    DWRITE_TEXT_METRICS metrics{};
    layout->GetMetrics(&metrics);
    // After an emergency break inside a word, a continuation that fills
    // the field exactly needs a pixel of clearance before the next word.
    // A whole word ending at that same boundary still fits.
    // An indented first line releases the indent on continuation.
    if (wrap && multiline && !style.indent && style.align=="left" && metrics.width==available &&
        metrics.lineCount>1 && metrics.lineCount<=4096 && available>1) {
        std::vector<DWRITE_LINE_METRICS> rows(metrics.lineCount);
        UINT32 count=0;
        if (SUCCEEDED(layout->GetLineMetrics(rows.data(),metrics.lineCount,&count))) {
            UINT32 offset=0;
            for (UINT32 i=0;i+1<count;++i) {
                offset+=rows[i].length;
                if (rows[i].trailingWhitespaceLength || rows[i].newlineLength || offset>=s.size()) continue;
                auto next=s.find(L' ',offset);
                if (next==std::wstring::npos || next>=offset+rows[i+1].length) continue;
                DWRITE_HIT_TEST_METRICS hit{};
                float right=0,y=0;
                if (SUCCEEDED(layout->HitTestTextPosition(offset+rows[i+1].length-1,TRUE,&right,&y,&hit))
                        && right==available) {
                    layout->SetMaxWidth(available-1.f);
                    layout->GetMetrics(&metrics);
                    break;
                }
            }
        }
    }
    if (style.leading != 0 && metrics.lineCount) {
        std::vector<DWRITE_LINE_METRICS> rows(metrics.lineCount);
        UINT32 count = 0;
        if (SUCCEEDED(layout->GetLineMetrics(rows.data(), metrics.lineCount, &count)) && count) {
            layout->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM,
                std::max(1.f, rows.front().height + style.leading), rows.front().baseline);
            layout->GetMetrics(&metrics);
        }
    }
    if (std::getenv("BVN_TEXT_TRACE"))
        fprintf(stderr, "[text] id=%p text=%s box=%.1fx%.1f layout=%.1fx%.1f font=%s size=%.1f color=%08x align=%s\n",
            this, utf8(s).c_str(), box.width(), box.height(), metrics.width, metrics.height,
            utf8(style.font).c_str(), style.size, style.argb, style.align.c_str());
    width = style.align=="left" ? metrics.widthIncludingTrailingWhitespace : metrics.width;
    height = metrics.height; lines = metrics.lineCount;
    // AIR exposes a final empty line to scripts without adding to text
    // height. A single row keeps its line box, while multiple rows only
    // count leading between rows.
    if (s.empty()) height=0;
    else {
        unsigned occupied=metrics.lineCount;
        if (s.back()=='\n' && metrics.lineCount>1) {
            DWRITE_HIT_TEST_METRICS end{};
            float x=0,y=0;
            if (SUCCEEDED(layout->HitTestTextPosition(UINT32(s.size()),FALSE,&x,&y,&end))) {
                height=y;
                --occupied;
            }
        }
        if (occupied>1) height-=style.leading;
        height=std::max(0.f,height);
    }
    if (autoSize != "none") {
        if (!wrap) {
            float w = std::ceil(width + margin);
            if (autoSize == "center") bounds.xmin += (box.width() - w) * .5f;
            if (autoSize == "right") bounds.xmin = box.xmax - w;
            bounds.xmax = bounds.xmin + w;
            layout->SetMaxWidth(std::max(1.f, w - margin));
        }
        bounds.ymax = bounds.ymin + std::ceil(height + 4);
    }
    layout->SetTextAlignment(style.align == "right" ? DWRITE_TEXT_ALIGNMENT_TRAILING :
        style.align == "center" ? DWRITE_TEXT_ALIGNMENT_CENTER :
        style.align == "justify" ? DWRITE_TEXT_ALIGNMENT_JUSTIFIED : DWRITE_TEXT_ALIGNMENT_LEADING);
}

// Only queried for line measurements or underlined text. Do not allocate
// a row table for each ordinary label in the fighting HUD.
static std::vector<DWRITE_LINE_METRICS> lineRows(const TextFieldState& f) {
    if (!f.layout || !f.lines) return {};
    std::vector<DWRITE_LINE_METRICS> rows(f.lines);
    UINT32 count=0;
    if (FAILED(f.layout->GetLineMetrics(rows.data(),f.lines,&count))) return {};
    rows.resize(count);
    return rows;
}
struct LineBox { float x=0,width=0; };
static LineBox lineBox(const TextFieldState& f,UINT32 start,const DWRITE_LINE_METRICS& row) {
    UINT32 length=row.length-(f.style.align=="left" ? row.newlineLength : row.trailingWhitespaceLength);
    float a=0,b=0,y=0;
    DWRITE_HIT_TEST_METRICS hit{};
    f.layout->HitTestTextPosition(start,FALSE,&a,&y,&hit);
    if (length) f.layout->HitTestTextPosition(start+length-1,TRUE,&b,&y,&hit);
    else b=a;
    return {std::min(a,b),std::abs(b-a)};
}
static void underlineDeviceText(Canvas& canvas,const TextFieldState& f,ID2D1Brush* ink,float x,float top) {
    UINT32 start=0;
    for (auto& row:lineRows(f)) {
        auto box=lineBox(f,start,row);
        // The Windows AIR player draws a single device pixel halfway
        // down the descent, independent of the font's underscore glyph.
        float y=top+row.baseline+std::floor((row.height-row.baseline-f.style.leading)*.5f);
        if (box.width>0) canvas.target->FillRectangle({x+box.x,y,x+box.x+box.width,y+1},ink);
        top+=row.height;
        start+=row.length;
    }
}
#include "device_text.inl"

static void drawStatic(Canvas& canvas, const TextFieldState& field) {
    const auto& text = *field.fixed;
    const auto& m = text.matrix;
    auto point = [&](const RtTextGlyph& g, float scale, float dx, float dy) {
        float x = g.x + dx * scale, y = g.y + dy * scale;
        return D2D1::Point2F(m.a*x + m.c*y + m.tx, m.b*x + m.d*y + m.ty);
    };
    for (auto& g : text.glyphs) {
        auto it = field.movie->fonts.find(g.font);
        if (it == field.movie->fonts.end() || g.index >= it->second.outlines.size()) continue;
        auto& outline = it->second.outlines[g.index];
        if (outline.empty()) continue;
        float scale = g.size / it->second.unitsPerEm;
        ComPtr<ID2D1PathGeometry> path;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(drawingContext().d2d->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) continue;
        bool open = false;
        for (auto& edge : outline) {
            auto p = point(g, scale, edge.x, edge.y);
            if (edge.kind == RtGlyphEdge::Move || !open) {
                if (open) sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->BeginFigure(p, D2D1_FIGURE_BEGIN_FILLED);
                open = true;
            } else if (edge.kind == RtGlyphEdge::Line) sink->AddLine(p);
            else sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(point(g, scale, edge.cx, edge.cy), p));
        }
        if (open) sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        auto brush = canvas.brush(g.argb);
        if (SUCCEEDED(sink->Close()) && brush) canvas.target->FillGeometry(path.Get(), brush.Get());
    }
}

RtBounds textBounds(const DlNode& n) {
    n.textField->measure();
    return n.textField->bounds;
}
bool renderText(const DlNode& n, DlLeaf& leaf) {
    auto& f = *n.textField;
    if (!f.fixed && f.value.empty() && !f.background && !f.border) return false;
    LoadProfile timing;
    auto b = textBounds(n);
    // Border pixels include the right/bottom endpoints. Keep layout and
    // textWidth on the original box so this cannot change line breaks.
    if (!f.fixed && f.border) { ++b.xmax; ++b.ymax; }
    const bool upright=leaf.world.d==1 && !leaf.world.b && !leaf.world.c && leaf.world.a>0;
    const float horizontal=upright && !f.wrap && !f.fixed && !f.border && !f.background &&
        !b.xmin && b.width()*leaf.world.a<=2048 ? leaf.world.a : 1.f;
    if (f.deviceInk && f.deviceWidthScale!=horizontal) f.cache.reset();
    if (!f.cache) {
        auto area=b;
        area.xmax*=horizontal;
        f.cache=drawDevice(f,area,horizontal);
        f.deviceInk=bool(f.cache);
        f.deviceWidthScale=horizontal;
    }
    if (f.deviceInk && upright) {
        b.xmax*=horizontal;
        leaf.world.a=1;
        leaf.world.tx=std::floor(leaf.world.tx+.5f);
        leaf.world.ty=std::floor(leaf.world.ty+.5f);
    }
    if (!f.cache) {
        double measure=timing.lap();
        // Device font advances are GDI pixels. Only authored glyph outlines
        // use the supersampled canvas.
        Canvas canvas(b, f.fixed!=nullptr, Canvas::Use::Text);
        canvas.deviceInk=!f.fixed && !f.background && (f.style.argb>>24)==255;
        double setup=timing.lap();
        if (!canvas.target) return false;
        if (f.fixed) drawStatic(canvas, f);
        else {
            if (f.background) if (auto brush = canvas.brush(0xff000000 | f.backgroundColor))
                canvas.target->FillRectangle({b.xmin, b.ymin, b.xmax, b.ymax}, brush.Get());
            if (f.border) if (auto brush = canvas.brush(0xff000000 | f.borderColor))
                canvas.target->DrawRectangle({b.xmin+.5f,b.ymin+.5f,b.xmax-.5f,b.ymax-.5f}, brush.Get());
            auto ink = canvas.brush(f.style.argb);
            if (ink && f.layout) {
                for (auto& span : f.spans) if (auto brush = canvas.brush(span.style.argb))
                    f.layout->SetDrawingEffect(brush.Get(), span.range);
                // Right-aligned device text ends one logical pixel inside the
                // normal two-pixel gutter. Keep wrapping and textWidth unchanged.
                float x = b.xmin + 2 + f.style.left + f.style.indent;
                if (f.style.align == "right") x -= 1;
                canvas.target->DrawTextLayout({x, b.ymin + 2}, f.layout.Get(), ink.Get());
                if (f.style.underline && f.spans.empty())
                    underlineDeviceText(canvas,f,ink.Get(),x,b.ymin+2);
                for (auto& span : f.spans) f.layout->SetDrawingEffect(nullptr, span.range);
            }
        }
        double draw=timing.lap();
        f.cache = canvas.finish();
        double finish=timing.lap();
        if (timing.active && measure+setup+draw+finish>1.)
            printf("[text-draw] len=%zu size=%ux%u fixed=%d measure=%.3f setup=%.3f draw=%.3f finish=%.3f\n",
                   f.value.size(),canvas.width,canvas.height,int(bool(f.fixed)),measure,setup,draw,finish);
    }
    return placeRaster(leaf, b, f.cache);
}
static DlNode* fieldNode(uint64_t self) {
    auto* n = DisplayList::g_active ? DisplayList::g_active->node(self) : nullptr;
    return n && n->textField ? n : nullptr;
}

static void setPlainText(DlNode& n, const std::string& value) {
    auto& f = *n.textField;
    // Reassigning text must reset HTML spans and the current format even
    // when the visible string is unchanged. Preserve the raster only for a
    // genuine no-op after AS3 has converted the incoming value.
    if (n.text==value && f.html.empty() && f.spans.empty() && f.style==f.base) return;
    f.invalidate();
    n.text = value;
    f.value = wide(value);
    f.html.clear(); f.spans.clear();
    f.style = f.base;
}

void initTextField(DlNode& n, const RtSwfTimeline* movie, const RtText* def) {
    if (n.textField) return;
    n.textField = std::make_shared<TextFieldState>();
    auto& f = *n.textField;
    f.movie = movie;
    if (def && movie) {
        f.box = def->bounds;
        if (!def->editable) {
            f.fixed = def;
            for (const auto& glyph : def->glyphs) {
                auto it = movie->fonts.find(glyph.font);
                if (it != movie->fonts.end() && glyph.index < it->second.codes.size())
                    f.value.push_back(wchar_t(it->second.codes[glyph.index]));
            }
            n.text = utf8(f.value);
            as3rt_set_prop(n.atom, "text", as3rt_make_string(n.text));
            return;
        }
        auto font = movie->fonts.find(def->font);
        if (font != movie->fonts.end()) {
            f.base.font = wide(font->second.name);
            f.base.bold = font->second.bold; f.base.italic = font->second.italic;
        } else if (!def->fontClass.empty()) f.base.font = wide(def->fontClass);
        f.base.size = def->size; f.base.argb = def->argb;
        f.base.left = def->left; f.base.right = def->right;
        f.base.leading = def->leading; f.base.indent = def->indent;
        f.base.align = def->align == 1 ? "right" : def->align == 2 ? "center" : def->align == 3 ? "justify" : "left";
    }
    f.style = f.base;
    auto hook = [&](const char* name, void (*cb)(void*, uint64_t)) {
        as3rt_set_prop_hook(n.atom, name, cb, &f);
    };
    as3rt_set_prop_hook(n.atom, "text", +[](void* p, uint64_t v) {
        setPlainText(*static_cast<DlNode*>(p), as3rt_to_string(v));
    }, &n);
    as3rt_set_prop_hook(n.atom, "htmlText", +[](void* p, uint64_t v) {
        auto& node = *static_cast<DlNode*>(p);
        node.textField->setHTML(node, as3rt_to_string(v));
    }, &n);
    hook("width", +[](void* p, uint64_t v) {
        auto& f = *static_cast<TextFieldState*>(p);
        f.update(f.box.xmax, f.box.xmin + std::max(0.f, float(as3rt_to_number(v))));
    });
    hook("height", +[](void* p, uint64_t v) {
        auto& f = *static_cast<TextFieldState*>(p);
        f.update(f.box.ymax, f.box.ymin + std::max(0.f, float(as3rt_to_number(v))));
    });
    hook("defaultTextFormat", +[](void* p, uint64_t v) {
        auto& f = *static_cast<TextFieldState*>(p);
        applyFormat(f.base, v);
        if (f.value.empty()) f.update(f.style,f.base);
    });
    hook("textColor", +[](void* p, uint64_t v) {
        auto& f = *static_cast<TextFieldState*>(p);
        const uint32_t color = 0xff000000 | uint32_t(as3rt_to_number(v));
        f.base.argb = color;
        f.update(f.style.argb,color,true);
        for (auto& span : f.spans) f.update(span.style.argb,color,true);
    });
    hook("autoSize", +[](void* p, uint64_t v) {
        auto& f = *static_cast<TextFieldState*>(p);
        f.update(f.autoSize, as3rt_to_string(v));
    });
    hook("wordWrap", +[](void* p, uint64_t v) {
        auto& f = *static_cast<TextFieldState*>(p); f.update(f.wrap, as3rt_to_bool(v) != 0);
    });
    hook("multiline", +[](void* p, uint64_t v) {
        auto& f = *static_cast<TextFieldState*>(p); f.update(f.multiline, as3rt_to_bool(v) != 0);
    });
    hook("displayAsPassword", +[](void* p, uint64_t v) {
        auto& f = *static_cast<TextFieldState*>(p); f.update(f.password, as3rt_to_bool(v) != 0);
    });
    hook("background", +[](void* p, uint64_t v) {
        auto& f = *static_cast<TextFieldState*>(p); f.update(f.background, as3rt_to_bool(v) != 0, true);
    });
    hook("backgroundColor", +[](void* p, uint64_t v) {
        auto& f = *static_cast<TextFieldState*>(p); f.update(f.backgroundColor, uint32_t(as3rt_to_number(v)), true);
    });
    hook("border", +[](void* p, uint64_t v) {
        auto& f = *static_cast<TextFieldState*>(p); f.update(f.border, as3rt_to_bool(v) != 0, true);
    });
    hook("borderColor", +[](void* p, uint64_t v) {
        auto& f = *static_cast<TextFieldState*>(p); f.update(f.borderColor, uint32_t(as3rt_to_number(v)), true);
    });
    as3rt_set_prop(n.atom, "multiline", as3rt_boolv(def && def->multiline));
    as3rt_set_prop(n.atom, "wordWrap", as3rt_boolv(def && def->wordWrap));
    as3rt_set_prop(n.atom, "border", as3rt_boolv(def && def->border));
    as3rt_set_prop(n.atom, "background", as3rt_boolv(def && def->border));
    as3rt_set_prop(n.atom, "backgroundColor", as3rt_int(0xffffff));
    as3rt_set_prop(n.atom, "borderColor", as3rt_int(0));
    as3rt_set_prop(n.atom, "displayAsPassword", as3rt_boolv(def && def->password));
    as3rt_set_prop(n.atom, "maxChars", as3rt_int(def ? def->maxChars : 0));
    as3rt_set_prop(n.atom, "type", as3rt_make_string(def && !def->readOnly ? "input" : "dynamic"));
    as3rt_set_prop(n.atom, "autoSize", as3rt_make_string(def && def->autoSize ? f.base.align : "none"));
    as3rt_set_prop(n.atom, def && def->html ? "htmlText" : "text", as3rt_make_string(def ? def->initial : ""));
}

static uint64_t getLineMetrics(uint64_t self,int argc,uint64_t* args) {
    auto n=fieldNode(self);
    if (!n) return as3rt_null();
    auto& f=*n->textField;
    f.measure();
    auto rows=lineRows(f);
    double index=argc ? std::trunc(as3rt_to_number(args[0])) : 0;
    if (!(index>=0 && index<rows.size())) {
        as3rt_raise_error("RangeError","Error #2006: The supplied index is out of bounds.");
        return as3rt_undefined();
    }
    UINT32 start=0;
    for (size_t i=0;i<size_t(index);++i) start+=rows[i].length;
    const auto& row=rows[size_t(index)];
    auto box=lineBox(f,start,row);
    // Device metrics include the display-list origin. Do not include the
    // window presentation, side panels or the host's camera correction.
    auto world=DisplayList::g_active->worldTransform(self);
    double scale=std::hypot(world.a,world.b);
    if (!(scale>0)) scale=1;
    const bool upright=!f.fixed && world.a>0 && !world.b && !world.c && world.d==1;
    double x=world.tx+f.bounds.xmin+deviceLineX(f,box,start,upright && !f.wrap ? world.a : 1.f);
    // AIR stores inverse device scale as a single-precision twips
    // multiplier. TextLineMetrics exposes the unrounded values.
    const double twips=float(20./scale);
    auto pixels=[&](double value){ return as3rt_double(value*twips/20.); };
    return as3rt_instance_new(as3rt_class_get("TextLineMetrics"),{
        pixels(std::round(x)),pixels(box.width),pixels(row.height),pixels(row.baseline),
        pixels(row.height-row.baseline-f.style.leading),pixels(f.style.leading)});
}
static double measuredText(uint64_t self,bool width) {
    auto n=fieldNode(self);
    if (!n) return 0;
    auto& f=*n->textField;
    f.measure();
    double value=width ? f.width : f.height;
    if (f.fixed || f.wrap) return value;
    const auto& world=DisplayList::g_active->worldTransform(self);
    // Upright device fonts keep pixel advances under horizontal scaling.
    // textWidth/textHeight round their inverse-scaled extents to a twip.
    if (!world.b && !world.c && world.a>0 && world.a!=1 && world.d==1)
        return std::round(value*20./world.a)/20.;
    return value;
}
void installTextClasses(uint64_t global) {
    auto tf = as3rt_class_get("TextField");
    auto getter = [tf](const char* key, uint64_t (*cb)(uint64_t,int,uint64_t*)) {
        as3rt_class_add_getter(tf, key, as3rt_make_host_function(key, cb));
    };
    getter("width", DisplayList::hostGetWidth);
    getter("height", DisplayList::hostGetHeight);
    getter("transform", DisplayList::hostGetTransform);
    getter("text", +[](uint64_t self, int, uint64_t*) {
        auto n = fieldNode(self);
        return as3rt_make_string(n ? n->text : "");
    });
    getter("htmlText", +[](uint64_t self, int, uint64_t*) {
        auto n = fieldNode(self);
        return as3rt_make_string(n ? (n->textField->html.empty() ? n->text : n->textField->html) : "");
    });
    getter("length", +[](uint64_t self, int, uint64_t*) {
        auto n = fieldNode(self);
        return as3rt_int(n ? int(n->textField->value.size()) : 0);
    });
    getter("textColor", +[](uint64_t self, int, uint64_t*) {
        auto n = fieldNode(self);
        return as3rt_int(n ? n->textField->style.argb & 0xffffff : 0);
    });
    getter("defaultTextFormat", +[](uint64_t self, int, uint64_t*) {
        auto n = fieldNode(self);
        return n ? makeFormat(n->textField->base) : as3rt_null();
    });
    getter("textWidth", +[](uint64_t self, int, uint64_t*) {
        return as3rt_double(measuredText(self,true));
    });
    getter("textHeight", +[](uint64_t self, int, uint64_t*) {
        return as3rt_double(measuredText(self,false));
    });
    getter("numLines", +[](uint64_t self, int, uint64_t*) {
        auto n = fieldNode(self);
        if (n) n->textField->measure();
        return as3rt_int(n ? int(n->textField->lines) : 0);
    });
    as3rt_class_add_method(tf,"getLineMetrics",as3rt_make_host_function("getLineMetrics",getLineMetrics));
    as3rt_class_add_method(tf, "getTextFormat", as3rt_make_host_function("getTextFormat", +[](uint64_t self, int argc, uint64_t* a) {
        auto n = fieldNode(self);
        if (!n) return as3rt_null();
        auto& f = *n->textField;
        int i = argc ? int(as3rt_to_number(a[0])) : 0;
        for (auto it = f.spans.rbegin(); it != f.spans.rend(); ++it)
            if (i >= 0 && unsigned(i) - it->range.startPosition < it->range.length) return makeFormat(it->style);
        return makeFormat(f.style);
    }));
    as3rt_class_add_method(tf, "setTextFormat", as3rt_make_host_function("setTextFormat", +[](uint64_t self, int argc, uint64_t* a) {
        auto n = fieldNode(self);
        if (!n || !argc) return as3rt_undefined();
        auto& f = *n->textField;
        int start = argc > 1 ? std::max(0, int(as3rt_to_number(a[1]))) : 0;
        int end = argc > 2 ? int(as3rt_to_number(a[2])) : -1;
        if (end < 0 || end > int(f.value.size())) end = int(f.value.size());
        if (start == 0 && end == int(f.value.size())) {
            const auto previous = f.style;
            applyFormat(f.style, a[0]);
            if (f.spans.empty() && previous==f.style) return as3rt_undefined();
            for (auto& span : f.spans) applyFormat(span.style, a[0]);
        } else if (end > start) {
            Format format = f.style;
            applyFormat(format, a[0]);
            f.spans.push_back({{UINT32(start), UINT32(end - start)}, format});
        }
        f.invalidate();
        return as3rt_undefined();
    }));
    as3rt_class_add_method(tf, "appendText", as3rt_make_host_function("appendText", +[](uint64_t self, int argc, uint64_t* a) {
        auto n = fieldNode(self);
        if (n && argc) {
            auto& f = *n->textField;
            auto s = wide(as3rt_to_string(a[0]));
            f.spans.push_back({{UINT32(f.value.size()), UINT32(s.size())}, f.base});
            f.value += s; n->text = utf8(f.value); f.html.clear(); f.invalidate();
        }
        return as3rt_undefined();
    }));
    for (const char* type : {"TextFieldAutoSize", "TextFormatAlign"}) {
        auto cls = as3rt_class_get(type);
        if (as3rt_tag_of(cls) != 10) cls = as3rt_define_class(type, "Object", {});
        for (auto item : {"left","center","right","none","justify"}) {
            std::string key(item);
            for (auto& c : key) c = char(std::toupper(c));
            as3rt_set_prop(cls, key, as3rt_make_string(item));
        }
        as3rt_set_prop(global, type, cls);
        as3rt_set_prop(global, std::string("flash.text:") + type, cls);
        as3rt_set_package_class(std::string("flash.text.") + type, cls);
    }
}
} // namespace bvn
