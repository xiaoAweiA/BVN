// 完整 DisplayList / MovieClip 运行时实现（P0 #3）。
#include "display_twips.hpp"
#include "events/event_state.hpp"
#include "media/flash_video.hpp"
#include "flash_transform.hpp"
#include "flash_projection.hpp"
#include "io/flash_loader_info.hpp"
#include "mods/mod_assets.hpp"
#include "media/audio.hpp"
#include "render/blend.hpp"
#include "drawing/flash_drawing.hpp"
#include "drawing/flash_pixels.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

namespace bvn {
bool as3rt_sprite_without_playhead(uint64_t instance);


void installPointerMethods(uint64_t methods);
void installContainerQueries(uint64_t methods);

DisplayList* DisplayList::g_active = nullptr;

void DisplayList::reportException(const char* phase, uint64_t e) {
    RuntimeException re;
    re.phase = phase ? phase : "?";
    re.value = e;
    re.text = as3rt_describe_error(e);
    exceptions.push_back(re);
    if (exceptions.size() > 200) exceptions.erase(exceptions.begin());
    fprintf(stderr, "[as3rt] uncaught exception in %s: %s\n", re.phase.c_str(), re.text.c_str());
    if (onException) onException(re);
}

DisplayList::DisplayList() { g_active = this; }
void DisplayList::setAirRuntime(const std::string& version) {
    as3rt_set_air_runtime(version);
}
GfxPack* DisplayList::graphicsPack(const std::string& id) {
    if (id.empty()) return nullptr;
    auto [it, inserted] = graphicsPacks_.try_emplace(id);
    auto& pack = it->second;
    if (inserted && (!pack.load(graphicsPath(id), true) || pack.id != id)) {
        fprintf(stderr, "[as3] failed to load graphics for %s\n", id.c_str());
        pack.id.clear();
    }
    return pack.id == id ? &pack : nullptr;
}
DisplayList::~DisplayList() {
    for (auto& entry : nodes_) {
        as3rt_clear_prop_hooks(entry.second.atom);
        if (entry.second.transformAtom) as3rt_clear_prop_hooks(entry.second.transformAtom);
    }
    if (g_active == this) g_active = nullptr;
}

static uint64_t makeObj(const std::string& cls) { return as3rt_new_object(cls); }

// A placement without SymbolClass is still an instance of a native class.
// Class names alone are insufficient for inherited setters and can resolve
// to an unrelated class in the caller's loader domain. Bind the native atom
// without running its constructor (the placement creates its own node).
static uint64_t makeNativeDisplay(const std::string& name) {
    auto atom=makeObj(name);
    if (auto cls=as3rt_domain_get_definition(0,name)) as3rt_copy_class_methods(atom,cls);
    return atom;
}

DlNode* DisplayList::node(uint64_t atom) {
    return const_cast<DlNode*>(static_cast<const DisplayList&>(*this).node(atom));
}
const DlNode* DisplayList::node(uint64_t atom) const {
    if (as3rt_tag_of(atom) != 7) return nullptr;
    const auto id = as3rt_payload(atom);
    auto& entry = nodeCache_->recent[id % nodeSlots];
    if (entry && entry->atom == atom) return entry;
    auto it = nodes_.find(id);
    if (it == nodes_.end()) return nullptr;
    return entry = &it->second;
}

// AIR uses quarter-degree sine samples. Its interpolation weight is the
// remaining angle in degrees, including between the last two samples.
static double propertySin(double degrees) {
    constexpr double pi = 3.14159265358979323846;
    static const auto table = [] {
        std::array<double,361> t{};
        for (size_t i=0; i<t.size(); ++i) t[i]=std::sin(i*pi/720.);
        return t;
    }();
    if (degrees < 0) degrees += 360;
    if (degrees >= 360) degrees -= 360;
    const double sign = degrees > 180 ? -1. : 1.;
    if (degrees > 180) degrees -= 180;
    if (degrees > 90) degrees = 180-degrees;
    if (degrees == 90) return sign;
    const int i = int(degrees*4);
    const double value = table[i]+(table[i+1]-table[i])*(degrees-i*.25);
    return sign*std::floor(value*65536.+.5)/65536.;
}

DlNode::Basis DlNode::localBasis() const {
    if (spatial) {
        const auto& m=spatial->local;
        return {m[0],m[1],m[4],m[5]};
    }
    constexpr double pi = 3.14159265358979323846;
    if (basisSource == BasisSource::Properties) {
        // Keep script-visible Numbers intact. Each axis has its own angle
        // after a skewed transform.matrix assignment. AIR applies the same
        // signed 16.16 sine table to both when a property changes.
        const double x=twips::integer(sx*65536.),y=twips::integer(sy*65536.);
        const bool perpendicular=!skew || std::abs(skew)==2*pi;
        if (!rot && perpendicular) return {float(x/65536.),0,0,float(y/65536.)};
        auto angle=[](double v){return std::fmod(twips::integer(v*65536.)/65536.,360.);};
        auto product=[](double v){return float(std::floor(v+.5)/65536.);};
        double ax=angle(rot),ay=perpendicular ? ax : std::fmod(ax+std::nearbyint(skew*(65536.*180./pi))/65536.,360.);
        double cs=propertySin(ax+90),sn=propertySin(ax);
        double ys=perpendicular ? sn : propertySin(ay);
        double yc=perpendicular ? cs : propertySin(ay+90);
        return {product(x*cs),product(x*sn),-product(y*ys),product(y*yc)};
    }
    if (!rot && !skew) return {sx,0,0,sy};
    const double rad = rot*pi/180.;
    if (basisSource==BasisSource::Matrix || basisSource==BasisSource::TimelineLeaf) {
        // Preserve exact zeroes on quarter turns and degenerate axes.
        auto axis=[&](double angle,double length) -> std::pair<float,float> {
            if (!angle) return {float(length),0.f};
            if (std::abs(angle)==pi) return {float(-length),0.f};
            if (angle==pi/2) return {0.f,float(length)};
            if (angle==-pi/2) return {0.f,float(-length)};
            return {float(std::cos(angle)*length),float(std::sin(angle)*length)};
        };
        auto x=axis(rad,sx),y=axis(rad+skew,sy);
        return {x.first,x.second,-y.second,y.first};
    }
    return {std::cos(rad)*sx, std::sin(rad)*sx,
            -std::sin(rad+skew)*sy, std::cos(rad+skew)*sy};
}

// Switching a matrix to display properties quantizes the two axis
// directions separately. Keep the original floating matrix untouched
// until a scale, angle or dimension actually changes.
static double propertySkew(const DlNode& n) {
    if (n.basisSource!=DlNode::BasisSource::Matrix || (!n.skew && n.sx && n.sy)) return n.skew;
    auto m=n.localBasis();
    if (!m.b && !m.c && (m.a==1 || m.d==1)) return 0;
    constexpr double unit=3.14159265358979323846/(65536.*180.);
    auto direction=[](double x,double y) {
        int64_t u=twips::integer(x*65536.),v=twips::integer(y*65536.);
        int64_t a=std::abs(u),b=std::abs(v),limit=std::max(a,b);
        if (!limit) return 90*65536;
        auto ratio=(std::min(a,b)*65536+limit/2)/limit;
        int result=int(std::floor(std::atan(ratio/65536.)/unit+.5));
        if (b>a) result=90*65536-result;
        if (u<0) result=180*65536-result;
        return v<0 ? -result : result;
    };
    double sign=n.sy<0 ? -1 : 1;
    return (direction(sign*m.d,-sign*m.c)-direction(m.a,m.b))*unit;
}

static Movement localMatrix(const DlNode& n,bool includeScroll=true) {
    Movement m;
    const auto basis = n.localBasis();
    m.a = float(basis.a); m.b = float(basis.b);
    m.c = float(basis.c); m.d = float(basis.d);
    m.tx = (float)n.x;
    m.ty = (float)n.y;
    // The viewport stays at the display object's origin. Scroll its contents
    // in local space before applying the camera scale, skew and rotation.
    if (includeScroll && n.scrollRectOn) {
        m.tx -= float(double(m.a) * n.srX + double(m.c) * n.srY);
        m.ty -= float(double(m.b) * n.srX + double(m.d) * n.srY);
    }
    return m;
}
// A render occurs after EXIT_FRAME even when no GPU frame is requested.
// Track the branches that contain viewports so a headless tick need not
// build a render list or scan every live or detached display object.
static void markScrollPath(DisplayList& display,DlNode* n) {
    while (n && !n->scrollBranch) {
        n->scrollBranch=true;
        n=display.node(n->parentAtom);
    }
}

struct ScrollShift { float x=0,y=0; };
static ScrollShift scrollShift(const DlNode& n,const Movement& world) {
    auto x=std::floor(double(world.a)*n.srX + double(world.c)*n.srY + .125);
    auto y=std::floor(double(world.b)*n.srX + double(world.d)*n.srY + .125);
    return {float(x),float(y)};
}
static ScrollShift commitViewport(const DlNode& n,const Movement& world) {
    n.scrollApplied=n.scrollRectOn;
    if (!n.scrollApplied) return {};
    // Snap content in output pixels, then convert back to the local twip
    // shift for AS3 queries. Drawing into BitmapData can have its own scale.
    auto [dx,dy]=scrollShift(n,world);
    twips::Point shift;
    if (!world.b && !world.c) {
        // AIR inverts pixels per twip. Inverting the scale before multiplying
        // by 20 can land on the opposite side of a half-twip when zooming.
        auto local=[](double pixels,float scale) {
            const float step=scale*.05f;
            return step ? twips::rounded(float(-pixels)*(1.f/step)) : 0;
        };
        if (world.a && world.d) shift={local(dx,world.a),local(dy,world.d)};
    } else {
        twips::Matrix basis{world.a,world.b,world.c,world.d,{}};
        if (basis.determinant())
            shift=basis.inverse().apply({twips::coordinate(-dx),twips::coordinate(-dy)});
    }
    n.viewport={shift.x,shift.y,twips::coordinate(n.srW),twips::coordinate(n.srH)};
    return {float(dx),float(dy)};
}

static void commitScrollTree(DisplayList& dl,DlNode& n,const Movement& parent,int depth=0) {
    if (depth>64) return;
    auto world=parent.mul(localMatrix(n,false));
    if (n.scrollRectOn || n.scrollApplied) commitViewport(n,world);
    if (!n.visible) return;
    bool keep=n.scrollRectOn;
    for (auto atom:n.children) {
        auto* child=dl.node(atom);
        if (!child || !child->scrollBranch) continue;
        commitScrollTree(dl,*child,world,depth+1);
        keep|=child->scrollBranch;
    }
    n.scrollBranch=keep;
}

static void copyMatrix(DlNode& n, const RtMatrix& m) {
    n.basisSource = n.leaf!=DlNode::Leaf::None ?
        DlNode::BasisSource::TimelineLeaf : DlNode::BasisSource::Matrix;
    // 将 SWF 矩阵分解回 x/y/rot/sx/sy（基于 a,b,c,d 的常用分解；纯平移/缩放用精确路径）
    n.sx = std::sqrt((double)m.a * m.a + (double)m.b * m.b);
    n.sy = std::sqrt((double)m.c * m.c + (double)m.d * m.d);
    double det = (double)m.a * m.d - (double)m.b * m.c;
    if (det < 0) n.sy = -n.sy;
    double angle = std::atan2(double(m.b), double(m.a));
    n.rot = angle * 180.0 / 3.14159265358979323846;
    // A skewed SWF transform has two independent axes. Preserve both through AS3 translation.
    double sign = n.sy < 0 ? -1.0 : 1.0;
    n.skew = std::atan2(-m.c * sign, m.d * sign) - angle;
    // A one-axis horizontal flip preserves its signed scale in AIR.
    if (!m.b && !m.c && m.d==1) {
        n.sx=m.a; n.sy=1; n.rot=n.skew=0;
    }
    // SWF translation was stored in whole twips. Undo the float conversion
    // before applying the separate AS3 coordinate setter's truncation.
    n.x = std::round(double(m.tx)*20)/20;
    n.y = std::round(double(m.ty)*20)/20;
}

static void applyAppearance(DlNode& node, const RtPlacement& pl, const RtFrameOp* delta = nullptr) {
    node.clipDepth = pl.clipDepth;
    node.placementRatio = pl.ratio;
    // PlaceObject updates act as a group, including on skips and rewinds.
    // AppearanceProbe checks assigning even the current value. A replacement
    // is a new instance, so it starts with the authored attributes again.
    if (node.scriptedAppearance) return;
    if (!delta || delta->hasCache) node.cacheRequested=pl.cacheAsBitmap;
    if (!delta || delta->hasBackground) node.opaqueRGB=pl.opaqueRGB;
    if (!delta || delta->hasMatrix) copyMatrix(node, pl.matrix);
    if (!delta || delta->hasVisible) {
        node.visible = pl.visible;
    }
    if (!delta || delta->ct.has) {
        node.ctMr = pl.ct.mr;
        node.ctMg = pl.ct.mg;
        node.ctMb = pl.ct.mb;
        node.ctAr = pl.ct.ar;
        node.ctAg = pl.ct.ag;
        node.ctAb = pl.ct.ab;
        node.ctAa = pl.ct.aa;
        node.ctMa = 1;
        node.alpha = pl.ct.ma;
    }
    if (!delta || delta->hasBlend || delta->blendMode) {
        const char* name=swfBlendName(pl.blendMode);
        node.blendMode=blendId(name);
        node.blendName=pl.blendMode>1 ? as3rt_make_string(name) : 0;
    }
    if (delta ? bool(delta->filters) : (pl.filters || node.filterCount))
        setTimelineFilters(node,pl.filters);
}

// DisplayList's C++ helpers allow probing an absent child. Only the AS3
// entry points perform typed argument checks and raise Flash errors.
extern "C" int32_t bvnrt_to_int(uint64_t);
extern "C" uint64_t bvnrt_op_istype(uint64_t,uint64_t);

namespace {
uint64_t childError(const char* kind,const char* message) {
    as3rt_raise_error(kind,message);
    return as3rt_undefined();
}
uint64_t wrongChildArity() {
    return childError("ArgumentError","Error #1063: Argument count mismatch.");
}
uint64_t childIndexError() {
    return childError("RangeError","Error #2006: The supplied index is out of bounds.");
}
uint64_t childNotFound() {
    return childError("ArgumentError","Error #2025: The supplied DisplayObject must be a child of the caller.");
}

bool displayArgument(DisplayList& dl,uint64_t child) {
    const auto kind=as3rt_tag_of(child);
    if (kind==4 || kind==5 || (kind==7 && dl.node(child))) return true;
    // Some script-created DisplayObjects are attached on the first add.
    if (kind==7 && as3rt_to_bool(bvnrt_op_istype(child,as3rt_class_get("DisplayObject"))))
        return true;
    childError("TypeError","Error #1034: Type coercion failed: expected a DisplayObject.");
    return false;
}

bool requiredChild(uint64_t child) {
    if (child!=as3rt_null() && child!=as3rt_undefined()) return true;
    childError("TypeError","Error #2007: Parameter child must be non-null.");
    return false;
}

bool displayChild(DisplayList& dl,uint64_t child) {
    return displayArgument(dl,child) && requiredChild(child);
}

bool containsChild(DisplayList& dl,uint64_t parent,uint64_t child) {
    for (auto* cursor=dl.node(child);cursor;cursor=dl.node(cursor->parentAtom))
        if (cursor->atom==parent) return true;
    return false;
}

uint64_t insertDisplayChild(DisplayList& dl,uint64_t self,int argc,uint64_t* argv,bool indexed) {
    if (argc!=(indexed?2:1)) return wrongChildArity();
    auto child=argv[0];
    if (!displayChild(dl,child)) return as3rt_undefined();
    if (self==child)
        return childError("ArgumentError","Error #2024: An object cannot be added as a child of itself.");
    int index=indexed ? bvnrt_to_int(argv[1]) : -1;
    if (indexed && (index<0 || index>dl.numChildren(self))) return childIndexError();
    if (!dl.node(child)) dl.attachObject(child,1,nullptr,0);
    if (dl.addChildAt(self,child,index)) return child;
    if (containsChild(dl,child,self))
        return childError("ArgumentError","Error #2150: An object cannot be added as a child of a descendant.");
    return as3rt_undefined();
}
}

void DisplayList::bindHostMethods(uint64_t target) {
    auto* n=node(target);
    const bool leaf=n && n->kind==0;
    auto& methods=leaf ? leafMethods_ : hostMethods_;
    if (!methods) {
        methods=makeObj("Host");
        bindDisplayMethods(methods);
        if (!leaf) bindContainerMethods(methods);
    }
    as3rt_share_host_methods(target,methods);
}
void DisplayList::bindContainerMethods(uint64_t atom) {
    installContainerQueries(atom);
    as3rt_make_host_method(atom, "addChild", hostAddChild);
    as3rt_make_host_method(atom, "addChildAt", +[](uint64_t self,int argc,uint64_t* argv) {
        return g_active ? insertDisplayChild(*g_active,self,argc,argv,true) : as3rt_undefined();
    });
    as3rt_make_host_method(atom, "removeChild", hostRemoveChild);
    as3rt_make_host_method(atom, "removeChildAt", +[](uint64_t self,int argc,uint64_t* argv) {
        if (argc!=1) return wrongChildArity();
        if (!g_active) return as3rt_undefined();
        int index=bvnrt_to_int(argv[0]);
        if (index<0 || index>=g_active->numChildren(self)) return childIndexError();
        return g_active->removeChildAt(self,index);
    });
    as3rt_make_host_method(atom, "contains", +[](uint64_t self,int argc,uint64_t* argv) {
        if (argc!=1) return wrongChildArity();
        if (!g_active || !displayChild(*g_active,argv[0])) return as3rt_undefined();
        return as3rt_boolv(containsChild(*g_active,self,argv[0]));
    });
    as3rt_make_host_method(atom, "getChildIndex", +[](uint64_t self,int argc,uint64_t* argv) {
        if (argc!=1) return wrongChildArity();
        if (!g_active || !displayChild(*g_active,argv[0])) return as3rt_undefined();
        int index=g_active->childIndex(self,argv[0]);
        return index<0 ? childNotFound() : as3rt_int(index);
    });
    as3rt_make_host_method(atom, "setChildIndex", +[](uint64_t self,int argc,uint64_t* argv) {
        if (argc!=2) return wrongChildArity();
        if (!g_active || !displayChild(*g_active,argv[0])) return as3rt_undefined();
        int index=bvnrt_to_int(argv[1]);
        if (index<0 || index>=g_active->numChildren(self)) return childIndexError();
        if (!g_active->setChildIndex(self,argv[0],index)) return childNotFound();
        return as3rt_undefined();
    });
    as3rt_make_host_method(atom, "swapChildren", +[](uint64_t self,int argc,uint64_t* argv) {
        if (argc!=2) return wrongChildArity();
        // AVM2 coerces both typed parameters before checking membership.
        if (!g_active || !displayArgument(*g_active,argv[0]) || !displayArgument(*g_active,argv[1]) ||
            !requiredChild(argv[0])) return as3rt_undefined();
        if (g_active->childIndex(self,argv[0])<0) return childNotFound();
        if (!requiredChild(argv[1])) return as3rt_undefined();
        if (!g_active->swapChildren(self,argv[0],argv[1])) return childNotFound();
        return as3rt_undefined();
    });
    as3rt_make_host_method(atom, "swapChildrenAt", +[](uint64_t self,int argc,uint64_t* argv) {
        if (argc!=2) return wrongChildArity();
        if (!g_active) return as3rt_undefined();
        int a=bvnrt_to_int(argv[0]),b=bvnrt_to_int(argv[1]),size=g_active->numChildren(self);
        if (a<0 || a>=size || b<0 || b>=size) return childIndexError();
        g_active->swapChildren(self,g_active->getChildAt(self,a),g_active->getChildAt(self,b));
        return as3rt_undefined();
    });
    as3rt_make_host_method(atom, "stopAllMovieClips", +[](uint64_t self,int argc,uint64_t*) {
        if (argc) return wrongChildArity();
        if (!g_active) return as3rt_undefined();
        // Only the current display subtree belongs to the receiver. Never
        // walk a symbol definition or detached instances of the same SWF.
        // Calling the native clock directly preserves listeners, pending
        // frame actions and the current playhead, including on the root.
        std::vector<uint64_t> pending;
        for (;;) {
            if (auto* n=g_active->node(self)) {
                if (n->kind==2) g_active->stop(self);
                pending.insert(pending.end(),n->children.rbegin(),n->children.rend());
            }
            if (pending.empty()) break;
            self=pending.back();
            pending.pop_back();
        }
        return as3rt_undefined();
    });
    as3rt_make_host_method(atom, "removeChildren", +[](uint64_t self,int argc,uint64_t* argv) {
        if (argc>2) return wrongChildArity();
        auto* owner=g_active ? g_active->node(self) : nullptr;
        if (!owner) return as3rt_undefined();
        int size=int(owner->children.size());
        int first=argc ? bvnrt_to_int(argv[0]) : 0;
        int last=argc>1 ? bvnrt_to_int(argv[1]) : INT32_MAX;
        // Only the default end index permits an empty range past the last child.
        if (first<0 || last<first || (last!=INT32_MAX && last>=size)) return childIndexError();
        if (first>=size) return as3rt_undefined();
        if (last==INT32_MAX) last=size-1;
        auto begin=owner->children.begin();
        std::vector<uint64_t> targets(begin+first,begin+last+1);
        for (auto c:targets) g_active->removeChild(self,c);
        return as3rt_undefined();
    });
    as3rt_make_host_method(atom, "getChildByName", hostGetChildByName);
    as3rt_make_host_method(atom, "getChildAt", hostGetChildAt, true);
    as3rt_make_host_method(atom, "numChildren", hostNumChildren);
    as3rt_make_host_method(atom, "gotoAndStop", hostGotoAndStop);
    as3rt_make_host_method(atom, "gotoAndPlay", hostGotoAndPlay);
    as3rt_make_host_method(atom, "play", hostPlay);
    as3rt_make_host_method(atom, "stop", hostStop);
    as3rt_make_host_method(atom, "nextScene",hostNextScene);
    as3rt_make_host_method(atom, "prevScene",hostPrevScene);
    as3rt_make_host_method(atom, "nextFrame", hostNextFrame);
    as3rt_make_host_method(atom, "prevFrame", hostPrevFrame);
    as3rt_make_host_method(atom, "addFrameScript", hostAddFrameScript);
}
void DisplayList::bindDisplayMethods(uint64_t atom) {
    installPointerMethods(atom);
    as3rt_make_host_method(atom, "addEventListener", hostAddEventListener);
    as3rt_make_host_method(atom, "removeEventListener", hostRemoveEventListener);
    as3rt_make_host_method(atom, "hasEventListener", hostHasEventListener);
    as3rt_make_host_method(atom, "willTrigger", hostWillTrigger);
    as3rt_make_host_method(atom, "dispatchEvent", hostDispatchEvent);
    as3rt_make_host_method(atom, "getBounds", hostGetBounds);
    as3rt_make_host_method(atom, "getRect", hostGetRect);
}

void DisplayList::bindStageMethods(uint64_t atom) { bindHostMethods(atom); }

// Native display slots are the authoritative values. An authored keyframe
// should not build a fresh AS3 dictionary or invoke a dozen setters per shape.
// Properties such as scrollRect and soundTransform construct a new object
// on each access. loaderInfo can also create persistent state on first read.
// Leave all computed fields out unless their read is explicitly stable.
static bool stableDisplayRead(std::string_view key) {
    return key=="name" || key=="parent" || key=="stage" || key=="root" ||
           key=="x" || key=="y" || key=="visible" || key=="alpha" ||
           key=="rotation" || key=="scaleX" || key=="scaleY" || key=="mask" ||
           key=="rotationX" || key=="rotationY" || key=="rotationZ" || key=="scaleZ" || key=="z" ||
           key=="mouseEnabled" || key=="mouseChildren" || key=="buttonMode" ||
           key=="useHandCursor" || key=="hitArea" || key=="smoothing";
}
// These names depend on the display subtype or on the audio host. Every
// other unhandled display read is an ordinary AS3 lookup on all instances.
static bool stableDisplayMiss(std::string_view key) {
    return key!="quality" && key!="smoothing" && key!="pixelSnapping" && key!="bitmapData" &&
           key!="hitArea" && key!="mouseEnabled" && key!="mouseChildren" &&
           key!="buttonMode" && key!="useHandCursor" && key!="soundTransform" &&
           key!="enabled" && key!="trackAsMenu";
}
template<bool painted=false>
static RtBounds displayBounds(const DisplayList&, const DlNode*, const Movement&,bool* nestedPlane=nullptr);
static bool displayField(void* context,std::string_view key,uint64_t& value,bool write) {
    auto& n=*static_cast<DlNode*>(context);
    if (n.spatial || key=="z" || key=="scaleZ" || key=="rotationX" ||
        key=="rotationY" || key=="rotationZ") {
        if (flashSpatialField(n,key,value,write)) return true;
    }
    if (key=="x" || key=="y") {
        auto& field=key=="x" ? n.x : n.y;
        if (write) {
            n.scriptedAppearance=true;
            field=twips::coordinate(as3rt_to_number(value))/20.;
        }
        else value=as3rt_double(field);
        return true;
    }
    if (key=="alpha") {
        if (write) {
            n.scriptedAppearance=true;
            n.alpha=twips::word(as3rt_to_number(value)*256.)/256.;
        }
        else value=as3rt_double(n.alpha);
        return true;
    }
    if (key=="scaleX" || key=="scaleY" || key=="rotation") {
        auto& field = key=="rotation" ? n.rot : (key=="scaleX" ? n.sx : n.sy);
        if (n.basisSource==DlNode::BasisSource::TimelineLeaf) {
            // AIR keeps the placement coefficients separate from the initial
            // DisplayObject script properties until an axis really changes.
            const double initial=key=="rotation" ? 0. : 1.;
            if (!write) { value=as3rt_double(initial); return true; }
            const double next=as3rt_to_number(value);
            if (next!=initial) {
                n.scriptedAppearance=true;
                n.sx=n.sy=1; n.rot=n.skew=0;
                n.basisSource=DlNode::BasisSource::Properties;
                field=next;
            }
            return true;
        }
        if (write) {
            n.scriptedAppearance=true;
            const double before=field;
            double next=as3rt_to_number(value);
            if (next!=before && n.basisSource!=DlNode::BasisSource::Matrix3D) {
                n.skew=propertySkew(n);
                n.basisSource=DlNode::BasisSource::Properties;
            }
            field=next;
        } else if (key=="rotation") {
            // Keep the raw angle for fixed-point conversion. The property
            // getter alone normalizes it, preserving the sign of 180.
            double angle=std::abs(field)>180 ? std::fmod(field,360.) : field;
            if (angle>180) angle-=360;
            if (angle< -180) angle+=360;
            value=as3rt_double(angle);
        } else if (n.basisSource==DlNode::BasisSource::Properties) {
            // Flash exposes property-based scale through a percentage.
            const double percent=field*100.;
            value=as3rt_double(std::isfinite(percent) ? percent/100. : field);
        } else value=as3rt_double(field);
        return true;
    }
    if (key=="cacheAsBitmap") {
        if (write) n.cacheRequested=as3rt_to_bool(value)!=0;
        else value=as3rt_boolv(n.cacheRequested || n.filterCount>0);
        return true;
    }
    if (key=="mouseX" || key=="mouseY") {
        double x=0,y=0;
        if (!write && DisplayList::g_active) {
            DisplayList::g_active->pointerLocal(n.atom,x,y);
            value=as3rt_double(key=="mouseX"?x:y);
        }
        return true;
    }
    if ((key=="hitArea" || key=="mouseEnabled" || key=="mouseChildren" ||
         key=="buttonMode" || key=="useHandCursor") &&
        (n.kind==videoDisplayKind || n.isBitmap || n.leaf!=DlNode::Leaf::None ||
         (n.kind==0 && !n.textField && as3rt_object_class_name(n.atom)=="Shape"))) return false;
    if (key=="hitArea") {
        if (write) n.hitArea=as3rt_tag_of(value)==7 ? value : 0;
        else value=n.hitArea ? n.hitArea : as3rt_null();
        return true;
    }
    if (key=="mouseEnabled" || key=="mouseChildren" || key=="buttonMode" || key=="useHandCursor") {
        auto& flag=key=="mouseEnabled"?n.mouseEnabled : key=="mouseChildren"?n.mouseChildren :
                   key=="buttonMode"?n.buttonMode:n.useHandCursor;
        if (write) flag=as3rt_to_bool(value)!=0;
        else value=as3rt_boolv(flag);
        return true;
    }
    if (n.kind==3 && key=="frameRate" && write) {
        // The stage owns one clock. AIR clamps even infinite rates but
        // preserves fractional rates and NaN on the public property.
        value=as3rt_double(std::clamp(as3rt_to_number(value),0.01,1000.));
        return false; // store the coerced value in the declared stage field
    }
    if (n.kind==3 && key=="quality") {
        // Desktop AIR accepts HIGH and BEST. The game's own quality levels
        // also control frame rate, compositing and effect smoothing in AS3.
        if (write) {
            auto q=as3rt_to_string(value);
            for (char& c:q) if (c>='a' && c<='z') c=char(c-'a'+'A');
            if (q=="HIGH" || q=="BEST") n.stageBestQuality=q=="BEST";
        } else value=as3rt_make_string(n.stageBestQuality ? "BEST" : "HIGH");
        return true;
    }
    if (key=="soundTransform") return flashAudioField(n.atom,value,write);
    if (key=="loaderInfo") {
        if (!write) value=displayLoaderInfo(n);
        return true;
    }
    if (key=="parent" || key=="stage" || key=="root") {
        auto link=key=="parent" ? n.parentAtom : key=="stage" ? n.stageAtom : n.rootAtom;
        if (!write) value=link ? link : as3rt_null();
        return true;
    }
    if (key=="visible") {
        if (write) n.visible=as3rt_to_bool(value)!=0;
        else value=as3rt_boolv(n.visible);
        return true;
    }
    if (key=="name") {
        if (write && n.timelineDepth>0)
            as3rt_raise_error("Error","Error #2078: The name property of a timeline-placed object cannot be modified.");
        else if (write) n.name=as3rt_to_string(value);
        else value=as3rt_make_string(n.name);
        return true;
    }
    if (key=="blendMode") {
        if (write) {
            auto name=as3rt_to_string(value);
            n.scriptedAppearance=true;
            n.blendMode=blendId(name);
            n.blendName=as3rt_make_string(name);
        } else value=n.blendName ? n.blendName : as3rt_make_string("normal");
        return true;
    }
    if (key=="mask") {
        if (!write) {
            value=n.maskAtom ? n.maskAtom : as3rt_null();
            return true;
        }
        auto* dl=DisplayList::g_active;
        if (!dl || value==n.atom || !displayArgument(*dl,value)) return true;
        // AIR links both ends. A stencil has a single owner, may be in a
        // different branch, and stays hidden even if its owner is detached.
        auto unlink=[&](DlNode& object) {
            if (auto* peer=dl->node(object.maskAtom); peer && peer->maskAtom==object.atom) {
                peer->maskAtom=0;
                peer->actsAsMask=false;
            }
            object.maskAtom=0;
            object.actsAsMask=false;
        };
        unlink(n);
        if (as3rt_tag_of(value)==7) {
            if (!dl->node(value)) dl->attachObject(value,1);
            auto* mask=dl->node(value);
            unlink(*mask);
            n.maskAtom=value;
            mask->maskAtom=n.atom;
            mask->actsAsMask=true;
        }
        return true;
    }
    if (n.isBitmap && key=="bitmapData" && !write) {
        if (n.originalBitmap) {
            // Each placement owns an independent surface. Delay allocating a
            // script object until the first access, including for offstage clips.
            auto& dl=*DisplayList::g_active;
            auto data=makeNativeDisplay("BitmapData");
            if (bindBitmapSymbol(dl,dl.surfaces[data],n.movieId,n.charId)) n.bitmapData=data;
            else dl.surfaces.erase(data);
            n.originalBitmap=false;
        }
        value=n.bitmapData ? n.bitmapData : as3rt_null();
        return true;
    }
    if (n.isBitmap && key=="smoothing") {
        if (write) n.bitmapSmooth=as3rt_to_bool(value)!=0;
        else value=as3rt_boolv(n.bitmapSmooth);
        return true;
    }
    if (n.isBitmap && key=="pixelSnapping") {
        using Snap=DlNode::Snap;
        if (write) {
            auto mode=as3rt_to_string(value);
            if (mode=="auto") n.pixelSnap=Snap::Auto;
            else if (mode=="always") n.pixelSnap=Snap::Always;
            else if (mode=="never") n.pixelSnap=Snap::Never;
            else as3rt_raise_error("ArgumentError","Error #2008: Invalid pixelSnapping");
        } else value=as3rt_make_string(n.pixelSnap==Snap::Auto ? "auto" : n.pixelSnap==Snap::Always ? "always" : "never");
        return true;
    }
    if (key=="scrollRect") {
        if (write) {
            bool clear=as3rt_tag_of(value)==4 || as3rt_tag_of(value)==5;
            if (!clear && !as3rt_to_bool(bvnrt_op_istype(value,as3rt_domain_get_definition(0,"Rectangle")))) {
                as3rt_raise_error("TypeError","Error #1034: Expected a Rectangle.");
                return true;
            }
            if (DisplayList::g_active) markScrollPath(*DisplayList::g_active,&n);
            n.scriptedAppearance=true;
            n.scrollRectOn=!clear;
            if (!clear) {
                auto edge=[&](const char* pos,const char* size,int32_t& start,int32_t& span) {
                    double v=as3rt_get_number_prop(value,pos);
                    double left=std::nearbyint(v),right=std::nearbyint(v+as3rt_get_number_prop(value,size));
                    start=left>=INT32_MIN && left<=INT32_MAX ? int32_t(left) : 0;
                    span=right>left && right<=INT32_MAX && left>=INT32_MIN && right-left<=INT32_MAX
                        ? int32_t(right-left) : 0;
                };
                edge("x","width",n.srX,n.srW);
                edge("y","height",n.srY,n.srH);
            }
        } else if (n.scrollRectOn) {
            value=as3rt_new_object("flash.geom:Rectangle");
            if (auto cls=as3rt_domain_get_definition(0,"Rectangle")) as3rt_copy_class_methods(value,cls);
            as3rt_set_prop(value,"x",as3rt_double(n.srX));
            as3rt_set_prop(value,"y",as3rt_double(n.srY));
            as3rt_set_prop(value,"width",as3rt_double(n.srW));
            as3rt_set_prop(value,"height",as3rt_double(n.srH));
        } else value=as3rt_null();
        return true;
    }
    if (key=="scale9Grid") {
        if (write) {
            RtBounds rect;
            if (value!=as3rt_null() && value!=as3rt_undefined()) {
                if (!as3rt_to_bool(bvnrt_op_istype(value,as3rt_domain_get_definition(0,"Rectangle")))) {
                    as3rt_raise_error("TypeError","Error #1034: Expected a Rectangle.");
                    return true;
                }
                auto get=[&](const char* name) {return float(as3rt_get_number_prop(value,name));};
                const float x=get("x"),y=get("y");
                rect={x,y,x+get("width"),y+get("height"),true};
                auto* display=DisplayList::g_active;
                const auto box=display ? displayBounds(*display,&n,Movement{}) : RtBounds{};
                if (!(rect.width()>0 && rect.height()>0 && box.valid &&
                      x>box.xmin && y>box.ymin && rect.xmax<box.xmax && rect.ymax<box.ymax)) {
                    as3rt_raise_error("ArgumentError","Error #2004: Invalid scale9Grid.");
                    return true;
                }
            }
            if (!n.options) n.options=std::make_shared<DlNode::OptionalFields>();
            n.scriptedAppearance=true;
            n.options->overridesGrid=true;
            n.options->grid=rect;
        } else {
            const auto r=n.scalingGrid();
            value=r.valid ? as3rt_instance_new(as3rt_domain_get_definition(0,"Rectangle"),{
                as3rt_double(std::trunc(r.xmin)),as3rt_double(std::trunc(r.ymin)),
                as3rt_double(std::trunc(r.width())),as3rt_double(std::trunc(r.height()))}) : as3rt_null();
        }
        return true;
    }
    // Special setters also retain the original reference in AS3 storage.
    if (key=="enabled" || key=="trackAsMenu") {
        if (n.kind!=2) return false;
        auto& flag=key=="enabled" ? n.enabled : n.trackAsMenu;
        if (write) flag=as3rt_to_bool(value)!=0;
        else value=as3rt_boolv(flag);
        return true;
    }
    if (key=="tabEnabled") {
        if (write) n.tabEnabled=as3rt_to_bool(value)!=0;
        else value=as3rt_boolv(n.tabEnabled<0 ? n.buttonMode : n.tabEnabled!=0);
        return true;
    }
    if (key=="opaqueBackground") {
        if (write) {
            n.scriptedAppearance=true;
            n.opaqueRGB=value==as3rt_null() || value==as3rt_undefined() ? -1 : (bvnrt_to_int(value)&0xffffff);
        } else value=n.opaqueRGB<0 ? as3rt_null() : as3rt_int(n.opaqueRGB);
        return true;
    }
    // These properties are declared on native base classes. Avoid creating
    // enumerable dynamic fields or keeping their references outside the GC.
    if (key=="tabChildren" || key=="tabIndex" || key=="doubleClickEnabled" ||
        key=="needsSoftKeyboard" || key=="focusRect" || key=="contextMenu" ||
        key=="softKeyboardInputAreaOfInterest" || key=="accessibilityImplementation" ||
        key=="accessibilityProperties" || key=="dropTarget" ||
        key=="cacheAsBitmapMatrix") {
        if (key=="dropTarget" || key=="cacheAsBitmapMatrix") {
            // The desktop software stage accepts a cache matrix but always
            // returns null. There is no drag target while not dragging.
            if (!write) value=as3rt_null();
            else if (key=="dropTarget")
                as3rt_raise_error("ReferenceError","Error #1074: Cannot assign to dropTarget.");
            return true;
        }
        const bool flag=key=="tabChildren" || key=="doubleClickEnabled" || key=="needsSoftKeyboard";
        if (write) {
            if (flag) value=as3rt_boolv(as3rt_to_bool(value));
            if (key=="tabIndex") {
                const int index=bvnrt_to_int(value);
                if (index < -1) {
                    as3rt_raise_error("RangeError","Error #2027: Invalid tab index.");
                    return true;
                }
                value=as3rt_int(index);
            }
            if (!n.options) n.options=std::make_shared<DlNode::OptionalFields>();
            n.options->values[std::string(key)]=value;
        } else {
            value=flag ? as3rt_boolv(key=="tabChildren") : key=="tabIndex" ? as3rt_int(-1) : as3rt_null();
            if (n.options) {
                auto it=n.options->values.find(std::string(key));
                if (it!=n.options->values.end()) value=it->second;
            }
        }
        return true;
    }
    // TextField supplies its own object-specific text and HTML accessors.
    if (!write) return false;
    if (key=="text" && !n.textField) n.text=as3rt_to_string(value);
    if (key=="bitmapData") {
        n.originalBitmap=false;
        n.bitmapData=as3rt_tag_of(value)==7 ? value : 0;
        // dispose releases the backing pixels. An existing Bitmap retains
        // its measured geometry until its bitmapData is assigned again.
        auto* dl=DisplayList::g_active;
        auto* surface=dl && n.bitmapData ? dl->surfaces.lookup(n.bitmapData) : nullptr;
        n.bitmapWidth=surface ? surface->width : 0;
        n.bitmapHeight=surface ? surface->height : 0;
        if (n.isBitmap) return true;
    }
    if (key=="filters") { setDisplayFilters(n,value); return true; }
    if (key=="colorTransform") {
        n.scriptedAppearance=true;
        if (as3rt_tag_of(value)==7) {
            auto component=[&](const char* key){ return float(as3rt_to_number(as3rt_get_prop(value,key))); };
            n.ctMr=component("redMultiplier"); n.ctMg=component("greenMultiplier");
            n.ctMb=component("blueMultiplier"); n.ctMa=component("alphaMultiplier");
            n.ctAr=component("redOffset")/255; n.ctAg=component("greenOffset")/255;
            n.ctAb=component("blueOffset")/255; n.ctAa=component("alphaOffset")/255;
        } else {
            n.ctMr=n.ctMg=n.ctMb=n.ctMa=1; n.ctAr=n.ctAg=n.ctAb=n.ctAa=0;
        }
    }
    return false;
}
void DisplayList::installPropHooks(uint64_t atom) {
    // Element addresses remain valid across a rehash of nodes_.
    if (auto* n=node(atom)) as3rt_native_fields(atom,n,displayField,stableDisplayRead,stableDisplayMiss);
}

int DisplayList::addMovie(const std::string& idStr, const std::string& gfxpackId, const std::string& swfSha,
                          const RtSwfTimeline* timeline, int domainId) {
    MovieDef m;
    m.id = static_cast<int>(movies_.size()) + 1;
    m.domainId = domainId;
    m.idStr = idStr;
    m.gfxpackId = gfxpackId;
    m.swfSha = swfSha;
    m.timeline = timeline;
    movies_.push_back(std::move(m));
    return movies_.back().id;
}
void DisplayList::registerExports(int id,const std::vector<SwfSymbolClass>& symbols) {
    if (symbols.empty()) return;
    auto& movie=movies_.at(size_t(id-1));
    movie.exports=symbols;
    linkExports(id,1,0);
}

void DisplayList::linkExports(int id,int frame,uint64_t root) {
    if (id<=0 || size_t(id)>movies_.size()) return;
    for (;;) {
        // An uncaughtError listener can itself navigate or load another
        // movie. Claim this entry before dispatch and reacquire the movie.
        auto& movie=movies_[size_t(id-1)];
        if (movie.nextExport==movie.exports.size()) return;
        const auto& entry=movie.exports[movie.nextExport];
        if (entry.frame>frame) return;
        ++movie.nextExport;
        const int domain=movie.domainId;
        const auto cls=as3rt_public_definition(domain,entry.name);
        if (as3rt_tag_of(cls)==10) {
            movie.activeSymbols.try_emplace(entry.id,cls);
            if (onSymbolLink) onSymbolLink(id,entry.id,cls);
        } else if (root) {
            // A missing late export is reported before the playhead moves.
            // The dispatched ReferenceError has errorID 0 and #1065 in
            // its text. Keep the numeric diagnostic without changing it.
            const auto message=as3rt_make_string("Error #1065: Variable "+entry.name+" is not defined.");
            auto error=as3rt_instance_new(as3rt_class_get("ReferenceError"),{message});
            if (as3rt_exception_pending()) error=as3rt_exception_take();
            reportCallbackException("symbolClass",root,error,domain,1065);
        }
    }
}

const RtSpriteTimeline* DisplayList::rootTimeline(int movieId) const {
    for (auto& m : movies_) {
        if (m.id != movieId) continue;
        if (m.rootTl) return m.rootTl.get();
        if (!m.timeline) return nullptr;
        // A repeated Loader can give the same immutable SWF another domain.
        // Movies stay registered for the life of this display list. The
        // owning unique_ptr keeps the timeline stable across vector growth.
        // Lookup by source identity so separately parsed movies stay separate.
        for (const auto& owner : movies_)
            if (owner.timeline == m.timeline && owner.rootTl) return owner.rootTl.get();
        auto rt = std::make_unique<RtSpriteTimeline>();
        rt->symbolId = 0;
        rt->frames = m.timeline->topFrames;
        rt->declaredFrames=m.timeline->declaredFrames;
        rt->shownFrames=m.timeline->shownFrames;
        rt->labels = m.timeline->topLabels;
        rt->sceneData=m.timeline->sceneData;
        m.rootTl = std::move(rt);
        return m.rootTl.get();
    }
    return nullptr;
}
const DisplayList::MovieDef* DisplayList::movie(int movieId) const {
    if (movieId <= 0 || size_t(movieId) > movies_.size()) return nullptr;
    return &movies_[size_t(movieId) - 1];
}

DlNode& DisplayList::ensureNode(uint64_t atom,bool reset) {
    auto [entry,inserted]=nodes_.try_emplace(as3rt_payload(atom));
    auto& n=entry->second;
    if (inserted) nodeCache_->all.push_back(&n);
    else if (reset) n=DlNode{};
    return n;
}

uint64_t DisplayList::initStage(int stageW, int stageH) {
    stage_ = makeObj("Stage");
    DlNode n;
    n.atom = stage_;
    n.kind = 3;
    n.name = "root1";
    n.stageAtom = stage_;
    n.rootAtom = stage_;
    n.documentRoot = true;
    n.addedToStage = true;
    ensureNode(stage_)=n;
    bindStageMethods(stage_);
    installPropHooks(stage_);
    as3rt_set_prop(stage_, "stageWidth", as3rt_int(stageW));
    as3rt_set_prop(stage_, "stageHeight", as3rt_int(stageH));
    as3rt_set_prop(stage_, "frameRate", as3rt_double(30.0));
    as3rt_set_prop(stage_, "scaleMode", as3rt_make_string("showAll"));
    as3rt_set_prop(stage_, "align", as3rt_make_string(""));
    as3rt_set_prop(stage_, "stageFocusRect", as3rt_boolv(true));
    as3rt_set_prop(stage_, "showDefaultContextMenu", as3rt_boolv(true));
    as3rt_set_prop(stage_, "focus", as3rt_null());
    as3rt_set_prop(stage_, "displayState", as3rt_make_string("normal"));
    as3rt_set_prop(stage_, "fullScreenSourceRect", as3rt_null());
    as3rt_set_prop(stage_, "allowsFullScreen", as3rt_boolv(true));
    as3rt_set_prop(stage_, "allowsFullScreenInteractive", as3rt_boolv(false));
    as3rt_set_prop(stage_, "fullScreenWidth", as3rt_int(stageW));
    as3rt_set_prop(stage_, "fullScreenHeight", as3rt_int(stageH));
    as3rt_set_prop(stage_, "color", as3rt_double(4294967295.));
    return stage_;
}

uint64_t DisplayList::makeSprite(const std::string& name) {
    uint64_t a = makeNativeDisplay("Sprite");
    attachObject(a, 1, nullptr, 0);
    if (!name.empty()) { node(a)->name = name; as3rt_set_prop(a, "name", as3rt_make_string(name)); }
    return a;
}

uint64_t DisplayList::makeMovieClip(const RtSpriteTimeline* tl, int symbol, const std::string& name, int movieId) {
    uint64_t a = tl && !tl->cls.empty() ? makeObj(tl->cls) : makeNativeDisplay("MovieClip");
    DlNode& n=ensureNode(a,true);
    n.atom = a;
    n.kind = 2;
    n.timeline = tl;
    n.symbol = symbol;
    n.movieId = movieId;
    n.charId = symbol;
    n.currentFrame = 1;
    n.frameDirty = true;
    n.playing = true;
    n.explicitPlay = false;
    n.name = name.empty() ? instanceName() : name;
    bindHostMethods(a);
    installPropHooks(a);
    if (tl && !tl->frames.empty()) applyTimelineFrame(n);
    return a;
}

uint64_t DisplayList::attachObject(uint64_t atom, int kind, const RtSpriteTimeline* tl, int symbol, int movieId) {
    DlNode& n=ensureNode(atom);
    if (!n.atom) n.name=instanceName();
    n.atom = atom;
    n.kind = kind;
    n.timeline = tl;
    n.symbol = symbol;
    n.movieId = movieId;
    if (!tl) n.charId = symbol;
    n.playing = true;
    n.explicitPlay = false;
    n.currentFrame = 1;
    if (kind==videoDisplayKind) installPointerMethods(atom);
    else bindHostMethods(atom);
    installPropHooks(atom);
    return atom;
}

// ---- 容器操作 ----------------------------------------------------------------
// Keep only actively playing, off-stage MovieClips in this table. A
// detached Sprite has no timeline but can still receive ENTER_FRAME events.
void DisplayList::resumeClock(DlNode& n) {
    n.clockDormant=false;
    n.clockMissing=false;
    if (!n.stageAtom) n.clockCheck=uint32_t(frameCount_+30);
    if (hasEventListener(n.atom,"enterFrame")) frameTargets_.insert(n.atom);
    if (hasEventListener(n.atom,"frameConstructed")) constructTargets_.insert(n.atom);
    if (hasEventListener(n.atom,"exitFrame")) exitTargets_.insert(n.atom);
    updateClock(n);
}

void DisplayList::updateClock(DlNode& n) {
    if (!n.playerClock || !n.timeline || n.timeline->frameCount()<2) return;
    if (!n.stageAtom && n.playing && !n.placementEnded && !n.clockDormant) {
        if (detached_.emplace(n.atom,&n).second) ++treeVersion_;
    } else if (detached_.erase(n.atom)) ++treeVersion_;
}
void DisplayList::ownClock(DlNode& n) {
    n.playerClock=true;
    updateClock(n);
    if (!n.tlChildren) return;
    for (auto [depth,atom]:*n.tlChildren)
        if (auto* c=node(atom); c && c->parentAtom==n.atom) ownClock(*c);
}
void DisplayList::retirePlacement(DlNode& n) {
    n.placementEnded=true;
    updateClock(n);
    // RemoveObject retires this placement, not the children which
    // remain attached to it. They retain their own player clocks. The
    // lifetime collector drops unreachable off-stage trees as a unit.
}

// A loaded SWF keeps its document root even inside another document's Loader.
// Raw AS3 symbols inherit the root of their current display tree.
void DisplayList::markDocument(uint64_t atom) {
    if (auto* n=node(atom)) {
        n->documentRoot=true;
        ownClock(*n);
        updateContext(*n,n->stageAtom,atom);
    }
}
void DisplayList::updateContext(DlNode& n,uint64_t stage,uint64_t root) {
    if (n.documentRoot) root=n.atom;
    if (n.stageAtom==stage && n.rootAtom==root) return;
    // Only sample clocks that actually left the stage. AS3 applications
    // also use permanent off-stage Sprites as their global tick source.
    if (stage || n.stageAtom) {
        n.clockCheck=stage ? 0 : uint32_t(frameCount_+30);
        n.clockMissing=false;
    }
    const bool changedStage=n.stageAtom!=stage;
    n.stageAtom=stage;
    n.rootAtom=root;
    if (stage && n.clockDormant) resumeClock(n);
    else updateClock(n);
    for (auto child:n.children)
        if (auto* c=node(child)) updateContext(*c,stage,root);
    // RENDER listeners become active upon reaching the stage. Subtrees
    // join in child-before-parent order, including hidden children.
    if (changedStage && !n.listeners.empty() && hasEventListener(n.atom,"render"))
        renderTarget(n.atom,stage!=0);
}
void DisplayList::dispatchLink(uint64_t atom,bool added) {
    if (!watchLinks_) return;
    const char* type=added ? "added" : "removed";
    if (!hasEventListener(atom,type,true)) return;
    DlEvent ev;
    ev.target=ev.currentTarget=atom;
    ev.type=type;
    ev.bubbles=true;
    dispatchEvent(atom,ev);
}


// ReparentProbe: removeChild, addChildAt and a script-driven reorder give
// the object to AS3. Keep a vacant depth until the next placement or rewind.
// The old timeline may no longer move the object or clear its named slot.
static void takePlacement(DlNode& parent, DlNode& child) {
    if (!parent.tlChildren || parent.tlChildren->empty()) return;
    auto it=parent.tlChildren->find(child.timelineDepth);
    if (it==parent.tlChildren->end() || it->second!=child.atom) return;
    it->second=0;
    child.timelineDepth=0;
    child.clipDepth=0;
}

static void insertChild(std::vector<uint64_t>& v, uint64_t child, int index) {
    if (index < 0 || index >= (int)v.size()) v.push_back(child);
    else v.insert(v.begin() + index, child);
}

bool DisplayList::addChild(uint64_t parentAtom, uint64_t childAtom) {
    return addChildAt(parentAtom, childAtom, -1);
}
bool DisplayList::addChildAt(uint64_t parentAtom, uint64_t childAtom, int index) {
    DlNode* p = node(parentAtom);
    DlNode* c = node(childAtom);
    if (!p || !c) return false;
    for (auto* ancestor = p; ancestor; ancestor = node(ancestor->parentAtom)) {
        if (ancestor == c) return false;
    }
    // Reordering an existing child must not restart its ADDED_TO_STAGE logic.
    if (c->parentAtom == parentAtom) {
        takePlacement(*p,*c);
        return setChildIndex(parentAtom, childAtom, index < 0 ? int(p->children.size()) - 1 : index);
    }
    if (c->parentAtom && !removeChild(c->parentAtom, childAtom)) return false;
    insertChild(p->children, childAtom, index);
    ++treeVersion_;
    c->parentAtom = parentAtom;
    if (parentAtom==stage_) {
        c->stageAttachment=treeVersion_;
        c->stageOwnerDomain=as3rt_domain_current();
        if (!c->stageOwnerDomain && c->movieId)
            if (auto* source=movie(c->movieId)) c->stageOwnerDomain=source->domainId;
    }
    if (c->scrollBranch) markScrollPath(*this,p);
    updateContext(*c,p->stageAtom,p->rootAtom);
    if (c->clockDormant) resumeClock(*c); // Also a retained off-stage parent.
    dispatchLink(childAtom,true);
    if (c->parentAtom==parentAtom && c->stageAtom) propagateAddedToStage(childAtom,true);
    return true;
}
// Parent pointers stay observable while a timeline placement is being
// constructed or retired. A walk down children cannot prove absence then.
struct UnlistedChild {
    DlNode& parent;
    bool previous;
    explicit UnlistedChild(DlNode& n) : parent(n), previous(n.unlistedChild) { n.unlistedChild=true; }
    ~UnlistedChild() { parent.unlistedChild=previous; }
};
bool DisplayList::removeChild(uint64_t parentAtom, uint64_t childAtom) {
    DlNode* p = node(parentAtom);
    DlNode* c = node(childAtom);
    if (!p || !c) return false;
    auto it = std::find(p->children.begin(), p->children.end(), childAtom);
    if (it == p->children.end() || c->removing) return false;
    // Both removal events still see the original parent, root and stage.
    // Listeners may reorder siblings, so refresh the iterator afterwards.
    UnlistedChild pending(*p);
    c->removing=true;
    // Removed timeline depths disappear from the index before REMOVED.
    // The old parent, stage and named slot remain available during dispatch.
    const bool retired=c->timelineDepth && (!p->tlChildren || !p->tlChildren->count(c->timelineDepth));
    if (retired) p->children.erase(it);
    else takePlacement(*p,*c);
    if (!c->pendingPlacement) dispatchLink(childAtom,false);
    if (c->addedToStage) propagateAddedToStage(childAtom,false);
    c->removing=false;
    if (!retired) {
        it=std::find(p->children.begin(),p->children.end(),childAtom);
        if (it==p->children.end()) return false;
        p->children.erase(it);
    }
    ++treeVersion_;
    c->parentAtom = 0;
    c->stageOwnerDomain=0;
    updateContext(*c,0,0);
    return true;
}
uint64_t DisplayList::removeChildAt(uint64_t parentAtom, int index) {
    DlNode* p = node(parentAtom);
    if (!p || index < 0 || index >= (int)p->children.size()) return as3rt_undefined();
    uint64_t c = p->children[index];
    removeChild(parentAtom, c);
    return c;
}
int DisplayList::childIndex(uint64_t parentAtom, uint64_t childAtom) const {
    const DlNode* p = node(parentAtom);
    if (!p) return -1;
    for (size_t i = 0; i < p->children.size(); i++) if (p->children[i] == childAtom) return (int)i;
    return -1;
}
int DisplayList::numChildren(uint64_t parentAtom) const {
    const DlNode* p = node(parentAtom);
    return p ? (int)p->children.size() : 0;
}
uint64_t DisplayList::getChildAt(uint64_t parentAtom, int index) const {
    const DlNode* p = node(parentAtom);
    if (!p || index < 0 || index >= (int)p->children.size()) return as3rt_undefined();
    const auto atom=p->children[index];
    const auto* child=node(atom);
    return child && (child->pendingPlacement || child->leaf==DlNode::Leaf::RawBitmap) ? as3rt_null() : atom;
}
uint64_t DisplayList::getChildByName(uint64_t parentAtom, const std::string& name) const {
    const DlNode* p = node(parentAtom);
    if (!p) return as3rt_undefined();
    for (uint64_t c : p->children) {
        const DlNode* cn = node(c);
        if (cn && !cn->pendingPlacement && cn->leaf!=DlNode::Leaf::RawBitmap && cn->name == name) return c;
    }
    return as3rt_undefined();
}
bool DisplayList::setChildIndex(uint64_t parentAtom, uint64_t childAtom, int index) {
    DlNode* p = node(parentAtom);
    if (!p) return false;
    auto it = std::find(p->children.begin(), p->children.end(), childAtom);
    if (it == p->children.end()) return false;
    if (index==int(it-p->children.begin())) return true;
    if (auto* child=node(childAtom)) takePlacement(*p,*child);
    p->children.erase(it);
    if (index < 0) index = 0;
    if (index > (int)p->children.size()) index = (int)p->children.size();
    p->children.insert(p->children.begin() + index, childAtom);
    return true;
}
bool DisplayList::swapChildren(uint64_t parentAtom, uint64_t a, uint64_t b) {
    DlNode* p = node(parentAtom);
    if (!p) return false;
    auto ia = std::find(p->children.begin(), p->children.end(), a);
    auto ib = std::find(p->children.begin(), p->children.end(), b);
    if (ia == p->children.end() || ib == p->children.end()) return false;
    if (auto* child=node(a)) takePlacement(*p,*child);
    if (auto* child=node(b)) takePlacement(*p,*child);
    std::iter_swap(ia, ib);
    return true;
}

// ---- MovieClip ---------------------------------------------------------------

void DisplayList::renderTarget(uint64_t atom,bool enabled) {
    auto it=std::find(renderTargets_.begin(),renderTargets_.end(),atom);
    if (enabled) {
        if (it==renderTargets_.end()) renderTargets_.push_back(atom);
    } else if (it!=renderTargets_.end()) renderTargets_.erase(it);
}

void DisplayList::broadcastFrame(const std::set<uint64_t>& targets,const char* type) {
    if (targets.empty()) return;
    // Detached display objects, e.g. the TweenLite clock, receive broadcasts.
    // Changes to the listener list take effect on the next broadcast.
    std::vector<uint64_t> snapshot(targets.begin(),targets.end());
    for (auto atom:snapshot) dispatchSimple(atom,type);
}

bool DisplayList::notifyUncaughtError(uint64_t target,uint64_t error) {
    if (dispatchingError_) return false;
    auto* n=node(target);
    uint64_t info=n ? displayLoaderInfo(*n) : as3rt_null();
    if (!n && as3rt_object_class_name(target)=="LoaderInfo") info=target;
    if (as3rt_tag_of(info)!=7) return false;
    auto path=uncaughtPath(info);
    bool observed=false;
    for (auto subject:path) {
        auto dispatcher=as3rt_get_own_prop(subject,"uncaughtErrorEvents");
        if (as3rt_tag_of(dispatcher)==7 && hasEventListener(dispatcher,"uncaughtError")) {
            observed=true;
            break;
        }
    }
    if (!observed) return false;
    auto cls=as3rt_class_get("UncaughtErrorEvent");
    if (as3rt_tag_of(cls)!=10) return false;
    auto event=as3rt_instance_new(cls,{as3rt_make_string("uncaughtError"),as3rt_boolv(true),
                                       as3rt_boolv(true),error});
    DlEvent ev;
    ev.type="uncaughtError";
    ev.object=event;
    ev.target=info;
    ev.bubbles=true;
    ev.loaderPath=&path;
    dispatchingError_=true;
    dispatchEvent(info,ev);
    dispatchingError_=false;
    return eventState::canceled(event);
}

// AIR exits the failing callback and still invokes unrelated listeners.
// Keep VM and navigation diagnostics distinct. Do not consume direct API
// throws, exceptions from constructors or unknown host errors here.
void DisplayList::reportCallbackException(const char* context,uint64_t target,uint64_t error,int ownerDomain,int diagnosticCode) {
    if (notifyUncaughtError(target,error)) return;
    const auto kind=as3rt_object_class_name(error);
    const auto id=diagnosticCode ? diagnosticCode :
        as3rt_tag_of(error)==7 ? as3rt_to_number(as3rt_get_own_prop(error,"errorID")) : 0.;
    bool navigation=kind=="ArgumentError" && (id==2108 || id==2109);
    bool script=(kind=="ReferenceError" && (id==1037 || id==1056 || id==1065 || id==1069 || id==1074)) ||
                (kind=="TypeError" && (id==1006 || id==1009 || id==1010 || id==1034 || id==2007)) ||
                (kind=="RangeError" && id==2006) ||
                (kind=="ArgumentError" && (id==1063 || id==2024 || id==2025 || id==2150));
    if (!navigation && !script) {
        reportException(context,error);
        return;
    }
    ++(navigation ? navigationErrorCount : scriptErrorCount);
    auto& records=navigation ? navigationErrors : scriptErrors;
    auto* n=node(target);
    if (onCallbackError) onCallbackError(context,int(id),n,ownerDomain);
    int movie=n?n->movieId:-1,symbol=n?n->symbol:-1,frame=n?n->currentFrame:-1;
    auto text=as3rt_describe_error(error);
    for (auto& r:records) {
        if (r.movie==movie && r.symbol==symbol && r.frame==frame && r.code==int(id) &&
            r.phase==context && r.text==text) {
            ++r.occurrences;
            return;
        }
    }
    if (records.size()>=200) return;
    records.push_back({context,error,text,movie,symbol,frame,int(id)});
    std::fprintf(stderr,"[%s] %s, movie=%d symbol=%d frame=%d: %s\n",
                 navigation?"timeline":"script",context,movie,symbol,frame,text.c_str());
}

void DisplayList::runFrameScript(DlNode& n,uint64_t fn,const char* context) {
    activeScripts_.push_back({n.atom,0,false});
    as3rt_aot_call(fn,n.atom,0,nullptr);
    const Seek seek=activeScripts_.back();
    activeScripts_.pop_back();
    if (as3rt_exception_pending()) {
        const auto error=as3rt_exception_take();
        // AIR pauses the failing playhead before uncaughtError is dispatched.
        // Its listener may resume playback. A self-seek queued by the frame
        // script still applies afterwards. Event listener faults do not pause.
        stop(n.atom);
        reportCallbackException(context,n.atom,error);
    }
    if (seek.frame) gotoAndStop(seek.atom,seek.frame,seek.stop);
}

void DisplayList::queueFrameScript(DlNode& n) {
    if (n.frameChangedThisTick || (n.frameScripts.empty() && !n.waitingForScript)) return;
    n.frameChangedThisTick=true;
    pendingScripts_.push_back(&n);
}

int DisplayList::runPendingScripts() {
    // A newly constructed tree participates in this script phase, including
    // a nested goto from its creator. Resolve the current playheads together:
    // a seek to frame 2 cancels frame 1 and must not overtake the parent.
    // Registration calls made from scripts are separate, repeatable actions.
    size_t keep=0;
    for (auto atom:createdScripts_) {
        auto* clip=node(atom);
        if (clip && clip->waitingForScript) queueFrameScript(*clip);
        else createdScripts_[keep++]=atom;
    }
    createdScripts_.resize(keep);
    // Match after construction, since ENTER_FRAME or FRAME_CONSTRUCTED may
    // register a script on a clip which previously had none.
    size_t count=0;
    for (auto* n:pendingScripts_) {
        bool first=n->waitingForScript && !n->initialScriptDone;
        const auto it=n->frameScripts.find(n->currentFrame-1);
        if (it==n->frameScripts.end() || !it->second ||
            (!n->stageAtom && !n->playerClock && (first ? !n->parentAtom : n->seekTick!=frameCount_))) {
            n->waitingForScript=false;
            n->frameChangedThisTick=false;
            continue;
        }
        pendingScripts_[count++]=n;
    }
    pendingScripts_.resize(count);
    if (count>1) {
        // Player order advances clocks. Script order follows the display
        // list as it is *now*, parent first and then ascending child index.
        // Only visit branches leading to scheduled clips. A fighter SWF
        // can contain thousands of passive shapes between its callbacks.
        std::vector<uint64_t> clockRoots;
        for (auto* n:pendingScripts_) {
            for (auto* p=n; p && !p->scriptBranch; p=node(p->parentAtom)) {
                p->scriptBranch=true;
                if (!p->parentAtom && !p->stageAtom && p->playerClock) clockRoots.push_back(p->atom);
            }
        }
        std::vector<DlNode*> ready;
        ready.reserve(count);
        std::vector<uint64_t> stack;
        auto schedule=[&](uint64_t root) {
            stack.push_back(root);
            while (!stack.empty()) {
                auto* n=node(stack.back());
                stack.pop_back();
                if (!n || !n->scriptBranch) continue;
                n->scriptBranch=false;
                if (n->frameChangedThisTick) {
                    ready.push_back(n);
                    n->frameChangedThisTick=false;
                }
                for (auto i=n->children.rbegin(); i!=n->children.rend(); ++i)
                    stack.push_back(*i);
            }
        };
        // A player-clock clip can still be on its final frame even after
        // timeline removal. Do not drop it when there is no stage path.
        // A first placement can be removed by a seek in the very
        // constructor that created it. Its already pending frame-1
        // script precedes that of the new detached replacement tree.
        for (auto* n:pendingScripts_)
            if (n->placementEnded && n->waitingForScript && !n->parentAtom) schedule(n->atom);
        for (auto root:clockRoots) schedule(root);
        schedule(stage_);
        for (auto* n:pendingScripts_) if (n->frameChangedThisTick) {
            auto* root=n;
            while (auto* p=node(root->parentAtom)) root=p;
            schedule(root->atom);
            if (n->frameChangedThisTick) schedule(n->atom);
        }
        pendingScripts_.assign(ready.rbegin(),ready.rend());
        for (auto* n:pendingScripts_) n->frameChangedThisTick=true;
    }
    int ran=0;
    // A seek from a script runs the other pending scripts before its own
    // EXIT_FRAME. Pop before calling AS3 so re-entry is safe.
    while (!pendingScripts_.empty()) {
        auto* n=pendingScripts_.back();
        pendingScripts_.pop_back();
        n->frameChangedThisTick=false;
        bool first=n->waitingForScript && !n->initialScriptDone;
        n->waitingForScript=false;
        auto it=n->frameScripts.find(n->currentFrame-1);
        if (it==n->frameScripts.end() || !it->second) continue;
        n->initialScriptDone=true;
        runFrameScript(*n,it->second,first ? "frame0" : n->seekTick==frameCount_ ? "gotoFrameScript" : "frameScript");
        ++ran;
    }
    return ran;
}


void DisplayList::gotoAndStop(uint64_t atom,int frame,bool stop) {
    auto* n=node(atom);
    if (!n || (!n->timeline && n->kind != 2)) return;
    // An AS3-created MovieClip has no authored frames. It still takes
    // part in seek broadcasts while its currentFrame getter stays at 0.
    int total = n->timeline ? n->timeline->frameCount() : 1;
    if (total <= 0) return;
    frame=std::clamp(frame,1,total);
    // At an uncommitted tail AIR keeps the pending tag state when the
    // caller selects the already visible last frame again.
    if (n->timeline && frame==n->timeline->visibleFrame(n->currentFrame))
        frame=n->currentFrame;
    // AIR defers navigation on a clip running its own frame script. Other
    // clips can be stepped repeatedly from the same script, even off stage.
    for (auto& seek:activeScripts_) {
        if (seek.atom!=atom) continue;
        seek={atom,frame,stop};
        return;
    }
    if (navigationDepth_>=128) {
        reportException("goto",as3rt_make_string("StackOverflowError: recursive frame navigation"));
        return;
    }
    ++navigationDepth_;
    if (n->clockDormant) resumeClock(*n);
    if (n->playerClock && n->placementEnded) frame=n->currentFrame;
    else if (onTimelineSeek && n->timeline) onTimelineSeek(atom,frame);
    if (n->documentRoot && n->symbol==0) linkExports(n->movieId,frame,n->atom);
    bool changed=n->timeline && frame!=n->displayedFrame;
    n->currentFrame=frame;
    n->seekTick=frameCount_;
    n->playing=!stop;
    n->explicitPlay=!stop;
    updateClock(*n);
    n->frameDirty=changed;
    // A seek to frame 1 on a newly constructed clip must still let its
    // pending frame-1 script run. A seek away cancels that first script.
    if (changed || !n->waitingForScript) n->initialScriptDone=true;
    // A same-frame seek also flushes scripts queued by this advance.
    if (changed) {
        queueFrameScript(*n);
        applyTimelineFrame(*n,true);
    }
    finishFrameScripts();
    --navigationDepth_;
}
void DisplayList::play(uint64_t atom) {
    if (auto* n=node(atom)) {
        n->playing=true;
        n->explicitPlay=true;
        if (n->clockDormant) resumeClock(*n);
        else updateClock(*n);
    }
}
void DisplayList::stop(uint64_t atom) {
    if (auto* n=node(atom)) {
        n->playing=false;
        n->explicitPlay=false;
        updateClock(*n);
    }
}
int DisplayList::currentFrame(uint64_t atom) const { const DlNode* n = node(atom); return n ? n->currentFrame : 0; }
int DisplayList::totalFrames(uint64_t atom) const { const DlNode* n = node(atom); return (n && n->timeline) ? n->timeline->frameCount() : 0; }
std::string DisplayList::currentLabel(uint64_t atom) const {
    const DlNode* n = node(atom);
    if (!n || !n->timeline) return "";
    if (const auto& data=n->timeline->sceneData; data && !data->labels.empty()) {
        auto next=std::upper_bound(data->labels.begin(),data->labels.end(),n->currentFrame,
            [](int f,const RtSceneTable::Entry& entry){return f<entry.frame;});
        return next==data->labels.begin()?std::string{}:std::prev(next)->name;
    }
    // The same label may occur on several frames. The lookup by name is
    // insufficient here (the fight UI has six independent "stop" markers).
    for (int i = std::min(n->currentFrame, n->timeline->frameCount()); i > 0; --i) {
        const auto& labels = n->timeline->frames[i - 1].labels;
        if (!labels.empty()) return labels.front();
    }
    // Synthetic timelines can supply only the name index.
    std::string best;
    int bestFrame = -1;
    for (const auto& kv : n->timeline->labels) {
        if (kv.second <= n->currentFrame && kv.second > bestFrame) { bestFrame = kv.second; best = kv.first; }
    }
    return best;
}
void DisplayList::initializeScriptSymbol(uint64_t atom) {
    // A new AS3 symbol is already on its first displayed frame. It joins
    // automatic playback only after that frame has had a chance to render.
    // Timers run between beginFrame() and the advance, before ENTER_FRAME.
    auto* n=node(atom);
    if (!n) return;
    ownClock(*n);
    // A loaded document completes its own script phase before INIT.
    // Unlike a symbol created during ENTER_FRAME it can advance next tick.
    n->autoplayAfter=n->documentRoot ? frameCount_ :
        frameCount_+((framePrepared_ && !advancing_) ? 0 : 1);
    // An AS3 constructor can register frame 1 after creating the symbol.
    // addChild dispatches ADDED_TO_STAGE synchronously, but the first
    // script waits for the next script phase, even on a detached clip.
    n->waitingForScript=true;
    createdScripts_.push_back(atom);
    applyFirstFrame(atom);
}
void DisplayList::applyFirstFrame(uint64_t atom) {
    DlNode* n = node(atom);
    if (!n || !n->timeline) return;
    n->currentFrame = 1;
    n->playing = n->timeline->frameCount()<2 || !as3rt_sprite_without_playhead(atom);
    n->explicitPlay = false;
    updateClock(*n);
    applyTimelineFrame(*n);
    runInitialScript(atom);
}

// A symbol's children exist before its AS3 constructor registers addFrameScript(0).
// Retry after construction, without rewinding the timeline or re-running the script.
void DisplayList::runInitialScript(uint64_t atom) {
    auto* n = node(atom);
    if (!n || n->initialScriptDone || n->waitingForScript || n->displayedFrame != 1) return;
    auto it = n->frameScripts.find(0);
    if (it != n->frameScripts.end() && it->second) {
        n->initialScriptDone = true;
        runFrameScript(*n,it->second,"frame0");
    }
}
void DisplayList::runCreatedScripts() {
    // A first script can create more clips or trigger a nested seek.
    // Detach the current batch so neither operation invalidates this loop.
    std::vector<uint64_t> batch;
    unsigned rounds=0;
    while (!createdScripts_.empty()) {
        if (++rounds>128) {
            for (auto atom:createdScripts_) if (auto* n=node(atom)) n->waitingForScript=false;
            createdScripts_.clear();
            reportException("addFrameScript",as3rt_make_string("StackOverflowError: recursive frame registration"));
            return;
        }
        batch.clear();
        batch.swap(createdScripts_);
        for (auto atom:batch) {
            auto* child=node(atom);
            if (!child) continue;
            if (child->waitingForScript) {
                child->waitingForScript=false;
                runInitialScript(atom);
            } else {
                // During script execution AIR appends one additional entry
                // per addFrameScript call. Look up the current callback now,
                // not the particular slot changed by that invocation.
                auto it=child->frameScripts.find(child->currentFrame-1);
                if (it!=child->frameScripts.end() && it->second) {
                    child->initialScriptDone=true;
                    runFrameScript(*child,it->second,"frameScript");
                }
            }
        }
    }
}
void DisplayList::addFrameScript(uint64_t atom, int frame0, uint64_t fnAtom) {
    DlNode* n = node(atom);
    if (!n || frame0 < 0) return;
    if (as3rt_tag_of(fnAtom) == 8) n->frameScripts.set(frame0,fnAtom);
    else if (!fnAtom || as3rt_tag_of(fnAtom) == 4) n->frameScripts.set(frame0,0);
}

// ---- 时间轴逐帧应用 ----------------------------------------------------------

uint64_t DisplayList::makeChildForChar(DlNode& parent, const RtPlacement& placement, bool deferConstruction) {
    int charId = placement.charId;
    const auto& name = placement.name;
    // 若 charId 是所属电影中的一个 sprite 且带时间轴 → 创建真实嵌套 MovieClip（首帧子对象递归创建）
    const RtSpriteTimeline* nestedTl = nullptr;
    const RtText* text = nullptr;
    DlNode::Leaf leaf=DlNode::Leaf::None;
    RtBounds bitmapSize;
    std::shared_ptr<const RtMorph> morph;
    if (const MovieDef* mv = movie(parent.movieId)) {
        if (RtSwfTimeline* tlm = const_cast<RtSwfTimeline*>(mv->timeline)) {
            auto it = tlm->sprites.find(charId);
            if (it != tlm->sprites.end()) nestedTl = &it->second;
            auto field = tlm->texts.find(charId);
            if (field != tlm->texts.end()) text = &field->second;
            if (!nestedTl && !text && !tlm->morphs.empty()) {
                auto it=tlm->morphs.find(charId);
                if (it!=tlm->morphs.end()) morph=it->second;
            }
            if (!nestedTl && !text && !morph) {
                if (auto bitmap=tlm->bitmapBounds.find(charId);bitmap!=tlm->bitmapBounds.end()) {
                    leaf=placement.image ? DlNode::Leaf::Bitmap : DlNode::Leaf::RawBitmap;
                    bitmapSize=bitmap->second;
                } else if (tlm->shapeBounds.count(charId)) leaf=DlNode::Leaf::Shape;
            }
        }
    }
    // A new instance must finish its first frame before playback can
    // advance. A back edge entirely inside that construction chain can
    // never finish. Ignore just this placement. Existing siblings and an
    // already displayed ancestor on a later frame remain valid instances.
    if (nestedTl) {
        size_t depth=0;
        for (const DlNode* active=&parent; active && !active->displayedFrame && active->currentFrame==1;
             active=active->parentAtom ? node(active->parentAtom) : nullptr) {
            if ((active->movieId==parent.movieId && active->timeline==nestedTl) || ++depth>256) {
                if (std::getenv("BVN_PLACEMENT_TRACE"))
                    std::fprintf(stderr,"[timeline] ignored recursive placement movie=%d parent=%d child=%d depth=%d\n",
                                 parent.movieId,parent.charId,charId,placement.depth);
                return 0;
            }
        }
    }
    // AS3/Flash 语义：时间轴上放置的 sprite 符号实例是 MovieClip（除非符号类另有指定）；
    // 否则 `mapMc.getChildByName("map") as MovieClip` 得到 null，原版 MapMain.initlize 会把 mapLayer 判空。
    std::string childCls = morph ? "MorphShape" : leaf==DlNode::Leaf::Shape ? "Shape" :
        bitmapSize.valid ? "Bitmap" : "Sprite";
    if (text) childCls = text->editable ? "TextField" : "StaticText";
    if (nestedTl) childCls = "MovieClip";
    // 若符号类已由 SWF 的 DoABC + AOT 注册（如 ichigo_fla:mc_0059_1）：必须实例化为真实类对象并执行构造器，
    // 否则时间轴实例的 addFrameScript 表为空，嵌套动画的帧脚本（idle/落地/攻击回调）全部丢失。
    uint64_t child = 0;
    uint64_t symCls = 0;
    // A character's nested symbols belong to the loaded SWF. The caller may
    // instead be the main game, or the native timeline scheduler.
    if (nestedTl && !nestedTl->cls.empty()) {
        const auto* source=movie(parent.movieId);
        if (source->exports.empty()) {
            // Synthetic timelines need no SWF symbol table.
            symCls=as3rt_domain_get_definition(source->domainId,nestedTl->cls);
        } else if (auto it=source->activeSymbols.find(charId);it!=source->activeSymbols.end()) {
            symCls=it->second;
        }
        if (symCls) symCls=as3rt_materialize_definition(symCls);
    }
    if (symCls && as3rt_tag_of(symCls)!=10) return 0;
    if (symCls && as3rt_tag_of(symCls) == 10) {
        std::string qname = as3rt_class_qname(symCls);
        child = makeObj(qname);
        as3rt_set_object_class(child, qname);
        as3rt_copy_class_methods(child, symCls);
    } else {
        // A SymbolClass string alone cannot create an AS3 class. If the
        // application domain has no matching definition, AIR instantiates
        // the native timeline base, with live getters and MovieClip type.
        child = makeNativeDisplay(childCls);
    }
    DlNode& cn=ensureNode(child,true);
    cn.atom = child;
    cn.kind = nestedTl ? 2 : (text || morph || leaf!=DlNode::Leaf::None) ? 0 : 1;
    cn.leaf=leaf;
    cn.originalShape=leaf==DlNode::Leaf::Shape;
    cn.isBitmap=cn.originalBitmap=bitmapSize.valid;
    if (cn.isBitmap) {
        cn.bitmapWidth=bitmapSize.width();
        cn.bitmapHeight=bitmapSize.height();
    }
    cn.charId = charId;
    cn.movieId = parent.movieId;
    cn.timeline = nestedTl;
    // A sprite exported with component skins can have additional design
    // frames in the SWF. Only MovieClip instances play those frames.
    if (nestedTl && symCls && nestedTl->frameCount()>1 && as3rt_sprite_without_playhead(child))
        cn.playing=false;
    // A constructor's initial display tree shares its first-frame hold.
    // A later seek creates a separate subtree. AIR advances that subtree
    // on the next tick even if its new parent still holds the seek frame.
    cn.autoplayAfter = parent.displayedFrame ? 0 : parent.autoplayAfter;
    cn.symbol = charId;
    // AIR exposes a unique name even for anonymous timeline objects.
    // Scripts pass it to getChildByName to detach an individual projectile.
    // Only explicitly named placements create a slot on the parent.
    cn.name = name.empty() ? instanceName() : name;
    UnlistedChild pending(parent);
    cn.parentAtom = parent.atom;
    cn.stageAtom = parent.stageAtom;
    cn.rootAtom = parent.rootAtom;
    cn.placedAt = placement.placedAt;
    cn.timelineDepth = placement.depth;
    cn.pendingPlacement = deferConstruction;
    // The symbol constructor can inspect its named children synchronously.
    // Their frame scripts wait for the parent's script phase, even if the
    // entire tree is still detached or its parent is a timeline-only clip.
    cn.waitingForScript = nestedTl && (deferConstruction || parent.waitingForScript);
    if (cn.waitingForScript && !deferConstruction) createdScripts_.push_back(child);
    cn.playerClock = parent.playerClock;
    updateClock(cn);
    bindHostMethods(child);
    installPropHooks(child);
    applyAppearance(cn, placement);
    if (text) initTextField(cn, movie(parent.movieId)->timeline, text);
    if (morph) initMorph(cn,std::move(morph));
    // 时间轴实例构造器（addFrameScript 收集帧脚本 + 初始化实例槽）
    if (nestedTl && !nestedTl->frames.empty()) {
        DlNode* cnPtr = node(child);
        if (cnPtr) {
            applyTimelineFrame(*cnPtr,deferConstruction);
            // 嵌套首帧可能产生带名字的子对象（bar.bar / bar.txt）
            as3rt_set_prop(child, "totalFrames", as3rt_int(nestedTl->reportedFrames()));
            as3rt_set_prop(child, "currentFrame", as3rt_int(1));
        }
    }
    // 父对象按名字可访问该子对象（this.bar / this.txt，AS3 时间轴实例名）
    // Bind first-frame controls before the constructor configures them.
    // Frame scripts still wait for the parent's normal script phase.
    if (!deferConstruction && symCls && as3rt_tag_of(symCls) == 10) {
        as3rt_call_ctor(child, symCls, 0, nullptr);
        if (as3rt_exception_pending()) reportException("timelineCtor", as3rt_exception_take());
    }
    bool bindName=!name.empty() && cn.leaf!=DlNode::Leaf::RawBitmap;
    if (deferConstruction) placements_.push_back({&parent,&cn,symCls,bindName});
    else if (bindName) as3rt_set_prop(parent.atom, name, child);
    return child;
}

void DisplayList::constructPlacements() {
    // A nested symbol's authored children exist by the time its constructor
    // runs. ADDED can look the child up by name before the instance slot on
    // its parent is assigned. An ENTER_FRAME handler can navigate away first.
    // Constructors and ADDED handlers may navigate, growing this vector
    // or recursively finishing the remaining placements.
    for (size_t i=0; i<placements_.size(); ++i) {
        auto [parent,child,cls,bindName]=placements_[i];
        if (!child->pendingPlacement) continue;
        child->pendingPlacement=false;
        if (child->parentAtom!=parent->atom) {
            child->waitingForScript=false;
            continue;
        }
        auto atom=child->atom;
        if (cls && as3rt_tag_of(cls)==10) {
            as3rt_call_ctor(atom,cls,0,nullptr);
            if (as3rt_exception_pending()) reportException("timelineCtor",as3rt_exception_take());
        }
        if (child->waitingForScript) queueFrameScript(*child);
        if (child->parentAtom!=parent->atom) continue;
        dispatchLink(atom,true);
        if (parent->addedToStage && child->parentAtom==parent->atom) propagateAddedToStage(atom,true);
        if (bindName && child->parentAtom==parent->atom && !child->name.empty())
            as3rt_set_prop(parent->atom,child->name,atom);
    }
    placements_.clear();
}

// On an off-stage playhead AIR replays tags into the occupied display
// list instead of restoring a clean snapshot. A new Place is ignored at
// an occupied depth. Remove and Move still take effect in tag order.
// Track only timelines that have actually wrapped or sought backwards.
using DepthState=std::map<int,RtPlacement>;
struct DetachedReplay {
    std::shared_ptr<DepthState> state;
    std::set<int> replaced;
    std::map<int,RtFrameOp> changed;

