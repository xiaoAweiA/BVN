#include "flash_filters.hpp"
#include "flash/flash_api.hpp"
#include "flash_pixels.hpp"
#include <algorithm>
#include <cmath>

namespace bvn {
namespace {
using Atom=uint64_t;
constexpr const char* names[]={"DropShadowFilter","BlurFilter","GlowFilter","BevelFilter",
    "GradientGlowFilter","ConvolutionFilter","ColorMatrixFilter","GradientBevelFilter","DisplacementMapFilter"};
constexpr const char* kinds[]={"dropShadow","blur","glow","bevel",
    "gradientGlow","convolution","colorMatrix","gradientBevel","displacement"};
int typeOf(Atom obj) {
    if (as3rt_tag_of(obj)!=7) return -1;
    auto name=as3rt_object_class_name(obj);
    auto pos=name.find_last_of(".:");
    if (pos!=name.npos) name.erase(0,pos+1);
    for (int i=0;i<=RtFilter::Displacement;++i) if (name==names[i]) return i;
    return -1;
}
double number(Atom a, double fallback=0) {
    double v=as3rt_to_number(a);
    return std::isfinite(v) ? std::clamp(v,-1.e20,1.e20) : fallback;
}
int count(Atom a, int limit) {
    return as3rt_tag_of(a)==9 ? int(std::clamp(number(as3rt_get_prop(a,"length")),0.,double(limit))) : 0;
}
double item(Atom a,int i) { return number(as3rt_get_prop(a,std::to_string(i))); }
uint32_t rgb(double c) { return uint32_t(int64_t(std::fmod(c,16777216.))) & 0xffffff; }
double alpha(double a) { return std::floor(std::clamp(a,0.,1.)*255.+1.e-7)/255.; }
enum Field { Matrix, Kernel, Colors, Alphas, Ratios, Alpha, Shadow, Highlight };
const char* keys[]={"matrix","matrix","colors","alphas","ratios","alpha","shadowAlpha","highlightAlpha"};
const char* storage[]={"__matrix","__matrix","__colors","__alphas","__ratios","__alpha","__shadowAlpha","__highlightAlpha"};
// The player copies vector-valued filter parameters in both directions. In
// particular, edits to f.matrix[0] only take effect after assigning it back.
template<Field F> Atom copyValue(Atom a, Atom self) {
    if constexpr (F>=Alpha) return as3rt_double(alpha(number(a)));
    auto out=as3rt_new_array();
    int n=count(a,F==Matrix ? 20 : F==Kernel ? 225 : 15);
    int size=n;
    if constexpr (F==Matrix) size=20;
    if constexpr (F==Kernel) {
        int x=int(std::clamp(number(as3rt_get_prop(self,"matrixX")),0.,15.));
        int y=int(std::clamp(number(as3rt_get_prop(self,"matrixY")),0.,15.));
        size=x*y;
    }
    for (int i=0;i<size;++i) {
        double v=i<n ? item(a,i) : (F==Matrix && !n && (i%6)==0 ? 1 : 0);
        if constexpr (F==Colors) v=rgb(v);
        if constexpr (F==Alphas) v=alpha(v);
        if constexpr (F==Ratios) v=int(std::clamp(v,0.,255.));
        as3rt_array_push(out,as3rt_double(v));
    }
    return out;
}
template<Field F> Atom getField(Atom self,int,Atom*) {
    return copyValue<F>(as3rt_get_own_prop(self,storage[F]),self);
}
template<Field F> Atom setField(Atom self,int argc,Atom* args) {
    if (argc) as3rt_set_prop(self,storage[F],copyValue<F>(args[0],self));
    return as3rt_undefined();
}
template<Field F> void field(Atom cls) {
    as3rt_class_add_getter(cls,keys[F],as3rt_make_host_function(std::string("getFilter")+keys[F],getField<F>));
    as3rt_class_add_setter(cls,keys[F],as3rt_make_host_function(std::string("setFilter")+keys[F],setField<F>));
}
constexpr const char* modes[]={"wrap","clamp","ignore","color"};
int modeIndex(const std::string& text) {
    for (int i=0;i<4;++i) if (text==modes[i]) return i;
    return -1;
}
Atom point(int x,int y) {
    return as3rt_instance_new(as3rt_domain_get_definition(0,"Point"),{as3rt_int(x),as3rt_int(y)});
}
enum MapField { MapBitmap, MapPoint, ComponentX, ComponentY, ScaleX, ScaleY, Mode, Color };
constexpr const char* mapNames[]={"mapBitmap","mapPoint","componentX","componentY","scaleX","scaleY","mode","color"};
constexpr const char* mapStorage[]={"__mapBitmap","__mapPoint","__componentX","__componentY","__scaleX","__scaleY","__mode","__color"};
template<MapField F> Atom getMap(Atom self,int,Atom*) {
    if constexpr (F==MapPoint) {
        return point(int(number(as3rt_get_own_prop(self,"__mapX"))),int(number(as3rt_get_own_prop(self,"__mapY"))));
    }
    auto value=as3rt_get_own_prop(self,mapStorage[F]);
    if constexpr (F==MapBitmap) return bitmapAlias(value);
    return value;
}
template<MapField F> Atom setMap(Atom self,int argc,Atom* args) {
    if (!argc) return as3rt_undefined();
    Atom value=args[0];
    if constexpr (F==MapPoint) {
        auto coord=[&](const char* key) {
            auto v=as3rt_tag_of(value)==7 ? number(as3rt_get_prop(value,key)) : 0.;
            return as3rt_int(int(std::clamp(v,-2147483648.,2147483647.)));
        };
        as3rt_set_prop(self,"__mapX",coord("x"));
        as3rt_set_prop(self,"__mapY",coord("y"));
        return as3rt_undefined();
    } else if constexpr (F==MapBitmap) {
        if (as3rt_tag_of(value)!=7) value=as3rt_null();
    } else if constexpr (F==Mode) {
        auto index=modeIndex(as3rt_to_string(value));
        if (index<0) {
            as3rt_raise_error("ArgumentError","Error #2008: Parameter mode must be one of the accepted values.");
            return as3rt_undefined();
        }
        value=as3rt_make_string(modes[index]);
    } else if constexpr (F==ScaleX || F==ScaleY) {
        value=as3rt_double(std::clamp(number(value),-65535.,65535.));
    } else if constexpr (F==Color) value=as3rt_int(rgb(number(value)));
    else value=as3rt_double(uint32_t(int64_t(std::fmod(number(value),4294967296.))));
    as3rt_set_prop(self,mapStorage[F],value);
    return as3rt_undefined();
}
template<MapField F> void mapField(Atom cls) {
    as3rt_class_add_getter(cls,mapNames[F],as3rt_make_host_function(std::string("getMap.")+mapNames[F],getMap<F>));
    as3rt_class_add_setter(cls,mapNames[F],as3rt_make_host_function(std::string("setMap.")+mapNames[F],setMap<F>));
}
template<class Range> Atom arrayOf(const Range& values) {
    Atom arr=as3rt_new_array();
    for (auto v:values) as3rt_array_push(arr,as3rt_double(v));
    return arr;
}
void populate(Atom self, const RtFilter& f, int argc=0, Atom* args=nullptr) {
    int i=0;
    auto arg=[&](const char* key,Atom val){
        as3rt_set_prop(self,key,i<argc ? args[i] : val);
        ++i;
    };
    auto num=[&](const char* key,double val){ arg(key,as3rt_double(val)); };
    auto flag=[&](const char* key,bool val){ arg(key,as3rt_boolv(val)); };
    if (f.type==RtFilter::Displacement) {
        const DisplacementMap empty;
        const auto& d=f.displacement ? *f.displacement : empty;
        arg("mapBitmap",d.bitmap ? d.bitmap : as3rt_null());
        arg("mapPoint",f.displacement ? point(d.x,d.y) : as3rt_null());
        num("componentX",d.componentX); num("componentY",d.componentY);
        num("scaleX",d.scaleX); num("scaleY",d.scaleY);
        arg("mode",as3rt_make_string(modes[d.mode]));
        num("color",f.rgb); num("alpha",f.alpha);
        return;
    }
    if (f.type==RtFilter::ColorMatrix) {
        arg("matrix",arrayOf(f.matrix));
        return;
    }
    if (f.type==RtFilter::Convolution) {
        num("matrixX",f.matrixX); num("matrixY",f.matrixY);
        arg("matrix",arrayOf(f.kernel)); num("divisor",f.divisor); num("bias",f.bias);
        flag("preserveAlpha",f.preserveAlpha); flag("clamp",f.clamp);
        num("color",f.rgb); num("alpha",f.alpha);
        return;
    }
    if (f.type!=RtFilter::Glow && f.type!=RtFilter::Blur) {
        num("distance",f.distance); num("angle",f.angle);
    }
    if (f.type==RtFilter::Bevel) {
        num("highlightColor",f.highlightColor); num("highlightAlpha",f.highlightAlpha);
        num("shadowColor",f.rgb); num("shadowAlpha",f.alpha);
    } else if (f.type==RtFilter::GradientGlow || f.type==RtFilter::GradientBevel) {
        auto c=as3rt_new_array(),a=as3rt_new_array(),r=as3rt_new_array();
        for (const auto& s:f.stops) {
            as3rt_array_push(c,as3rt_int(s.color)); as3rt_array_push(a,as3rt_double(s.alpha));
            as3rt_array_push(r,as3rt_int(s.ratio));
        }
        arg("colors",c); arg("alphas",a); arg("ratios",r);
    } else if (f.type!=RtFilter::Blur) {
        num("color",f.rgb); num("alpha",f.alpha);
    }
    num("blurX",f.blurX); num("blurY",f.blurY);
    if (f.type!=RtFilter::Blur) num("strength",f.strength);
    num("quality",f.quality);
    if (f.type==RtFilter::Blur) return;
    if (f.type==RtFilter::DropShadow || f.type==RtFilter::Glow) flag("inner",f.inner);
    else arg("type",as3rt_make_string(f.inner ? "inner" : f.full ? "full" : "outer"));
    flag("knockout",f.knockout);
    if (f.type==RtFilter::DropShadow) flag("hideObject",f.hideObject);
}
} // namespace

const char* filterClassName(RtFilter::Type t) { return names[t]; }
const char* filterShortName(RtFilter::Type t) { return kinds[t]; }

void installFilterAccessors(Atom cls,RtFilter::Type t) {
    if (t==RtFilter::Displacement) {
        mapField<MapBitmap>(cls); mapField<MapPoint>(cls);
        mapField<ComponentX>(cls); mapField<ComponentY>(cls);
        mapField<ScaleX>(cls); mapField<ScaleY>(cls);
        mapField<Mode>(cls); mapField<Color>(cls); field<Alpha>(cls);
    }
    if (t==RtFilter::ColorMatrix) field<Matrix>(cls);
    if (t==RtFilter::Convolution) field<Kernel>(cls);
    if (t==RtFilter::Bevel) { field<Highlight>(cls); field<Shadow>(cls); }
    if (t==RtFilter::Glow || t==RtFilter::DropShadow || t==RtFilter::Convolution) field<Alpha>(cls);
    if (t==RtFilter::GradientGlow || t==RtFilter::GradientBevel) {
        field<Colors>(cls); field<Alphas>(cls); field<Ratios>(cls);
    }
}

Atom FlashApi::filterCtorHost(Atom self,int argc,Atom* args) {
    int t=typeOf(self);
    if (t<0) return as3rt_undefined();
    RtFilter f;
    f.type=RtFilter::Type(t); f.blurX=f.blurY=4;
    f.distance=4; f.angle=45; f.inner=t==RtFilter::Bevel || t==RtFilter::GradientGlow || t==RtFilter::GradientBevel;
    if (t==RtFilter::Glow) { f.rgb=0xff0000; f.strength=2; f.blurX=f.blurY=6; }
    if (t==RtFilter::Convolution || t==RtFilter::Displacement) f.alpha=0;
    if (t==RtFilter::ColorMatrix) for (int j=0;j<20;j+=6) f.matrix[j]=1;
    populate(self,f,argc,args);
    return as3rt_undefined();
}

bool refreshDisplacement(RtFilter& f) {
    if (!f.displacement || !FlashApi::active) return false;
    auto& d=*f.displacement;
    auto& surfaces=FlashApi::active->display().surfaces;
    auto i=surfaces.find(d.bitmap);
    auto image=i==surfaces.end() ? nullptr : bitmapSnapshot(i->second);
    if (image==d.image) return false;
    d.image=std::move(image);
    return true;
}

bool readFilter(Atom obj,RtFilter& f) {
    int type=typeOf(obj);
    if (type<0) return false;
    f=RtFilter{};
    f.type=RtFilter::Type(type);
    auto get=[&](const char* key){ return as3rt_get_prop(obj,key); };
    auto num=[&](const char* key){ return number(get(key)); };
    auto flag=[&](const char* key){ return as3rt_to_bool(get(key))!=0; };
    if (type==RtFilter::Displacement) {
        f.displacement=std::make_shared<DisplacementMap>();
        auto& d=*f.displacement;
        d.bitmap=as3rt_get_own_prop(obj,"__mapBitmap");
        d.x=int(number(as3rt_get_own_prop(obj,"__mapX")));
        d.y=int(number(as3rt_get_own_prop(obj,"__mapY")));
        d.componentX=unsigned(num("componentX")); d.componentY=unsigned(num("componentY"));
        d.scaleX=num("scaleX"); d.scaleY=num("scaleY");
        d.mode=DisplacementMap::Mode(std::max(0,modeIndex(as3rt_to_string(get("mode")))));
        f.rgb=rgb(num("color")); f.alpha=float(num("alpha"));
        refreshDisplacement(f);
        return true;
    }
    if (type==RtFilter::ColorMatrix) {
        Atom m=get("matrix");
        for (int i=0;i<20;++i) f.matrix[i]=float(item(m,i));
        return true;
    }
    if (type==RtFilter::Convolution || type==RtFilter::DropShadow || type==RtFilter::Glow) {
        f.rgb=rgb(num("color")); f.alpha=float(std::clamp(num("alpha"),0.,1.));
    }
    if (type==RtFilter::Convolution) {
        f.matrixX=int(std::clamp(num("matrixX"),0.,15.));
        f.matrixY=int(std::clamp(num("matrixY"),0.,15.));
        f.preserveAlpha=flag("preserveAlpha"); f.clamp=flag("clamp");
        f.divisor=float(num("divisor")); f.bias=float(num("bias"));
        Atom m=get("matrix");
        for (int i=0;i<f.matrixX*f.matrixY;++i) f.kernel.push_back(float(item(m,i)));
        return true;
    }
    f.blurX=float(std::clamp(num("blurX"),0.,255.));
    f.blurY=float(std::clamp(num("blurY"),0.,255.));
    f.quality=int(std::clamp(num("quality"),0.,15.));
    if (type==RtFilter::Blur) return true;
    f.strength=float(std::clamp(num("strength"),0.,255.));
    f.knockout=flag("knockout");
    if (type==RtFilter::Glow || type==RtFilter::DropShadow) f.inner=flag("inner");
    else {
        auto mode=as3rt_to_string(get("type"));
        f.inner=mode=="inner"; f.full=mode=="full";
    }
    if (type==RtFilter::Glow) return true;
    f.distance=float(std::clamp(num("distance"),-65535.,65535.));
    f.angle=float(std::fmod(num("angle"),360.));
    if (type==RtFilter::DropShadow) f.hideObject=flag("hideObject");
    else if (type==RtFilter::Bevel) {
        f.rgb=rgb(num("shadowColor")); f.alpha=float(std::clamp(num("shadowAlpha"),0.,1.));
        f.highlightColor=rgb(num("highlightColor")); f.highlightAlpha=float(std::clamp(num("highlightAlpha"),0.,1.));
    } else {
        Atom c=get("colors"), a=get("alphas"), r=get("ratios");
        int size=std::min({count(c,15),count(a,15),count(r,15)});
        for (int i=0;i<size;++i)
            f.stops.push_back({rgb(item(c,i)),float(std::clamp(item(a,i),0.,1.)),uint8_t(std::clamp(item(r,i),0.,255.))});
        std::stable_sort(f.stops.begin(),f.stops.end(),[](auto x,auto y){return x.ratio<y.ratio;});
    }
    return true;
}

Atom writeFilter(const RtFilter& f) {
    auto name=filterClassName(f.type);
    auto obj=as3rt_new_object(name), cls=as3rt_class_get(name);
    if (as3rt_tag_of(cls)==10) as3rt_copy_class_methods(obj,cls);
    populate(obj,f);
    return obj;
}

Atom cloneFilter(Atom obj,int,Atom*) {
    RtFilter f;
    return readFilter(obj,f) ? writeFilter(f) : as3rt_null();
}

Atom generateFilterRect(Atom self,int argc,Atom* args) {
    if (argc<2) return as3rt_null();
    RtFilter f;
    bool valid=readFilter(args[1],f);
    auto m=valid ? bitmapFilterMargins(f) : FilterMargins{};
    auto get=[&](const char* key){return number(as3rt_get_prop(args[0],key));};
    double x=get("x"),y=get("y"),w=get("width"),h=get("height");
    // AIR rounds both edges and intersects the source with the receiving
    // bitmap before padding. Inner effects also clip the expanded result.
    double right=std::round(x+w),bottom=std::round(y+h);
    x=std::max(0.,std::round(x)); y=std::max(0.,std::round(y));
    auto& surfaces=FlashApi::active->display().surfaces;
    auto it=surfaces.find(self);
    if (it==surfaces.end()) return as3rt_null();
    const double width=it->second.width,height=it->second.height;
    right=std::min(right,width); bottom=std::min(bottom,height);
    bool empty=x>right || y>bottom;
    // The bundled player represents a disjoint pixel rect with this
    // origin. Zero-sized, intersecting requests still get the margins.
    if (empty) x=y=right=bottom=134217727.;
    if (!empty || !valid || !f.inner) {
        x-=m.left; y-=m.top; right+=m.right; bottom+=m.bottom;
    }
    if (!empty && valid && f.inner) {
        x=std::max(0.,x); y=std::max(0.,y);
        right=std::min(right,width); bottom=std::min(bottom,height);
    }
    return as3rt_instance_new(as3rt_domain_get_definition(0,"Rectangle"),{
        as3rt_double(x),as3rt_double(y),as3rt_double(right-x),as3rt_double(bottom-y)});
}
} // namespace bvn
