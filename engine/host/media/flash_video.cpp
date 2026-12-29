#include "flash_video.hpp"
#include "flash/flash_api.hpp"
#include <algorithm>

namespace bvn {
namespace {
using Atom = uint64_t;
using Fn = Atom (*)(Atom, int, Atom*);
extern "C" int32_t bvnrt_to_int(Atom);

// These private, non-enumerable traits are per instance. No viewport-sized
// buffer is allocated merely to answer getBounds or set the display scale.
constexpr char viewportWidth[] = "\x01videoViewportWidth";
constexpr char viewportHeight[] = "\x01videoViewportHeight";
constexpr char smooth[] = "\x01videoSmoothing";
constexpr char blocks[] = "\x01videoDeblocking";

Atom fail(const char* type, const char* message) {
    as3rt_raise_error(type,message);
    return as3rt_undefined();
}
Atom arity() {
    return fail("ArgumentError","Error #1063: Argument count mismatch.");
}
Atom construct(Atom self,int n,Atom* args) {
    if (n>2) return arity();
    int w=n>0 ? bvnrt_to_int(args[0]) : 320;
    int h=n>1 ? bvnrt_to_int(args[1]) : 240;
    if (w<0 || h<0) return fail("RangeError","Error #2006: The supplied index is out of bounds.");
    if (!w || !h) { w=320; h=240; }
    auto* dl=DisplayList::g_active;
    if (!dl) return fail("Error","Video requires a display list.");
    dl->attachObject(self,videoDisplayKind);
    as3rt_set_prop(self,viewportWidth,as3rt_int(w));
    as3rt_set_prop(self,viewportHeight,as3rt_int(h));
    as3rt_set_prop(self,smooth,as3rt_boolv(false));
    as3rt_set_prop(self,blocks,as3rt_int(0));
    return as3rt_undefined();
}
Atom smoothing(Atom self,int n,Atom* args) {
    if (!n) return as3rt_get_prop(self,smooth);
    as3rt_set_prop(self,smooth,as3rt_boolv(as3rt_to_bool(args[0])!=0));
    return as3rt_undefined();
}
Atom deblocking(Atom self,int n,Atom* args) {
    if (!n) return as3rt_get_prop(self,blocks);
    as3rt_set_prop(self,blocks,as3rt_int(std::clamp(bvnrt_to_int(args[0]),0,7)));
    return as3rt_undefined();
}
// The intrinsic viewport survives clear and disconnect. videoWidth and
// videoHeight describe the input frame, never the display's scaled bounds.
template<bool width> Atom frameSize(Atom self,int,Atom*) {
    auto* dl=DisplayList::g_active;
    const auto* node=dl ? dl->node(self) : nullptr;
    if (node && node->bitmapData) {
        auto it=dl->surfaces.find(node->bitmapData);
        if (it!=dl->surfaces.end())
            return as3rt_int(int(width ? it->second.width : it->second.height));
    }
    return as3rt_int(0);
}
Atom readOnly(Atom,int,Atom*) {
    return fail("ReferenceError","Error #1074: Illegal write to read-only property.");
}
Atom clearFrame(Atom self,int n,Atom*) {
    if (n) return arity();
    auto* dl=DisplayList::g_active;
    if (auto* node=dl ? dl->node(self) : nullptr) node->bitmapData=0;
    return as3rt_undefined();
}
extern "C" uint64_t bvnrt_op_istype(uint64_t,uint64_t);
Atom attachStream(Atom self,int n,Atom* args) {
    if (n!=1) return arity();
    const auto tag=as3rt_tag_of(args[0]);
    if (tag!=4 && tag!=5 &&
        !as3rt_to_bool(bvnrt_op_istype(args[0],as3rt_domain_get_definition(0,"NetStream"))))
        return fail("TypeError","Error #1034: Type Coercion failed. No compatible video source.");
    as3rt_set_prop(self,"\x01videoStream",tag==5 ? as3rt_null() : args[0]);
    return clearFrame(self,0,nullptr);
}
Atom disconnect(Atom self,int n,Atom* args) {
    if (n!=1) return arity();
    if (as3rt_tag_of(args[0])!=4 && as3rt_tag_of(args[0])!=5)
        return fail("TypeError","Error #1034: Type Coercion failed. No compatible video source.");
    return clearFrame(self,0,nullptr);
}
} // namespace

RtBounds videoBounds(Atom atom) {
    return {0,0,float(as3rt_to_number(as3rt_get_prop(atom,viewportWidth))),
                float(as3rt_to_number(as3rt_get_prop(atom,viewportHeight))),true};
}

uint64_t installVideoClass() {
    auto cls=as3rt_define_class("flash.media:Video","DisplayObject",{});
    int index=0;
    for (auto key:{viewportWidth,viewportHeight,smooth,blocks}) as3rt_class_add_slot(cls,key,++index);
    as3rt_set_public_vars(cls,{});
    as3rt_class_set_ctor(cls,as3rt_make_host_function("Video",construct));
    auto property=[&](const char* name,Fn get,Fn set=nullptr) {
        as3rt_class_add_getter(cls,name,as3rt_make_host_function(name,get));
        if (set) as3rt_class_add_setter(cls,name,as3rt_make_host_function(name,set));
    };
    auto method=[&](const char* name,Fn fn) {
        as3rt_class_add_method(cls,name,as3rt_make_host_function(name,fn));
    };
    property("width",DisplayList::hostGetWidth,DisplayList::hostSetWidth);
    property("height",DisplayList::hostGetHeight,DisplayList::hostSetHeight);
    property("transform",DisplayList::hostGetTransform);
    property("smoothing",smoothing,smoothing);
    property("deblocking",deblocking,deblocking);
    property("videoWidth",frameSize<true>,readOnly);
    property("videoHeight",frameSize<false>,readOnly);
    method("getBounds",DisplayList::hostGetBounds);
    method("getRect",DisplayList::hostGetBounds);
    method("clear",clearFrame);
    method("attachCamera",disconnect);
    method("attachNetStream",attachStream);
    return cls;
}
} // namespace bvn