    void advance(const RtFrame& step,int frame) {
        // A remove consumes everything earlier at that depth. The parsed
        // snapshot already contains the final placement after the remove.
        std::set<int> removedHere;
        for (int depth:step.removedDepths) {
            removedHere.insert(depth);
            state->erase(depth);
            replaced.insert(depth);
            changed.erase(depth);
            auto it=step.state.find(depth);
            if (it!=step.state.end() && it->second.hasChar) (*state)[depth]=it->second;
        }
        for (const auto& op:step.ops) {
            auto depth=op.depth;
            if (removedHere.count(depth)) continue;
            auto it=state->find(depth);
            bool occupied=it!=state->end() && it->second.hasChar;
            if (op.kind==RtOpKind::Place && occupied) continue;
            if (op.kind==RtOpKind::Update && !occupied) continue;
            if (op.hasChar) replaced.insert(depth);
            else {
                auto& delta=changed[depth];
                delta.hasMatrix|=op.hasMatrix;
                delta.ct.has|=op.ct.has;
                delta.hasVisible|=op.hasVisible;
                delta.hasCache|=op.hasCache;
                delta.hasBackground|=op.hasBackground;
                delta.hasBlend|=op.hasBlend || op.blendMode!=0;
                if (op.filters) delta.filters=op.filters;
            }
            applyPlacement(*state,op,frame);
        }
    }
};

void DisplayList::applyTimelineFrame(DlNode& n, bool deferConstruction) {
    if (!n.timeline || n.timeline->frames.empty()) return;
    int frame = std::clamp(n.currentFrame, 1, n.timeline->frameCount());
    const RtFrame& fr = n.timeline->frames[frame - 1];
    const bool sequential = n.displayedFrame > 0 && frame == n.displayedFrame + 1;
    const bool rewind = frame < n.displayedFrame;

    // Parsed snapshots preserve tag order (including Remove followed by Place at one depth).
    // Synthetic timelines may supply only ops. Rebuild those with the same placement rules.
    std::optional<DepthState> fallback;
    const auto* state = &fr.state;
    std::optional<DetachedReplay> replay;
    // AIR 3.4 replays detached tags on top of the last state. AIR 19
    // reconciles against the target snapshot, including for nested clips
    // and movies with old SWF headers, so future depths cannot survive.
    if (rewind && (n.stageAtom || !as3rt_legacy_air())) n.replayDepths.reset();
    if (as3rt_legacy_air() && n.playerClock && n.displayedFrame && fr.hasSnapshot &&
        (n.replayDepths || (rewind && !n.stageAtom))) {
        if (!n.replayDepths)
            n.replayDepths=std::make_shared<DepthState>(n.timeline->frames[n.displayedFrame-1].state);
        else if (n.replayDepths.use_count()!=1)
            n.replayDepths=std::make_shared<DepthState>(*n.replayDepths);
        // A recursive goto may replace the state while dispatching REMOVED.
        replay.emplace().state=n.replayDepths;
        for (int i=rewind ? 0 : n.displayedFrame;i<frame;++i)
            replay->advance(n.timeline->frames[i],i+1);
        state=replay->state.get();
    } else if (!fr.hasSnapshot && fr.state.empty()) {
        auto& reconstructed=fallback.emplace();
        for (int i = 0; i < frame; ++i) {
            const auto& step = n.timeline->frames[i];
            if (step.hasSnapshot || !step.state.empty()) {
                reconstructed = step.state;
                continue;
            }
            for (int depth : step.removedDepths) reconstructed.erase(depth);
            for (const auto& op : step.ops) applyPlacement(reconstructed, op, i + 1);
        }
        state = &reconstructed;
    }

    // Only timeline owners allocate a depth tree. Keep stable iterators
    // across constructor calls and recursive navigation.
    auto& depths=n.tlChildren ? *n.tlChildren : n.tlChildren.emplace();
    std::vector<int> removed;
    for (const auto& [depth, atom] : depths) {
        auto it = state->find(depth);
        if (!atom) {
            if (replay ? it==state->end() || replay->replaced.count(depth)
                             : rewind || it==state->end() || it->second.placedAt>n.displayedFrame)
                removed.push_back(depth);
            continue;
        }
        const DlNode* child = node(atom);
        // PlacementProbe: a forward seek observes intervening removals.
        // On rewind AIR matches the depth, character and ratio instead. Two
        // placements of the same MovieClip can have independent playheads.
        if (it == state->end() || !child || child->charId != it->second.charId ||
            (replay ? replay->replaced.count(depth)!=0 : rewind ? child->placementRatio != it->second.ratio
                    : child->placedAt != it->second.placedAt)) removed.push_back(depth);
    }
    for (int depth : removed) {
        auto it = depths.find(depth);
        if (it == depths.end()) continue;
        uint64_t old = it->second;
        depths.erase(it);
        if (!old) continue;
        if (auto* child=node(old); child && child->parentAtom==n.atom) retirePlacement(*child);
        // The departing child sees its parent's previous frame during
        // REMOVED. A nested navigation can supersede this frame.
        int previous=n.displayedFrame;
        if (previous && n.playerClock) n.currentFrame=previous;
        removeChild(n.atom, old);
        if (n.displayedFrame!=previous) return;
        n.currentFrame=frame;
        if (auto* child = node(old); child && !child->name.empty() &&
            as3rt_get_own_prop(n.atom, child->name) == old) {
            as3rt_set_prop(n.atom, child->name, as3rt_null());
        }
    }
    for (const auto& [depth, pl] : *state) {
        if (!pl.hasChar) continue;
        auto it = depths.lower_bound(depth);
        if (it == depths.end() || it->first != depth) {
            uint64_t child = makeChildForChar(n, pl, deferConstruction);
            if (!child) continue;
            // New timeline children go below later depths and any AS3 overlays.
            auto pos = n.children.begin();
            for (auto lower=it;lower!=depths.begin();) {
                uint64_t below=(--lower)->second;
                if (!below) continue;
                auto found=std::find(n.children.begin(),n.children.end(),below);
                if (found==n.children.end()) continue;
                pos=std::next(found);
                break;
            }
            n.children.insert(pos, child);
            ++treeVersion_;
            depths.emplace(depth, child);
            if (!deferConstruction) {
                dispatchLink(child,true);
                // A child must find itself by name from its own frame-1 script.
                // Its script may immediately reparent it to another container.
                if (node(child)->parentAtom==n.atom) runInitialScript(child);
                if (n.addedToStage && node(child)->parentAtom==n.atom) propagateAddedToStage(child,true);
            }
            continue;
        }
        if (!it->second) continue;
        DlNode& child = *node(it->second);
        if (replay) {
            auto delta=replay->changed.find(depth);
            if (delta!=replay->changed.end()) applyAppearance(child,pl,&delta->second);
        } else if (!sequential && frame != n.displayedFrame) {
            // A seek over unchanged depths must preserve properties set
            // by AS3. Only restore attributes touched by the skipped tags.
            auto previous=child.placedAt;
            child.placedAt=pl.placedAt;
            if (previous!=pl.placedAt || !n.displayedFrame || !fr.hasSnapshot) {
                applyAppearance(child,pl);
            } else {
                RtFrameOp changed;
                // On rewind AIR restores the authored cache flag even if
                // no later Move tag explicitly carried HasCacheAsBitmap.
                changed.hasCache=rewind;
                changed.hasBackground=rewind;
                for (int f=std::min(frame,n.displayedFrame); f<std::max(frame,n.displayedFrame); ++f) {
                    for (const auto& op:n.timeline->frames[f].ops) {
                        if (op.depth!=depth) continue;
                        changed.hasMatrix|=op.hasMatrix;
                        changed.ct.has|=op.ct.has;
                        changed.hasVisible|=op.hasVisible;
                        changed.hasCache|=op.hasCache;
                        changed.hasBackground|=op.hasBackground;
                        changed.hasBlend|=op.hasBlend || op.blendMode!=0;
                        if (op.filters) changed.filters=op.filters;
                    }
                }
                applyAppearance(child,pl,&changed);
            }
        }
        // A retained instance also keeps its name when the clip loops.
        if (!rewind && pl.hasName && child.name != pl.name) {
            if (!child.name.empty() && as3rt_get_own_prop(n.atom, child.name) == child.atom)
                as3rt_set_prop(n.atom, child.name, as3rt_null());
            child.name = pl.name;
            as3rt_set_prop(child.atom, "name", as3rt_make_string(pl.name));
            if (!pl.name.empty() && child.leaf!=DlNode::Leaf::RawBitmap)
                as3rt_set_prop(n.atom, pl.name, child.atom);
        }
    }
    if (sequential && !replay) {
        // Visit changed depths directly. Properties not authored on this frame
        // (including script-supplied filters) keep their current values.
        for (const auto& op : fr.ops) {
            auto it = depths.find(op.depth);
            auto placed = state->find(op.depth);
            if (it == depths.end() || placed == state->end() || placed->second.placedAt == frame) continue;
            if (auto* child = node(it->second)) applyAppearance(*child, placed->second, &op);
        }
    }
    if (soundEvent && frame != n.displayedFrame) {
        for (const auto& event : fr.sounds) soundEvent(n,event);
    }
    n.displayedFrame = frame;
    n.frameDirty = false;

}

void DisplayList::propagateAddedToStage(uint64_t atom, bool added) {
    DlNode* n = node(atom);
    if (!n || n->pendingPlacement || n->addedToStage==added) return;
    n->addedToStage=added;
    if (added) runInitialScript(atom);
    if (!n->listeners.empty()) dispatchSimple(atom,added ? "addedToStage" : "removedFromStage");
    if (n->addedToStage!=added) return;
    // 遍历子对象（复制列表，避免回调修改 children）
    std::vector<uint64_t> kids = n->children;
    for (uint64_t c : kids) {
        DlNode* cn = node(c);
        if (!cn || cn->parentAtom!=atom) continue;
        propagateAddedToStage(c, added);
    }
}

// ---- 事件 ------------------------------------------------------------------

// Small owners usually have just one or two listeners. Keep them allocation
// free. Large owners get a non-owning index over stable vector positions.
DisplayList::ListenerIndex* DisplayList::listenerIndex(uint64_t atom,const std::vector<DlListener>& list) {
    if (list.size()<64) return nullptr;
    auto [it,created]=listenerIndexes_.try_emplace(as3rt_payload(atom));
    auto& index=it->second;
    if (created) {
        for (size_t i=0;i<list.size();++i)
            if (!list[i].removed) index.add(list[i],i);
    }
    return &index;
}
uint64_t DisplayList::addEventListener(uint64_t atom, const std::string& type, uint64_t fnAtom,
                                       std::function<void(DlEvent&)> host, bool capture, int priority) {
    auto* n=node(atom);
    if (n && n->clockDormant) resumeClock(*n);
    auto& list=n ? n->listeners : extraListeners_[as3rt_payload(atom)];
    auto* index=listenerIndex(atom,list);
    // Duplicate registrations keep the original priority.
    if (fnAtom) {
        if (index) {
            auto found=index->active.find({fnAtom,type,capture});
            if (found!=index->active.end()) return list[found->second].id;
        } else {
            for (const auto& l:list)
                if (!l.removed && l.fnAtom==fnAtom && l.capture==capture && l.type==type) return l.id;
        }
    }
    DlListener l;
    l.id = nextListenerId_++;
    l.type = type;
    l.fnAtom = fnAtom;
    l.host = std::move(host);
    l.capture = capture;
    l.priority = priority;
    if (fnAtom) l.ownerDomain=as3rt_domain_current();
    if (type=="added" || type=="removed") watchLinks_=true;
    if (n && type=="enterFrame") frameTargets_.insert(atom);
    if (n && type=="frameConstructed") constructTargets_.insert(atom);
    if (n && type=="exitFrame") exitTargets_.insert(atom);
    if (n && n->stageAtom && type=="render") renderTarget(atom,true);
    list.push_back(std::move(l));
    if (index) index->add(list.back(),list.size()-1);
    return list.back().id;
}
void DisplayList::removeEventListener(uint64_t atom, const std::string& type, uint64_t fnAtom, int capture) {
    auto* n=node(atom);
    auto* list=n ? &n->listeners : nullptr;
    // Native teardown uses capture=-1 and an empty type as a wildcard.
    // AS3 always supplies a capture flag and may register the empty string.
    const bool allTypes=capture<0 && type.empty();
    if (!list) {
        auto it=extraListeners_.find(as3rt_payload(atom));
        if (it==extraListeners_.end()) return;
        list=&it->second;
    }
    if (auto* index=listenerIndex(atom,*list)) {
        auto it=index->active.lower_bound({fnAtom,type,false});
        while (it!=index->active.end()) {
            auto& l=(*list)[it->second];
            if (l.fnAtom!=fnAtom || (!allTypes && type!=l.type)) break;
            if (capture>=0 && l.capture!=bool(capture)) { ++it; continue; }
            l.removed=true;
            auto count=index->byType.find(l.type);
            if (!--count->second) index->byType.erase(count);
            it=index->active.erase(it);
        }
    } else {
        for (auto& l:*list) if (l.fnAtom==fnAtom && (l.type==type || allTypes) &&
            (capture<0 || l.capture==bool(capture))) l.removed=true;
    }
    if (!n) return;
    if ((type.empty() || type=="enterFrame") && !hasEventListener(atom,"enterFrame")) frameTargets_.erase(atom);
    if ((type.empty() || type=="frameConstructed") && !hasEventListener(atom,"frameConstructed")) constructTargets_.erase(atom);
    if ((type.empty() || type=="exitFrame") && !hasEventListener(atom,"exitFrame")) exitTargets_.erase(atom);
    if ((type.empty() || type=="render") && !hasEventListener(atom,"render")) renderTarget(atom,false);
}
bool DisplayList::hasEventListener(uint64_t atom, const std::string& type, bool includeAncestors) const {
    auto matches = [&](const DlListener& l) { return !l.removed && l.type == type; };
    while (atom) {
        auto* n=node(atom);
        auto slot=listenerIndexes_.find(as3rt_payload(atom));
        if (slot!=listenerIndexes_.end()) {
            if (slot->second.byType.count(type)) return true;
        } else if (n) {
            if (std::any_of(n->listeners.begin(), n->listeners.end(), matches)) return true;
        } else {
            auto it=extraListeners_.find(as3rt_payload(atom));
            return it!=extraListeners_.end() && std::any_of(it->second.begin(),it->second.end(),matches);
        }
        if (!n || !includeAncestors) break;
        atom=n->parentAtom;
    }
    return false;
}
// The VM reads BVN_RT_DBG at startup. Keep the same process-wide
// setting across timeline and event dispatch, including nested listeners.
static bool dbgDl() {
    static const bool enabled=std::getenv("BVN_RT_DBG")!=nullptr;
    return enabled;
}
bool DisplayList::callAs3Listener(uint64_t fnAtom, DlEvent& ev, bool observe, int ownerDomain) {
    if (!fnAtom) return false;
    if (dbgDl()) fprintf(stderr, "[dl] callAs3Listener type=%s fn=%llx target=%llx\n", ev.type.c_str(), (unsigned long long)fnAtom, (unsigned long long)ev.target);
    if (!ev.object) {
        const char* eventClass = ev.type == "timer" || ev.type == "timerComplete" ? "TimerEvent" :
                                 ev.type == "keyDown" || ev.type == "keyUp" ? "KeyboardEvent" : "Event";
        ev.object = makeObj(eventClass);
        auto cls = as3rt_class_get(eventClass);
        if (as3rt_tag_of(cls) == 10) as3rt_copy_class_methods(ev.object, cls);
        as3rt_init_field(ev.object, "bubbles", as3rt_boolv(ev.bubbles));
        as3rt_init_field(ev.object, "type", as3rt_make_string(ev.type));
        as3rt_init_field(ev.object,"cancelable",as3rt_boolv(false));
        if (ev.type=="keyDown" || ev.type=="keyUp") {
            as3rt_init_field(ev.object,"keyCode",as3rt_int(ev.keyCode));
            as3rt_init_field(ev.object,"charCode",as3rt_int(ev.charCode));
            as3rt_init_field(ev.object,"keyLocation",as3rt_int(ev.keyLocation));
            as3rt_init_field(ev.object,"shiftKey",as3rt_boolv(ev.keyModifiers&2));
            as3rt_init_field(ev.object,"altKey",as3rt_boolv(ev.keyModifiers&4));
            as3rt_init_field(ev.object,"ctrlKey",as3rt_boolv(ev.keyModifiers&1));
            as3rt_init_field(ev.object,"controlKey",as3rt_boolv(ev.keyModifiers&1));
            as3rt_init_field(ev.object,"commandKey",as3rt_boolv(false));
        }
    }
    uint64_t evObj = ev.object;
    as3rt_init_field(evObj,"eventPhase",as3rt_int(ev.phase));
    as3rt_init_field(evObj, "target", ev.target);
    as3rt_init_field(evObj, "currentTarget", ev.currentTarget);
    // Listeners may retain the Event. Never expose a pointer to the dispatch stack.
    bool readOnly=false;
    if (observe) readOnly=as3rt_observe_listener(fnAtom,ev.target,evObj);
    else as3rt_aot_call(fnAtom, ev.target, 1, &evObj);
    const int flags=eventState::flags(evObj);
    if (flags&eventState::Immediate) ev.stopImmediate=true;
    if (ev.stopImmediate || (flags&eventState::Stop)) ev.stopped=true;
    if (as3rt_exception_pending()) {
        uint64_t e = as3rt_exception_take();
        reportCallbackException(("listener:" + ev.type).c_str(),ev.currentTarget,e,ownerDomain);
        return false;
    }
    return readOnly;
}
void DisplayList::dispatchSimple(uint64_t atom, const std::string& type) {
    DlEvent ev; ev.type = type; ev.target = atom; ev.currentTarget = atom;
    dispatchEvent(atom, ev);
}
void DisplayList::dispatchEvent(uint64_t atom, DlEvent& ev) {
    struct Dispatch {
        unsigned& depth;
        explicit Dispatch(unsigned& value) : depth(value) { ++depth; }
        ~Dispatch() { --depth; }
    } dispatch(dispatchDepth_);
    eventLog++;
    if (!atom) return;
    if (ev.object) eventState::begin(ev.object);
    auto fire = [&](uint64_t a, int phase) {
        // EventProbe: target listeners only run with useCapture=false.
        ev.phase=phase+1;
        if (ev.loaderPath) a=as3rt_get_own_prop(a,"uncaughtErrorEvents");
        std::vector<DlListener>* ls = nullptr;
        if (DlNode* n = node(a)) ls = &n->listeners;
        else { auto it = extraListeners_.find(as3rt_payload(a)); if (it != extraListeners_.end()) ls = &it->second; }
        if (!ls) return;
        // AIR snapshots one priority at a time. Registrations may relocate the
        // listener vector, so keep indices and copy each host callback before use.
        std::vector<size_t> order;
        bool scripts=false, sorted=true;
        const bool capture=phase==0;
        for (size_t i=0; i<ls->size(); ++i) {
            const auto& l=(*ls)[i];
            if (l.removed || l.capture!=capture || (!l.type.empty() && l.type!=ev.type)) continue;
            scripts |= !l.host && l.fnAtom!=0;
            if (!order.empty() && (*ls)[order.back()].priority<l.priority) sorted=false;
            order.push_back(i);
        }
        if (order.empty()) return;
        if (!sorted) std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            return (*ls)[a].priority > (*ls)[b].priority;
        });
        // ENTER_FRAME factories can install thousands of distinct closures.
        // Preserve every identity, removal and position. Only adjacent equal
        // reads with no writes or external calls share an execution.
        const bool observe=order.size()>=8 && !ev.explicitDispatch && ev.type=="enterFrame";
        uint64_t observed=0;
        size_t shared=0;
        auto invoke=[&](size_t i) {
            if ((*ls)[i].host) {
                observed=0;
                auto host=(*ls)[i].host;
                host(ev);
            } else if (auto fn=(*ls)[i].fnAtom) {
                if (observed && as3rt_same_observation(observed,fn)) { ++shared; return; }
                observed=callAs3Listener(fn,ev,observe,(*ls)[i].ownerDomain) ? fn : 0;
            }
            if (ev.stopImmediate) ev.stopped=true;
        };
        if (!scripts) {
            // A host-only list has no AVM2 priority buckets.
            for (auto i:order) {
                if ((*ls)[i].removed) continue;
                invoke(i);
                if (ev.stopImmediate) return;
            }
        } else {
            auto bucket=[&](auto first,auto last) {
                // Removals affect later priorities but not peers already captured.
                last=std::remove_if(first,last,[&](size_t i){ return (*ls)[i].removed; });
                for (;first!=last;++first) {
                    invoke(*first);
                    if (ev.stopImmediate) return;
                }
            };
            for (auto first=order.begin();first!=order.end();) {
                int priority=(*ls)[*first].priority;
                auto last=first+1;
                while (last!=order.end() && (*ls)[*last].priority==priority) ++last;
                size_t before=ls->size();
                bucket(first,last);
                if (ev.stopImmediate) return;
                first=last;
                if (ls->size()==before) continue;
                auto affects=[&](const DlListener& l) {
                    return !l.host && l.fnAtom && l.capture==capture && l.priority<priority;
                };
                if (std::none_of(ls->begin()+before,ls->end(),affects)) continue;

                // Only an actual insertion at a lower priority needs this slow
                // path. AIR walks a fixed number of priority slots backwards.
                // Other event types and erased listeners still occupy their slot
                // in the same capture list (ListenerMutationProbe.as).
                std::map<int,std::vector<size_t>,std::greater<int>> pending;
                for (size_t i=0;i<before;++i) {
                    const auto& l=(*ls)[i];
                    if (!affects(l)) continue;
                    auto& ids=pending[l.priority];
                    if (!l.removed && (l.type.empty() || l.type==ev.type)) ids.push_back(i);
                }
                // Native instrumentation (frame sampler, replay clock, input)
                // must never consume or displace an AVM2 priority slot. Merge
                // these callbacks back only when their own turn is reached.
                std::vector<size_t> hosts;
                for (auto it=first;it!=order.end();++it) {
                    if ((*ls)[*it].host) hosts.push_back(*it);
                }
                auto host=hosts.begin();
                while (!pending.empty()) {
                    // Adding a new, lower slot displaces the next highest one.
                    // Appending to an existing slot preserves its peer order.
                    for (size_t i=before;i<ls->size();++i) {
                        const auto& l=(*ls)[i];
                        if (l.host || !l.fnAtom || l.capture!=capture || l.priority>pending.begin()->first) continue;
                        auto [it,inserted]=pending.try_emplace(l.priority);
                        if (inserted) pending.erase(pending.begin());
                        if (!l.removed && (l.type.empty() || l.type==ev.type)) it->second.push_back(i);
                    }
                    before=ls->size();
                    auto next=pending.begin();
                    if (host!=hosts.end() && (*ls)[*host].priority>next->first) {
                        size_t i=*host++;
                        if (!(*ls)[i].removed) invoke(i);
                        if (ev.stopImmediate) return;
                        continue;
                    }
                    auto& ids=next->second;
                    if (host!=hosts.end() && (*ls)[*host].priority==next->first) {
                        const auto mid=ids.size();
                        do { ids.push_back(*host++); }
                        while (host!=hosts.end() && (*ls)[*host].priority==next->first);
                        std::inplace_merge(ids.begin(),ids.begin()+mid,ids.end());
                    }
                    bucket(ids.begin(),ids.end());
                    if (ev.stopImmediate) return;
                    pending.erase(next);
                }
                for (;host!=hosts.end();++host) {
                    if (!(*ls)[*host].removed) invoke(*host);
                    if (ev.stopImmediate) return;
                }
                break;
            }
        }
        if (shared && std::getenv("BVN_OBSERVER_TRACE"))
            fprintf(stderr,"[observer] listeners=%zu reused=%zu\n",order.size(),shared);
    };
    if (!ev.bubbles && !ev.explicitDispatch) {
        // 非冒泡事件（ENTER_FRAME/FRAME_CONSTRUCTED/EXIT_FRAME 等）：仅在目标对象上触发
        ev.currentTarget = atom;
        fire(atom, 1);
        return;
    }
    std::vector<uint64_t> chain;
    if (ev.loaderPath) chain=*ev.loaderPath;
    else for (uint64_t cur = atom; cur;) {
        chain.push_back(cur);
        DlNode* n = node(cur);
        cur = n ? n->parentAtom : 0;
    }
    // 捕获阶段：根 → 目标的父
    for (int i = (int)chain.size() - 1; i >= 1 && !ev.stopped; i--) {
        ev.currentTarget = chain[i];
        fire(chain[i], 0);
    }
    // At target. Explicit dispatch also captures a non-bubbling Event.
    if (!ev.stopped) {
        ev.currentTarget = chain[0];
        fire(chain[0], 1);
    }
    // 冒泡阶段：目标的父 → 根
    for (int i = 1; ev.bubbles && i < (int)chain.size() && !ev.stopped; i++) {
        ev.currentTarget = chain[i];
        fire(chain[i], 2);
    }
}

