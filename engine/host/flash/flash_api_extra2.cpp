// Flash API 兼容层（P0 #4 扩展 2）：TextFormat/TextFieldType/Keyboard/Rectangle/Point/Matrix/Stage 常量等最小类。
// 由 flashApiInstallExtras(globalObj) 注册；在 FlashApi::installGlobalClasses 末尾调用。
#include "flash_api.hpp"
#include "mods/mod_assets.hpp"
#include "bvn/as3_unicode.hpp"
#include "xml_name.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace bvn {

static uint64_t exArg(int argc, uint64_t* argv, int i) { return (argv && i < argc) ? argv[i] : as3rt_undefined(); }
static double exNum(int argc, uint64_t* argv, int i) { double d = as3rt_to_number(exArg(argc, argv, i)); return d; }

// Rectangle's edge properties are derived from its four mutable fields.
// DisplayList.getBounds also creates instances without invoking the ctor.
namespace {
using Atom=uint64_t;
using RectFn=Atom(*)(Atom,int,Atom*);
double coordinate(Atom object,const char* name) {
    return as3rt_get_number_prop(object,name);
}
struct Box {
    double x=0,y=0,w=0,h=0;
    static Box from(Atom obj) {
        Box b;
        if (as3rt_read_rectangle(obj,b.x,b.y,b.w,b.h)) return b;
        return {coordinate(obj,"x"),coordinate(obj,"y"),coordinate(obj,"width"),coordinate(obj,"height")};
    }
    double right() const { return x+w; }
    double bottom() const { return y+h; }
    bool empty() const { return w<=0 || h<=0; }
    bool contains(double px,double py) const {
        return px>=x && px<right() && py>=y && py<bottom();
    }
    void put(Atom obj) const {
        if (as3rt_write_rectangle(obj,x,y,w,h)) return;
        as3rt_set_prop(obj,"x",as3rt_double(x));
        as3rt_set_prop(obj,"y",as3rt_double(y));
        as3rt_set_prop(obj,"width",as3rt_double(w));
        as3rt_set_prop(obj,"height",as3rt_double(h));
    }
    Atom make() const {
        auto result=as3rt_new_object("flash.geom:Rectangle");
        as3rt_copy_class_methods(result,as3rt_domain_get_definition(0,"Rectangle"));
        put(result);
        return result;
    }
};
Atom rectCtor(Atom self,int n,Atom* a) {
    Box b{n>0?exNum(n,a,0):0,n>1?exNum(n,a,1):0,n>2?exNum(n,a,2):0,n>3?exNum(n,a,3):0};
    b.put(self);
    return as3rt_undefined();
}
bool rectArgument(int n,Atom* a) {
    if (!n) as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
    else if (as3rt_tag_of(a[0])==4 || as3rt_tag_of(a[0])==5)
        as3rt_raise_error("TypeError","Error #1009: Cannot access a property or method of a null object reference.");
    else if (as3rt_tag_of(a[0])!=7) as3rt_raise_error("TypeError","Error #1034: Invalid geometry argument.");
    else return true;
    return false;
}

enum class Pair { Intersects,Intersection,Contains,Union,Equals,Copy };
template<Pair op> Atom rectPair(Atom self,int n,Atom* a) {
    auto b=Box::from(self);
    if constexpr (op==Pair::Intersection || op==Pair::Intersects) {
        if (b.empty()) return op==Pair::Intersection?Box{}.make():as3rt_boolv(false);
    }
    if (!rectArgument(n,a)) return as3rt_undefined();
    auto other=Box::from(a[0]);
    if constexpr (op==Pair::Copy) {
        other.put(self);
        return as3rt_undefined();
    } else if constexpr (op==Pair::Equals) {
        return as3rt_boolv(b.x==other.x && b.y==other.y && b.w==other.w && b.h==other.h);
    } else if constexpr (op==Pair::Contains) {
        // AIR includes the left/top corner in [min,max), the opposite one
        // in (min,max]. A zero-width interior rectangle can be contained.
        return as3rt_boolv(b.contains(other.x,other.y) && other.right()>b.x &&
                           other.right()<=b.right() && other.bottom()>b.y && other.bottom()<=b.bottom());
    } else if constexpr (op==Pair::Union) {
        if (b.empty()) return other.make();
        if (other.empty()) return b.make();
        double x=std::min(b.x,other.x),y=std::min(b.y,other.y);
        return Box{x,y,std::max(b.right(),other.right())-x,std::max(b.bottom(),other.bottom())-y}.make();
    } else {
        double x=std::max(b.x,other.x),y=std::max(b.y,other.y);
        double w=std::min(b.right(),other.right())-x,h=std::min(b.bottom(),other.bottom())-y;
        bool hits=w>0 && h>0;
        if constexpr (op==Pair::Intersects) return as3rt_boolv(hits);
        return (hits?Box{x,y,w,h}:Box{}).make();
    }
}
template<bool vertical,bool opposite> Atom rectEdge(Atom self,int n,Atom* a) {
    auto origin=vertical?"y":"x",extent=vertical?"height":"width";
    double p=coordinate(self,origin),v=coordinate(self,extent);
    if (!n) return as3rt_double(opposite?p+v:p);
    double value=as3rt_to_number(a[0]);
    if (!opposite) as3rt_set_prop(self,origin,as3rt_double(value));
    as3rt_set_prop(self,extent,as3rt_double(opposite?value-p:p+v-value));
    return as3rt_undefined();
}
enum class PointField { TopLeft, BottomRight, Size };
template<PointField field> Atom rectPoint(Atom self,int n,Atom* a) {
    auto b=Box::from(self);
    if (!n) {
        double x=field==PointField::Size?b.w:field==PointField::TopLeft?b.x:b.right();
        double y=field==PointField::Size?b.h:field==PointField::TopLeft?b.y:b.bottom();
        return as3rt_instance_new(as3rt_domain_get_definition(0,"Point"),{as3rt_double(x),as3rt_double(y)});
    }
    if (!rectArgument(n,a)) return as3rt_undefined();
    double x=coordinate(a[0],"x"),y=coordinate(a[0],"y");
    if (field==PointField::TopLeft) b={x,y,b.right()-x,b.bottom()-y};
    else if (field==PointField::BottomRight) b={b.x,b.y,x-b.x,y-b.y};
    else b={b.x,b.y,x,y};
    b.put(self);
    return as3rt_undefined();
}
enum class Delta { Contains,Offset,Inflate };
template<Delta op,bool point> Atom rectXY(Atom self,int n,Atom* a) {
    if (point && !rectArgument(n,a)) return as3rt_undefined();
    const double x=point?coordinate(a[0],"x"):exNum(n,a,0);
    const double y=point?coordinate(a[0],"y"):exNum(n,a,1);
    auto b=Box::from(self);
    if constexpr (op==Delta::Contains) return as3rt_boolv(b.contains(x,y));
    if (op==Delta::Offset) b={b.x+x,b.y+y,b.w,b.h};
    else b={b.x-x,b.y-y,b.w+2*x,b.h+2*y};
    b.put(self);
    return as3rt_undefined();
}
void installRectangle(Atom cls) {
    auto property=[&](const char* name,RectFn fn) {
        auto accessor=as3rt_make_host_function(name,fn);
        as3rt_class_add_getter(cls,name,accessor);
        as3rt_class_add_setter(cls,name,accessor);
    };
    auto method=[&](const char* name,RectFn fn) {
        as3rt_class_add_method(cls,name,as3rt_make_host_function(name,fn));
    };
    property("left",rectEdge<false,false>);
    property("right",rectEdge<false,true>);
    property("top",rectEdge<true,false>);
    property("bottom",rectEdge<true,true>);
    property("topLeft",rectPoint<PointField::TopLeft>);
    property("bottomRight",rectPoint<PointField::BottomRight>);
    property("size",rectPoint<PointField::Size>);
    method("clone",[](Atom self,int,Atom*) { return Box::from(self).make(); });
    method("isEmpty",[](Atom self,int,Atom*) {
        Box b;
        if (as3rt_read_rectangle(self,b.x,b.y,b.w,b.h)) return as3rt_boolv(b.empty());
        return as3rt_boolv(coordinate(self,"width")<=0 || coordinate(self,"height")<=0);
    });
    method("setEmpty",[](Atom self,int,Atom*) { Box{}.put(self); return as3rt_undefined(); });
    method("setTo",rectCtor);
    method("toString",[](Atom self,int,Atom*) {
        auto number=[&](const char* key) { return as3rt_to_string(as3rt_get_prop(self,key)); };
        return as3rt_make_string("(x="+number("x")+", y="+number("y")+
                                 ", w="+number("width")+", h="+number("height")+")");
    });
    method("intersects",rectPair<Pair::Intersects>);
    method("intersection",rectPair<Pair::Intersection>);
    method("containsRect",rectPair<Pair::Contains>);
    method("union",rectPair<Pair::Union>);
    method("equals",rectPair<Pair::Equals>);
    method("copyFrom",rectPair<Pair::Copy>);
    method("contains",rectXY<Delta::Contains,false>);
    method("containsPoint",rectXY<Delta::Contains,true>);
    method("offset",rectXY<Delta::Offset,false>);
    method("offsetPoint",rectXY<Delta::Offset,true>);
    method("inflate",rectXY<Delta::Inflate,false>);
    method("inflatePoint",rectXY<Delta::Inflate,true>);
}
} // namespace
static uint64_t pointCtor(uint64_t self, int argc, uint64_t* argv) {
    if (as3rt_tag_of(self) == 7) {
        // Keep conversion and assignment interleaved if an argument can
        // call back into a script observing the partially written Point.
        if ((argc<1 || as3rt_tag_of(argv[0])<=2) && (argc<2 || as3rt_tag_of(argv[1])<=2) &&
            as3rt_write_point(self,argc>0?exNum(argc,argv,0):0,argc>1?exNum(argc,argv,1):0))
            return as3rt_undefined();
        as3rt_set_prop(self, "x", as3rt_double(argc > 0 ? exNum(argc, argv, 0) : 0));
        as3rt_set_prop(self, "y", as3rt_double(argc > 1 ? exNum(argc, argv, 1) : 0));
    }
    return as3rt_undefined();
}
#include "flash_point.inl"

