#pragma once
#include "bvn/as3rt.hpp"
#include <algorithm>
#include <string>
#include <tuple>
#include <vector>

namespace bvn::mod_gameplay {
using Atom = uint64_t;
using Slots = std::vector<std::tuple<std::string,int,int,std::string,double>>;

inline Atom arity(const char* name) {
    as3rt_raise_error("ArgumentError",std::string("Error #1063: Argument count mismatch on ")+name+".");
    return as3rt_undefined();
}

inline Atom actionController(Atom self,int argc,Atom*) {
    if (argc) return arity("FighterMcCtrler.getActionCtrler");
    // The controller changes when AI takes control. Read the live slot,
    // including null, instead of retaining the first controller returned.
    return as3rt_get_prop(self,"_actionCtrler");
}

inline Atom move(Atom self,int argc,Atom* args) {
    if (argc!=2) return arity("GameCamera.move");
    auto point=as3rt_instance_new(as3rt_domain_get_definition(0,"Point"),{args[0],args[1]});
    if (as3rt_exception_pending()) return as3rt_undefined();
    // The current render reads _focus.length even in point mode. A single
    // fixed target has the same renderX/Y path as the old _point and keeps
    // bounds, easing, zoom, and the timing of the next render intact.
    auto targets=as3rt_new_array();
    as3rt_array_push(targets,point);
    return as3rt_call_method(self,"focus",{targets,as3rt_boolv(false)});
}

inline Atom moveCenter(Atom self,int argc,Atom*) {
    if (argc) return arity("GameCamera.moveCenter");
    auto size=as3rt_get_prop(self,"stageSize");
    if (as3rt_exception_pending()) return as3rt_undefined();
    if (as3rt_tag_of(size)!=7) {
        as3rt_raise_error("TypeError","Error #1009: GameCamera.stageSize is null.");
        return as3rt_undefined();
    }
    Atom center[]={as3rt_double(as3rt_to_number(as3rt_get_prop(size,"x"))*.5),
                   as3rt_double(as3rt_to_number(as3rt_get_prop(size,"y"))*.5)};
    return move(self,2,center);
}

// Some later launchers route meter queries through FighterCtrler. In
// particular its existing "energy" accessor returns energyMax, not energy.
enum class Meter { Energy, Overload, SpendEnergy, SpendQi };
template<Meter op>
inline Atom meter(Atom self,int argc,Atom* args) {
    constexpr bool spend=op==Meter::SpendEnergy || op==Meter::SpendQi;
    if (argc!=(spend ? 1 : 0)) {
        return arity(op==Meter::Energy ? "FighterCtrler.getEnergy" :
                     op==Meter::Overload ? "FighterCtrler.getEnergyOverload" :
                     op==Meter::SpendEnergy ? "FighterCtrler.loseEnergy" : "FighterCtrler.loseQi");
    }
    auto fighter=as3rt_get_prop(self,"_fighter");
    if (as3rt_tag_of(fighter)!=7) {
        as3rt_raise_error("TypeError","Error #1009: FighterCtrler has no fighter.");
        return as3rt_undefined();
    }
    if constexpr (spend) {
        // The fighter owns the overload lock, recovery delay and insufficient
        // qi check. Both legacy wrappers discard the use* return value.
        as3rt_call_method(fighter,op==Meter::SpendEnergy ? "useEnergy" : "useQi",{args[0]});
        return as3rt_undefined();
    }
    return as3rt_get_prop(fighter,op==Meter::Energy ? "energy" : "energyOverLoad");
}

// Called once when linking the host with a mod profile. Use the host ABC's
// slot numbers, never indices from a fighter, or a second copy of a value.
// This also preserves coercion on computed property writes and getslot.
inline void bind(Atom cls,const std::string& owner,const Slots& slots,const Slots& statics) {
    if (as3rt_tag_of(cls)!=10 || as3rt_class_qname(cls)!=owner ||
        as3rt_domain_get_definition(0,owner)!=cls) return;
    auto alias=[&](const std::string& old,const std::string& current,bool isStatic=false) {
        if (as3rt_class_has_trait(cls,old) || as3rt_has_own_prop(cls,old)) return;
        for (const auto& field:isStatic ? statics : slots) {
            if (std::get<0>(field)!=current || std::get<1>(field)<=0) continue;
            const int id=std::get<1>(field);
            if (isStatic) as3rt_class_add_static_slot(cls,old,id,0,{},0);
            else as3rt_class_add_slot(cls,old,id);
            return;
        }
    };
    auto method=[&](const char* name,Atom (*fn)(Atom,int,Atom*)) {
        if (!as3rt_class_has_trait(cls,name))
            as3rt_class_add_method(cls,name,as3rt_make_host_function(name,fn));
    };
    if (owner=="net.play5d.game.obvn.fighter:FighterAction") {
        for (const auto* suffix:{"","W","S"})
            alias(std::string("waiKai")+suffix,std::string("wanKai")+suffix);
    } else if (owner=="net.play5d.game.obvn.map:MapMain") {
        alias("gameState","gameStage");
    } else if (owner=="net.play5d.game.obvn:MainGame") {
        alias("stageCtrl","stageCtrler",true);
    } else if (owner=="net.play5d.game.obvn.fighter.ctrler:FighterCtrler") {
        if (std::any_of(slots.begin(),slots.end(),[](auto& s){return std::get<0>(s)=="_fighter";})) {
            method("getEnergy",meter<Meter::Energy>);
            method("getEnergyOverload",meter<Meter::Overload>);
            method("loseEnergy",meter<Meter::SpendEnergy>);
            method("loseQi",meter<Meter::SpendQi>);
        }
    } else if (owner=="net.play5d.game.obvn.fighter.ctrler:FighterMcCtrler") {
        if (std::any_of(slots.begin(),slots.end(),[](auto& s){return std::get<0>(s)=="_actionCtrler";}))
            method("getActionCtrler",actionController);
    } else if (owner=="net.play5d.game.obvn.ctrler:GameCamera" && as3rt_class_has_trait(cls,"focus")) {
        method("move",move);
        method("moveCenter",moveCenter);
    }
}
} // namespace bvn::mod_gameplay
