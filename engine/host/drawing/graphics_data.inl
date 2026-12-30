extern "C" int32_t bvnrt_to_int(uint64_t);
// Graphics data records retain their source vectors. drawGraphicsData reads
// the current values and copies geometry into the normal graphics state.
namespace graphicsData {
using Value=uint64_t;
using Method=Value(*)(Value,int,Value*);
static Value str(const char* s) { return as3rt_make_string(s); }
static Value get(Value self,const char* key) { return as3rt_get_prop(self,key); }
static bool empty(Value v) { return as3rt_tag_of(v)==4 || as3rt_tag_of(v)==5; }
static bool nonzero(Value rule) {
    auto s=as3rt_to_string(rule);
    if (s!="evenOdd" && s!="nonZero")
        as3rt_raise_error("ArgumentError","Error #2008: Parameter winding must be one of the accepted values.");
    return s=="nonZero";
}
static Value setWinding(Value self,int n,Value* a) {
    if (n) {
        nonzero(a[0]);
        if (!as3rt_exception_pending()) as3rt_set_prop(self,"_graphicsWinding",a[0]);
    }
    return as3rt_undefined();
}
static Value pathVector(Value self,const char* key,const char* element) {
    auto v=get(self,key);
    if (empty(v)) {
        v=as3rt_instance_new(as3rt_vector_class(as3rt_class_get(element)),{});
        as3rt_set_prop(self,key,v);
    }
    return v;
}
static constexpr int arity[]={0,2,2,4,4,4,6};
template<int command> static Value record(Value self,int n,Value* a) {
    bool wide=command==4 || command==5;
    const int length=wide ? 2 : arity[command];
    if (n<length) {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
        return as3rt_undefined();
    }
    auto commands=pathVector(self,"commands","int");
    auto coords=pathVector(self,"data","Number");
    as3rt_array_push(commands,as3rt_int(command));
    if (wide) {
        as3rt_array_push(coords,as3rt_double(0));
        as3rt_array_push(coords,as3rt_double(0));
    }
    for (int i=0;i<length && !as3rt_exception_pending();i++)
        as3rt_array_push(coords,as3rt_double(as3rt_to_number(a[i])));
    return as3rt_undefined();
}
static int length(Value v) {
    return empty(v) ? 0 : bvnrt_to_int(get(v,"length"));
}
static Value path(Value self,int n,Value* a) {
    if (n<2 || empty(a[0]) || empty(a[1])) return as3rt_undefined();
    const bool winding=n>2 && nonzero(a[2]);
    auto s=state(self);
    if (!s || as3rt_exception_pending()) return as3rt_undefined();
    int count=length(a[0]),size=length(a[1]),offset=0;
    s->pathOpen=false;
    for (int i=0;i<count && !as3rt_exception_pending();++i) {
        int cmd=bvnrt_to_int(as3rt_get_prop(a[0],std::to_string(i)));
        if (cmd<1 || cmd>6) continue;
        int used=arity[cmd];
        if (size-offset<used) break;
        Value coords[6];
        for (int j=0;j<used;++j) coords[j]=as3rt_get_prop(a[1],std::to_string(offset++));
        switch(cmd) {
        case 1: case 4: pathCommand<Segment::Move>(self,2,coords+used-2);break;
        case 2: case 5: pathCommand<Segment::Line>(self,2,coords+used-2);break;
        case 3: pathCommand<Segment::Quad>(self,4,coords);break;
        case 6: pathCommand<Segment::Cubic>(self,6,coords);break;
        }
    }
    if (s->pathOpen) s->shapes.back().nonzero=winding;
    s->pathOpen=false;
    return as3rt_undefined();
}
static Value draw(Value self,int n,Value* a) {
    if (!n) return as3rt_undefined();
    auto paint=[&](Value fill,bool pen) {
        const auto name=as3rt_object_class_name(fill);
        if (name=="GraphicsSolidFill" && !pen)
            as3rt_call_method(self,"beginFill",{get(fill,"color"),get(fill,"alpha")});
        else if (name=="GraphicsBitmapFill")
            as3rt_call_method(self,pen?"lineBitmapStyle":"beginBitmapFill",
                {get(fill,"bitmapData"),get(fill,"matrix"),get(fill,"repeat"),get(fill,"smooth")});
        else if (name=="GraphicsGradientFill")
            as3rt_call_method(self,pen?"lineGradientStyle":"beginGradientFill",
                {get(fill,"type"),get(fill,"colors"),get(fill,"alphas"),get(fill,"ratios"),
                 get(fill,"matrix"),get(fill,"spreadMethod"),get(fill,"interpolationMethod"),get(fill,"focalPointRatio")});
        else if (name=="GraphicsEndFill") as3rt_call_method(self,"endFill",{});
    };
    int count=length(a[0]);
    for (int i=0;i<count && !as3rt_exception_pending();++i) {
        auto item=as3rt_get_prop(a[0],std::to_string(i));
        if (empty(item)) continue;
        auto name=as3rt_object_class_name(item);
        if (name=="GraphicsPath") {
            Value args[]={get(item,"commands"),get(item,"data"),get(item,"winding")};
            path(self,3,args);
        } else if (name=="GraphicsStroke") {
            auto ink=get(item,"fill"),width=get(item,"thickness");
            if (empty(ink) || std::isnan(as3rt_to_number(width))) {
                as3rt_call_method(self,"lineStyle",{});
                continue;
            }
            bool solid=as3rt_object_class_name(ink)=="GraphicsSolidFill";
            as3rt_call_method(self,"lineStyle",{width,solid?get(ink,"color"):as3rt_int(0),
                solid?get(ink,"alpha"):as3rt_double(1),get(item,"pixelHinting"),get(item,"scaleMode"),
                get(item,"caps"),get(item,"joints"),get(item,"miterLimit")});
            if (!solid) paint(ink,true);
        } else paint(item,false);
    }
    return as3rt_undefined();
}
// Two quadratic arcs per corner, in clockwise order.
static Value corners(Value self,int n,Value* a) {
    if (n<8) return as3rt_undefined();
    float x=number(a[0]),y=number(a[1]),w=number(a[2]),h=number(a[3]);
    if (!w || !h) return as3rt_undefined();
    float maxR=std::min(std::abs(w),std::abs(h));
    auto r=[&](int k){return std::clamp(number(a[k]),0.f,maxR);};
    float tl=r(4),tr=r(5),bl=r(6),br=r(7);
    float sx=w>0?1.f:-1.f,sy=h>0?1.f:-1.f;
    auto point=[&](float X,float Y,bool start=false){
        Value p[]={as3rt_double(x+sx*X),as3rt_double(y+sy*Y)};
        if (start) pathCommand<Segment::Move>(self,2,p);
        else pathCommand<Segment::Line>(self,2,p);
    };
    auto arc=[&](float cx,float cy,float radius,float u,float v){
        if (!radius) return;
        constexpr float t=.41421356237f,c=.70710678118f;
        auto curve=[&](float f,float g,float h,float j){
            Value args[]={as3rt_double(x+sx*(cx+radius*f)),as3rt_double(y+sy*(cy+radius*g)),
                          as3rt_double(x+sx*(cx+radius*h)),as3rt_double(y+sy*(cy+radius*j))};
            pathCommand<Segment::Quad>(self,4,args);
        };
        curve(u-t*v,v+t*u,c*(u-v),c*(u+v));
        curve(t*u-v,t*v+u,-v,u);
    };
    w=std::abs(w);h=std::abs(h);
    point(tl,0,true);
    point(w-tr,0); arc(w-tr,tr,tr,0,-1);
    point(w,h-br); arc(w-br,h-br,br,1,0);
    point(bl,h); arc(bl,h-bl,bl,0,1);
    point(0,tl); arc(tl,tl,tl,-1,0);
    if (auto s=state(self)) s->pathOpen=false;
    return as3rt_undefined();
}
static Value init(Value self,int n,Value* a) {
    int i=0;
    auto field=[&](const char* key,Value def){
        as3rt_set_prop(self,key,i<n?a[i]:def);++i;
    };
    auto name=as3rt_object_class_name(self);
    if (name=="GraphicsPath") {
        field("commands",as3rt_null());field("data",as3rt_null());
        field("winding",str("evenOdd"));
    } else if (name=="GraphicsSolidFill") {
        field("color",as3rt_int(0));field("alpha",as3rt_double(1));
    } else if (name=="GraphicsBitmapFill") {
        field("bitmapData",as3rt_null());field("matrix",as3rt_null());
        field("repeat",as3rt_boolv(true));field("smooth",as3rt_boolv(false));
    } else if (name=="GraphicsGradientFill") {
        field("type",str("linear"));field("colors",as3rt_null());field("alphas",as3rt_null());
        field("ratios",as3rt_null());field("matrix",as3rt_null());field("spreadMethod",str("pad"));
        field("interpolationMethod",str("rgb"));field("focalPointRatio",as3rt_double(0));
    } else if (name=="GraphicsStroke") {
        field("thickness",as3rt_double(NAN));field("pixelHinting",as3rt_boolv(false));
        field("scaleMode",str("normal"));field("caps",str("none"));field("joints",str("round"));
        field("miterLimit",as3rt_double(3));field("fill",as3rt_null());
    }
    return as3rt_undefined();
}
static void install(Value g) {
    auto define=[&](const std::string& name,const char* kind=nullptr){
        std::vector<std::string> interfaces;
        if (kind) interfaces={"IGraphicsData",kind};
        auto cls=as3rt_define_class(name,"Object",interfaces);
        as3rt_set_prop(g,name,cls);
        as3rt_set_prop(g,"flash.display:"+name,cls);
        as3rt_set_package_class("flash.display."+name,cls);
        if (kind) as3rt_class_set_ctor(cls,as3rt_make_host_function(name,init));
        else {
            as3rt_set_class_attributes(cls,5,0x16);
            as3rt_class_set_ctor(cls,as3rt_make_host_function("interface",+[](Value,int,Value*) {
                as3rt_raise_error("VerifyError","Error #1001: The method is not implemented.");
                return as3rt_undefined();
            }));
        }
        return cls;
    };
    for (auto name:{"IGraphicsData","IGraphicsPath","IGraphicsFill","IGraphicsStroke"}) define(name);
    auto solid=define("GraphicsSolidFill","IGraphicsFill");
    as3rt_class_field(solid,"color",As3Field::UInt);
    as3rt_class_field(solid,"alpha",As3Field::Number);
    auto bitmap=define("GraphicsBitmapFill","IGraphicsFill");
    for (auto name:{"repeat","smooth"}) as3rt_class_field(bitmap,name,As3Field::Boolean);
    auto grad=define("GraphicsGradientFill","IGraphicsFill");
    as3rt_class_field(grad,"focalPointRatio",As3Field::Number);
    define("GraphicsEndFill","IGraphicsFill");
    auto pen=define("GraphicsStroke","IGraphicsStroke");
    as3rt_class_field(pen,"thickness",As3Field::Number);
    as3rt_class_field(pen,"miterLimit",As3Field::Number);
    as3rt_class_field(pen,"pixelHinting",As3Field::Boolean);
    auto cls=define("GraphicsPath","IGraphicsPath");
    as3rt_class_add_setter(cls,"winding",as3rt_make_host_function("winding",setWinding));
    as3rt_class_add_getter(cls,"winding",as3rt_make_host_function("winding",
        +[](Value self,int,Value*){return get(self,"_graphicsWinding");}));
    auto bind=[&](const char* name,Method fn){
        as3rt_class_add_method(cls,name,as3rt_make_host_function(name,fn));
    };
    bind("moveTo",record<1>);bind("lineTo",record<2>);bind("curveTo",record<3>);
    bind("wideMoveTo",record<4>);bind("wideLineTo",record<5>);bind("cubicCurveTo",record<6>);
}
} // namespace graphicsData
