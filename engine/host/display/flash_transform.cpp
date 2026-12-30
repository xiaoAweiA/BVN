#include "flash_transform.hpp"
#include "flash_projection.hpp"
#include "flash_matrix3d.hpp"
#include "display_twips.hpp"
#include "bvn/as3rt.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <vector>

namespace bvn {
extern "C" int32_t bvnrt_to_i32(uint64_t);
extern "C" uint64_t bvnrt_op_istype(uint64_t,uint64_t);
namespace {

using Atom = uint64_t;
using HostMethod = Atom (*)(Atom, int, Atom*);
constexpr double radians = 3.14159265358979323846 / 180;
constexpr char ownerKey[] = "\x01owner";
constexpr char perspectiveKey[] = "\x01perspective";
constexpr char attachedKey[] = "\x01matrix3DRef";

double number(Atom obj, const char* field) {
    return as3rt_to_number(as3rt_get_prop(obj,field));
}
double argument(int argc, Atom* argv, int i, double fallback = 0) {
    return i < argc ? as3rt_to_number(argv[i]) : fallback;
}
void set(Atom obj, const char* field, double n) {
    as3rt_set_prop(obj, field, as3rt_double(n));
}
bool object(Atom value) { return as3rt_tag_of(value) == 7; }
Atom fail(const char* kind, const char* code) {
    as3rt_raise_error(kind, code);
    return as3rt_undefined();
}
Atom nullArgument() { return fail("TypeError", "Error #2007"); }
Atom nullReference() { return fail("TypeError", "Error #1009"); }
Atom make(const char* type, std::initializer_list<double> components) {
    std::vector<Atom> args;
    args.reserve(components.size());
    for (double v : components) args.push_back(as3rt_double(v));
    // Native geometry results belong to the system domain, even when
    // the caller defines an unrelated class with the same short name.
    return as3rt_instance_new(as3rt_domain_get_definition(0,type),args);
}
void method(Atom cls, const char* name, HostMethod fn) {
    as3rt_class_add_method(cls, name, as3rt_make_host_function(name,fn));
}
void property(Atom cls, const char* name, HostMethod get, HostMethod put = nullptr) {
    as3rt_class_add_getter(cls, name, as3rt_make_host_function(name,get));
    if (put) as3rt_class_add_setter(cls, name, as3rt_make_host_function(name,put));
}
Atom geometryType(Atom global, const std::string& name, HostMethod ctor) {
    auto cls = as3rt_class_get(name);
    if (as3rt_tag_of(cls) != 10) cls = as3rt_define_class(name,"Object",{});
    as3rt_class_set_ctor(cls,as3rt_make_host_function(name,ctor));
    as3rt_set_prop(global,name,cls);
    as3rt_set_prop(global,"flash.geom:"+name,cls);
    as3rt_set_package_class("flash.geom."+name,cls);
    return cls;
}

// Matrix is a mutable AS3 Number value type. Only DisplayObject assignments
// quantize the translation to twips, never intermediate matrix operations.
struct Affine {
    double a = 1, b = 0, c = 0, d = 1, tx = 0, ty = 0;
    Affine mul(const Affine& m) const {
        return {a*m.a + c*m.b, b*m.a + d*m.b,
                a*m.c + c*m.d, b*m.c + d*m.d,
                a*m.tx + c*m.ty + tx, b*m.tx + d*m.ty + ty};
    }
    Atom copy() const { return make("Matrix",{a,b,c,d,tx,ty}); }
    Atom store(Atom obj) const {
        set(obj,"a",a); set(obj,"b",b); set(obj,"c",c); set(obj,"d",d);
        set(obj,"tx",tx); set(obj,"ty",ty);
        return as3rt_undefined();
    }
};
Affine matrixOf(Atom obj) {
    return {number(obj,"a"),number(obj,"b"),number(obj,"c"),number(obj,"d"),number(obj,"tx"),number(obj,"ty")};
}
Affine rotated(double sx, double sy, double angle, double tx = 0, double ty = 0) {
    const auto cs = std::cos(angle), sn = std::sin(angle);
    return {sx*cs,sy*sn,-sx*sn,sy*cs,tx,ty};
}

template<bool delta>
Atom transformPoint(Atom self, int argc, Atom* argv) {
    if (!argc || !object(argv[0])) return nullReference();
    auto m = matrixOf(self);
    const double x = number(argv[0],"x"), y = number(argv[0],"y");
    return make("Point",{m.a*x+m.c*y+(delta ? 0 : m.tx),m.b*x+m.d*y+(delta ? 0 : m.ty)});
}
template<bool column>
Atom copyTo(Atom self, int argc, Atom* argv) {
    if (argc < 2 || !object(argv[1])) return nullReference();
    auto m = matrixOf(self);
    auto index = argument(argc,argv,0);
    if (!(index >= 0 && index < 3)) return as3rt_undefined();
    std::array<double,9> elements{m.a,m.c,m.tx,m.b,m.d,m.ty,0,0,1};
    int i = int(index);
    int start = column ? i : 3*i, stride = column ? 3 : 1;
    set(argv[1],"x",elements[start]);
    set(argv[1],"y",elements[start+stride]);
    set(argv[1],"z",elements[start+2*stride]);
    return as3rt_undefined();
}
Atom copyRow(Atom self, int argc, Atom* argv) {
    if (argc < 2 || !object(argv[1])) return nullReference();
    auto index = argument(argc,argv,0);
    if (!(index >= 0 && index < 2)) return as3rt_undefined();
    auto v = argv[1];
    bool second = int(index) == 1;
    set(self,second ? "b":"a",number(v,"x"));
    set(self,second ? "d":"c",number(v,"y"));
    set(self,second ? "ty":"tx",number(v,"z"));
    return as3rt_undefined();
}
void installMatrixMethods() {
    auto cls = as3rt_class_get("Matrix");
    for (auto name : {"a","b","c","d","tx","ty"}) as3rt_set_numeric_slot(cls,name,"Number");
    method(cls,"clone",[](Atom self, int, Atom*) { return matrixOf(self).copy(); });
    method(cls,"copyFrom",[](Atom self, int argc, Atom* argv) {
        if (!argc || !object(argv[0])) return nullReference();
        return matrixOf(argv[0]).store(self);
    });
    method(cls,"setTo",[](Atom self, int argc, Atom* argv) {
        return Affine{argument(argc,argv,0),argument(argc,argv,1),argument(argc,argv,2),
                      argument(argc,argv,3),argument(argc,argv,4),argument(argc,argv,5)}.store(self);
    });
    method(cls,"createBox",[](Atom self, int argc, Atom* argv) {
        return rotated(argument(argc,argv,0),argument(argc,argv,1),argument(argc,argv,2),
                       argument(argc,argv,3),argument(argc,argv,4)).store(self);
    });
    method(cls,"translate",[](Atom self, int argc, Atom* argv) {
        set(self,"tx",number(self,"tx")+argument(argc,argv,0));
        set(self,"ty",number(self,"ty")+argument(argc,argv,1));
        return as3rt_undefined();
    });
    method(cls,"scale",[](Atom self, int argc, Atom* argv) {
        double x = argument(argc,argv,0), y = argument(argc,argv,1);
        auto m = matrixOf(self);
        return Affine{x*m.a,y*m.b,x*m.c,y*m.d,x*m.tx,y*m.ty}.store(self);
    });
    method(cls,"rotate",[](Atom self, int argc, Atom* argv) {
        return rotated(1,1,argument(argc,argv,0)).mul(matrixOf(self)).store(self);
    });
    method(cls,"concat",[](Atom self, int argc, Atom* argv) {
        if (!argc || !object(argv[0])) return nullReference();
        return matrixOf(argv[0]).mul(matrixOf(self)).store(self);
    });
    method(cls,"invert",[](Atom self, int, Atom*) {
        auto m = matrixOf(self);
        // AIR's diagonal fast path keeps IEEE infinities for zero scales.
        if (m.b == 0 && m.c == 0)
            return Affine{1/m.a,0,0,1/m.d,-m.tx/m.a,-m.ty/m.d}.store(self);
        const double det = m.a*m.d-m.b*m.c;
        if (det == 0) return Affine{}.store(self);
        return Affine{m.d/det,-m.b/det,-m.c/det,m.a/det,
                      (m.c*m.ty-m.d*m.tx)/det,(m.b*m.tx-m.a*m.ty)/det}.store(self);
    });
    method(cls,"transformPoint",transformPoint<false>);
    method(cls,"deltaTransformPoint",transformPoint<true>);
    method(cls,"copyColumnTo",copyTo<true>);
    method(cls,"copyRowTo",copyTo<false>);
    // The desktop AIR runtime writes rows for both *From entry points.
    method(cls,"copyColumnFrom",copyRow);
    method(cls,"copyRowFrom",copyRow);
    method(cls,"toString",[](Atom self, int, Atom*) {
        std::string value = "(";
        for (auto key : {"a","b","c","d","tx","ty"}) {
            if (value.size()>1) value += ", ";
            value += key;
            value += '=';
            value += as3rt_to_string(as3rt_get_prop(self,key));
        }
        return as3rt_make_string(value+")");
    });
}

DlNode* nodeOf(Atom obj) {
    auto* dl = DisplayList::g_active;
    return dl && object(obj) ? dl->node(obj) : nullptr;
}
DlNode* ownerOf(Atom wrapper) {
    return nodeOf(as3rt_get_own_prop(wrapper,ownerKey));
}
Atom childValue(const DlNode& n, const char* field) {
    return as3rt_get_own_prop(n.atom,field);
}
Affine local(const DlNode& n) {
    const auto basis = n.localBasis();
    return {basis.a,basis.b,basis.c,basis.d,n.x,n.y};
}
void setLocal(DlNode& n, const Affine& m, bool snap) {
    n.scriptedAppearance=true;
    n.basisSource = DlNode::BasisSource::Matrix;
    double sx = std::hypot(m.a,m.b), sy = std::hypot(m.c,m.d);
    double theta = std::atan2(m.b,m.a);
    bool flip = m.a*m.d < m.b*m.c;
    n.sx = sx;
    n.sy = flip ? -sy : sy;
    n.rot = theta*180./3.14159265358979323846;
    n.skew = std::atan2(flip ? m.c : -m.c,flip ? -m.d : m.d) - theta;
    if (!m.b && !m.c && m.d==1) {
        n.sx=m.a; n.sy=1; n.rot=n.skew=0;
    }
    n.x = snap ? twips::coordinate(m.tx)/20. : m.tx;
    n.y = snap ? twips::coordinate(m.ty)/20. : m.ty;
}

struct Color {
    std::array<double,4> mul{1,1,1,1};
    std::array<double,4> add{};
    Color concat(const Color& child) const {
        Color result;
        for (int i = 0; i < 4; ++i) {
            result.mul[i] = mul[i]*child.mul[i];
            result.add[i] = add[i] + mul[i]*child.add[i];
        }
        return result;
    }
    void quantize(bool combined=false) {
        // Assignments truncate. Accumulation uses an arithmetic shift at
        // each level, which rounds negative products toward minus infinity.
        for (auto& n : mul) n=twips::word(combined ? std::floor(n*256.) : n*256.)/256.;
        for (auto& n : add) n=twips::word(combined ? std::floor(n) : n);
    }
    Atom copy() const {
        return make("ColorTransform",{mul[0],mul[1],mul[2],mul[3],add[0],add[1],add[2],add[3]});
    }
};
constexpr const char* multipliers[] = {"redMultiplier","greenMultiplier","blueMultiplier","alphaMultiplier"};
constexpr const char* offsets[] = {"redOffset","greenOffset","blueOffset","alphaOffset"};
Color colorOf(Atom ct) {
    Color result;
    for (int i = 0; i < 4; ++i) {
        result.mul[i] = number(ct,multipliers[i]);
        result.add[i] = number(ct,offsets[i]);
    }
    return result;
}
Color colorOf(const DlNode& n) {
    return {{n.ctMr,n.ctMg,n.ctMb,n.alpha*n.ctMa},
            {n.ctAr*255.f,n.ctAg*255.f,n.ctAb*255.f,n.ctAa*255.f}};
}
void setColor(DlNode& n, Color ct) {
    n.scriptedAppearance=true;
    ct.quantize();
    n.ctMr = float(ct.mul[0]); n.ctMg = float(ct.mul[1]); n.ctMb = float(ct.mul[2]);
    n.ctMa = 1;
    n.alpha = ct.mul[3];
    n.ctAr = float(ct.add[0]/255); n.ctAg = float(ct.add[1]/255);
    n.ctAb = float(ct.add[2]/255); n.ctAa = float(ct.add[3]/255);
}

constexpr double defaultFov = 55;
constexpr double projectionSize = 500;
double stageSize(const char* key) {
    auto* dl = DisplayList::g_active;
    double result = dl && dl->stage() ? number(dl->stage(),key) : 0;
    return result > 0 ? result : projectionSize;
}
double projectionWidth(Atom self) {
    return ownerOf(self) ? stageSize("stageWidth") : projectionSize;
}
double focal(Atom self) {
    return projectionWidth(self) / (2*std::tan(number(self,"_fov")*radians/2));
}
void rememberProjection(Atom self) {
    if (auto* owner=ownerOf(self)) {
        as3rt_set_prop(owner->atom,perspectiveKey,self);
        if (!owner->lens) {
            owner->lens=std::make_shared<DlNode::Lens>();
            owner->lens->cx=stageSize("stageWidth")/2;
            owner->lens->cy=stageSize("stageHeight")/2;
        }
        owner->lens->focal=focal(self);
    }
}
Atom createProjection(DlNode& target, Atom source) {
    auto p = make("PerspectiveProjection",{});
    if (object(source)) {
        for (auto field : {"_fov","_cx","_cy"}) set(p,field,number(source,field));
    } else if (target.documentRoot && target.kind != 3) {
        set(p,"_cx",stageSize("stageWidth")/2);
        set(p,"_cy",stageSize("stageHeight")/2);
    }
    as3rt_set_prop(p,ownerKey,target.atom);
    return p;
}
Atom matrix3D(std::initializer_list<double> values) {
    auto raw = as3rt_new_array();
    for (double n : values) as3rt_array_push(raw,as3rt_double(n));
    return as3rt_instance_new(as3rt_class_get("Matrix3D"),{raw});
}
void installProjection(Atom global) {
    auto p = geometryType(global,"PerspectiveProjection",[](Atom self, int, Atom*) {
        set(self,"_fov",defaultFov);
        set(self,"_cx",projectionSize/2);
        set(self,"_cy",projectionSize/2);
        return as3rt_undefined();
    });
    property(p,"fieldOfView",
        [](Atom self, int, Atom*) { return as3rt_get_prop(self,"_fov"); },
        [](Atom self, int argc, Atom* argv) {
            double angle = argument(argc,argv,0);
            if (!(angle > 0 && angle < 180)) return fail("ArgumentError","Error #2182");
            set(self,"_fov",angle);
            rememberProjection(self);
            return as3rt_undefined();
        });
    property(p,"focalLength",
        [](Atom self, int, Atom*) { return as3rt_double(float(focal(self))); },
        [](Atom self, int argc, Atom* argv) {
            double f = argument(argc,argv,0);
            if (!(f > 0)) return fail("ArgumentError","Error #2186");
            set(self,"_fov",2*std::atan(projectionWidth(self)/(2*f))/radians);
            rememberProjection(self);
            return as3rt_undefined();
        });
    property(p,"projectionCenter",
        [](Atom self, int, Atom*) { return make("Point",{number(self,"_cx"),number(self,"_cy")}); },
        [](Atom self, int argc, Atom* argv) {
            if (!argc || !object(argv[0])) return nullArgument();
            set(self,"_cx",number(argv[0],"x"));
            set(self,"_cy",number(argv[0],"y"));
            rememberProjection(self);
            return as3rt_undefined();
        });
    method(p,"toMatrix3D",[](Atom self, int, Atom*) {
        double f = focal(self);
        return matrix3D({f,0,0,0, 0,f,0,0, 0,0,1,1, 0,0,0,0});
    });
}

Atom current3D(const DlNode& node) {
    return childValue(node,attachedKey);
}
void detach3D(DlNode& node) {
    auto matrix = current3D(node);
    if (!object(matrix)) return;
    as3rt_set_prop(matrix,ownerKey,as3rt_null());
    as3rt_set_prop(node.atom,attachedKey,as3rt_null());
    node.spatial.reset();
}
Atom lifted(const Affine& m) {
    return matrix3D({m.a,m.b,0,0, m.c,m.d,0,0, 0,0,1,0, m.tx,m.ty,0,1});
}
Atom attach3D(DlNode& node, Atom m) {
    if (!object(m)) {
        if (object(current3D(node))) {
            detach3D(node);
            setLocal(node,{},false);
        }
        return as3rt_undefined();
    }
    if (auto* owner = ownerOf(m); owner && owner != &node)
        return fail("ArgumentError","Error #2181");
    detach3D(node);
    as3rt_set_prop(node.atom,attachedKey,m);
    as3rt_set_prop(m,ownerKey,node.atom);
    flashUpdateAttachedMatrix3D(m,flashReadMatrix3D(m));
    return as3rt_undefined();
}
Atom sync3D(const DlNode& node) {
    auto m = current3D(node);
    if (!object(m)) return as3rt_null();
    return m;
}
Atom world3D(const DlNode* n) {
    auto world = make("Matrix3D",{});
    for (; n; n = nodeOf(n->parentAtom)) {
        auto next = object(current3D(*n)) ? sync3D(*n) : lifted(local(*n));
        as3rt_call_method(world,"append",{next});
    }
    return world;
}
Atom relativeMatrix(Atom self, int argc, Atom* argv) {
    if (!argc || !object(argv[0])) return nullArgument();
    auto* source = ownerOf(self);
    auto* target = nodeOf(argv[0]);
    if (!source || !target || !object(current3D(*source))) return as3rt_null();
    auto inverse = world3D(target);
    if (!as3rt_to_bool(as3rt_call_method(inverse,"invert",{}))) return as3rt_null();
    auto result = world3D(source);
    as3rt_call_method(result,"append",{inverse});
    return result;
}

Atom getMatrix(Atom self, int, Atom*) {
    auto* n = ownerOf(self);
    if (!n || object(current3D(*n))) return as3rt_null();
    return local(*n).copy();
}
Atom setMatrix(Atom self, int argc, Atom* argv) {
    auto* n = ownerOf(self);
    if (!n) return as3rt_undefined();
    if (!argc || !object(argv[0])) {
        if (!object(current3D(*n))) return attach3D(*n,lifted(local(*n)));
        return as3rt_undefined();
    }
    detach3D(*n);
    auto m = matrixOf(argv[0]);
    // Transform stores explicit coefficients as floats. Standalone Matrix
    // arithmetic continues to operate on AS3 Numbers.
    m.a = float(m.a); m.b = float(m.b); m.c = float(m.c); m.d = float(m.d);
    setLocal(*n,m,true);
    return as3rt_undefined();
}
// On stage, AIR accumulates transforms from the screen towards the leaf.
// A detached object reports its own transform even in a detached subtree.
template<class Visit>
bool transformPath(const DlNode* leaf,Visit visit) {
    if (!leaf) return true;
    if (!leaf->stageAtom) return visit(*leaf);
    // Avoid allocating a temporary vector on common display paths. Deep
    // authoring hierarchies still traverse all ancestors in stage order.
    std::array<const DlNode*,16> path;
    size_t used=0;
    std::vector<const DlNode*> extra;
    for (auto* n=leaf;n;n=nodeOf(n->parentAtom)) {
        if (used<path.size()) path[used++]=n;
        else extra.push_back(n);
    }
    for (auto it=extra.rbegin();it!=extra.rend();++it)
        if (!visit(**it)) return false;
    while (used) if (!visit(*path[--used])) return false;
    return true;
}
Atom concatenatedMatrix(Atom self, int, Atom*) {
    auto* leaf=ownerOf(self);
    if (!leaf) return Affine{}.copy();
    // The stage maps 20 twips to four subpixels. Compose each translation
    // in that grid before returning pixel units. Stage itself has no parent.
    twips::Matrix result;
    if (leaf->stageAtom && leaf->stageAtom!=leaf->atom) result.a=result.d=.2f;
    bool is2D=transformPath(leaf,[&](const DlNode& n) {
        if (object(current3D(n))) return false;
        // Only ancestor scroll offsets affect the concatenated matrix.
        result=result.mul(twips::local(n,&n!=leaf));
        return true;
    });
    if (!is2D) return as3rt_null();
    return make("Matrix",{result.a*5.f,result.b*5.f,result.c*5.f,result.d*5.f,
                          result.offset.x/4.,result.offset.y/4.});
}
Atom getColor(Atom self, int, Atom*) {
    auto* n = ownerOf(self);
    return n ? colorOf(*n).copy() : as3rt_null();
}
Atom putColor(Atom self, int argc, Atom* argv) {
    if (!argc || !object(argv[0])) return nullArgument();
    if (auto* n = ownerOf(self)) setColor(*n,colorOf(argv[0]));
    return as3rt_undefined();
}
Atom concatenatedColor(Atom self, int, Atom*) {
    Color result;
    transformPath(ownerOf(self),[&](const DlNode& n) {
        result=result.concat(colorOf(n));
        result.quantize(true);
        return true;
    });
    return result.copy();
}
Atom getProjection(Atom self, int, Atom*) {
    auto* n = ownerOf(self);
    if (!n) return as3rt_null();
    auto value = childValue(*n,perspectiveKey);
    if (!object(value) && (!n->documentRoot || as3rt_tag_of(value) == 4)) return as3rt_null();
    auto result=createProjection(*n,value);
    if (n->lens) n->lens->focal=focal(result);
    return result;
}
Atom setProjection(Atom self, int argc, Atom* argv) {
    if (auto* n = ownerOf(self)) {
        auto p = argc && object(argv[0]) ? createProjection(*n,argv[0]) : as3rt_null();
        as3rt_set_prop(n->atom,perspectiveKey,p);
        if (!object(p)) n->lens.reset();
        else {
            n->lens=std::make_shared<DlNode::Lens>();
            n->lens->cx=n->lens->cy=projectionSize*.5;
            n->lens->focal=focal(argv[0]);
        }
    }
    return as3rt_undefined();
}
Atom pixelBounds(Atom self, int, Atom*) {
    auto* n = ownerOf(self);
    if (!n) return as3rt_null();
    auto* dl = DisplayList::g_active;
    auto b = dl->worldBounds(n->atom);
    if (!b.valid) {
        auto m = dl->worldTransform(n->atom);
        return make("Rectangle",{std::floor(m.tx),std::floor(m.ty),0,0});
    }
    double x = std::floor(b.xmin), y = std::floor(b.ymin);
    return make("Rectangle",{x,y,std::ceil(b.xmax)-x,std::ceil(b.ymax)-y});
}
Atom copyTransform(Atom self, int argc, Atom* argv) {
    if (!argc || !object(argv[0])) return nullArgument();
    auto* source = ownerOf(argv[0]);
    auto* target = nodeOf(self);
    if (!source || !target || source == target) return as3rt_undefined();
    if (object(current3D(*source))) {
        attach3D(*target,as3rt_call_method(sync3D(*source),"clone",{}));
    } else {
        detach3D(*target);
        setLocal(*target,local(*source),false);
    }
    setColor(*target,colorOf(*source));
    return as3rt_undefined();
}

} // namespace

#include "flash_spatial.inl"

uint64_t flashDisplayTransform(DlNode& node) {
    return as3rt_instance_new(as3rt_class_get("Transform"),{node.atom});
}

void flashApiInstallTransform(uint64_t globalObj) {
    installMatrixMethods();
    installProjection(globalObj);
    auto cls = geometryType(globalObj,"Transform",[](Atom self, int argc, Atom* argv) {
        if (!argc || !nodeOf(argv[0])) return nullArgument();
        // Resolve the live node through the AS3 owner. A retained Transform
        // must never hold a dangling pointer after a DisplayList is destroyed.
        as3rt_set_prop(self,ownerKey,argv[0]);
        return as3rt_undefined();
    });
    property(cls,"matrix",getMatrix,setMatrix);
    property(cls,"concatenatedMatrix",concatenatedMatrix);
    property(cls,"colorTransform",getColor,putColor);
    property(cls,"concatenatedColorTransform",concatenatedColor);
    property(cls,"pixelBounds",pixelBounds);
    property(cls,"perspectiveProjection",getProjection,setProjection);
    property(cls,"matrix3D",
        [](Atom self, int, Atom*) {
            auto* n = ownerOf(self);
            return n ? sync3D(*n) : as3rt_null();
        },
        [](Atom self, int argc, Atom* argv) {
            auto* n = ownerOf(self);
            return n ? attach3D(*n,argc ? argv[0] : as3rt_null()) : as3rt_undefined();
        });
    method(cls,"getRelativeMatrix3D",relativeMatrix);
    auto display = as3rt_class_get("DisplayObject");
    // The geometry accessors also belong to non-container timeline
    // symbols, including StaticText and MorphShape.
    property(display,"width",DisplayList::hostGetWidth,DisplayList::hostSetWidth);
    property(display,"height",DisplayList::hostGetHeight,DisplayList::hostSetHeight);
    property(display,"transform",DisplayList::hostGetTransform,copyTransform);
    auto ct=as3rt_class_get("ColorTransform");
    property(ct,"color",[](Atom self,int,Atom*) {
        // AIR combines converted offsets as unsigned words, without clamping.
        uint32_t rgb=0;
        for (int i=0;i<3;++i)
            rgb=(rgb<<8) | uint32_t(bvnrt_to_i32(as3rt_get_prop(self,offsets[i])));
        return as3rt_pack(2,rgb);
    },[](Atom self,int argc,Atom* argv) {
        const uint32_t rgb=argc ? uint32_t(bvnrt_to_i32(argv[0])) : 0u;
        for (int i=0;i<3;++i) {
            set(self,multipliers[i],0);
            set(self,offsets[i],(rgb>>(16-8*i))&255u);
        }
        return as3rt_undefined();
    });
    method(ct,"toString",[](Atom self,int,Atom*) {
        std::string text="(";
        for (int i=0;i<8;++i) {
            const char* key=i<4 ? multipliers[i] : offsets[i-4];
            if (i) text+=", ";
            text+=key;
            text+='=';
            text+=as3rt_to_string(as3rt_get_prop(self,key));
        }
        return as3rt_make_string(text+")");
    });
    method(ct,"concat",[](Atom self, int argc, Atom* argv) {
        if (!argc || !object(argv[0])) return nullReference();
        auto result = colorOf(self).concat(colorOf(argv[0]));
        for (int i = 0; i < 4; ++i) {
            set(self,multipliers[i],result.mul[i]);
            set(self,offsets[i],result.add[i]);
        }
        return as3rt_undefined();
    });
}

} // namespace bvn
