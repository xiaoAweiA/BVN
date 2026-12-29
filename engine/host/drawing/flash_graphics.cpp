#include "flash_canvas.hpp"
#include "flash/flash_quality.hpp"
#include "bvn/swf_morph.hpp"
#include "flash_pixels.hpp"
#include <algorithm>
#include <cmath>

namespace bvn {
namespace {
struct Paint {
    bool filled = false, radial = false;
    uint64_t bitmap=0;
    bool repeat=true,smooth=false,strokeFill=false,closeStroke=false;
    D2D1_EXTEND_MODE spread=D2D1_EXTEND_MODE_CLAMP;
    D2D1_GAMMA gamma=D2D1_GAMMA_2_2;
    float focus=0;
    float stroke = 0;
    uint32_t fill = 0, line = 0;
    ComPtr<ID2D1StrokeStyle> strokeStyle;
    std::vector<D2D1_GRADIENT_STOP> gradient;
    D2D1::Matrix3x2F transform = D2D1::Matrix3x2F::Identity();
};
struct Segment {
    enum Kind { Move, Line, Quad, Cubic } kind;
    D2D1_POINT_2F end, c1{}, c2{};
};
struct Primitive {
    enum Kind { Rect, RoundRect, Ellipse, Circle, Path } kind;
    RtBounds bounds;
    float rx, ry;
    Paint paint;
    std::vector<Segment> edges;
    ComPtr<ID2D1Geometry> outline;

    D2D1_ELLIPSE ellipse() const {
        return {{(bounds.xmin+bounds.xmax)*.5f, (bounds.ymin+bounds.ymax)*.5f},
                bounds.width()*.5f, bounds.height()*.5f};
    }
    D2D1_ROUNDED_RECT roundedRect() const {
        return {{bounds.xmin,bounds.ymin,bounds.xmax,bounds.ymax},rx,ry};
    }

