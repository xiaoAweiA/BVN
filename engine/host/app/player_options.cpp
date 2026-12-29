#include "player_options.hpp"
#include "flash/flash_api.hpp"
#include "bvn/as3rt.hpp"

namespace bvn {
namespace {
using Atom=uint64_t;
Atom forward(Atom fn,Atom self,std::vector<Atom>& values) {
    return as3rt_aot_call(fn,self,int(values.size()),values.empty() ? nullptr : values.data());
}

Atom applyConfig(Atom original,Atom self,int n,Atom* args) {
    auto& options=FlashApi::active->player;
    const auto choice=as3rt_to_string(as3rt_get_prop(self,"quality"));
    const bool low=choice=="low";
    const bool high=choice=="high" || choice=="higher" || choice=="best";
    options.quality=high ? PlayerOptions::Quality::High :
                    low ? PlayerOptions::Quality::Low : PlayerOptions::Quality::Medium;
    // Preserve the game's coupled FPS_GAME / SPEED_PLUS / shine settings.
    // Its "low" preset also halves the simulation rate. Use the matching
    // 60 Hz presets just for this call, never as the persisted menu values.
    as3rt_set_prop(self,"bgmVolume",as3rt_double(0));
    as3rt_set_prop(self,"quality",as3rt_make_string(high ? "best" : low ? "medium" : "higher"));
    auto result=as3rt_aot_call(original,self,n,args);
    as3rt_set_prop(self,"quality",as3rt_make_string(high ? "high" : low ? "low" : "medium"));
    return result;
}

Atom addButton(Atom original,Atom self,int n,Atom* args) {
    std::vector<Atom> values;
    if (n>0) values.assign(args,args+n);
    const auto label=n ? as3rt_to_string(args[0]) : std::string{};
    if (label=="QUALITY" && n>=3) {
        // Keep the SWF's original bitmap labels, Chinese descriptions,
        // event handlers and values. BEST is now represented by HIGH.
        values[2]=as3rt_call_method(args[2],"slice",{as3rt_double(0),as3rt_double(3)});
    }
    auto button=forward(original,self,values);
    if (label=="BGM" && !as3rt_exception_pending()) {
        // initMainBtns continues to configure the returned SetBtn. Retain
        // the typed object but remove it from both layout and navigation
        // before addBtn calculates the position of the next control.
        as3rt_call_method(self,"removeChild",{button});
        if (!as3rt_exception_pending())
            as3rt_call_method(as3rt_get_prop(self,"_btns"),"pop",{});
    }
    return button;
}

Atom noMusic(Atom,Atom,int,Atom*) { return as3rt_undefined(); }

Atom preloadEffects(Atom original,Atom self,int n,Atom* args) {
    // AssetManager assembles both groups from preload.xml before calling
    // loadSnds. Pass it just the effects so its progress counter stays exact.
    std::vector<Atom> values;
    if (n>0) values.assign(args,args+n);
    if (n>0 && as3rt_tag_of(args[0])==9) {
        values[0]=as3rt_new_array();
        const auto count=as3rt_to_number(as3rt_get_prop(args[0],"length"));
        for (int i=0;i<count;++i) {
            const auto sound=as3rt_get_prop(args[0],std::to_string(i));
            auto path=as3rt_to_string(sound);
            for (auto& c:path) {
                if (c=='\\') c='/';
                else if (c>='A' && c<='Z') c+=('a'-'A');
            }
            if (path.rfind("bgm/",0)!=0 && path.find("/bgm/")==std::string::npos)
                as3rt_array_push(values[0],sound);
        }
    }
    return forward(original,self,values);
}

Atom skipMusicLoad(Atom original,Atom self,int n,Atom* args) {
    // An empty playlist takes the AS3 loader's normal success path,
    // including clearing its old cache and invoking the continuation.
    std::vector<Atom> values{as3rt_new_array()};
    if (n>1) values.insert(values.end(),args+1,args+n);
    return forward(original,self,values);
}
} // namespace

void PlayerOptions::bind(Atom cls,const std::string& owner,
                         const std::vector<std::tuple<std::string,int,Atom>>& methods) {
    if (!enabled) return;
    auto bindMethod=[&](const std::string& target,HostForwarder handler) {
        for (const auto& [name,kind,fn]:methods) {
            if (kind!=1 || name!=target) continue;
            as3rt_class_add_method(cls,name,as3rt_forward_method(name,fn,handler));
            break;
        }
    };
    if (owner=="net.play5d.game.obvn.vo:ConfigVO") bindMethod("applyConfig",applyConfig);
    else if (owner=="net.play5d.game.obvn.ui:SetBtnGroup") bindMethod("addBtn",addButton);
    else if (owner=="net.play5d.game.obvn.ctrler:AssetManager") bindMethod("loadSnds",preloadEffects);
    else if (owner=="net.play5d.game.obvn.ctrler:SoundCtrler") {
        bindMethod("loadFightBGM",skipMusicLoad);
        for (auto name:{"BGM","playBgm","playFightBGM"}) bindMethod(name,noMusic);
    } else if (owner=="net.play5d.kyo.sound:KyoBGSounder") bindMethod("play",noMusic);
}
} // namespace bvn