// ---- 每帧推进 ---------------------------------------------------------------

void DisplayList::beginFrame() {
    if (framePrepared_) return;
    framePrepared_=true;
    ++frameCount_;
    // Construct this tick's visual frame before ENTER_FRAME. The old
    // play state decides who steps. A play() during the event starts on
    // the next tick. The corresponding scripts run after FRAME_CONSTRUCTED.
    if (playbackVersion_ != treeVersion_) {
        playbackVersion_=treeVersion_;
        timelines_.clear();
        // An authored child advances its last frame before its parent's
        // timeline removes it. The pending script survives clock retirement.
        for (auto it=detached_.rbegin(); it!=detached_.rend(); ++it) timelines_.push_back(it->second);
        std::vector<std::pair<DlNode*,bool>> stack{{node(stage_),false}};
        while (!stack.empty()) {
            auto [n,leaving]=stack.back();
            stack.pop_back();
            if (!n) continue;
            if (n->kind==2 && n->timeline && n->timeline->frameCount()>1) {
                if (n->playerClock && !leaving && !n->children.empty()) stack.emplace_back(n,true);
                else timelines_.push_back(n);
            }
            if (!leaving) for (auto i=n->children.rbegin(); i!=n->children.rend(); ++i)
                stack.emplace_back(node(*i),false);
        }
    }
}
int DisplayList::finishFrameScripts() {
    constructPlacements();
    broadcastFrame(constructTargets_,"frameConstructed");
    int count=runPendingScripts();
    runCreatedScripts();
    broadcastFrame(exitTargets_,"exitFrame");
    return count;
}
int DisplayList::advanceFrame() { return advanceFrame({}); }
int DisplayList::advanceFrame(const std::function<void()>& afterEnter) {
    beginFrame();
    advancing_=true;
    for (auto* n:timelines_) {
        if ((!n->stageAtom && !n->playerClock) || n->placementEnded || !n->playing || n->seekTick==frameCount_ ||
            n->autoplayAfter>=frameCount_ || !n->timeline) continue;
        int total=n->timeline->frameCount();
        int next=n->currentFrame+1;
        if (n->documentRoot && n->symbol==0) linkExports(n->movieId,next>total ? 1 : next,n->atom);
        n->currentFrame=next>total ? 1 : next;
        n->initialScriptDone=true;
        queueFrameScript(*n);
        applyTimelineFrame(*n,true);
    }
    broadcastFrame(frameTargets_,"enterFrame");
    if (afterEnter) afterEnter();
    int count=finishFrameScripts();
    if (invalidated_) {
        invalidated_=false;
        dispatchingRender_=true;
        const auto targets=renderTargets_;
        for (auto a:targets) {
            if (auto* n=node(a);n && n->stageAtom) dispatchSimple(a,"render");
        }
        dispatchingRender_=false;
    }
    if (!queryPlacements_.empty()) queryPlacements_.clear();
    if (auto* stage=node(stage_); stage && stage->scrollBranch) commitScrollTree(*this,*stage,Movement{});
    advancing_=false;
    framePrepared_=false;
    return count;
}