    // Build on first bounds query or draw. A later lineTo can extend a
    // previously rendered path, so retain the commands as well as the raster.
    void buildPath() {
        if (outline || edges.empty()) return;
        auto& factory = drawingContext().d2d;
        ComPtr<ID2D1PathGeometry> geometry;
        ComPtr<ID2D1GeometrySink> sink;
        if (!factory || FAILED(factory->CreatePathGeometry(&geometry)) || FAILED(geometry->Open(&sink))) return;
        sink->SetFillMode(D2D1_FILL_MODE_ALTERNATE);
        bool started = false;
        D2D1_POINT_2F first{},last{};
        auto end=[&] {
            sink->EndFigure(paint.closeStroke && first.x==last.x && first.y==last.y
                ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
        };
        for (auto& edge : edges) {
            switch (edge.kind) {
            case Segment::Move:
                if (started) end();
                first=edge.end;
                sink->BeginFigure(edge.end, paint.filled ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
                started = true;
                break;
            case Segment::Line: sink->AddLine(edge.end); break;
            case Segment::Quad: sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(edge.c1, edge.end)); break;
            case Segment::Cubic: sink->AddBezier(D2D1::BezierSegment(edge.c1, edge.c2, edge.end)); break;
            }
            last=edge.end;
        }
        if (started) end();
        if (FAILED(sink->Close())) return;
        D2D1_RECT_F rect{};
        HRESULT hr = paint.stroke
            ? geometry->GetWidenedBounds(paint.stroke, paint.strokeStyle.Get(), nullptr, &rect)
            : geometry->GetBounds(nullptr, &rect);
        if (FAILED(hr) || rect.right <= rect.left || rect.bottom <= rect.top) return;
        bounds = {rect.left, rect.top, rect.right, rect.bottom, true};
        outline = std::move(geometry);
    }

    // The D2D fill bounds of an open, stroke-only path can be empty.
    // Measure script-visible edges independently of rasterization, including
    // zero-length lines. A curve may reach an extremum between its anchors.
    RtBounds scriptBox(bool stroke) const {
        RtBounds rect=bounds;
        if (kind==Path) {
            rect={};
            D2D1_POINT_2F p{};
            for (const auto& edge:edges) {
                const auto q=edge.end;
                if (edge.kind==Segment::Move) { p=q; continue; }
                if (!rect.valid) rect={p.x,p.y,p.x,p.y,true};
                auto axis=[&](double a,double b,double c,double d,float& lo,float& hi) {
                    auto add=[&](double value) {
                        lo=std::min(lo,float(value));
                        hi=std::max(hi,float(value));
                    };
                    add(a); add(d);
                    if (edge.kind==Segment::Quad) {
                        const double denom=(a-b)+(d-b);
                        if (!denom) return;
                        double t=(a-b)/denom,u=1-t;
                        if (t>0 && t<1) add(u*u*a+2*u*t*b+t*t*d);
                    } else if (edge.kind==Segment::Cubic) {
                        auto at=[&](double t) {
                            if (!(t>0 && t<1)) return;
                            double u=1-t;
                            add(u*u*u*a+3*u*u*t*b+3*u*t*t*c+t*t*t*d);
                        };
                        // B'(t)/3 = A*t*t + 2*B*t + C.
                        double A=(d-a)+3*(b-c), B=(a-b)+(c-b), C=b-a;
                        if (!A) { if (B) at(-C/(2*B)); return; }
                        double det=B*B-A*C;
                        if (det<0) return;
                        double root=-B-std::copysign(std::sqrt(det),B);
                        at(root/A);
                        if (root) at(C/root);
                    }
                };
                axis(p.x,edge.c1.x,edge.c2.x,q.x,rect.xmin,rect.xmax);
                axis(p.y,edge.c1.y,edge.c2.y,q.y,rect.ymin,rect.ymax);
                p=q;
            }
        }
        if (stroke && rect.valid) {
            float r=paint.stroke*.5f;
            rect.xmin-=r; rect.ymin-=r; rect.xmax+=r; rect.ymax+=r;
        }
        return rect;
    }

    RtBounds inkBounds() {
        if (kind == Path) {
            buildPath();
            return bounds; // GetWidenedBounds already includes caps and joins.
        }
        const float p = paint.stroke*.5f;
        return {bounds.xmin-p, bounds.ymin-p, bounds.xmax+p, bounds.ymax+p, bounds.valid};
    }

    // Rendering uses the fast primitive drawing calls. Create equivalent
    // geometry only when a pointer actually reaches the primitive's bounds.
    void buildOutline() {
        if (outline || kind == Path) return;
        auto& factory = drawingContext().d2d;
        if (!factory) return;
        if (kind == Ellipse || kind == Circle) {
            ComPtr<ID2D1EllipseGeometry> shape;
            if (SUCCEEDED(factory->CreateEllipseGeometry(ellipse(), &shape))) outline = std::move(shape);
        } else if (kind == Rect) {
            ComPtr<ID2D1RectangleGeometry> shape;
            if (SUCCEEDED(factory->CreateRectangleGeometry(roundedRect().rect, &shape))) outline = std::move(shape);
        } else {
            ComPtr<ID2D1RoundedRectangleGeometry> shape;
            if (SUCCEEDED(factory->CreateRoundedRectangleGeometry(roundedRect(), &shape))) outline = std::move(shape);
        }
    }
};
float number(uint64_t atom, float fallback = 0) {
    auto v = as3rt_to_number(atom);
    return std::isfinite(v) ? float(v) : fallback;
}
uint32_t color(uint64_t rgb, float alpha) {
    return (uint32_t(as3rt_to_number(rgb)) & 0xffffff) | (uint32_t(std::clamp(alpha, 0.f, 1.f) * 255 + .5f) << 24);
}
}

struct GraphicsState {
    std::shared_ptr<const RtMorph> morph;
    std::shared_ptr<const Raster> solid;
    uint32_t solidColor=0;
    int ratio=-1;
    uint64_t atom = 0;
    Paint paint;
    std::vector<Primitive> shapes;
    RtBounds bounds,edges,ink;
    std::shared_ptr<const Raster> cache,maskCache;
    RtBounds maskBounds;
    // A composite mask is held by its first contributing drawing. Weak
    // references ensure the cache never extends a child's display lifetime.
    struct MaskPart {
        std::weak_ptr<GraphicsState> graphic;
        uint64_t generation;
        Movement local;
    };
    uint64_t generation=0;
    std::vector<MaskPart> maskParts;
    D2D1_POINT_2F pen{};
    bool pathOpen = false, moved = false;

    // Preserve raster identity across frames. BitmapData writes use copy on
    // write, so a replacement snapshot invalidates the drawing exactly once.
    std::map<uint64_t,std::shared_ptr<const Raster>> images;
    void track() {
        if (paint.bitmap) images.try_emplace(paint.bitmap);
    }
    void refresh() {
        auto dl=DisplayList::g_active;
        if (!dl) return;
        for (auto& [atom,prev]:images) {
            auto i=dl->surfaces.find(atom);
            auto current=i==dl->surfaces.end() || i->second.width<=0 || i->second.height<=0 ?
                nullptr : bitmapSnapshot(i->second);
            if (current!=prev) {
                prev=std::move(current);
                cache.reset();
            }
        }
    }
    void invalidate() { bounds = {}; edges={}; ink={}; cache.reset(); maskCache.reset(); maskParts.clear(); ++generation; }

