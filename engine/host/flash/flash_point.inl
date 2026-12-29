// The public Point fields are native Number slots. Work in doubles all
// the way through the math, without converting through display twips.
namespace {
extern "C" uint64_t bvnrt_op_istype(uint64_t,uint64_t);
struct XY {
    double x,y;
    static XY read(Atom p) {
        XY result{};
        if (as3rt_read_point(p,result.x,result.y)) return result;
        return {coordinate(p,"x"),coordinate(p,"y")};
    }
    double length() const {return std::sqrt(x*x+y*y);}
    void write(Atom p) const {
        if (as3rt_write_point(p,x,y)) return;
        as3rt_set_prop(p,"x",as3rt_double(x));
        as3rt_set_prop(p,"y",as3rt_double(y));
    }
    Atom make() const {
        auto p=as3rt_new_object("Point");
        as3rt_copy_class_methods(p,as3rt_domain_get_definition(0,"Point"));
        write(p);
        return p;
    }
};
bool pointArgument(Atom p) {
    int tag=as3rt_tag_of(p);
    if (tag==4 || tag==5)
        as3rt_raise_error("TypeError","Error #1009: Cannot access a property or method of a null object reference.");
    else if (tag==7 && as3rt_to_bool(bvnrt_op_istype(p,as3rt_domain_get_definition(0,"Point"))))
        return true;
    else as3rt_raise_error("TypeError","Error #1034: Expected Point.");
    return false;
}
enum class PointOp { Add, Subtract, Clone, Equals, Copy, Normalize, Offset, Set, Text, Distance, Interpolate, Polar };
template<PointOp op> Atom pointMethod(Atom self,int n,Atom* a) {
    constexpr int argc=op==PointOp::Clone || op==PointOp::Text ? 0 :
        op==PointOp::Offset || op==PointOp::Set || op==PointOp::Polar || op==PointOp::Distance ? 2 :
        op==PointOp::Interpolate ? 3 : 1;
    if (n!=argc) {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
        return as3rt_undefined();
    }
    if constexpr (op==PointOp::Polar) {
        double radius=exNum(n,a,0),angle=exNum(n,a,1);
        return XY{radius*std::cos(angle),radius*std::sin(angle)}.make();
    } else if constexpr (op==PointOp::Distance || op==PointOp::Interpolate) {
        if (!pointArgument(a[0]) || !pointArgument(a[1])) return as3rt_undefined();
        auto p=XY::read(a[0]),q=XY::read(a[1]);
        if constexpr (op==PointOp::Distance)
            return as3rt_double(XY{p.x-q.x,p.y-q.y}.length());
        double f=exNum(n,a,2);
        return XY{q.x+f*(p.x-q.x),q.y+f*(p.y-q.y)}.make();
    } else {
        auto p=XY::read(self);
        if constexpr (op==PointOp::Clone) return p.make();
        else if constexpr (op==PointOp::Text)
            return as3rt_make_string("(x="+as3rt_to_string(as3rt_double(p.x))+
                                     ", y="+as3rt_to_string(as3rt_double(p.y))+")");
        else if constexpr (op==PointOp::Set || op==PointOp::Offset) {
            XY q{exNum(n,a,0),exNum(n,a,1)};
            if constexpr (op==PointOp::Offset) { q.x+=p.x; q.y+=p.y; }
            q.write(self);
        } else if constexpr (op==PointOp::Normalize) {
            const auto size=exNum(n,a,0),len=p.length();
            if (len>0) {
                double factor=size/len;
                XY{factor*p.x,factor*p.y}.write(self);
            }
        } else {
            if (!pointArgument(a[0])) return as3rt_undefined();
            auto q=XY::read(a[0]);
            if constexpr (op==PointOp::Add) return XY{p.x+q.x,p.y+q.y}.make();
            if constexpr (op==PointOp::Subtract) return XY{p.x-q.x,p.y-q.y}.make();
            if constexpr (op==PointOp::Equals) return as3rt_boolv(p.x==q.x && p.y==q.y);
            if constexpr (op==PointOp::Copy) q.write(self);
        }
    }
    return as3rt_undefined();
}
void installPoint(Atom cls) {
    as3rt_set_class_attributes(cls,1,0x16);
    auto method=[&](const char* name, RectFn fn) {
        as3rt_class_add_method(cls,name,as3rt_make_host_function(name,fn));
    };
    as3rt_class_add_getter(cls,"length",as3rt_make_host_function("length",+[](Atom p,int,Atom*) {
        return as3rt_double(XY::read(p).length());
    },true));
    method("clone",pointMethod<PointOp::Clone>);
    method("add",pointMethod<PointOp::Add>);
    method("subtract",pointMethod<PointOp::Subtract>);
    method("equals",pointMethod<PointOp::Equals>);
    method("copyFrom",pointMethod<PointOp::Copy>);
    method("setTo",pointMethod<PointOp::Set>);
    method("normalize",pointMethod<PointOp::Normalize>);
    method("offset",pointMethod<PointOp::Offset>);
    method("toString",pointMethod<PointOp::Text>);
    as3rt_set_prop(cls,"distance",as3rt_make_host_function("distance",pointMethod<PointOp::Distance>));
    as3rt_set_prop(cls,"interpolate",as3rt_make_host_function("interpolate",pointMethod<PointOp::Interpolate>));
    as3rt_set_prop(cls,"polar",as3rt_make_host_function("polar",pointMethod<PointOp::Polar>));
}
} // namespace