static uint64_t matrixCtor(uint64_t self, int argc, uint64_t* argv) {
    if (as3rt_tag_of(self) == 7) {
        double a = argc > 0 ? exNum(argc, argv, 0) : 1, b = argc > 1 ? exNum(argc, argv, 1) : 0;
        double c = argc > 2 ? exNum(argc, argv, 2) : 0, d = argc > 3 ? exNum(argc, argv, 3) : 1;
        double tx = argc > 4 ? exNum(argc, argv, 4) : 0, ty = argc > 5 ? exNum(argc, argv, 5) : 0;
        as3rt_set_prop(self, "a", as3rt_double(a)); as3rt_set_prop(self, "b", as3rt_double(b));
        as3rt_set_prop(self, "c", as3rt_double(c)); as3rt_set_prop(self, "d", as3rt_double(d));
        as3rt_set_prop(self, "tx", as3rt_double(tx)); as3rt_set_prop(self, "ty", as3rt_double(ty));
    }
    return as3rt_undefined();
}
static uint64_t textLineMetricsCtor(uint64_t self,int argc,uint64_t* argv) {
    static constexpr const char* keys[]={"x","width","height","ascent","descent","leading"};
    for (int i=0;i<6;++i)
        as3rt_set_prop(self,keys[i],as3rt_double(i<argc ? exNum(argc,argv,i) : 0));
    return as3rt_undefined();
}
static uint64_t textFormatCtor(uint64_t self, int argc, uint64_t* argv) {
    if (as3rt_tag_of(self) == 7) {
        static const char* keys[] = {"font", "size", "color", "bold", "italic", "underline",
            "url", "target", "align", "leftMargin", "rightMargin", "indent", "leading"};
        for (int i = 0; i < 13; ++i) as3rt_set_prop(self, keys[i], i < argc ? argv[i] : as3rt_null());
    }
    return as3rt_undefined();
}
static uint64_t colorTransformCtor(uint64_t self, int argc, uint64_t* argv) {
    if (as3rt_tag_of(self) == 7) {
        as3rt_set_prop(self, "redMultiplier", as3rt_double(argc > 0 ? exNum(argc, argv, 0) : 1));
        as3rt_set_prop(self, "greenMultiplier", as3rt_double(argc > 1 ? exNum(argc, argv, 1) : 1));
        as3rt_set_prop(self, "blueMultiplier", as3rt_double(argc > 2 ? exNum(argc, argv, 2) : 1));
        as3rt_set_prop(self, "alphaMultiplier", as3rt_double(argc > 3 ? exNum(argc, argv, 3) : 1));
        as3rt_set_prop(self, "redOffset", as3rt_double(argc > 4 ? exNum(argc, argv, 4) : 0));
        as3rt_set_prop(self, "greenOffset", as3rt_double(argc > 5 ? exNum(argc, argv, 5) : 0));
        as3rt_set_prop(self, "blueOffset", as3rt_double(argc > 6 ? exNum(argc, argv, 6) : 0));
        as3rt_set_prop(self, "alphaOffset", as3rt_double(argc > 7 ? exNum(argc, argv, 7) : 0));
    }
    return as3rt_undefined();
}
static uint64_t noopCtorX(uint64_t, int, uint64_t*) { return as3rt_undefined(); }
extern "C" int32_t bvnrt_to_i32(uint64_t);
static uint64_t errCtorX(uint64_t self, int argc, uint64_t* argv) {
    if (as3rt_tag_of(self)!=7) return as3rt_undefined();
    const auto cls=as3rt_object_class_name(self);
    const bool io=cls=="IOError" || cls=="EOFError" || cls=="MemoryError";
    auto message=argc ? argv[0] : as3rt_make_string("");
    // The public Error constructor accepts an untyped message, while
    // flash.errors classes pass their String argument through to Error.
    if (io) message=as3rt_tag_of(message)==4 || as3rt_tag_of(message)==5 ?
        as3rt_null() : as3rt_make_string(as3rt_to_string(message));
    const bool named=cls=="TypeError" || cls=="ReferenceError" || cls=="SyntaxError" ||
        cls=="RangeError" || cls=="URIError" || cls=="ArgumentError" ||
        cls=="VerifyError" || cls=="EvalError" || cls=="DefinitionError";
    as3rt_set_prop(self,"name",as3rt_make_string(named ? cls : "Error"));
    as3rt_set_prop(self,"message",message);
    as3rt_set_prop(self,"errorID",as3rt_int(argc>1 ? bvnrt_to_i32(argv[1]) : 0));
    as3rt_capture_error_frames(self);
    return as3rt_undefined();
}
static uint64_t errStringX(uint64_t self,int,uint64_t*) {
    auto name=as3rt_to_string(as3rt_get_prop(self,"name"));
    auto message=as3rt_to_string(as3rt_get_prop(self,"message"));
    return as3rt_make_string(message.empty() ? name : name+": "+message);
}
static uint64_t errStackX(uint64_t self,int,uint64_t*) {
    auto frames=as3rt_error_frames(self);
    if (frames==as3rt_null()) return frames;
    auto summary=errStringX(self,0,nullptr);
    return as3rt_make_string(as3rt_to_string(summary)+as3rt_to_string(frames));
}
static uint64_t soundTransformCtor(uint64_t self, int argc, uint64_t* argv) {
    if (as3rt_tag_of(self) == 7) {
        as3rt_set_prop(self, "volume", as3rt_double(argc > 0 ? exNum(argc, argv, 0) : 1.0));
        as3rt_set_prop(self, "pan", as3rt_double(argc > 1 ? exNum(argc, argv, 1) : 0.0));
    }
    return as3rt_undefined();
}