// ---- 渲染叶子收集 -----------------------------------------------------------

static Movement worldMatrix(const DisplayList& dl, const DlNode* n) {
    Movement m;
    for (; n; n = dl.node(n->parentAtom)) m = localMatrix(*n).mul(m);
    return m;
}

Movement DisplayList::worldTransform(uint64_t atom) const {
    return worldMatrix(*this, node(atom));
}

static bool matrixToTarget(const DisplayList& dl, const DlNode* n, const DlNode* target, Movement& out) {
    // FighterMC measures hitboxes relative to an ancestor. Keep camera transforms out.
    for (auto* p = n; p; p = dl.node(p->parentAtom)) {
        if (p == target) return true;
        out = localMatrix(*p).mul(out);
    }
    const Movement t = worldMatrix(dl, target);
    const float det = t.a * t.d - t.b * t.c;
    if (!det) return false;
    out.tx -= t.tx;
    out.ty -= t.ty;
    out = Movement{t.d / det, -t.b / det, -t.c / det, t.a / det, 0, 0}.mul(out);
    return true;
}

static void extendBounds(RtBounds& b, float x, float y) {
    if (!b.valid) b = {x, y, x, y, true};
    b.xmin = std::min(b.xmin, x); b.xmax = std::max(b.xmax, x);
    b.ymin = std::min(b.ymin, y); b.ymax = std::max(b.ymax, y);
}

