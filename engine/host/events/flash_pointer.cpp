#include "display/display_twips.hpp"
#include "display/flash_transform.hpp"
#include "display/flash_projection.hpp"
#include "drawing/flash_drawing.hpp"
#include <algorithm>
#include <cmath>

namespace bvn {
extern "C" uint64_t bvnrt_op_istype(uint64_t,uint64_t);
namespace {
bool contains(const RtBounds& b, double x, double y) {
    return b.valid && x>=b.xmin && y>=b.ymin && x<b.xmax && y<b.ymax;
}

bool localPoint(const Movement& world,double sx,double sy,double& x,double& y) {
    double det=double(world.a)*world.d-double(world.b)*world.c;
    if (std::abs(det)<1e-12) return false;
    sx-=world.tx; sy-=world.ty;
    x=(world.d*sx-world.c*sy)/det;
    y=(world.a*sy-world.b*sx)/det;
    return std::isfinite(x) && std::isfinite(y);
}

// Shapes and bitmaps can supply hit geometry but cannot be MouseEvent
// targets. Retarget to the closest eligible container, including a parent
// with mouseChildren=false (common for a label over a button background).
struct Hit { bool geometry=false; uint64_t target=0; };
struct Picking {
    const DisplayList& dl;
    double sx,sy;
    bool shapeTest=false;
    Hit walk(const DlNode* n,int depth=0,bool stencil=false) const {
        if (!n || n->pendingPlacement || depth>80 ||
            (!stencil && (n->actsAsMask || (!shapeTest && !n->visible)))) return {};
        double x,y;
        PlaneProjection plane;
        if (flashProjection(*n,plane)) {
            x=sx; y=sy;
            if (!plane.unproject(x,y) || plane.depth(x,y)<=0) return {};
        } else if (!localPoint(dl.worldTransform(n->atom),sx,sy,x,y)) return {};
        if (n->scrollRectOn && (x<n->srX || y<n->srY || x>=double(n->srX)+n->srW || y>=double(n->srY)+n->srH))
            return {};
        if (!stencil && n->maskAtom && !walk(dl.node(n->maskAtom),depth+1,true).geometry) return {};
        bool interactive=!n->isBitmap && (n->kind>=1 || n->textField) &&
                         !(n->charId && !n->timeline && !n->textField);
        auto own=[&]() -> Hit {
            if (stencil || shapeTest || !interactive) return {true,0};
            return n->mouseEnabled ? Hit{true,n->atom} : Hit{};
        };
        if (!shapeTest && !stencil && n->hitArea && dl.node(n->hitArea))
            return walk(dl.node(n->hitArea),depth+1,true).geometry ? own() : Hit{};
        for (auto i=n->children.rbegin(); i!=n->children.rend(); ++i) {
            auto* child=dl.node(*i);
            if (!child || child->clipDepth>child->timelineDepth) continue;
            auto hit=walk(child,depth+1,stencil);
            if (!hit.geometry) continue;
            bool clipped=false;
            if (!stencil) {
                for (auto other:n->children) {
                    auto* sibling=dl.node(other);
                    if (!sibling) continue;
                    if (sibling->maskAtom==*i && !sibling->actsAsMask) { clipped=true; break; }
                    if (child->timelineDepth>sibling->timelineDepth &&
                        child->timelineDepth<=sibling->clipDepth &&
                        !walk(sibling,depth+1,true).geometry) { clipped=true; break; }
                }
            }
            if (clipped) continue;
            if (n->mouseChildren && hit.target) return hit;
            if (shapeTest || !n->mouseChildren || n->mouseEnabled || !interactive || stencil) return own();
        }
        if (n->drawn()) return graphicsContains(*n,x,y) ? own() : Hit{};
        if (n->textField && contains(textBounds(*n),x,y)) return own();
        if (n->bitmapData) {
            auto it=dl.surfaces.find(n->bitmapData);
            if (it!=dl.surfaces.end() && x>=0 && y>=0 && x<it->second.width && y<it->second.height) return own();
        }
        if (!n->timeline && n->charId && (n->leaf!=DlNode::Leaf::Bitmap || n->originalBitmap)) {
            auto movie=dl.movie(n->movieId);
            if (movie && movie->timeline && contains(movie->timeline->boundsOf(n->charId),x,y)) return own();
        }
        return {};
    }
};

// The display-list query returns painted objects in drawing order. This is
// deliberately separate from Picking: hit areas, interactive ancestors and
// mouseChildren redirect MouseEvents but must not hide a leaf from this API.
struct ObjectQuery {
    DisplayList& dl;
    std::unordered_map<uint64_t,Movement>& placements;
    double px,py;
    uint64_t output;
    bool content(const DlNode& n,double x,double y,bool bounds) const {
        if (n.drawn()) {
            if (bounds) {
                auto b=graphicsBounds(n);
                return b.valid && x>=b.xmin && x<=b.xmax && y>=b.ymin && y<=b.ymax;
            }
            return graphicsContains(n,x,y);
        }
        if (n.textField) return contains(textBounds(n),x,y);
        if (n.bitmapData) {
            auto it=dl.surfaces.find(n.bitmapData);
            return it!=dl.surfaces.end() && x>=0 && y>=0 &&
                (bounds ? x<=it->second.width && y<=it->second.height :
                          x<it->second.width && y<it->second.height);
        }
        if (!n.timeline && n.charId && (n.leaf!=DlNode::Leaf::Bitmap || n.originalBitmap)) {
            auto* movie=dl.movie(n.movieId);
            if (movie && movie->timeline) return contains(movie->timeline->boundsOf(n.charId),x,y);
        }
        return false;
    }
    void walk(const DlNode* n,const Movement& parent,double screenX,double screenY,int depth=0) {
        if (!n || depth>128 || n->pendingPlacement || !n->visible || n->actsAsMask ||
            n->clipDepth>n->timelineDepth || !n->stageAtom) return;
        const auto basis=n->localBasis();
        Movement m=parent.mul({float(basis.a),float(basis.b),float(basis.c),float(basis.d),float(n->x),float(n->y)});
        double x,y;
        if (n->spatial) {
            // A projected plane establishes a fresh coordinate system for
            // its descendants. The outer translations are already in W.
            PlaneProjection plane;
            x=px; y=py;
            if (!flashProjection(*n,plane) || !plane.unproject(x,y) || plane.depth(x,y)<=0) return;
            screenX=x; screenY=y;
            m={};
        } else if (!localPoint(m,screenX,screenY,x,y)) return;
        if (n->scrollApplied) {
            if (x<0 || y<0 || x*20>=n->viewport.width || y*20>=n->viewport.height) return;
            if (!n->spatial) {
                m=m.mul(Movement::translate(n->viewport.dx/20.f,n->viewport.dy/20.f));
                if (!localPoint(m,screenX,screenY,x,y)) return;
            }
        }
        if (n->maskAtom && !Picking{dl,px,py,true}.walk(dl.node(n->maskAtom),0,true).geometry) return;
        if (content(*n,x,y,true)) {
            // AIR tests the current bounds and the object's cached drawing
            // placement. During one render interval a subsequent query may
            // start at a different ancestor or follow a change in scale.
            // Bitmap data in AIR 19 follows the current transform even
            // when vector graphics in the same query use cached placements.
            double u=x,v=y;
            bool valid=(n->bitmapData && !as3rt_legacy_air()) ||
                       localPoint(placements.try_emplace(n->atom,m).first->second,screenX,screenY,u,v);
            if (valid && content(*n,u-.0001,v+.0001,false)) as3rt_array_push(output,n->atom);
        }
        for (auto child:n->children) {
            auto* node=dl.node(child);
            if (!node) continue;
            bool masked=false;
            if (node->timelineDepth>0) {
                for (auto sibling:n->children) {
                    auto* clip=dl.node(sibling);
                    if (clip && node->timelineDepth>clip->timelineDepth &&
                        node->timelineDepth<=clip->clipDepth &&
                        !Picking{dl,px,py,true}.walk(clip,0,true).geometry) { masked=true; break; }
                }
            }
            if (!masked) walk(node,m,screenX,screenY,depth+1);
        }
    }
};

template<bool inaccessible>
uint64_t queryPoint(uint64_t self,int argc,uint64_t* argv) {
    if (argc!=1 || !argv) {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
        return as3rt_undefined();
    }
    if (argv[0]==as3rt_null() || argv[0]==as3rt_undefined()) {
        as3rt_raise_error("TypeError","Error #2007: Parameter point must be non-null.");
        return as3rt_undefined();
    }
    const auto type=as3rt_domain_get_definition(0,"Point");
    if (!as3rt_to_bool(bvnrt_op_istype(argv[0],type))) {
        as3rt_raise_error("TypeError","Error #1034: Expected a Point.");
        return as3rt_undefined();
    }
    // Local movies share one trusted sandbox, including child application
    // domains. No cross-sandbox object is exposed by this player.
    if constexpr (inaccessible) return as3rt_boolv(false);
    auto* dl=DisplayList::g_active;
    const double x=as3rt_to_number(as3rt_get_prop(argv[0],"x"));
    const double y=as3rt_to_number(as3rt_get_prop(argv[0],"y"));
    return dl ? dl->objectsUnderPoint(self,x,y) : as3rt_new_array();
}
} // namespace

uint64_t DisplayList::objectsUnderPoint(uint64_t root,double x,double y) {
    auto result=as3rt_new_array();
    if (std::isfinite(x) && std::isfinite(y)) {
        ObjectQuery query{*this,queryPlacements_,std::trunc(x),std::trunc(y),result};
        query.walk(node(root),{},query.px,query.py);
    }
    return result;
}

void installContainerQueries(uint64_t methods) {
    as3rt_make_host_method(methods,"getObjectsUnderPoint",queryPoint<false>);
    as3rt_make_host_method(methods,"areInaccessibleObjectsUnderPoint",queryPoint<true>);
}

static uint64_t transformPoint(uint64_t self,int argc,uint64_t* argv,bool inverse) {
    auto* dl=DisplayList::g_active;
    if (!dl || !dl->node(self)) return as3rt_null();
    if (argc!=1 || !argv) {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
        return as3rt_undefined();
    }
    if (argv[0]==as3rt_null() || argv[0]==as3rt_undefined()) {
        as3rt_raise_error("TypeError","Error #2007: Parameter point must be non-null.");
        return as3rt_undefined();
    }
    const auto pointType=as3rt_domain_get_definition(0,"Point");
    if (!as3rt_to_bool(bvnrt_op_istype(argv[0],pointType))) {
        as3rt_raise_error("TypeError","Error #1034: Expected a Point.");
        return as3rt_undefined();
    }
    const twips::Point input{
        twips::coordinate(as3rt_to_number(as3rt_get_prop(argv[0],"x"))),
        twips::coordinate(as3rt_to_number(as3rt_get_prop(argv[0],"y")))};
    const auto* n=dl->node(self);
    double x=input.x/20.,y=input.y/20.;
    if (n && flashProjectPoint(*n,inverse,x,y)) return as3rt_instance_new(pointType,{as3rt_double(x),as3rt_double(y)});
    auto m=twips::world(*dl,n);
    const auto result=!inverse ? m.apply(input) :
        (m.determinant() ? m.inverse().apply(input) : input);
    auto p=as3rt_new_object("flash.geom:Point");
    as3rt_copy_class_methods(p,as3rt_domain_get_definition(0,"Point"));
    as3rt_set_prop(p,"x",as3rt_double(result.x/20.));
    as3rt_set_prop(p,"y",as3rt_double(result.y/20.));
    return p;
}

void installPointerMethods(uint64_t methods) {
    flashInstallSpatialMethods(methods);
    as3rt_make_host_method(methods,"localToGlobal",+[](uint64_t self,int argc,uint64_t* argv){
        return transformPoint(self,argc,argv,false);
    });
    as3rt_make_host_method(methods,"globalToLocal",+[](uint64_t self,int argc,uint64_t* argv){
        return transformPoint(self,argc,argv,true);
    });
    as3rt_make_host_method(methods,"hitTestObject",DisplayList::hostHitTestObject);
    as3rt_make_host_method(methods,"hitTestPoint",+[](uint64_t self,int argc,uint64_t* argv){
        auto* dl=DisplayList::g_active;
        auto* n=dl ? dl->node(self) : nullptr;
        if (argc<2 || argc>3 || !argv) {
            as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
            return as3rt_undefined();
        }
        if (!n) return as3rt_boolv(false);
        double x=as3rt_to_number(argv[0]), y=as3rt_to_number(argv[1]);
        // The explicit query is independent of mouseEnabled and visibility.
        // Real mouse dispatch still follows the interactive display list.
        if (argc>=3 && as3rt_to_bool(argv[2]))
            return as3rt_boolv(n->stageAtom && Picking{*dl,x,y,true}.walk(n).geometry);
        return as3rt_boolv(contains(dl->worldBounds(self),x,y));
    });
}

uint64_t DisplayList::pointerTarget(double x,double y) const {
    auto target=Picking{*this,x,y}.walk(node(stage_)).target;
    return target ? target : stage_;
}

bool DisplayList::pointerLocal(uint64_t atom,double& x,double& y) const {
    PlaneProjection plane;
    if (auto* target=node(atom);target && flashProjection(*target,plane)) {
        x=pointerX_;y=pointerY_;
        return plane.unproject(x,y) && plane.depth(x,y)>0;
    }
    return localPoint(worldTransform(atom),pointerX_,pointerY_,x,y);
}

bool DisplayList::handCursor() const {
    for (auto* n=node(hover_);n && n->stageAtom;n=node(n->parentAtom)) {
        if (n->buttonMode && n->enabled) return n->useHandCursor;
    }
    return false;
}

void DisplayList::pointer(PointerAction kind,double x,double y,int delta,unsigned modifiers) {
    if (kind==PointerAction::Cancel) {
        hover_=pressed_=0;
        return;
    }
    bool leave=kind==PointerAction::Leave;
    if (!leave) { pointerX_=x; pointerY_=y; }
    uint64_t target=leave ? 0 : pointerTarget(x,y);
    if (target && kind==PointerAction::Up && std::getenv("BVN_HOST_PROFILE"))
        fprintf(stderr,"[pointer] click %.0f %.0f %s registered=%d\n",x,y,as3rt_object_class_name(target).c_str(),int(hasEventListener(target,"click",true)));
    auto send=[&](uint64_t at,const char* name,uint64_t related=0,bool bubbles=true) {
        if (!at || !hasEventListener(at,name,bubbles)) return;
        double lx=0,ly=0;
        pointerLocal(at,lx,ly);
        DlEvent ev;
        ev.type=name;
        ev.bubbles=bubbles;
        ev.target=ev.currentTarget=at;
        auto obj=as3rt_new_object("MouseEvent");
        auto cls=as3rt_class_get("MouseEvent");
        if (as3rt_tag_of(cls)==10) as3rt_copy_class_methods(obj,cls);
        ev.object=obj;
        as3rt_init_field(obj,"type",as3rt_make_string(name));
        as3rt_init_field(obj,"bubbles",as3rt_boolv(bubbles));
        as3rt_init_field(obj,"cancelable",as3rt_boolv(false));
        as3rt_init_field(obj,"localX",as3rt_double(lx));
        as3rt_init_field(obj,"localY",as3rt_double(ly));
        as3rt_init_field(obj,"clickCount",as3rt_int(kind==PointerAction::Down || kind==PointerAction::Up ? 1 : 0));
        as3rt_init_field(obj,"controlKey",as3rt_boolv((modifiers&1)!=0));
        as3rt_init_field(obj,"commandKey",as3rt_boolv(false));
        as3rt_init_field(obj,"isRelatedObjectInaccessible",as3rt_boolv(false));
        as3rt_init_field(obj,"buttonDown",as3rt_boolv(pressed_!=0));
        as3rt_init_field(obj,"relatedObject",related ? related : as3rt_null());
        as3rt_init_field(obj,"delta",as3rt_int(delta));
        as3rt_init_field(obj,"ctrlKey",as3rt_boolv((modifiers&1)!=0));
        as3rt_init_field(obj,"shiftKey",as3rt_boolv((modifiers&2)!=0));
        as3rt_init_field(obj,"altKey",as3rt_boolv((modifiers&4)!=0));
        dispatchEvent(at,ev);
    };
    if (hover_!=target) {
        auto path=[&](uint64_t atom) {
            std::vector<uint64_t> out;
            for (auto n=node(atom);n;n=node(n->parentAtom)) out.push_back(n->atom);
            return out;
        };
        uint64_t old=hover_;
        auto from=path(old),to=path(target);
        while (!from.empty() && !to.empty() && from.back()==to.back()) {
            from.pop_back(); to.pop_back();
        }
        hover_=target;
        send(old,"mouseOut",target);
        for (auto a:from) send(a,"rollOut",target,false);
        for (auto it=to.rbegin();it!=to.rend();++it) send(*it,"rollOver",old,false);
        send(target,"mouseOver",old);
    }
    switch (kind) {
    case PointerAction::Move: send(target,"mouseMove"); break;
    case PointerAction::Down:
        pressed_=target;
        send(target,"mouseDown");
        break;
    case PointerAction::Up: {
        auto down=pressed_;
        pressed_=0;
        send(target,"mouseUp");
        if (down && target==down && node(target) && node(target)->stageAtom)
            send(target,"click");
        else if (down) send(down,"releaseOutside");
        break;
    }
    case PointerAction::Wheel: send(target,"mouseWheel"); break;
    case PointerAction::Leave: break;
    case PointerAction::Cancel: break;
    }
}

} // namespace bvn