void flashApiInstallExtras(uint64_t g) {
    auto existing = [&](const char* n) { return as3rt_class_get(n); };
    auto bind = [&](const char* plain, const char* pkg, uint64_t cls) {
        if (!cls) return;
        as3rt_set_prop(g, plain, cls);
        std::string q = std::string(pkg) + ":" + plain;
        as3rt_set_prop(g, q, cls);
        as3rt_set_package_class(std::string(pkg) + "." + plain, cls);
    };
    // 内建类名可能已在 as3rt_startup 注册；若缺失则创建
    auto ensure = [&](const char* name, const char* super, uint64_t (*ctor)(uint64_t,int,uint64_t*)) -> uint64_t {
        uint64_t cls = existing(name);
        if (as3rt_tag_of(cls) != 10) cls = as3rt_define_class(name, super, {});
        if (ctor) as3rt_class_set_ctor(cls, as3rt_make_host_function(name, ctor));
        return cls;
    };
    {
        uint64_t rect = ensure("Rectangle", "Object", rectCtor); bind("Rectangle", "flash.geom", rect);
        installRectangle(rect);
        uint64_t pt = ensure("Point", "Object", pointCtor); bind("Point", "flash.geom", pt);
        installPoint(pt);
        uint64_t mx = ensure("Matrix", "Object", matrixCtor); bind("Matrix", "flash.geom", mx);
        as3rt_class_add_method(mx, "identity", as3rt_make_host_function("identity", +[](uint64_t self, int, uint64_t*) {
            return matrixCtor(self, 0, nullptr);
        }));
        as3rt_class_add_method(mx, "createGradientBox", as3rt_make_host_function("createGradientBox", +[](uint64_t self, int argc, uint64_t* argv) {
            if (argc < 2) return as3rt_undefined();
            double w = exNum(argc, argv, 0), h = exNum(argc, argv, 1);
            double r = argc > 2 ? exNum(argc, argv, 2) : 0;
            double x = argc > 3 ? exNum(argc, argv, 3) : 0;
            double y = argc > 4 ? exNum(argc, argv, 4) : 0;
            double sx = w / 1638.4, sy = h / 1638.4;
            uint64_t args[] = {as3rt_double(sx * cos(r)), as3rt_double(sy * sin(r)),
                as3rt_double(-sx * sin(r)), as3rt_double(sy * cos(r)),
                as3rt_double(x + w / 2), as3rt_double(y + h / 2)};
            return matrixCtor(self, 6, args);
        }));
        // UUID.create concatenates Capabilities.serverString with numbers.
        // Undefined changes AVM2 add into numeric addition, so every player
        // ended up sharing the same ID and the same training recovery timer.
        auto caps = ensure("Capabilities", "Object", nullptr);
        bind("Capabilities", "flash.system", caps);
        auto security=ensure("Security","Object",nullptr);
        bind("Security","flash.system",security);
        for (auto [key,name]:{std::pair{"APPLICATION","application"},
                              {"LOCAL_TRUSTED","localTrusted"},{"LOCAL_WITH_FILE","localWithFile"},
                              {"LOCAL_WITH_NETWORK","localWithNetwork"},{"REMOTE","remote"}})
            as3rt_set_prop(security,key,as3rt_make_string(name));
        as3rt_set_prop(security,"exactSettings",as3rt_boolv(true));
        as3rt_set_prop(security,"disableAVM1Loading",as3rt_boolv(false));
        as3rt_class_add_getter(security,"sandboxType",as3rt_make_host_function("sandboxType",
            +[](uint64_t,int,uint64_t*) { return as3rt_make_string("application"); }));
        as3rt_class_add_getter(security,"pageDomain",as3rt_make_host_function("pageDomain",
            +[](uint64_t,int,uint64_t*) { return as3rt_null(); }));
        // Policy loading has no synchronous result. In the application sandbox
        // this player grants no URL access and never issues a network request.
        as3rt_set_prop(security,"loadPolicyFile",as3rt_make_host_function("loadPolicyFile",
            +[](uint64_t,int n,uint64_t* args) {
                if (n!=1) as3rt_raise_error("ArgumentError","Error #1063: Expected one URL.");
                else if (args[0]==as3rt_null() || args[0]==as3rt_undefined())
                    as3rt_raise_error("TypeError","Error #2007: Parameter url must be non-null.");
                else (void)as3rt_to_string(args[0]);
                return as3rt_undefined();
            }));
        // An AIR application cannot opt into either cross-domain exception.
        // Never pass these script calls through to an OS or network policy.
        for (auto name:{"allowDomain","allowInsecureDomain"})
            as3rt_set_prop(security,name,as3rt_make_host_function(name,+[](uint64_t,int,uint64_t*) {
                as3rt_raise_error("SecurityError","Error #3207: Application sandbox cannot allow other domains.");
                return as3rt_undefined();
            }));
        // Desktop AIR reports the primary display in logical screen pixels.
        // The player may be system-DPI aware, unlike the movie. Keep this
        // query local to the calling thread and independent of window size.
        using SetContext=DPI_AWARENESS_CONTEXT (WINAPI *)(DPI_AWARENESS_CONTEXT);
        auto setContext=reinterpret_cast<SetContext>(GetProcAddress(
            GetModuleHandleW(L"user32.dll"),"SetThreadDpiAwarenessContext"));
        auto oldContext=setContext ? setContext(DPI_AWARENESS_CONTEXT_UNAWARE) : nullptr;
        int screenX=GetSystemMetrics(SM_CXSCREEN);
        int screenY=GetSystemMetrics(SM_CYSCREEN);
        if (oldContext) setContext(oldContext);
        auto stage=FlashApi::active ? FlashApi::active->stage() : 0;
        if (screenX<=0) screenX=stage ? int(as3rt_get_number_prop(stage,"stageWidth")) : 800;
        if (screenY<=0) screenY=stage ? int(as3rt_get_number_prop(stage,"stageHeight")) : 600;
        as3rt_set_prop(caps,"screenResolutionX",as3rt_double(screenX));
        as3rt_set_prop(caps,"screenResolutionY",as3rt_double(screenY));
        as3rt_set_prop(caps,"pixelAspectRatio",as3rt_double(1));
        if (stage) {
            as3rt_set_prop(stage,"fullScreenWidth",as3rt_int(screenX));
            as3rt_set_prop(stage,"fullScreenHeight",as3rt_int(screenY));
        }
        as3rt_set_prop(caps, "os", as3rt_make_string("Windows"));
        as3rt_set_prop(caps, "cpuArchitecture", as3rt_make_string("x86"));
        as3rt_set_prop(caps, "playerType", as3rt_make_string("Desktop"));
        as3rt_set_prop(caps, "isDebugger", as3rt_boolv(false));
        as3rt_set_prop(caps, "supports64BitProcesses", as3rt_boolv(sizeof(void*) == 8));
        as3rt_set_prop(caps, "serverString", as3rt_make_string("OS=Windows&ARCH=x86&PT=Desktop&DEB=f"));
        uint64_t ct = existing("ColorTransform");
        if (as3rt_tag_of(ct) == 10) as3rt_class_set_ctor(ct, as3rt_make_host_function("ColorTransform", colorTransformCtor));
        bind("ColorTransform", "flash.geom", ct);
        uint64_t tf = ensure("TextFormat", "Object", textFormatCtor); bind("TextFormat", "flash.text", tf);
        bind("TextLineMetrics","flash.text",ensure("TextLineMetrics","Object",textLineMetricsCtor));
        uint64_t tft = existing("TextFieldType");
        if (as3rt_tag_of(tft) != 10) tft = as3rt_define_class("TextFieldType", "Object", {});
        as3rt_set_prop(tft, "DYNAMIC", as3rt_make_string("dynamic"));
        as3rt_set_prop(tft, "INPUT", as3rt_make_string("input"));
        as3rt_set_prop(tft, "STATIC", as3rt_make_string("static"));
        bind("TextFieldType", "flash.text", tft);
        // StageAlign / StageScaleMode / BlendMode 常量
        uint64_t sa = as3rt_define_class("StageAlign", "Object", {});
        as3rt_set_prop(sa, "TOP_LEFT", as3rt_make_string("TL")); as3rt_set_prop(sa, "TOP", as3rt_make_string("T"));
        as3rt_set_prop(sa,"TOP_RIGHT",as3rt_make_string("TR"));
        as3rt_set_prop(sa,"LEFT",as3rt_make_string("L"));
        as3rt_set_prop(sa,"RIGHT",as3rt_make_string("R"));
        as3rt_set_prop(sa,"BOTTOM_LEFT",as3rt_make_string("BL"));
        as3rt_set_prop(sa,"BOTTOM",as3rt_make_string("B"));
        as3rt_set_prop(sa,"BOTTOM_RIGHT",as3rt_make_string("BR"));
        bind("StageAlign", "flash.display", sa);
        uint64_t ssm = as3rt_define_class("StageScaleMode", "Object", {});
        as3rt_set_prop(ssm, "SHOW_ALL", as3rt_make_string("showAll"));
        as3rt_set_prop(ssm, "NO_SCALE", as3rt_make_string("noScale"));
        as3rt_set_prop(ssm, "EXACT_FIT", as3rt_make_string("exactFit"));
        as3rt_set_prop(ssm,"NO_BORDER",as3rt_make_string("noBorder"));
        bind("StageScaleMode", "flash.display", ssm);
        auto quality=as3rt_define_class("StageQuality","Object",{});
        as3rt_set_prop(quality,"LOW",as3rt_make_string("low"));
        as3rt_set_prop(quality,"MEDIUM",as3rt_make_string("medium"));
        as3rt_set_prop(quality,"HIGH",as3rt_make_string("high"));
        as3rt_set_prop(quality,"BEST",as3rt_make_string("best"));
        for (auto v:{std::pair{"HIGH_8X8","8x8"},{"HIGH_8X8_LINEAR","8x8linear"},
                     {"HIGH_16X16","16x16"},{"HIGH_16X16_LINEAR","16x16linear"}})
            as3rt_set_prop(quality,v.first,as3rt_make_string(v.second));
        bind("StageQuality","flash.display",quality);
        uint64_t bm = as3rt_define_class("BlendMode", "Object", {});
        struct BV { const char* n; const char* v; };
        static const BV bvs[] = { {"NORMAL","normal"},{"ADD","add"},{"MULTIPLY","multiply"},{"SCREEN","screen"},
            {"OVERLAY","overlay"},{"HARDLIGHT","hardlight"},{"LIGHTEN","lighten"},{"DARKEN","darken"},{"DIFFERENCE","difference"},
            {"SUBTRACT","subtract"},{"INVERT","invert"},{"ALPHA","alpha"},{"ERASE","erase"},{"LAYER","layer"} };
        for (auto& b : bvs) as3rt_set_prop(bm, b.n, as3rt_make_string(b.v));
        bind("BlendMode", "flash.display", bm);
        auto snap=as3rt_define_class("PixelSnapping","Object",{});
        as3rt_set_prop(snap,"AUTO",as3rt_make_string("auto"));
        as3rt_set_prop(snap,"ALWAYS",as3rt_make_string("always"));
        as3rt_set_prop(snap,"NEVER",as3rt_make_string("never"));
        bind("PixelSnapping","flash.display",snap);
        // Error 类（AS3 中 new Error(msg) 是语言语义，但某些代码用 Error 类）
        // EventDispatcher：通用事件 API（非 DisplayObject 对象，如 KyoStageCtrler / LoaderInfo / URLLoader）
        uint64_t ed = existing("EventDispatcher");
        if (as3rt_tag_of(ed) != 10) ed = as3rt_define_class("EventDispatcher", "Object", {});
        as3rt_class_set_ctor(ed, as3rt_make_host_function("EventDispatcherCtor", noopCtorX));
        as3rt_class_add_method(ed, "addEventListener", as3rt_make_host_function("edAddEventListener", FlashApi::eventDispatcherAddHost));
        as3rt_class_add_method(ed, "removeEventListener", as3rt_make_host_function("edRemoveEventListener", FlashApi::eventDispatcherRemoveHost));
        as3rt_class_add_method(ed, "dispatchEvent", as3rt_make_host_function("edDispatchEvent", FlashApi::eventDispatcherDispatchHost));
        as3rt_class_add_method(ed, "hasEventListener", as3rt_make_host_function("edHasEventListener", FlashApi::eventDispatcherHasHost));
        as3rt_class_add_method(ed, "willTrigger", as3rt_make_host_function("edWillTrigger", DisplayList::hostWillTrigger));
        bind("EventDispatcher", "flash.events", ed);
        uint64_t emc = existing("EmbeddedMovieClip");
        if (as3rt_tag_of(emc) != 10) emc = as3rt_define_class("EmbeddedMovieClip", "MovieClip", {});
        as3rt_class_set_ctor(emc, as3rt_make_host_function("EmbeddedMovieClip", FlashApi::embeddedClipCtorHost));
        {
            uint64_t gd = as3rt_make_host_function("getMovieClipData", FlashApi::embeddedClipDataHost);
            as3rt_class_add_getter(emc, "movieClipData", gd);
        }
        bind("EmbeddedMovieClip", "flash.compiler.embed", emc);
        uint64_t stx = existing("SoundTransform");
        if (as3rt_tag_of(stx) != 10) stx = as3rt_define_class("SoundTransform", "Object", {});
        as3rt_class_set_ctor(stx, as3rt_make_host_function("SoundTransform", soundTransformCtor));
        bind("SoundTransform", "flash.media", stx);
        const auto errorCtor=as3rt_make_host_function("ErrorCtor",errCtorX);
        for (auto name:{"Error","TypeError","ReferenceError","ArgumentError","RangeError","VerifyError",
                       "SyntaxError","URIError","EvalError","DefinitionError","SecurityError"}) {
            auto cls=existing(name);
            as3rt_class_set_ctor(cls,errorCtor);
            as3rt_set_prop(cls,"length",as3rt_int(1));
        }
        for (auto name:{"IOError","EOFError","MemoryError","IllegalOperationError","InvalidSWFError",
                       "ScriptTimeoutError","StackOverflowError"})
            as3rt_class_set_ctor(existing(name),errorCtor);
        as3rt_class_add_method(existing("Error"),"toString",as3rt_make_host_function("toString",errStringX));
        as3rt_class_add_method(existing("Error"),"getStackTrace",as3rt_make_host_function("getStackTrace",errStackX));
        // DisplayObject/BitmapData/Bitmap/SimpleButton/TextField 等构造（确保已注册）
        for (const char* n : {"TextField","SimpleButton","Bitmap","BitmapData","Sound","SoundChannel","Loader","LoaderInfo","LoaderContext","Timer","TimerEvent","URLLoader","URLRequest","ByteArray","Dictionary","Namespace","QName","RegExp","Date","Vector","Array"}) {
            uint64_t c = existing(n);
            if (as3rt_tag_of(c) != 10) continue;
        }
        (void)ct;
    }
}

} // namespace bvn