static RtBounds transformedBounds(const RtBounds& b, const Movement& m) {
    if (!b.valid) return {};
    RtBounds r;
    for (float x : {b.xmin, b.xmax}) for (float y : {b.ymin, b.ymax}) {
        float px, py;
        m.apply(x, y, px, py);
        extendBounds(r, px, py);
    }
    return r;
}

static RtBounds ownBounds(const DisplayList& dl, const DlNode& n,bool includeStroke=true) {
    if (n.bitmapData) {
        auto it=dl.surfaces.find(n.bitmapData);
        if (it!=dl.surfaces.end()) return {0,0,it->second.width,it->second.height,true};
        if (n.bitmapWidth && n.bitmapHeight) return {0,0,n.bitmapWidth,n.bitmapHeight,true};
    }
    // An empty Bitmap still contributes its registration point to its
    // parent's bounds, unlike a Shape with no paths.
    if (n.isBitmap && !n.originalBitmap && (!n.charId || n.leaf==DlNode::Leaf::Bitmap))
        return {0,0,0,0,true};
    if (n.kind==videoDisplayKind) return videoBounds(n.atom);
    if (n.textField) return textBounds(n);
    if (n.drawn()) return graphicsBounds(n,includeStroke);
    if (!n.timeline && n.charId) {
        auto* movie=dl.movie(n.movieId);
        if (movie && movie->timeline)
            return movie->timeline->boundsOf(n.charId,n.placementRatio,includeStroke);
    }
    return {};
}