    RtBounds measure(bool script=false,bool includeStroke=true) {
        auto& box=script ? (includeStroke ? ink : edges) : bounds;
        if (box.valid) return box;
        for (auto& shape : shapes) {
            auto b = script ? shape.scriptBox(includeStroke) : shape.inkBounds();
            if (!b.valid) continue;
            if (!box.valid) box = b;
            else {
                box.xmin = std::min(box.xmin, b.xmin); box.ymin = std::min(box.ymin, b.ymin);
                box.xmax = std::max(box.xmax, b.xmax); box.ymax = std::max(box.ymax, b.ymax);
            }
        }
        return box;
    }
};
#include "flash_morph.inl"
#include "flash_stencil.inl"

static GraphicsState* state(uint64_t self,bool writing=true) {
    auto dl = DisplayList::g_active;
    auto node = dl ? dl->node(as3rt_get_own_prop(self, "__owner")) : nullptr;
    if (node && writing) node->originalShape=false;
    return node ? node->graphics.get() : nullptr;
}
static uint64_t getGraphics(uint64_t self, int, uint64_t*) {
    auto dl = DisplayList::g_active;
    auto n = dl ? dl->node(self) : nullptr;
    if (!n) return as3rt_undefined();
    if (!n->graphics) {
        n->graphics = std::make_shared<GraphicsState>();
        auto obj = n->graphics->atom = as3rt_new_object("Graphics");
        as3rt_copy_class_methods(obj, as3rt_class_get("Graphics"));
        as3rt_set_prop(obj, "__owner", self);
    }
    return n->graphics->atom;
}
template<Segment::Kind K>
static uint64_t pathCommand(uint64_t self, int argc, uint64_t* args) {
    auto s = state(self);
    constexpr int n = K == Segment::Cubic ? 6 : K == Segment::Quad ? 4 : 2;
    if (!s || argc < n) return as3rt_undefined();
    auto start = s->pen;
    s->pen = {number(args[n-2]), number(args[n-1])};
    if (K == Segment::Move || (!s->paint.stroke && !s->paint.filled)) {
        s->moved = true;
        return as3rt_undefined();
    }
    if (!s->pathOpen) {
        s->track();
        s->shapes.push_back({Primitive::Path, {}, 0, 0, s->paint});
        s->pathOpen = s->moved = true;
    }
    auto& shape = s->shapes.back();
    if (s->moved) {
        shape.edges.push_back({Segment::Move, start});
        s->moved = false;
    }
    Segment edge{K, s->pen};
    if constexpr (n >= 4) edge.c1 = {number(args[0]), number(args[1])};
    if constexpr (n >= 6) edge.c2 = {number(args[2]), number(args[3])};
    shape.edges.push_back(edge);
    shape.outline.Reset();
    shape.bounds = {};
    s->invalidate();
    return as3rt_undefined();
}
template<Primitive::Kind K>
static uint64_t shape(uint64_t self, int argc, uint64_t* a) {
    auto s = state(self);
    if (!s || argc < (K == Primitive::Circle ? 3 : 4) || (!s->paint.filled && !s->paint.stroke)) return as3rt_undefined();
    float x = number(a[0]), y = number(a[1]), w = number(a[2]), h, rx = 0, ry = 0;
    if (K == Primitive::Circle) { x -= w; y -= w; w *= 2; h = w; }
    else h = number(a[3]);
    if (K == Primitive::RoundRect && argc > 4) {
        rx = number(a[4]) * .5f; ry = argc > 5 ? number(a[5], rx * 2) * .5f : rx;
    }
    if (w < 0) { x += w; w = -w; }
    if (h < 0) { y += h; h = -h; }
    if (!w || !h) return as3rt_undefined();
    s->track();
    s->shapes.push_back({K, {x,y,x+w,y+h,true}, rx, ry, s->paint});
    s->pathOpen = false;
    s->invalidate();
    return as3rt_undefined();
}
static uint64_t gradient(uint64_t self, int argc, uint64_t* a) {
    auto s = state(self);
    if (!s || argc < 4) return as3rt_undefined();
    s->pathOpen = false;
    auto& p = s->paint;
    p.bitmap=0;
    p.radial = as3rt_to_string(a[0]) == "radial";
    p.gradient.clear();
    int count = std::clamp(int(number(as3rt_get_prop(a[1],"length"))), 0, 15);
    for (int i = 0; i < count; ++i) {
        auto k = std::to_string(i);
        auto c = color(as3rt_get_prop(a[1], k), number(as3rt_get_prop(a[2], k), 1));
        float ratio = std::clamp(number(as3rt_get_prop(a[3], k)) / 255.f, 0.f, 1.f);
        p.gradient.push_back({ratio, argbColor(c)});
    }
    p.filled = count > 0;
    p.transform = D2D1::Matrix3x2F::Identity();
    if (argc >= 5 && as3rt_tag_of(a[4]) == 7) {
        auto get = [&](const char* name) { return number(as3rt_get_prop(a[4], name)); };
        p.transform = D2D1::Matrix3x2F(get("a"),get("b"),get("c"),get("d"),get("tx"),get("ty"));
    }
    return as3rt_undefined();
}
extern "C" uint64_t bvnrt_op_istype(uint64_t,uint64_t);
static bool checkArgument(uint64_t value,const char* type) {
    auto tag=as3rt_tag_of(value);
    if (tag==4 || tag==5) {
        as3rt_raise_error("TypeError","Error #2007: Parameter must be non-null.");
        return false;
    }
    if (tag!=7 || !as3rt_to_bool(bvnrt_op_istype(value,as3rt_domain_get_definition(0,type)))) {
        as3rt_raise_error("TypeError",std::string("Error #1034: Expected ")+type);
        return false;
    }
    return true;
}
static uint64_t bitmapFill(uint64_t self,int argc,uint64_t* args) {
    auto result=as3rt_undefined();
    if (argc<1 || argc>4) {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch on beginBitmapFill.");
        return result;
    }
    auto s=state(self);
    if (!s || !checkArgument(args[0],"BitmapData")) return result;
    auto matrix=D2D1::Matrix3x2F::Identity();
    if (argc>1 && as3rt_tag_of(args[1])!=4 && as3rt_tag_of(args[1])!=5) {
        if (!checkArgument(args[1],"Matrix")) return result;
        auto get=[&](const char* key) {return number(as3rt_get_prop(args[1],key));};
        matrix=D2D1::Matrix3x2F(get("a"),get("b"),get("c"),get("d"),get("tx"),get("ty"));
        if (!matrix.IsInvertible()) matrix=D2D1::Matrix3x2F::Identity();
    }
    // The coordinates are captured by value. Pixel changes and disposal
    // remain visible to every shape that uses this BitmapData.
    auto& p=s->paint;
    s->pathOpen=false;
    p.gradient.clear();
    p.filled=true;
    p.bitmap=args[0];
    p.transform=matrix;
    p.repeat=argc<3 || as3rt_to_bool(args[2]);
    p.smooth=argc>3 && as3rt_to_bool(args[3]);
    return result;
}
static uint64_t copyGraphics(uint64_t self,int argc,uint64_t* args) {
    if (argc!=1) {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch on copyFrom.");
        return as3rt_undefined();
    }
    if (!checkArgument(args[0],"Graphics")) return as3rt_undefined();
    if (args[0]==self) return as3rt_undefined();
    auto src=state(args[0],false),dst=state(self);
    if (src && dst && src!=dst) {
        *dst=*src;
        dst->atom=self;
    }
    return as3rt_undefined();
}

using Textures=std::map<uint64_t,ComPtr<ID2D1Bitmap>>;
static ComPtr<ID2D1Brush> bitmapBrush(Canvas& canvas,const Paint& p,
                                       const GraphicsState& state,Textures& textures) {
    auto it=state.images.find(p.bitmap);
    if (it==state.images.end() || !it->second) return {};
    const auto& image=*it->second;
    auto& texture=textures[p.bitmap];
    if (!texture) {
        if (!image.resolve()) return {};
        std::vector<uint8_t> bgra(image.rgba.size());
        for (size_t i=0;i<bgra.size();i+=4) {
            const auto a=image.rgba[i+3];
            for (size_t c=0;c<3;++c)
                bgra[i+c]=uint8_t((image.rgba[i+2-c]*a+127)/255);
            bgra[i+3]=a;
        }
        const auto props=D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (FAILED(canvas.target->CreateBitmap(D2D1::SizeU(image.width,image.height),bgra.data(),
            image.width*4,props,&texture))) return {};
    }
    const auto wrap=p.repeat ? D2D1_EXTEND_MODE_WRAP : D2D1_EXTEND_MODE_CLAMP;
    const auto filter=p.smooth ? D2D1_BITMAP_INTERPOLATION_MODE_LINEAR :
                                 D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR;
    ComPtr<ID2D1BitmapBrush> brush;
    canvas.target->CreateBitmapBrush(texture.Get(),D2D1::BitmapBrushProperties(wrap,wrap,filter),&brush);
    if (brush) brush->SetTransform(p.transform);
    return brush;
}
static ComPtr<ID2D1Brush> fillBrush(Canvas& canvas, const Paint& p) {
    if (!p.filled && !p.strokeFill) return {};
    if (p.gradient.empty()) return canvas.brush(p.fill);
    ComPtr<ID2D1GradientStopCollection> stops;
    if (FAILED(canvas.target->CreateGradientStopCollection(p.gradient.data(), UINT32(p.gradient.size()),p.gamma,p.spread,&stops))) return {};
    if (p.radial) {
        ComPtr<ID2D1RadialGradientBrush> brush;
        canvas.target->CreateRadialGradientBrush({{0,0},{p.focus*819.2f,0},819.2f,819.2f}, stops.Get(), &brush);
        if (brush) brush->SetTransform(p.transform);
        return brush;
    }
    ComPtr<ID2D1LinearGradientBrush> brush;
    canvas.target->CreateLinearGradientBrush({{-819.2f,0},{819.2f,0}}, stops.Get(), &brush);
    if (brush) brush->SetTransform(p.transform);
    return brush;
}
void graphicsReferences(const DlNode& n,std::vector<uint64_t>& out) {
    if (!n.graphics || n.graphics->morph) return;
    out.push_back(n.graphics->atom);
    if (n.graphics->paint.bitmap) out.push_back(n.graphics->paint.bitmap);
    for (const auto& i:n.graphics->images) out.push_back(i.first);
}
RtBounds graphicsBounds(const DlNode& node,bool includeStroke,bool script) {
    auto& g=*node.graphics;
    // AIR exposes the authored start box even as the rendered outline changes.
    return g.morph ? g.morph->box(script ? 0 : node.placementRatio,includeStroke) : g.measure(true,includeStroke);
}
bool graphicsMask(const MaskSource* sources,size_t count,bool axisAligned,RtBounds& bounds,
                  std::shared_ptr<const Raster>& raster) {
    for (size_t i=0;i<count;++i) ensureMorph(*sources[i].node);
    auto& g=*sources[0].node->graphics;
    // Stencils count filled geometry, including transparent paint, but not
    // painted strokes. Rectangular masks need only the existing scissor.
    if (count==1 && axisAligned && g.shapes.size()==1 && g.shapes[0].kind==Primitive::Rect) {
        const auto& shape=g.shapes[0];
        bounds=shape.bounds;
        return shape.paint.filled && bounds.valid && bounds.width()>0 && bounds.height()>0;
    }
    auto matches=[&] {
        if (!g.maskCache || g.maskParts.size()!=(count>1 ? count:0)) return false;
        for (size_t i=0;i<g.maskParts.size();++i) {
            const auto& old=g.maskParts[i];
            const auto& part=sources[i].node->graphics;
            auto a=old.local,b=sources[i].local;
            if (old.generation!=part->generation || old.graphic.lock()!=part ||
                a.a!=b.a || a.b!=b.b || a.c!=b.c || a.d!=b.d || a.tx!=b.tx || a.ty!=b.ty)
                return false;
        }
        return true;
    };
    if (!matches()) {
        auto basis=[](Movement m) {return D2D1::Matrix3x2F(m.a,m.b,m.c,m.d,m.tx,m.ty);};
        RtBounds box;
        bool curved=false;
        for (size_t i=0;i<count;++i) {
            auto mat=basis(sources[i].local);
            for (auto& shape:sources[i].node->graphics->shapes) {
                if (!shape.paint.filled) continue;
                if (shape.kind==Primitive::Path) shape.buildPath();
                else shape.buildOutline();
                D2D1_RECT_F b{};
                if (!shape.outline || FAILED(shape.outline->GetBounds(&mat,&b)) ||
                    !(b.right>b.left && b.bottom>b.top)) continue;
                curved|=shape.kind!=Primitive::Rect || mat._12 || mat._21;
                if (!box.valid) box={b.left,b.top,b.right,b.bottom,true};
                else {
                    box.xmin=std::min(box.xmin,b.left); box.ymin=std::min(box.ymin,b.top);
                    box.xmax=std::max(box.xmax,b.right); box.ymax=std::max(box.ymax,b.bottom);
                }
            }
        }
        if (!box.valid) return false;
        // Small curved masks use the same four-by-four coverage grid as
        // bitmap clips. Keep large masks at source size and cache the result.
        bool grid=box.width()<=2048 && box.height()<=2048 &&
            std::ceil(box.width())*std::ceil(box.height())<=65536 && curved;
        if (grid && count==1) {
            if (auto stencil=scanPath(sources[0],box)) {
                g.maskParts.clear();
                bounds=g.maskBounds=box;
                raster=g.maskCache=std::move(stencil);
                return true;
            }
        }
        RtBounds area=box;
        if (grid) area={0,0,std::ceil(box.width())*4,std::ceil(box.height())*4,true};
        Canvas canvas(area,false);
        auto white=canvas.brush(0xffffffff);
        if (!white) return false;
        if (grid) canvas.target->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        auto base=D2D1::Matrix3x2F::Translation(-box.xmin,-box.ymin) *
                  D2D1::Matrix3x2F::Scale(canvas.width/box.width(),canvas.height/box.height());
        for (size_t i=0;i<count;++i) {
            canvas.target->SetTransform(basis(sources[i].local)*base);
            for (auto& shape:sources[i].node->graphics->shapes) {
                if (shape.paint.filled && shape.outline)
                    canvas.target->FillGeometry(shape.outline.Get(),white.Get());
            }
        }
        auto coverage=canvas.finish();
        if (!coverage) return false;
        if (grid) {
            auto reduced=std::make_shared<Raster>();
            reduced->width=coverage->width/4;
            reduced->height=coverage->height/4;
            reduced->rgba.resize(size_t(reduced->width)*reduced->height*4,255);
            for (unsigned y=0;y<reduced->height;++y) for (unsigned x=0;x<reduced->width;++x) {
                unsigned sum=0;
                for (unsigned v=4*y;v<4*y+4;++v) for (unsigned u=4*x;u<4*x+4;++u)
                    sum+=coverage->rgba[(v*coverage->width+u)*4+3];
                reduced->rgba[(y*reduced->width+x)*4+3]=uint8_t(sum/16);
            }
            coverage=std::move(reduced);
        }
        g.maskParts.clear();
        if (count>1) for (size_t i=0;i<count;++i) {
            const auto& part=sources[i].node->graphics;
            g.maskParts.push_back({part,part->generation,sources[i].local});
        }
        g.maskBounds=box;
        g.maskCache=std::move(coverage);
    }
    bounds=g.maskBounds;
    raster=g.maskCache;
    return true;
}
bool graphicsContains(const DlNode& node, double x, double y) {
    if (!node.graphics || !std::isfinite(x) || !std::isfinite(y)) return false;
    auto inside = [x,y](const RtBounds& b) {
        return b.valid && x >= b.xmin && x <= b.xmax && y >= b.ymin && y <= b.ymax;
    };
    ensureMorph(node);
    auto& g = *node.graphics;
    if (!inside(g.measure())) return false;
    const D2D1_POINT_2F point{float(x),float(y)};
    constexpr float tolerance = 1.f / 20; // one Flash twip in local coordinates
    for (auto& shape : g.shapes) {
        if (!inside(shape.inkBounds())) continue;
        shape.buildOutline();
        if (!shape.outline) continue;
        // A transparent fill can be an intentional hit area. An unfilled
        // outline only responds on its actual stroke.
        const auto& p = shape.paint;
        BOOL hit = FALSE;
        if (p.filled && SUCCEEDED(shape.outline->FillContainsPoint(point,nullptr,tolerance,&hit)) && hit)
            return true;
        if (p.stroke && SUCCEEDED(shape.outline->StrokeContainsPoint(
                point,p.stroke,p.strokeStyle.Get(),nullptr,tolerance,&hit)) && hit)
            return true;
    }
    return false;
}
// A device-pixel hairline covers the row or column containing its centre.
// D3D includes a quad's top/left edge, which otherwise puts an integer-centred
// stroke on the preceding pixel. Keep the full outline for layout and zooms.
static void alignHairline(const Primitive& obj, DlLeaf& leaf) {
    if (obj.edges.size() != 2 || obj.edges[1].kind != Segment::Line || !obj.paint.stroke ||
        leaf.world.b != 0 || leaf.world.c != 0) return;
    const auto p = obj.edges[0].end, q = obj.edges[1].end;
    const bool round = obj.paint.strokeStyle && obj.paint.strokeStyle->GetStartCap() == D2D1_CAP_STYLE_ROUND;
    if (p.y == q.y && p.x != q.x && std::abs(leaf.world.d) * leaf.imageHeight == 1) {
        leaf.world.ty = std::floor(leaf.world.ty + .5f);
        if (round) {
            auto left = std::min(p.x, q.x) - obj.bounds.xmin;
            leaf.world.tx += left * leaf.world.a;
            leaf.u0 = left / leaf.imageWidth;
            leaf.u1 = 1 - leaf.u0;
            leaf.imageWidth = std::abs(q.x - p.x);
        }
    } else if (p.x == q.x && p.y != q.y && std::abs(leaf.world.a) * leaf.imageWidth == 1) {
        leaf.world.tx = std::floor(leaf.world.tx + .5f);
        if (round) {
            auto top = std::min(p.y, q.y) - obj.bounds.ymin;
            leaf.world.ty += top * leaf.world.d;
            leaf.v0 = top / leaf.imageHeight;
            leaf.v1 = 1 - leaf.v0;
            leaf.imageHeight = std::abs(q.y - p.y);
        }
    }
}
bool renderGraphics(const DlNode& node, DlLeaf& leaf) {
    if (node.graphics->morph && morphRectangle(node,leaf)) return true;
    ensureMorph(node);
    auto& s = *node.graphics;
    if (!s.measure().valid) return false;
    if (!s.images.empty() && !s.morph) s.refresh();
    std::shared_ptr<const Raster> temporary;
    const int grid=BitmapQuality::grid;
    // Quality-specific paths are sampled in destination pixel coordinates.
    // Do not publish their coverage as the normal stage cache.
    if (grid && s.shapes.size()==1 && s.shapes[0].kind==Primitive::Path) {
        RtBounds box;
        for (auto x:{s.bounds.xmin,s.bounds.xmax}) for (auto y:{s.bounds.ymin,s.bounds.ymax}) {
            float px,py;
            leaf.world.apply(x,y,px,py);
            if (!box.valid) box={px,py,px,py,true};
            else {
                box.xmin=std::min(px,box.xmin); box.xmax=std::max(px,box.xmax);
                box.ymin=std::min(py,box.ymin); box.ymax=std::max(py,box.ymax);
            }
        }
        if (auto sampled=scanPath({&node,leaf.world},box,grid,false)) {
            leaf.world=Movement{};
            leaf.sampling=DlLeaf::Sampling::Point;
            return placeRaster(leaf,box,sampled);
        }
    }
    auto& cache=grid ? temporary : s.cache;
    if (!cache) {
        // A rectangular blit of a complete image can share the immutable
        // raster directly, with no BGRA conversion or offscreen allocation.
        if (s.shapes.size()==1 && !s.images.empty()) {
            const auto& shape=s.shapes.front();
            const auto& p=shape.paint;
            const auto& m=p.transform;
            auto it=s.images.find(p.bitmap);
            if (shape.kind==Primitive::Rect && !p.stroke && it!=s.images.end() && it->second) {
                if (m._11==1 && m._22==1 && !m._12 && !m._21 &&
                    m._31==s.bounds.xmin && m._32==s.bounds.ymin &&
                    s.bounds.width()==it->second->width && s.bounds.height()==it->second->height)
                    return placeRaster(leaf,s.bounds,it->second);
                cache=rasterizeBitmapFill(*it->second,s.bounds,m,p.repeat,p.smooth);
                if (cache) return placeRaster(leaf,s.bounds,cache);
            }
        }
        Textures textures;
        // A smooth bitmap fill samples at the centre of the destination
        // pixel. Supersampling it here shifts the sample during draw().
        bool smoothBitmap=!s.images.empty() && std::any_of(s.shapes.begin(),s.shapes.end(),
            [](const Primitive& p) { return p.paint.bitmap && p.paint.smooth; });
        Canvas canvas(s.bounds,!smoothBitmap && (!grid || grid>=4));
        if (!canvas.target) return false;
        if (grid==1) canvas.target->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        for (auto& obj : s.shapes) {
            auto& p = obj.paint;
            auto fill = p.bitmap ? bitmapBrush(canvas,p,s,textures) : fillBrush(canvas,p);
            ComPtr<ID2D1Brush> line;
            if (p.strokeFill) line=std::move(fill);
            else if (p.stroke) line=canvas.brush(p.line);
            if (obj.kind == Primitive::Path) {
                if (!obj.outline) continue;
                if (fill) canvas.target->FillGeometry(obj.outline.Get(), fill.Get());
                if (line) canvas.target->DrawGeometry(obj.outline.Get(), line.Get(), p.stroke, p.strokeStyle.Get());
            } else if (obj.kind == Primitive::Ellipse || obj.kind == Primitive::Circle) {
                auto e = obj.ellipse();
                if (fill) canvas.target->FillEllipse(e, fill.Get());
                if (line) canvas.target->DrawEllipse(e, line.Get(), p.stroke, p.strokeStyle.Get());
            } else {
                auto rect = obj.roundedRect();
                if (fill) canvas.target->FillRoundedRectangle(rect, fill.Get());
                if (line) canvas.target->DrawRoundedRectangle(rect, line.Get(), p.stroke, p.strokeStyle.Get());
            }
        }
        cache = canvas.finish();
    }
    if (!placeRaster(leaf, s.bounds, cache)) return false;
    if (s.shapes.size() == 1) alignHairline(s.shapes.front(), leaf);
    return true;
}
void installDrawingClasses(uint64_t g) {
    installTextClasses(g);
    for (auto name : {"Shape", "Sprite", "MovieClip"}) {
        auto c = as3rt_class_get(name);
        as3rt_class_add_getter(c, "graphics", as3rt_make_host_function("graphics", getGraphics));
    }
    auto shapeClass = as3rt_class_get("Shape");
    as3rt_class_add_getter(shapeClass, "width", as3rt_make_host_function("width", DisplayList::hostGetWidth));
    as3rt_class_add_getter(shapeClass, "height", as3rt_make_host_function("height", DisplayList::hostGetHeight));
    as3rt_class_add_setter(shapeClass, "width", as3rt_make_host_function("setWidth", DisplayList::hostSetWidth));
    as3rt_class_add_setter(shapeClass, "height", as3rt_make_host_function("setHeight", DisplayList::hostSetHeight));
    as3rt_class_add_getter(shapeClass, "transform", as3rt_make_host_function("transform", DisplayList::hostGetTransform));
    auto type = as3rt_class_get("GradientType");
    if (as3rt_tag_of(type) != 10) type = as3rt_define_class("GradientType", "Object", {});
    as3rt_set_prop(type, "LINEAR", as3rt_make_string("linear"));
    as3rt_set_prop(type, "RADIAL", as3rt_make_string("radial"));
    as3rt_set_prop(g, "GradientType", type);
    as3rt_set_prop(g, "flash.display:GradientType", type);
    as3rt_set_package_class("flash.display.GradientType", type);
    auto c = as3rt_class_get("Graphics");
    auto bind = [c](const char* name, uint64_t (*fn)(uint64_t,int,uint64_t*)) {
        as3rt_class_add_method(c, name, as3rt_make_host_function(name, fn));
    };
    bind("drawRect", shape<Primitive::Rect>);
    bind("drawRoundRect", shape<Primitive::RoundRect>);
    bind("drawCircle", shape<Primitive::Circle>);
    bind("drawEllipse", shape<Primitive::Ellipse>);
    bind("moveTo", pathCommand<Segment::Move>);
    bind("lineTo", pathCommand<Segment::Line>);
    bind("curveTo", pathCommand<Segment::Quad>);
    bind("cubicCurveTo", pathCommand<Segment::Cubic>);
    bind("beginGradientFill", gradient);
    bind("beginBitmapFill",bitmapFill);
    bind("copyFrom",copyGraphics);
    bind("clear", +[](uint64_t self, int, uint64_t*) {
        if (auto s = state(self)) {
            s->invalidate(); s->shapes.clear(); s->images.clear(); s->paint = {};
            s->pen = {}; s->pathOpen = s->moved = false;
        }
        return as3rt_undefined();
    });
    bind("beginFill", +[](uint64_t self, int argc, uint64_t* args) {
        if (auto s = state(self); s && argc) {
            s->pathOpen = false;
            s->paint.fill = color(args[0], argc > 1 ? number(args[1], 1) : 1);
            s->paint.filled = true; s->paint.gradient.clear(); s->paint.bitmap=0;
        }
        return as3rt_undefined();
    });
    bind("endFill", +[](uint64_t self, int, uint64_t*) {
        if (auto s = state(self)) { s->pathOpen = false; s->paint.filled = false; s->paint.gradient.clear(); s->paint.bitmap=0; }
        return as3rt_undefined();
    });
    bind("lineStyle", +[](uint64_t self, int argc, uint64_t* args) {
        if (auto s = state(self)) {
            s->pathOpen = false;
            auto w = argc ? number(args[0], -1) : -1;
            s->paint.stroke = w < 0 ? 0.f : w == 0 ? 1.f : std::min(w, 255.f);
            s->paint.line = color(argc > 1 ? args[1] : as3rt_int(0), argc > 2 ? number(args[2], 1) : 1);
            s->paint.strokeStyle.Reset();
            if (!s->paint.stroke) return as3rt_undefined();
            auto caps = argc > 5 ? as3rt_to_string(args[5]) : "round";
            auto joins = argc > 6 ? as3rt_to_string(args[6]) : "round";
            auto cap = caps == "none" ? D2D1_CAP_STYLE_FLAT : caps == "square" ? D2D1_CAP_STYLE_SQUARE : D2D1_CAP_STYLE_ROUND;
            auto join = joins == "bevel" ? D2D1_LINE_JOIN_BEVEL : joins == "miter" ? D2D1_LINE_JOIN_MITER_OR_BEVEL : D2D1_LINE_JOIN_ROUND;
            auto limit = argc > 7 ? std::clamp(number(args[7], 3), 1.f, 255.f) : 3.f;
            auto style = D2D1::StrokeStyleProperties(cap, cap, cap, join, limit);
            if (auto& factory = drawingContext().d2d)
                factory->CreateStrokeStyle(style, nullptr, 0, &s->paint.strokeStyle);
        }
        return as3rt_undefined();
    });
}
}