namespace bvn {
#include "flash_global_text.inl"

static uint64_t fnIsNaN(uint64_t, int argc, uint64_t* argv) {
    if (argc>1) return globalArityError();
    if (argc < 1) return as3rt_boolv(true);
    double d = bvnrt_to_number(argv[0]);
    return as3rt_boolv(std::isnan(d));
}
static uint64_t fnIsFinite(uint64_t, int argc, uint64_t* argv) {
    if (argc>1) return globalArityError();
    if (argc < 1) return as3rt_boolv(false);
    double d = bvnrt_to_number(argv[0]);
    return as3rt_boolv(std::isfinite(d));
}
static uint64_t fnParseInt(uint64_t, int argc, uint64_t* argv) {
    if (argc>2) return globalArityError();
    return as3rt_double(as3rt_parse_int(exArg(argc,argv,0),exArg(argc,argv,1)));
}
static uint64_t fnParseFloat(uint64_t, int argc, uint64_t* argv) {
    if (argc>1) return globalArityError();
    return as3rt_double(as3rt_parse_float(exArg(argc,argv,0)));
}
static uint64_t fnGetQualifiedClassName(uint64_t, int argc, uint64_t* argv) {
    if (argc < 1) return as3rt_make_string("Object");
    return as3rt_make_string(as3rt_qualified_name(argv[0]));
}
static uint64_t fnGetQualifiedSuperclassName(uint64_t, int argc, uint64_t* argv) {
    auto name=as3rt_qualified_name(argc ? argv[0] : as3rt_undefined(),true);
    return name.empty() ? as3rt_null() : as3rt_make_string(name);
}

void flashApiInstallGlobals(uint64_t g) {
    auto set = [&](const char* n, uint64_t (*f)(uint64_t,int,uint64_t*),bool utility=false) {
        uint64_t fa = as3rt_make_host_function(n, f);
        as3rt_export_function(utility ? "flash.utils" : "",n,fa);
        as3rt_set_prop(g,n,fa);
        if (utility) as3rt_set_prop(g,std::string("flash.utils:")+n,fa);
    };
    set("trace", FlashApi::traceHost);
    set("isNaN", fnIsNaN);
    set("isFinite", fnIsFinite);
    set("parseInt", fnParseInt);
    set("parseFloat", fnParseFloat);
    set("getDefinitionByName", +[](uint64_t,int argc,uint64_t* argv) {
        std::string name=argc ? as3rt_to_string(argv[0]) : "";
        auto pos=name.find("::");
        if (pos!=std::string::npos) name.erase(pos,1);
        auto value=as3rt_materialize_definition(resolveScriptDefinition(as3rt_domain_current(),name));
        if (value) return value;
        as3rt_raise_error("ReferenceError","Error #1065: "+name+" is not defined");
        return as3rt_undefined();
    },true);
    set("describeType", FlashApi::describeTypeHost,true);
    set("getQualifiedClassName", fnGetQualifiedClassName,true);
    set("getQualifiedSuperclassName", fnGetQualifiedSuperclassName,true);
    set("getTimer", FlashApi::getTimerHost,true);
    set("setTimeout", FlashApi::setTimeoutHost,true);
    set("clearTimeout", FlashApi::clearTimeoutHost,true);
    set("setInterval", FlashApi::setIntervalHost,true);
    set("clearInterval", FlashApi::clearTimeoutHost,true);
    set("encodeURI",uri::encode<uri::Mode::Full>);
    set("encodeURIComponent",uri::encode<uri::Mode::Component>);
    set("decodeURI",uri::decode<uri::Mode::Full>);
    set("decodeURIComponent",uri::decode<uri::Mode::Component>);
    set("escape",uri::encode<uri::Mode::Escape>);
    set("unescape",uri::unescape);
    set("escapeMultiByte",uri::encode<uri::Mode::MultiByte>,true);
    set("unescapeMultiByte",uri::unescapeMulti,true);
    set("isXMLName",validXMLName);
    flashApiInstallNet(g);
}
} // namespace bvn


namespace bvn {
uint64_t FlashApi::eventDispatcherAddHost(uint64_t self, int argc, uint64_t* argv) {
    return DisplayList::hostAddEventListener(self,argc,argv);
}
uint64_t FlashApi::eventDispatcherRemoveHost(uint64_t self, int argc, uint64_t* argv) {
    return DisplayList::hostRemoveEventListener(self,argc,argv);
}
uint64_t FlashApi::eventDispatcherDispatchHost(uint64_t self, int argc, uint64_t* argv) {
    return DisplayList::hostDispatchEvent(self,argc,argv);
}
uint64_t FlashApi::eventDispatcherHasHost(uint64_t self, int argc, uint64_t* argv) {
    return DisplayList::hostHasEventListener(self,argc,argv);
}
} // namespace bvn