// Measure live shapes, including hidden collision boxes, instead of a cached first frame.
// Only a painted alpha mask includes the filters' pixel margins. AS3
// getBounds, hit tests and uncached vector clips keep the logical bounds.
template<bool painted>
static RtBounds displayBounds(const DisplayList& dl, const DlNode* n, const Movement& m,bool* nestedPlane) {
    if (!n) return {};
    auto result=transformedBounds(ownBounds(dl,*n),m);
    for (auto atom : n->children) {
        const auto* child = dl.node(atom);
        if (!child) continue;
        if (nestedPlane && child->spatial) *nestedPlane=true;
        auto b = displayBounds<painted>(dl, child, m.mul(localMatrix(*child)),nestedPlane);
        if (!b.valid) continue;
        extendBounds(result, b.xmin, b.ymin);
        extendBounds(result, b.xmax, b.ymax);
    }
    if constexpr (painted) includeFilterMargins(*n,result);
    return result;
}

RtBounds DisplayList::worldBounds(uint64_t atom) const {
    return displayBounds(*this, node(atom), worldTransform(atom));
}

static bool intersectClip(RtBounds& clip, const RtBounds& region) {
    if (!region.valid) return false;
    if (!clip.valid) clip = region;
    clip.xmin = std::max(clip.xmin, region.xmin); clip.xmax = std::min(clip.xmax, region.xmax);
    clip.ymin = std::max(clip.ymin, region.ymin); clip.ymax = std::min(clip.ymax, region.ymax);
    return clip.width() > 0 && clip.height() > 0;
}

void DisplayList::drawToSurface(uint64_t target, uint64_t source, const Movement& matrix) {
    auto* src = node(source);
    auto dst = surfaces.find(target);
    if (!src || dst == surfaces.end()) return;
    // AIR draws the source in its own space even at scaleX=0. Its viewport,
    // filters and mask remain active, along with all child transforms.
    std::vector<DlLeaf> snapshot;
    collectLeavesRec(source, matrix, 1, snapshot, 0, DrawOrigin::BitmapData);
    // A mask belongs to the drawing, including when AS3 detaches the original
    // MovieClip immediately after caching it in BitmapData.
    for (auto& leaf : snapshot) {
        if (!leaf.shapeMask) continue;
        auto mask = node(leaf.shapeMask);
        while (mask && mask->children.size() == 1) mask = node(mask->children.front());
        Movement relative;
        if (mask && mask->charId && !mask->timeline && mask->children.empty() &&
            matrixToTarget(*this,mask,src,relative)) {
            leaf.maskWorld = matrix.mul(relative);
            leaf.maskMovieId = mask->movieId;
            leaf.maskSymbol = mask->charId;
            leaf.shapeMask = 0;
        }
    }
    if (src->textField && std::getenv("BVN_TEXT_TRACE"))
        fprintf(stderr, "[text] draw '%s' to %llx %.1fx%.1f layers=%zu\n",src->text.c_str(),
                (unsigned long long)target,dst->second.width,dst->second.height,snapshot.size());
    dst->second.readCache.reset();
    auto& layers = dst->second.layers;
    layers.insert(layers.end(), snapshot.begin(), snapshot.end());
}

// Bitmap snapping happens during rasterization. Keep the unrounded matrix
// for other leaves, masks, script-visible coordinates and hit testing.
struct DisplayList::BitmapPath {
    const BitmapPath* previous;
    const Movement& parent;
    const DlNode* local;
    ScrollShift scroll;
    bool localPlane=false;

    bool inSnapshot() const {
        auto* origin=this;
        while (origin->previous) origin=origin->previous;
        return origin->local==nullptr;
    }

    // Find the mask's branch in this draw. Relating two unsnapped global
    // matrices after scrolling the owner would add its camera's fractional
    // remainder to an independent mask in another branch.
    bool maskMatrix(const DisplayList& dl,const DlNode& mask,Movement& result,
                    const DlNode* sourceOwner) const {
        const DlNode* chain[64];
        unsigned count=0;
        auto project=[&](Movement base) {
            while (count) {
                auto* node=chain[--count];
                base=base.mul(localMatrix(*node,false));
                // The mask subtree contributes raw fills. Viewports on its
                // ancestors reposition the mask, its own viewport does not.
                if (node!=&mask && node->scrollRectOn) {
                    auto delta=scrollShift(*node,base);
                    base.tx-=delta.x;
                    base.ty-=delta.y;
                }
            }
            result=base;
            return true;
        };
        for (auto* child=&mask; child && count<64; child=dl.node(child->parentAtom)) {
            chain[count++]=child;
            if (!child->parentAtom) {
                // BitmapData.draw transforms only the submitted subtree.
                // An external stencil keeps its stage (or detached) position.
                return inSnapshot() && project({});
            }
            if (sourceOwner && child->parentAtom==sourceOwner->atom) {
                auto base=parent;
                base.tx-=scroll.x;
                base.ty-=scroll.y;
                return project(base);
            }
            for (auto* p=this;p;p=p->previous) {
                if (p->local && p->local->parentAtom==child->parentAtom) return project(p->parent);
            }
        }
        return false;
    }

    void align(Movement& m, DlNode::Snap snap) const {
        if (m.a && m.d && !m.b && !m.c) {
            double x=0, y=0;
            auto* p=this;
            for (; p; p=p->previous) {
                const auto& basis=p->parent;
                if (basis.b || basis.c) break;
                // A supplied draw() matrix truncates to the subpixel grid.
                // Each child translation rounds separately in output pixels.
                if (!p->previous) {
                    x+=std::trunc(double(basis.tx)*4);
                    y+=std::trunc(double(basis.ty)*4);
                }
                if (p->local) {
                    x+=std::nearbyint(p->local->x*basis.a*4);
                    y+=std::nearbyint(p->local->y*basis.d*4);
                }
                x-=p->scroll.x*4;
                y-=p->scroll.y*4;
            }
            if (!p) {
                m.tx=float(x*.25);
                m.ty=float(y*.25);
            }
        }
        // AIR's Auto interval spans -50..+49 fixed-point steps around
        // positive unity. A reflection must retain the subpixel phase.
        auto unit=[](float a) {return a>=1-50.f/65536 && a<1+50.f/65536;};
        const bool unscaled=!m.b && !m.c && unit(m.a) && unit(m.d);
        if (snap==DlNode::Snap::Always || (snap==DlNode::Snap::Auto && unscaled)) {
            if (unscaled) m.a=m.d=1;
            m.tx=std::floor(m.tx+.5f);
            m.ty=std::floor(m.ty+.5f);
        }
    }
};

// AIR unites geometry in a vector mask subtree, even on invisible layers.
// A single mask may combine timeline contours and script Graphics.
static bool maskSources(const DisplayList& dl,const DlNode& root,const Movement& local,
                        std::vector<MaskSource>& sources,unsigned depth=0) {
    if (depth>64 || root.textField) return false;
    if (root.drawn() || root.isBitmap || root.bitmapData ||
        (root.charId && !root.timeline && root.children.empty())) {
        sources.push_back({&root,local});
    }
    for (auto atom:root.children) {
        auto* child=dl.node(atom);
        if (child && !maskSources(dl,*child,local.mul(localMatrix(*child,false)),sources,depth+1))
            return false;
    }
    return true;
}

// Resolve simple masks in symbol space so a moving fighter doesn't
// regenerate a texture on every frame. A handled mask with invalid bounds
// clips everything. Return false only to request the legacy symbol path.
static bool localStencil(const DisplayList& dl,const DlNode& owner,std::vector<MaskSource>& parts,
                         Movement& matrix,RtBounds& box,std::shared_ptr<const Raster>& pixels,
                         const DlNode*& atlas,bool snapshot,bool* skipDepth=nullptr) {
    if (parts.empty()) return false;
    auto basis=matrix;
    if (parts.size()==1) {
        basis=matrix.mul(parts[0].local);
        parts[0].local={};
    }
    const bool aligned=!basis.b && !basis.c;
    if (aligned && parts.size()==1 && (parts[0].node->isBitmap || parts[0].node->bitmapData)) {
        box=ownBounds(dl,*parts[0].node);
    } else if (std::all_of(parts.begin(),parts.end(),[](const auto& p){return p.node->drawn();})) {
        // An authored morph can start only a few pixels tall. Sampling
        // its local raster after a large stretch produces repeated rows.
        // Keep translation and reflection outside the cached coverage.
        if (aligned && parts.size()==1) {
            const float sx=std::abs(basis.a),sy=std::abs(basis.d);
            if ((sx!=1 || sy!=1) && (snapshot || sx>=2 || sy>=2) && graphicsPathMask(*parts[0].node)) {
                auto area=ownBounds(dl,*parts[0].node);
                const float w=sx*area.width(),h=sy*area.height();
                if (area.valid && w>=1 && h>=1 && w<=2048 && h<=2048) {
                    parts[0].local=Movement::scale(sx,sy);
                    basis.a=std::copysign(1.f,basis.a);
                    basis.d=std::copysign(1.f,basis.d);
                }
            }
        }
        if (parts.size()==1 && !aligned) {
            auto offset=Movement{};
            offset.tx=std::floor(basis.tx);
            offset.ty=std::floor(basis.ty);
            parts[0].local=basis;
            parts[0].local.tx-=offset.tx;
            parts[0].local.ty-=offset.ty;
            basis=offset;
        }
        if (!graphicsMask(parts.data(),parts.size(),aligned,box,pixels)) box={};
    } else {
        bool single=parts.size()==1;
        auto area=single ? ownBounds(dl,*parts[0].node) : displayBounds(dl,&owner,Movement{});
        auto stencil=timelineStencil(dl,owner,parts,area,single && aligned,snapshot ? &basis : nullptr);
        if (!stencil) return false;
        // A direct clipDepth on a multi-layer DefineShape leaves its
        // range open in AIR. Wrapping the shape or assigning .mask in
        // AS3 uses its contour. Never remove the display object itself.
        if (skipDepth && stencil->layered && parts[0].node==&owner) *skipDepth=true;
        box=stencil->area;
        pixels=stencil->pixels;
        if (stencil->atlasCompatible) atlas=parts[0].node;
    }
    matrix=basis;
    return true;
}

void DisplayList::collectLeaves(std::vector<DlLeaf>& out) const {
    if (stage_) collectLeavesRec(stage_, Movement{1, 0, 0, 1, 0, 0}, 1.0, out, 0);
}
static const std::shared_ptr<const Raster>& opaqueUnit() {
    static const auto unit=[]() -> std::shared_ptr<const Raster> {
        auto raster=std::make_shared<Raster>();
        raster->width=raster->height=1;
        raster->rgba.assign(4,255);
        return raster;
    }();
    return unit;
}

void DisplayList::collectLeavesRec(uint64_t atom, const Movement& parentWorld, double parentAlpha,
                                   std::vector<DlLeaf>& out, int depthGuard, DrawOrigin origin, bool parentMasked,
                                   bool parentSR, double parentSrX, double parentSrY,
                                   double parentSrW, double parentSrH,
                                   float pctMr, float pctMg, float pctMb, float pctMa,
                                   float pctAr, float pctAg, float pctAb, float pctAa, int parentBlend,
                                   uint64_t parentMask) const {
    collectNode(nullptr, atom, parentWorld, parentAlpha, out, depthGuard, origin, parentMasked,
                parentSR, parentSrX, parentSrY, parentSrW, parentSrH, pctMr, pctMg, pctMb, pctMa,
                pctAr, pctAg, pctAb, pctAa, parentBlend, parentMask,nullptr);
}

void DisplayList::collectForWindow(std::vector<DlLeaf>& out,const Presentation& view,bool cull) const {
    if (!stage_) return;
    collectNode(nullptr,stage_,Movement{},1,out,0,cull?DrawOrigin::Viewport:DrawOrigin::Stage,
                false,false,0,0,0,0,1,1,1,1,0,0,0,0,0,0,&view);
}

Movement DisplayList::windowTransform(uint64_t atom,const Presentation& view) const {
    auto world=worldTransform(atom);
    if (view.closeUpScrollY && view.cameraClip) {
        for (auto* n=node(atom);n;n=node(n->parentAtom)) {
            if (n->atom!=view.cameraClip) continue;
            world.ty-=view.closeUpScrollY;
            break;
        }
    }
    return world;
}

// At the end of a short stage there is no scenery beyond the map wall.
// Reflect only background fragments into that margin. Never submit the
// player, UI, foreground animation or a second copy of the display object.
static void fillMargin(std::vector<DlLeaf>& layers,size_t begin,size_t end,
                       float edge,float low,float high) {
    if (high-low<.1f || !std::isfinite(edge)) return;
    for (size_t i=begin;i<end;++i) {
        auto& src=layers[i];
        if (src.projection || src.shapeMask || src.masked || !src.hasScrollRect) continue;
        double x0=std::max(double(low),2.*edge-src.srX-src.srW);
        double x1=std::min(double(high),2.*edge-src.srX);
        if (x0>=x1) continue;
        auto copy=src;
        const Movement mirror{-1,0,0,1,2*edge,0};
        copy.world=mirror.mul(src.world);
        if (src.maskSymbol || src.maskRaster) copy.maskWorld=mirror.mul(src.maskWorld);
        copy.srX=x0;
        copy.srW=x1-x0;
        layers.push_back(std::move(copy));
    }
}

#include "flash_scaling_grid.inl"

