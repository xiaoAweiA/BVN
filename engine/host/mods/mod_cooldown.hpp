#pragma once
#include "bvn/as3rt.hpp"
#include <string>
#include <tuple>
#include <vector>

namespace bvn {
extern "C" int32_t bvnrt_to_i32(uint64_t);
extern "C" uint64_t bvnrt_del_property_dyn(uint64_t,uint64_t);

namespace mod_cooldown {
using Atom = uint64_t;
inline constexpr auto owner = "net.play5d.game.obvn.fighter:FighterAction";
inline constexpr auto timers = "cooldown";

inline Atom setCD(Atom self,int argc,Atom* args) {
    if (argc!=2) {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch on FighterAction.setCD.");
        return as3rt_undefined();
    }
    auto id="_"+as3rt_to_string(args[0]);
    auto config=as3rt_domain_get_definition(0,"net.play5d.game.obvn.data:GameConfig");
    double rate=as3rt_to_number(as3rt_get_prop(config,"FPS_GAME"));
    auto time=bvnrt_to_i32(args[1]);
    if (as3rt_exception_pending()) return as3rt_undefined();
    auto table=as3rt_host_data(self,timers);
    if (as3rt_tag_of(table)!=7) {
        table=as3rt_new_object("Object");
        as3rt_set_host_data(self,timers,table);
    }
    // setCD divides by FPS_GAME. The original render uses AVM2 decrement
    // (Number), not decrement_i. A fractional final tick is significant.
    as3rt_set_prop(table,id,as3rt_double(time/rate));
    return as3rt_undefined();
}

inline Atom CDOK(Atom self,int argc,Atom* args) {
    if (argc!=1) {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch on FighterAction.CDOK.");
        return as3rt_undefined();
    }
    auto id="_"+as3rt_to_string(args[0]);
    auto table=as3rt_host_data(self,timers);
    return as3rt_boolv(as3rt_tag_of(table)!=7 || !as3rt_to_bool(as3rt_get_own_prop(table,id)));
}

inline Atom render(Atom original,Atom self,int argc,Atom* args) {
    auto result=as3rt_aot_call(original,self,argc,args);
    if (as3rt_exception_pending()) return result;
    // Let the game's fighter controller decide when to step. Pauses, hit
    // stops and slow motion use the original render cadence. No clock or
    // strong reference to the action survives its owner.
    auto table=as3rt_host_data(self,timers);
    if (as3rt_tag_of(table)==7) for (const auto& key:as3rt_object_keys(table)) {
        const double left=as3rt_to_number(as3rt_get_own_prop(table,key))-1.0;
        if (left<=0) bvnrt_del_property_dyn(table,as3rt_make_string(key));
        else as3rt_set_prop(table,key,as3rt_double(left));
    }
    return result;
}

// Called only while binding the root FighterTester classes of a mod profile.
// Never replace an existing cooldown implementation or a same-named child.
inline void bind(Atom cls,const std::vector<std::tuple<std::string,int,Atom>>& traits) {
    if (as3rt_domain_get_definition(0,owner)!=cls || as3rt_class_qname(cls)!=owner) return;
    for (auto name:{"CDOK","setCD"}) if (as3rt_has_own_prop(cls,name)) return;
    Atom step=0;
    for (const auto& [name,kind,fn]:traits) {
        if (name=="CDOK" || name=="setCD") return;
        if (name=="render" && kind==1 && as3rt_tag_of(fn)==8) step=fn;
    }
    if (!step) return;
    as3rt_class_add_method(cls,"render",as3rt_forward_method("render",step,render));
    as3rt_class_add_method(cls,"setCD",as3rt_make_host_function("setCD",setCD));
    as3rt_class_add_method(cls,"CDOK",as3rt_make_host_function("CDOK",CDOK));
}
} // namespace mod_cooldown
} // namespace bvn