void DisplayList::collectNode(const BitmapPath* path, uint64_t atom,
                              const Movement& parentWorld, double parentAlpha,
                              std::vector<DlLeaf>& out, int depthGuard, DrawOrigin origin, bool parentMasked,
                              bool parentSR, double parentSrX, double parentSrY,
                              double parentSrW, double parentSrH,
                              float pctMr, float pctMg, float pctMb, float pctMa,
                              float pctAr, float pctAg, float pctAb, float pctAa, int parentBlend,
                              uint64_t parentMask,const Presentation* view) const {
    if (depthGuard > 64 || (view && (atom==view->excluded || view->hidden(atom)))) return;
    const DlNode* n = node(atom);
    const bool maskPass=origin==DrawOrigin::AlphaMask;
    const bool source = origin == DrawOrigin::BitmapData || maskPass || origin==DrawOrigin::LocalPlane;
    if (view && view->nativeContacts && n && n->contactPlaceholder) return;
    if (!n || (n->actsAsMask && !maskPass) || (!source && !n->visible && !n->scrollRectOn && !n->scrollApplied)) return;
    // A clipDepth stencil is visible through its masked range only. A
    // BitmapData.draw of the stencil itself has no color output.
    if (source && n->timelineDepth>0 && n->clipDepth>n->timelineDepth) return;
    const auto firstLayer = out.size();
    BitmapPath placement{path,parentWorld,source ? nullptr : n,{},
                         origin==DrawOrigin::LocalPlane || (path && path->localPlane)};
    Movement world = parentWorld;
    double alpha = parentAlpha;
    float ctMr = pctMr, ctMg = pctMg, ctMb = pctMb, ctMa = pctMa;
    float ctAr = pctAr, ctAg = pctAg, ctAb = pctAb, ctAa = pctAa;
    int blend = parentBlend;
    if (!source) {
        world = parentWorld.mul(localMatrix(*n,false));
        if (view && n->isBitmap && view->fillCount && view->screenFill(atom) &&
            n->bitmapWidth>0 && n->bitmapHeight>0 && view->right>view->left) {
            world=Movement{(view->right-view->left)/n->bitmapWidth,0,0,
                           600.f/n->bitmapHeight,view->left,0};
        }
        // An edge-on XY basis can still cover visible pixels under
        // perspective. Keep an invertible working plane for this subtree.
        if (n->spatial && std::abs(double(world.a)*world.d-double(world.b)*world.c)<1e-8)
            world=parentWorld.mul(Movement{1,0,0,1,float(n->x),float(n->y)});
        alpha *= n->alpha;
        // c' = mulP * (mulC * c + addC) + addP
        ctMr *= n->ctMr; ctMg *= n->ctMg; ctMb *= n->ctMb; ctMa *= n->ctMa;
        ctAr += pctMr * n->ctAr; ctAg += pctMg * n->ctAg;
        ctAb += pctMb * n->ctAb; ctAa += pctMa * n->ctAa;
        if (n->blendMode != 0) blend = n->blendMode;
    }
    // AIR composites a planar subtree in local pixels before perspective
    // division. A scissor inherited from a 2D ancestor stays in that
    // ancestor's space, including when the destination is BitmapData.
    if (n->spatial && !source && !placement.localPlane && n->visible && !parentMasked && !n->maskAtom) {
        auto localPlane=[&]() {
            const auto* top=&placement;
            const DlNode* child=n;
            while (top->previous) {
                child=top->local;
                top=top->previous;
            }
            PlaneProjection camera;
            if (!flashProjection(*n,camera,0,top->local ? top->local : child,true)) return false;
            if (!top->local) {
                const auto& m=top->parent;
                camera=PlaneProjection{m.a,m.b,m.c,m.d,m.tx,m.ty}.compose(camera);
            }
            // Pixel centers on a projected plane rotate about texel
            // centers. Coordinate queries continue to use geometric edges.
            camera=PlaneProjection{1,0,0,1,.5,.5}.compose(camera)
                   .compose({1,0,0,1,-.5,-.5});
            // Only a flat subtree shares a single texture. A child with
            // its own depth must compose the ancestor matrices in 3D.
            bool nestedPlane=false;
            const auto box=displayBounds<true>(*this,n,Movement{},&nestedPlane);
            if (!box.valid || nestedPlane) return false;
            // Two transparent texels isolate the edges from the clamp sampler.
            const float x=std::floor(box.xmin)-2, y=std::floor(box.ymin)-2;
            Surface local;
            local.width=std::ceil(box.xmax)+2-x;
            local.height=std::ceil(box.ymax)+2-y;
            if (!(local.width>4 && local.height>4 && local.width<=4096 && local.height<=4096 &&
                  local.width*local.height<=1024*1024)) return false;
            collectNode(nullptr,atom,Movement{},alpha,local.layers,depthGuard+1,DrawOrigin::LocalPlane,
                        false,false,0,0,0,0,1,1,1,1,0,0,0,0,Normal,0,view);
            if (local.layers.empty()) return true;
            if (local.layers.size()>256) return false;
            for (auto& part:local.layers) {
                if (part.projection || part.windowLayer.owner || part.shapeMask || part.maskSymbol)
                    return false;
                part.world.tx-=x;
                part.world.ty-=y;
                if (part.hasScrollRect) { part.srX-=x; part.srY-=y; }
                if (part.maskRaster) { part.maskWorld.tx-=x; part.maskWorld.ty-=y; }
            }
            DlLeaf leaf;
            leaf.owner=atom;
            leaf.name=n->name;
            leaf.depth=depthGuard;
            leaf.blendMode=blend;
            leaf.ctMul[0]=ctMr; leaf.ctMul[1]=ctMg; leaf.ctMul[2]=ctMb; leaf.ctMul[3]=ctMa;
            leaf.ctAdd[0]=ctAr; leaf.ctAdd[1]=ctAg; leaf.ctAdd[2]=ctAb; leaf.ctAdd[3]=ctAa;
            leaf.alpha=1;
            leaf.hasScrollRect=parentSR;
            leaf.srX=parentSrX; leaf.srY=parentSrY; leaf.srW=parentSrW; leaf.srH=parentSrH;
            // The projected rectangle spans both end samples in Flash.
            leaf.world=Movement{1+1/local.width,0,0,1+1/local.height,x,y};
            if (!composePlane(*n,local,leaf,camera,!top->local)) return false;
            if (leaf.raster) out.push_back(std::move(leaf));
            return true;
        };
        if (localPlane()) return;
    }
    // A filter consumes the colors of its children. The transform of the
    // filtered object and of its ancestors is applied to the finished
    // surface, including newly generated halo pixels.
    const bool postColor=n->filters && (ctMr!=1 || ctMg!=1 || ctMb!=1 || ctMa!=1 ||
                                       ctAr || ctAg || ctAb || ctAa);
    const float postMul[4]={ctMr,ctMg,ctMb,ctMa};
    const float postAdd[4]={ctAr,ctAg,ctAb,ctAa};
    if (postColor) {
        ctMr=ctMg=ctMb=ctMa=1;
        ctAr=ctAg=ctAb=ctAa=0;
    }
    // A display container with its own blend is a separate compositing
    // group. Applying Add to every child brightens overlapping animations
    // more than once. A cached source bakes alpha into its children.
    const bool grouped = !source && !n->children.empty() && !n->filters &&
        (n->blendMode!=Normal || n->cacheRequested ||
         (n->blendName && as3rt_to_string(n->blendName)=="layer"));
    // A parent filter can pull an offscreen child back into the viewport.
    // Apply visibility only at the final compositing boundary.
    const bool viewport=origin==DrawOrigin::Viewport && !n->spatial;
    const auto childOrigin=viewport && !grouped && !n->filters ? DrawOrigin::Viewport : DrawOrigin::Stage;
    const int groupMode = blend;
    // A filtered object blends with the backdrop after its own pixels have
    // been filtered. Subtracting into the empty intermediate erases them.
    const bool filterBlend=!source && n->filters && n->blendMode!=Normal;
    if (filterBlend) blend=Normal;
    const double groupAlpha = grouped && !n->cacheRequested ? alpha : 1.;
    if (grouped) {
        blend=Normal;
        if (!n->cacheRequested) alpha=1.;
    }
    // An alpha-mask pass reads the stencil itself. Its reverse AS3 link
    // points at the target and must never be followed recursively.
    const auto ownMask=maskPass ? uint64_t(0) : n->maskAtom;
    bool masked = parentMasked || ownMask != 0;
    uint64_t shapeMask = ownMask ? ownMask : parentMask;
    RtBounds clip{float(parentSrX), float(parentSrY), float(parentSrX + parentSrW),
                  float(parentSrY + parentSrH), parentSR};
    const auto parentClip=clip;
    Movement scrollMask;
    bool useScrollMask=false;
    if (origin!=DrawOrigin::LocalPlane && (n->scrollRectOn || n->scrollApplied)) {
        auto shift=commitViewport(*n,world);
        if (!source && !n->visible) return;
        if (n->scrollRectOn) {
            RtBounds rect{0,0,float(n->srW),float(n->srH),n->srW>0 && n->srH>0};
            if (!world.b && !world.c && placement.inSnapshot()) {
                // The viewport is positioned before applying its own scroll
                // shift. In BitmapData.draw it covers the same subpixel grid
                // as the content, including reflected and nested cameras.
                auto origin=world;
                placement.align(origin,DlNode::Snap::Never);
                auto x=origin.tx+std::nearbyint(world.a*rect.xmax*4.f)*.25f;
                auto y=origin.ty+std::nearbyint(world.d*rect.ymax*4.f)*.25f;
                rect={std::min(origin.tx,x),std::min(origin.ty,y),
                      std::max(origin.tx,x),std::max(origin.ty,y),rect.valid};
            } else {
                // A scissor alone would reveal the triangular corners of
                // the bounding box when the viewport is rotated or skewed.
                if ((world.b || world.c) && (world.a || world.d)) {
                    scrollMask=world.mul(Movement::scale(rect.xmax,rect.ymax));
                    useScrollMask=true;
                }
                rect=transformedBounds(rect,world);
            }
            if (view && (atom==view->rootClip || atom==view->cameraClip) &&
                !world.b && !world.c && rect.valid && std::abs(rect.width()-800)<6) {
                rect.xmin+=view->left;
                rect.xmax+=view->right-800;
            }
            if (!intersectClip(clip,rect)) return;
            // Account for the window framing in both the visible tree and
            // its relative bitmap/mask paths, after committing the AS3 scroll.
            if (view && atom==view->cameraClip) shift.y+=view->closeUpScrollY;
            placement.scroll=shift;
            world.tx-=shift.x;
            world.ty-=shift.y;
        }
    }
    std::shared_ptr<const Raster> maskRaster;
    const DlNode* snapshotMask=nullptr;
    const DlNode* atlasMask=nullptr;
    bool alphaMask=false;
    Movement maskToWorld;
    if (ownMask) {
        const auto* mask = node(ownMask);
        if (!mask) return;
        Movement maskWorld;
        if (!placement.maskMatrix(*this,*mask,maskWorld,source ? n : nullptr)) {
            Movement relative;
            if (!matrixToTarget(*this,mask,n,relative)) return;
            maskWorld=world.mul(relative);
        }
        std::vector<MaskSource> layers;
        RtBounds box;
        alphaMask=(n->cacheRequested || n->filterCount) && (mask->cacheRequested || mask->filterCount);
        if (alphaMask) {
            // Only the two-sided cacheAsBitmap case uses paint alpha.
            // Apply the transform before painting. Filter radii and shadow
            // offsets are in destination pixels even under a mirrored mask.
            if (!maskWorld.b && !maskWorld.c) {
                maskWorld.tx=std::nearbyint(maskWorld.tx*4)*.25f;
                maskWorld.ty=std::nearbyint(maskWorld.ty*4)*.25f;
            }
            auto area=displayBounds<true>(*this,mask,maskWorld);
            if (!area.valid) return;
            box={std::floor(area.xmin),std::floor(area.ymin),std::ceil(area.xmax),std::ceil(area.ymax),true};
            if (!(box.width()>0 && box.height()>0) || !std::isfinite(box.width()+box.height())) return;
            if (!intersectClip(clip,box)) return;
            float scale=std::min(1.f,2048.f/std::max(box.width(),box.height()));
            Surface surface;
            surface.width=std::ceil(box.width()*scale);
            surface.height=std::ceil(box.height()*scale);
            auto map=Movement::scale(surface.width/box.width(),surface.height/box.height())
                .mul(Movement::translate(-box.xmin,-box.ymin));
            collectNode(nullptr,ownMask,map.mul(maskWorld),mask->alpha,surface.layers,depthGuard+1,
                        DrawOrigin::AlphaMask,false,false,0,0,0,0,1,1,1,mask->ctMa,
                        0,0,0,mask->ctAa,Normal,0,nullptr);
            maskRaster=alphaCoverage(*mask,surface);
            if (!maskRaster) return;
            maskToWorld={box.width(),0,0,box.height(),box.xmin,box.ymin};
        } else if (maskSources(*this,*mask,{},layers) &&
                   localStencil(*this,*mask,layers,maskWorld,box,maskRaster,atlasMask,placement.inSnapshot())) {
            if (!box.valid) return;
            const bool aligned=!maskWorld.b && !maskWorld.c;
            RtBounds region;
            if (aligned && (placement.inSnapshot() || !maskRaster)) {
                // Quantize translation and geometry separately. AIR projects
                // twips through a float scale before rounding quarter pixels.
                maskWorld.tx=std::nearbyint(maskWorld.tx*4.f)*.25f;
                maskWorld.ty=std::nearbyint(maskWorld.ty*4.f)*.25f;
                auto edge=[](float x,float scale,float origin) {
                    return origin+std::nearbyint((x*80.f)*(scale*.05f))*.25f;
                };
                float x0=edge(box.xmin,maskWorld.a,maskWorld.tx),x1=edge(box.xmax,maskWorld.a,maskWorld.tx);
                float y0=edge(box.ymin,maskWorld.d,maskWorld.ty),y1=edge(box.ymax,maskWorld.d,maskWorld.ty);
                region={std::min(x0,x1),std::min(y0,y1),std::max(x0,x1),std::max(y0,y1),true};
            } else region=transformedBounds(box,maskWorld);
            if (!intersectClip(clip,region)) return;
            if (maskRaster) maskToWorld=maskWorld.mul(
                Movement{box.width(),0,0,box.height(),box.xmin,box.ymin});
            else if (atlasMask && !parentMask) {
                snapshotMask=atlasMask;
                maskToWorld=maskWorld;
            } else shapeMask=parentMask;
        } else {
            if (!intersectClip(clip,displayBounds(*this,mask,maskWorld))) return;
            if (placement.inSnapshot()) {
                // Use the same projection for a SWF texture and its scissor.
                // Recomputing relative to the source would move an external
                // mask when that source has a non-identity transform.
                auto* shape=mask;
                while (shape && shape->children.size()==1) {
                    shape=node(shape->children.front());
                    if (shape) maskWorld=maskWorld.mul(localMatrix(*shape,false));
                }
                if (shape && shape->charId && !shape->timeline && shape->children.empty()) {
                    snapshotMask=shape;
                    maskToWorld=maskWorld;
                }
            }
        }
    }
    if (n->opaqueRGB>=0 && !maskPass) {
        // The opaque underlay fills the object's local bounds, including
        // gaps. It has no display child, hit area or per-pixel alpha of its
        // own. Share one texel across all sizes and colors.
        const auto b=displayBounds(*this,n,Movement{});
        if (b.valid && b.width()>0 && b.height()>0) {
            DlLeaf bg;
            bg.owner=atom;
            bg.depth=depthGuard;
            bg.raster=opaqueUnit();
            bg.sampling=DlLeaf::Sampling::Point;
            const float inclusive=n->timelineDepth>0 ? 1.f : 0.f;
            bg.imageWidth=b.width()+inclusive; bg.imageHeight=b.height()+inclusive;
            bg.world=world.mul(Movement{1,0,0,1,b.xmin,b.ymin});
            bg.blendMode=blend;
            bg.masked=masked;
            bg.shapeMask=shapeMask;
            bg.hasScrollRect=clip.valid;
            bg.srX=clip.xmin; bg.srY=clip.ymin; bg.srW=clip.width(); bg.srH=clip.height();
            for (int c=0;c<3;++c) bg.ctMul[c]=float((n->opaqueRGB>>(16-8*c))&255)/255.f;
            out.push_back(std::move(bg));
        }
    }
    if (n->bitmapData) {
        auto it = surfaces.find(n->bitmapData);
        if (it == surfaces.end()) return;
        if (n->isBitmap) placement.align(world,n->pixelSnap);
        auto& surface = it->second;
        if (!intersectClip(clip, transformedBounds({0, 0, surface.width, surface.height, true}, world))) return;
        auto submit=[&](DlLeaf lf) {
            if (n->isBitmap) lf.sampling=n->bitmapSmooth ? DlLeaf::Sampling::Linear : DlLeaf::Sampling::Point;
            auto region = clip;
            if (lf.hasScrollRect && !intersectClip(region, transformedBounds({float(lf.srX), float(lf.srY),
                float(lf.srX + lf.srW), float(lf.srY + lf.srH), true}, world))) return;
            lf.world = world.mul(lf.world);
            if (lf.maskSymbol || lf.maskRaster) lf.maskWorld = world.mul(lf.maskWorld);
            lf.alpha *= alpha;
            const float mul[] = {ctMr, ctMg, ctMb, ctMa}, add[] = {ctAr, ctAg, ctAb, ctAa};
            for (int k = 0; k < 4; ++k) {
                lf.ctMul[k] *= mul[k];
                lf.ctAdd[k] = lf.ctAdd[k] * mul[k] + add[k];
            }
            if (shapeMask && !lf.maskSymbol && !lf.maskRaster) lf.shapeMask = shapeMask;
            lf.masked |= masked;
            if (blend) lf.blendMode = blend;
            lf.hasScrollRect = true;
            lf.srX = region.xmin; lf.srY = region.ymin;
            lf.srW = region.width(); lf.srH = region.height();
            out.push_back(std::move(lf));
        };
        // Finish blends in bitmap space before applying the Bitmap's own
        // alpha, transform or blend mode to the composed pixels.
        // When shrinking a composite Bitmap in a snapshot, sample the
        // completed texels. Scaling the individual layer edges would
        // invent partial coverage at interior seams.
        const bool reduce=!surface.layers.empty() && !n->bitmapSmooth && !world.b && !world.c &&
                          (std::abs(world.a)<1 || std::abs(world.d)<1) &&
                          (placement.inSnapshot() || (surface.width*surface.height<=1024*1024 &&
                           std::any_of(surface.layers.begin(),surface.layers.end(),[](const DlLeaf& layer) {
                               return layer.world.b || layer.world.c;
                           })));
        const bool group=reduce || alpha!=1 || blend!=Normal || ctMa!=1 || ctAa!=0;
        auto merged=n->isBitmap ? isolatedBitmap(surface,group) : nullptr;
        if (merged) {
            DlLeaf leaf;
            leaf.imageWidth=surface.width;
            leaf.imageHeight=surface.height;
            leaf.raster=std::move(merged);
            submit(std::move(leaf));
        } else for (const auto& leaf:surface.layers) submit(leaf);
    } else if (n->textField || n->drawn() || (n->charId && !n->timeline && n->children.empty() &&
                                                (n->leaf!=DlNode::Leaf::Bitmap || n->originalBitmap))) {
        DlLeaf lf;
        lf.charId = n->charId;
        lf.movieId = n->movieId;
        if (const MovieDef* mv = movie(n->movieId)) {
            lf.gfxpackId = mv->gfxpackId;
            if (n->originalBitmap && mv->timeline) attachBitmapSource(lf,*mv->timeline);
        }
        if (n->originalBitmap && n->leaf==DlNode::Leaf::Bitmap) {
            placement.align(world,n->pixelSnap);
            lf.sampling=n->bitmapSmooth ? DlLeaf::Sampling::Linear : DlLeaf::Sampling::Point;
        }
        lf.owner = atom;
        lf.world = world;
        lf.alpha = alpha;
        lf.name = n->name;
        lf.depth = depthGuard;
        lf.ctMul[0] = ctMr; lf.ctMul[1] = ctMg; lf.ctMul[2] = ctMb; lf.ctMul[3] = ctMa;
        lf.ctAdd[0] = ctAr; lf.ctAdd[1] = ctAg; lf.ctAdd[2] = ctAb; lf.ctAdd[3] = ctAa;
        lf.blendMode = blend;
        lf.masked = masked;
        lf.shapeMask = shapeMask;
        lf.hasScrollRect = clip.valid;
        lf.srX = clip.xmin; lf.srY = clip.ymin; lf.srW = clip.width(); lf.srH = clip.height();
        // Sprite.graphics is behind all display children. Capturing a BitmapData
        // snapshots the same immutable raster that the stage displays.
        if (n->textField ? renderText(*n, lf) : n->drawn() ? renderGraphics(*n, lf) : true)
            out.push_back(std::move(lf));
    }
    struct DepthMask {
        int from,to;
        uint64_t atom;
        RtBounds bounds;
        std::shared_ptr<const Raster> coverage;
        Movement toWorld;
        bool rectangular=false;
        std::vector<MaskSource> pending;
        std::shared_ptr<const WindowStencil> stencil;
        const DlNode* atlas=nullptr;
    };
    std::vector<DepthMask> masks;
    std::vector<uint64_t> maskObjects;
    for (auto atom : n->children) {
        const auto* child = node(atom);
        if (!child) continue;
        if (child->maskAtom && !child->actsAsMask) maskObjects.push_back(child->maskAtom);
        if (child->clipDepth > child->timelineDepth && child->timelineDepth > 0) {
            auto matrix=world.mul(localMatrix(*child));
            DepthMask mask{child->timelineDepth,child->clipDepth,atom,displayBounds(*this,child,matrix)};
            // A clipDepth can be a vector tween (or a MovieClip holding
            // one). Its coverage must be frozen in this frame's space.
            std::vector<MaskSource> parts;
            bool skipDepth=false;
            if (maskSources(*this,*child,{},parts) && !parts.empty()) {
                bool multi=parts.size()>1 && std::any_of(parts.begin(),parts.end(),
                    [](const auto& p){return !p.node->drawn();});
                RtBounds box;
                if (!multi && localStencil(*this,*child,parts,matrix,box,mask.coverage,mask.atlas,
                                           placement.inSnapshot(),&skipDepth)) {
                    mask.bounds=transformedBounds(box,matrix);
                    mask.toWorld=matrix.mul(Movement{box.width(),0,0,box.height(),box.xmin,box.ymin});
                    mask.rectangular=!mask.coverage;
                } else if (multi) {
                    for (auto& part:parts) part.local=matrix.mul(part.local);
                    auto area=mask.bounds;
                    if (area.valid && clip.valid && !intersectClip(area,clip)) area={};
                    if (area.valid && viewport && !intersectClip(area,{view ? view->left : 0.f,0,
                                                                      view ? view->right : 800.f,600,true})) area={};
                    mask.bounds=area;
                    if (area.valid) mask.pending=std::move(parts);
                }
            }
            maskObjects.push_back(atom);
            if (skipDepth) continue;
            // AIR pops clip ranges as a stack. If a later stencil crosses
            // an outer end depth, the outer scope also stays active.
            for (auto& prior:masks) if (prior.from<mask.from && mask.from<=prior.to)
                prior.to=std::max(prior.to,mask.to);
            masks.push_back(std::move(mask));
        }
    }
    int precedingDepth=0;
    std::vector<DepthMask*> activeMasks;
    for (auto c : n->children) {
        const auto* child = node(c);
        if (!child) continue;
        if (child->timelineDepth>0) precedingDepth=child->timelineDepth;
        if (std::find(maskObjects.begin(), maskObjects.end(), c) != maskObjects.end()) continue;
        RtBounds region = clip;
        bool clipped = masked, visible = true;
        uint64_t childMask = shapeMask;
        activeMasks.clear();
        for (auto& mask : masks) {
            // addChild() places an object between authored depths. An open
            // clip remains in force until the next placement ends its range.
            // Never give a script child ownership of a timeline slot.
            if (precedingDepth<mask.from || precedingDepth>mask.to ||
                (precedingDepth==mask.from && child->timelineDepth>0)) continue;
            clipped = true;
            if (!mask.rectangular) {
                childMask=mask.atom;
                if (mask.coverage || !mask.pending.empty()) activeMasks.push_back(&mask);
            }
            if (!intersectClip(region, mask.bounds)) { visible = false; break; }
        }
        size_t first=out.size();
        // A timeline stencil clips the filtered output, not the blur input.
        const auto& inputClip=child->filters ? clip : region;
        if (visible) collectNode(&placement, c, world, alpha, out, depthGuard + 1, childOrigin, clipped, inputClip.valid,
            inputClip.xmin, inputClip.ymin, inputClip.width(), inputClip.height(),
            ctMr, ctMg, ctMb, ctMa, ctAr, ctAg, ctAb, ctAa, blend, childMask,view);
        if (out.size()==first) continue;
        if (child->filters && region.valid && !masks.empty()) {
            for (size_t i=first;i<out.size();++i) {
                auto& leaf=out[i];
                RtBounds visibleArea=region;
                if (leaf.hasScrollRect && !intersectClip(visibleArea,
                    {float(leaf.srX),float(leaf.srY),float(leaf.srX+leaf.srW),float(leaf.srY+leaf.srH),true})) {
                    leaf.alpha=0;
                    continue;
                }
                leaf.hasScrollRect=true;
                leaf.srX=visibleArea.xmin; leaf.srY=visibleArea.ymin;
                leaf.srW=visibleArea.width(); leaf.srH=visibleArea.height();
            }
        }
        for (auto* vectorMask:activeMasks) {
            const auto& maskOwner=*node(vectorMask->atom);
            if (!vectorMask->pending.empty()) {
                // Snapshotting a clip before addChild can leave only a tiny
                // placeholder in an otherwise enormous range. Fit the stencil
                // to that child's ink, without changing its script bounds.
                auto area=vectorMask->bounds;
                bool perChild=placement.inSnapshot() && !child->filters && !child->spatial &&
                              (area.width()>2048 || area.height()>2048);
                if (perChild) {
                    auto ink=displayBounds(*this,child,world.mul(localMatrix(*child)));
                    if (ink.valid) {
                        RtBounds box{std::floor(ink.xmin)-1,std::floor(ink.ymin)-1,
                                     std::ceil(ink.xmax)+1,std::ceil(ink.ymax)+1,true};
                        if (!intersectClip(area,box)) {out.resize(first); break;}
                    }
                }
                auto stencil=timelineStencil(*this,maskOwner,vectorMask->pending,area);
                if (!perChild) vectorMask->pending.clear();
                if (!stencil) continue;
                vectorMask->stencil=stencil;
                vectorMask->coverage=stencil->pixels;
                vectorMask->toWorld={area.width(),0,0,area.height(),area.xmin,area.ymin};
            }
            // A bitmap snapshot may already contain masked sprites. On the
            // final viewport, isolate those layers before applying the outer
            // contour. Do not replace their own masks or read pixels back.
            const bool isolate=activeMasks.size()==1 && vectorMask->stencil && childOrigin==DrawOrigin::Viewport &&
                child->isBitmap && !child->spatial && !child->filters && out.size()>first+1 &&
                std::none_of(out.begin()+first,out.end(),[](const DlLeaf& leaf){return leaf.windowLayer.owner!=0;});
            for (size_t j=first;j<out.size();++j) {
                auto& leaf=out[j];
                if (isolate) {
                    if (leaf.shapeMask==childMask) leaf.shapeMask=0;
                    leaf.windowLayer={c,Normal,1,vectorMask->stencil};
                    continue;
                }
                applyStencil(maskOwner,leaf,vectorMask->coverage,vectorMask->toWorld,vectorMask->atlas);
            }
        }
    }
    // Freeze coverage for BitmapData.draw. A later graphics.clear() or
    // transfer of the mask to another owner cannot change this snapshot.
    if (!source && out.size()>firstLayer && n->scalingGrid().valid)
        scaleVectorGrid(*this,*n,parentWorld,world,out,firstLayer);
    const auto* maskOwner=maskRaster ? node(ownMask) : nullptr;
    if (maskOwner && alphaMask) compositeMaskInput(*n,out,firstLayer);
    if (maskOwner || snapshotMask) for (size_t i=firstLayer;i<out.size();++i) {
        auto& leaf=out[i];
        if (snapshotMask) {
            if (leaf.shapeMask!=ownMask) continue;
            leaf.maskMovieId=snapshotMask->movieId;
            leaf.maskSymbol=snapshotMask->charId;
            leaf.maskWorld=maskToWorld;
            leaf.shapeMask=0;
        } else applyStencil(*maskOwner,leaf,maskRaster,maskToWorld,atlasMask);
    }
    if (useScrollMask && out.size()>firstLayer) {
        // The mask transform carries the four edges. All scrollRects can
        // share a single texel, even when the camera moves each frame.
        const auto& unit=opaqueUnit();
        for (size_t i=firstLayer;i<out.size();++i)
            applyStencil(*n,out[i],unit,scrollMask,nullptr);
    }
    if (grouped && out.size()>firstLayer)
        compositeContainer(*n,out,firstLayer,groupMode,groupAlpha,viewport);
    if (n->filters && out.size() > firstLayer) {
        // The object's mask/scrollRect has already clipped the input.
        // Only the ancestor clip limits the resulting halo or shadow.
        renderDisplayFilters(*n,displayBounds(*this,n,Movement{}),world,alpha,parentClip,out,firstLayer,!postColor,viewport);
        if (filterBlend) for (size_t i=firstLayer;i<out.size();++i) {
            if (out.size()==firstLayer+1 || out[i].blendMode==Normal) out[i].blendMode=groupMode;
        }
        if (postColor) for (size_t i=firstLayer;i<out.size();++i) {
            // If the surface was too large, keep the color on the fallback
            // layers too. Their local transforms may still be non-identity.
            auto& leaf=out[i];
            leaf.postFilterColor=leaf.owner==atom && bool(leaf.raster);
            for (int k=0;k<4;++k) {
                leaf.ctMul[k]*=postMul[k];
                leaf.ctAdd[k]=leaf.ctAdd[k]*postMul[k]+postAdd[k];
            }
        }
    }
    if (view && (atom==view->backdrop || atom==view->terrain) &&
        !world.b && !world.c && !n->spatial && out.size()>firstLayer) {
        const bool bg=atom==view->backdrop;
        float width=bg?n->bitmapWidth:view->terrainWidth;
        if (bg && n->bitmapData) {
            auto it=surfaces.find(n->bitmapData);
            if (it!=surfaces.end()) width=float(it->second.width);
        }
        float start=world.tx,stop=world.tx+world.a*width;
        const size_t end=out.size();
        if (stop-start>=796) {
            fillMargin(out,firstLayer,end,start,view->left,std::min(start,0.f));
            fillMargin(out,firstLayer,end,stop,std::max(stop,800.f),view->right);
        }
    }
    // Draw after the terrain's extended edges, before fighters and their
    // effects. All feet share one soft contact texture. It never samples a
    // character, child sprite, mask, attack effect or stage framebuffer.
    if (view && atom==view->terrain && view->shadowCount && !source) {
        static const auto penumbra=[] {
            auto p=std::make_shared<Raster>();
            p->width=96; p->height=32;
            p->rgba.resize(4*96*32);
            for (int j=0;j<32;++j) for (int i=0;i<96;++i) {
                float x=(i-47.5f)/48,y=(j-15.5f)/16;
                float v=std::max(0.f,1-x*x-y*y);
                auto q=&p->rgba[4*(j*96+i)];
                q[0]=7; q[1]=6; q[2]=22;
                q[3]=uint8_t(v*v*(1.4f-.4f*v)*249);
            }
            return p;
        }();
        for (unsigned i=0;i<view->shadowCount;++i) {
            auto& s=view->shadows[i];
            DlLeaf leaf;
            leaf.name="contactShadow";
            leaf.raster=penumbra;
            leaf.sampling=DlLeaf::Sampling::Linear;
            leaf.imageWidth=96; leaf.imageHeight=32;
            leaf.alpha=s.alpha;
            leaf.world=Movement{s.w/96,0,0,s.h/32,s.x-s.w*.5f,s.y-s.h*.5f};
            out.emplace_back(std::move(leaf));
        }
    }
    // Finish compositing in the local plane. Nested spatial children have
    // already accumulated the full chain of matrices, including this one.
    // Keep the ordinary affine path for every 2D-only branch of the movie.
    if (n->spatial && !source && firstLayer<out.size()) {
        const auto* top=&placement;
        while (top->previous) top=top->previous;
        PlaneProjection projected,back;
        const PlaneProjection flat{world.a,world.b,world.c,world.d,world.tx,world.ty};
        if (top->local && flat.inverse(back) && flashProjection(*n,projected,0,top->local)) {
            auto map=std::make_shared<PlaneProjection>(projected.compose(back));
            for (size_t i=firstLayer;i<out.size();++i)
                if (!out[i].projection) out[i].projection=map;
        }
    }
}

// ---- host 回调 --------------------------------------------------------------

static uint64_t argOrUndef(int argc, uint64_t* argv, int i) {
    return (argv && i < argc) ? argv[i] : as3rt_undefined();
}

uint64_t DisplayList::hostAddChild(uint64_t self,int argc,uint64_t* argv) {
    return g_active ? insertDisplayChild(*g_active,self,argc,argv,false) : as3rt_undefined();
}
uint64_t DisplayList::hostRemoveChild(uint64_t self,int argc,uint64_t* argv) {
    if (argc!=1) return wrongChildArity();
    if (!g_active || !displayChild(*g_active,argv[0])) return as3rt_undefined();
    if (!g_active->removeChild(self,argv[0])) return childNotFound();
    return argv[0];
}
uint64_t DisplayList::hostGetChildByName(uint64_t self,int argc,uint64_t* argv) {
    if (argc!=1) return wrongChildArity();
    if (!g_active) return as3rt_undefined();
    if (argv[0]==as3rt_null() || argv[0]==as3rt_undefined())
        return childError("TypeError","Error #2007: Parameter name must be non-null.");
    auto child=g_active->getChildByName(self,as3rt_to_string(argv[0]));
    return child==as3rt_undefined() ? as3rt_null() : child;
}
uint64_t DisplayList::hostGetChildAt(uint64_t self,int argc,uint64_t* argv) {
    if (argc!=1) return wrongChildArity();
    if (!g_active) return as3rt_undefined();
    int index=bvnrt_to_int(argv[0]);
    if (index<0 || index>=g_active->numChildren(self)) return childIndexError();
    return g_active->getChildAt(self,index);
}
uint64_t DisplayList::hostNumChildren(uint64_t self, int argc, uint64_t* argv) {
    (void)argc; (void)argv;
    DisplayList* dl = g_active;
    return dl ? as3rt_int(dl->numChildren(self)) : as3rt_int(0);
}
uint64_t DisplayList::hostPlay(uint64_t self, int argc, uint64_t* argv) { (void)argc; (void)argv; if (g_active) g_active->play(self); return as3rt_undefined(); }
uint64_t DisplayList::hostStop(uint64_t self, int argc, uint64_t* argv) { (void)argc; (void)argv; if (g_active) g_active->stop(self); return as3rt_undefined(); }
uint64_t DisplayList::hostNextFrame(uint64_t self, int, uint64_t*) {
    if (!g_active) return as3rt_undefined();
    DlNode* n = g_active->node(self);
    // 诊断：nextFrame 调用时无 timeline 说明该对象不是通过 classSymbols 绑定创建的（用普通 MovieClipCtor）
    if (dbgDl()) fprintf(stderr, "[dl] nextFrame self=%llx node=%d tl=%d frame=%d/%d%c", (unsigned long long)self, n != nullptr, n && n->timeline != nullptr, n ? n->currentFrame : -1, (n && n->timeline) ? n->timeline->frameCount() : -1, 10);
    // AIR still broadcasts FRAME_CONSTRUCTED and EXIT_FRAME at an endpoint.
    if (n) g_active->gotoAndStop(self, n->currentFrame + 1, true);
    return as3rt_undefined();
}
uint64_t DisplayList::hostPrevFrame(uint64_t self, int, uint64_t*) {
    if (!g_active) return as3rt_undefined();
    DlNode* n = g_active->node(self);
    if (n) g_active->gotoAndStop(self,(n->timeline ? n->timeline->visibleFrame(n->currentFrame) : n->currentFrame)-1,true);
    return as3rt_undefined();
}
uint64_t DisplayList::hostGetTotalFrames(uint64_t self, int, uint64_t*) {
    DlNode* n = g_active ? g_active->node(self) : nullptr;
    return as3rt_int(n && n->timeline ? n->timeline->reportedFrames() : 1);
}
uint64_t DisplayList::hostGetFramesLoaded(uint64_t self, int, uint64_t*) { return hostGetTotalFrames(self, 0, nullptr); }
uint64_t DisplayList::hostGetCurrentFrameLabel(uint64_t self, int, uint64_t*) {
    DlNode* n = g_active ? g_active->node(self) : nullptr;
    if (!n || !n->timeline) return as3rt_null();
    const int frame=n->timeline->visibleFrame(n->currentFrame);
    if (frame >= 1 && frame <= n->timeline->frameCount()) {
        const auto& labels = n->timeline->frames[frame - 1].labels;
        if (!labels.empty()) return as3rt_make_string(labels.front());
    }
    if (n->timeline->sceneData && !n->timeline->sceneData->labels.empty()) return as3rt_null();
    for (auto& kv : n->timeline->labels) if (kv.second == frame) return as3rt_make_string(kv.first);
    return as3rt_null();
}
uint64_t DisplayList::hostGetCurrentLabel(uint64_t self, int, uint64_t*) {
    DlNode* n = g_active ? g_active->node(self) : nullptr;
    if (!n || !n->timeline) return as3rt_null();
    std::string best = g_active->currentLabel(self);
    return best.empty() ? as3rt_null() : as3rt_make_string(best);
}
// AIR first measures the live subtree in the requested object's own
// coordinate system. getBounds then maps the four corners through stage
// space and into the destination, rounding at both boundaries.
struct ScriptBounds {
    twips::Point low, high;
    bool valid = false;

    // A signed extent that wrapped past the 32-bit range has no usable
    // dimensions. getBounds still exposes its individual coordinate edges.
    bool measurable() const {
        return int64_t(high.x)-low.x<=INT32_MAX && int64_t(high.y)-low.y<=INT32_MAX;
    }
    double width() const { return measurable() ? (double(high.x)-low.x)/20 : 0; }
    double height() const { return measurable() ? (double(high.y)-low.y)/20 : 0; }
    void include(twips::Point p) {
        if (!valid) { low=high=p; valid=true; return; }
        low.x=std::min(low.x,p.x); high.x=std::max(high.x,p.x);
        low.y=std::min(low.y,p.y); high.y=std::max(high.y,p.y);
    }
    ScriptBounds mapped(const twips::Matrix& src, const twips::Matrix& target) const {
        ScriptBounds out;
        const auto dst=target.inverse();
        auto map=[&](twips::Point p) {
            const auto w=src.apply(p);
            out.include(target.determinant() ? dst.apply(w) : w);
        };
        if (valid) {
            for (auto x:{low.x,high.x}) for (auto y:{low.y,high.y}) map({x,y});
        } else {
            // Empty objects have no origin in another object's space. AIR
            // maps the empty rectangle sentinel, keeping zero area.
            constexpr int32_t empty=1 << 27;
            map({empty,empty});
        }
        return out;
    }
};

static void includeScriptBounds(ScriptBounds& out,const DisplayList& dl,const DlNode& n,
                                const twips::Matrix& m,bool includeStroke) {
    if (n.scrollApplied) {
        for (int32_t x:{0,n.viewport.width}) for (int32_t y:{0,n.viewport.height})
            out.include(m.apply({x,y}));
        return;
    }
    const auto b=n.drawn() ? graphicsBounds(n,includeStroke,true) : ownBounds(dl,n,includeStroke);
    if (b.valid) {
        // Graphics and timeline bounds are stored as pixel floats. Recover
        // their original whole twips before multiplying by the transform.
        for (float x:{b.xmin,b.xmax}) for (float y:{b.ymin,b.ymax})
            out.include(m.apply({twips::rounded(x*20),twips::rounded(y*20)}));
    }
    for (auto atom:n.children)
        if (auto* child=dl.node(atom)) includeScriptBounds(out,dl,*child,m.mul(twips::local(*child,false)),includeStroke);
}

static ScriptBounds scriptBounds(const DisplayList& dl,const DlNode& n,const twips::Matrix& m={},bool includeStroke=true) {
    ScriptBounds result;
    includeScriptBounds(result,dl,n,twips::Matrix{}.mul(m),includeStroke);
    return result;
}

uint64_t DisplayList::hostGetWidth(uint64_t self, int, uint64_t*) {
    DlNode* n = g_active ? g_active->node(self) : nullptr;
    if (!n) return as3rt_double(0);
    uint64_t v = as3rt_get_own_prop(self, "__w");
    if (as3rt_tag_of(v) != 5) return v;
    return as3rt_double(scriptBounds(*g_active,*n,twips::local(*n,false)).width());
}
uint64_t DisplayList::hostGetHeight(uint64_t self, int, uint64_t*) {
    DlNode* n = g_active ? g_active->node(self) : nullptr;
    if (!n) return as3rt_double(0);
    uint64_t v = as3rt_get_own_prop(self, "__h");
    if (as3rt_tag_of(v) != 5) return v;
    return as3rt_double(scriptBounds(*g_active,*n,twips::local(*n,false)).height());
}
// Recompute both axes using the live bounds at unit scale. The other axis
// is inherited in whole twips from the current displayed size.
static uint64_t resizeDisplayObject(uint64_t self, uint64_t value, bool horizontal) {
    const double requested = as3rt_to_number(value);
    auto* dl = DisplayList::g_active;
    auto* n = dl ? dl->node(self) : nullptr;
    if (!n || !(requested>=0) ||
        n->basisSource == DlNode::BasisSource::Matrix3D) return as3rt_undefined();
    n->scriptedAppearance=true;
    twips::Matrix reference;
    const bool placed=n->basisSource==DlNode::BasisSource::TimelineLeaf;
    double skew=placed ? 0 : propertySkew(*n);
    if (!placed && (n->rot || skew)) {
        DlNode unit;
        unit.rot=n->rot;
        unit.skew=skew;
        unit.basisSource=DlNode::BasisSource::Properties;
        reference=twips::local(unit,false);
    }
    const auto base=scriptBounds(*dl,*n,reference);
    const auto current=scriptBounds(*dl,*n,twips::local(*n,false));
    const double w=base.width(), h=base.height();
    const double width=horizontal ? requested : current.width();
    const double height=horizontal ? current.height() : requested;
    n->sx=w > 0 ? width/w : 0;
    n->sy=h > 0 ? height/h : 0;
    n->skew=skew;
    if (placed) n->rot=0;
    n->basisSource=DlNode::BasisSource::Properties;
    return as3rt_undefined();
}
uint64_t DisplayList::hostSetWidth(uint64_t self, int argc, uint64_t* argv) {
    return resizeDisplayObject(self,argOrUndef(argc,argv,0),true);
}
uint64_t DisplayList::hostSetHeight(uint64_t self, int argc, uint64_t* argv) {
    return resizeDisplayObject(self,argOrUndef(argc,argv,0),false);
}
static uint64_t measuredRectangle(uint64_t self,int argc,uint64_t* argv,bool includeStroke) {
    auto* g_active=DisplayList::g_active;
    const auto* n = g_active ? g_active->node(self) : nullptr;
    if (argc!=1 || !argv) return wrongChildArity();
    if (n && !displayArgument(*g_active,argv[0])) return as3rt_undefined();
    const auto* target = n ? g_active->node(argv[0]) : nullptr;
    ScriptBounds b;
    if (n) {
        b=scriptBounds(*g_active,*n,{},includeStroke);
        // A null target means the object's own space, as does getBounds(this).
        if (target && target!=n)
            b=b.mapped(twips::world(*g_active,n),twips::world(*g_active,target));
    }
    uint64_t rect = as3rt_new_object("flash.geom:Rectangle");
    if (auto cls = as3rt_domain_get_definition(0,"Rectangle")) as3rt_copy_class_methods(rect, cls);
    if (as3rt_write_rectangle(rect,b.low.x/20.,b.low.y/20.,
                              b.high.x/20.-b.low.x/20.,b.high.y/20.-b.low.y/20.)) return rect;
    as3rt_set_prop(rect, "x", as3rt_double(b.low.x/20.));
    as3rt_set_prop(rect, "y", as3rt_double(b.low.y/20.));
    as3rt_set_prop(rect, "width", as3rt_double(b.high.x/20.-b.low.x/20.));
    as3rt_set_prop(rect, "height", as3rt_double(b.high.y/20.-b.low.y/20.));
    return rect;
}
uint64_t DisplayList::hostGetBounds(uint64_t self,int argc,uint64_t* argv) {
    return measuredRectangle(self,argc,argv,true);
}
uint64_t DisplayList::hostGetRect(uint64_t self,int argc,uint64_t* argv) {
    return measuredRectangle(self,argc,argv,false);
}
uint64_t DisplayList::hostHitTestObject(uint64_t self,int argc,uint64_t* argv) {
    if (argc!=1 || !argv) return wrongChildArity();
    if (!g_active) return as3rt_boolv(false);
    if (!displayArgument(*g_active,argv[0])) return as3rt_undefined();
    if (argv[0]==as3rt_null() || argv[0]==as3rt_undefined())
        return childError("TypeError","Error #2007: Parameter obj must be non-null.");
    auto* a=g_active->node(self);
    auto* b=g_active->node(argv[0]);
    if (!a || !b) return as3rt_boolv(false);
    auto first=scriptBounds(*g_active,*a,twips::world(*g_active,a));
    auto other=scriptBounds(*g_active,*b,twips::world(*g_active,b));
    // AIR uses inclusive pixel edges for object overlap. A position
    // within two twips of the next pixel snaps outwards on either axis.
    auto pixel=[](int32_t t) { return (int64_t(t)+(t<0?-2:2))/20; };
    return as3rt_boolv(first.valid && other.valid &&
        pixel(first.low.x)<=pixel(other.high.x) && pixel(first.high.x)>=pixel(other.low.x) &&
        pixel(first.low.y)<=pixel(other.high.y) && pixel(first.high.y)>=pixel(other.low.y));
}
uint64_t DisplayList::hostGetTransform(uint64_t self, int, uint64_t*) {
    DlNode* n = g_active ? g_active->node(self) : nullptr;
    return n ? flashDisplayTransform(*n) : as3rt_undefined();
}
uint64_t DisplayList::hostAddFrameScript(uint64_t self, int argc, uint64_t* argv) {
    if (g_active) {
        for (int i = 0; i + 1 < argc; i += 2) {
            int f = (int)as3rt_to_number(argv[i]);
            g_active->addFrameScript(self, f, argv[i + 1]);
        }
        auto* n=g_active->node(self);
        if (argc>=2 && n && n->playerClock && !n->waitingForScript && n->displayedFrame) {
            if (!g_active->activeScripts_.empty()) g_active->createdScripts_.push_back(self);
            else if (g_active->advancing_ || g_active->navigationDepth_) g_active->queueFrameScript(*n);
        }
    }
    return as3rt_undefined();
}
namespace {
bool listenerArguments(int argc,uint64_t* argv,int required,int maximum) {
    if (argc<required || argc>maximum) {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
        return false;
    }
    if (required==2 && as3rt_tag_of(argv[1])!=8) {
        if (argv[1]!=as3rt_null() && argv[1]!=as3rt_undefined()) {
            as3rt_raise_error("TypeError","Error #1034: Type coercion failed: expected a Function.");
            return false;
        }
        as3rt_raise_error("TypeError","Error #2007: Parameter listener must be non-null.");
        return false;
    }
    if (argv[0]==as3rt_null() || argv[0]==as3rt_undefined()) {
        as3rt_raise_error("TypeError","Error #2007: Parameter type must be non-null.");
        return false;
    }
    return true;
}
}
uint64_t DisplayList::hostAddEventListener(uint64_t self, int argc, uint64_t* argv) {
    if (!g_active || !listenerArguments(argc,argv,2,5)) return as3rt_undefined();
    auto type=as3rt_to_string(argv[0]);
    bool capture=argc>=3 && as3rt_to_bool(argv[2]);
    int priority=argc>=4 ? bvnrt_to_int(argv[3]) : 0;
    if (!as3rt_exception_pending())
        g_active->addEventListener(self,type,argv[1],nullptr,capture,priority);
    return as3rt_undefined();
}
uint64_t DisplayList::hostRemoveEventListener(uint64_t self, int argc, uint64_t* argv) {
    if (!g_active || !listenerArguments(argc,argv,2,3)) return as3rt_undefined();
    auto type=as3rt_to_string(argv[0]);
    if (!as3rt_exception_pending())
        g_active->removeEventListener(self,type,argv[1],argc>=3 && as3rt_to_bool(argv[2]));
    return as3rt_undefined();
}
uint64_t DisplayList::hostHasEventListener(uint64_t self, int argc, uint64_t* argv) {
    if (!listenerArguments(argc,argv,1,1)) return as3rt_undefined();
    return as3rt_boolv(g_active && g_active->hasEventListener(self,as3rt_to_string(argv[0])));
}
uint64_t DisplayList::hostWillTrigger(uint64_t self, int argc, uint64_t* argv) {
    if (!listenerArguments(argc,argv,1,1)) return as3rt_undefined();
    return as3rt_boolv(g_active && g_active->hasEventListener(self,as3rt_to_string(argv[0]),true));
}
uint64_t DisplayList::hostDispatchEvent(uint64_t self, int argc, uint64_t* argv) {
    DisplayList* dl = g_active;
    if (!dl) return as3rt_boolv(false);
    if (argc!=1) return childError("ArgumentError","Error #1063: Argument count mismatch.");
    if (argv[0]==as3rt_null() || argv[0]==as3rt_undefined())
        return childError("TypeError","Error #1009: Cannot access a property or method of a null object reference.");
    if (as3rt_tag_of(argv[0])!=7 ||
        !as3rt_to_bool(bvnrt_op_istype(argv[0],as3rt_domain_get_definition(0,"flash.events:Event"))))
        return childError("TypeError","Error #1034: Type coercion failed: expected an Event.");
    uint64_t evObj = argv[0];
    auto type=as3rt_to_string(as3rt_get_prop(evObj,"type"));
    if (!dl->hasEventListener(self,type,true)) return as3rt_boolv(true);
    // An Event retained by a listener keeps its original target. Let an
    // overridden clone() carry the payload when AS3 redispatches the event.
    if (as3rt_tag_of(as3rt_get_prop(evObj,"target"))==7 && as3rt_has_method(evObj,"clone")) {
        evObj=as3rt_call_method(evObj,"clone",{});
        if (as3rt_exception_pending() || as3rt_tag_of(evObj)!=7) return as3rt_boolv(false);
    }
    DlEvent ev;
    ev.explicitDispatch=true;
    ev.object = evObj;
    ev.type = as3rt_to_string(as3rt_get_prop(evObj, "type"));
    ev.target = self;
    ev.currentTarget = self;
    if (ev.type == "keyDown" || ev.type == "keyUp")
        ev.keyCode = (int)as3rt_to_number(as3rt_get_prop(evObj, "keyCode"));
    ev.bubbles = as3rt_to_bool(as3rt_get_prop(evObj, "bubbles")) != 0;
    if (dbgDl()) fprintf(stderr, "[dl] dispatchEvent type=%s\n", ev.type.c_str());
    dl->dispatchEvent(self, ev);
    return as3rt_boolv(!eventState::canceled(evObj));
}

} // namespace bvn
