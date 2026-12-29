// Desktop Flash classes shared by independently loaded movies.
#include "flash_api.hpp"
#include "media/audio.hpp"
#include <windows.h>
#include <psapi.h>
#include <Xinput.h>
#include <algorithm>
#include <cmath>

namespace bvn {
namespace {
using Atom=uint64_t;
using Handler=Atom(*)(Atom,int,Atom*);
Atom arg(int n,Atom* args,int i,Atom fallback) { return n>i ? args[i] : fallback; }
Atom flag(int n,Atom* args,int i) { return as3rt_boolv(n>i && as3rt_to_bool(args[i])); }
Atom missing(const char* type,const char* message) {
    as3rt_raise_error(type,message);
    return as3rt_undefined();
}
Atom define(Atom global,const std::string& package,const std::string& name,const std::string& parent,
            Handler ctor=nullptr) {
    auto cls=as3rt_define_class(name,parent,{});
    as3rt_set_prop(global,name,cls);
    as3rt_set_prop(global,package+":"+name,cls);
    as3rt_set_prop(global,package+"."+name,cls);
    as3rt_set_package_class(package+"."+name,cls);
    if (ctor) as3rt_class_set_ctor(cls,as3rt_make_host_function(name,ctor));
    return cls;
}
void method(Atom cls,const char* name,Handler fn) {
    as3rt_class_add_method(cls,name,as3rt_make_host_function(name,fn));
}
void constants(Atom cls,std::initializer_list<std::pair<const char*,const char*>> values) {
    for (const auto& [key,text]:values) {
        as3rt_set_prop(cls,key,as3rt_make_string(text));
        as3rt_class_read_only(cls,key);
    }
}
#include "events/flash_keyboard.inl"
Atom activity(Atom self,int n,Atom* args) {
    initEvent(self,n,args,false);
    as3rt_set_prop(self,"activating",flag(n,args,3));
    return as3rt_undefined();
}
Atom fullScreen(Atom self,int n,Atom* args) {
    activity(self,n,args);
    as3rt_set_prop(self,"fullScreen",flag(n,args,3));
    as3rt_set_prop(self,"interactive",flag(n,args,4));
    return as3rt_undefined();
}
Atom focus(Atom self,int n,Atom* args) {
    initEvent(self,n,args,true);
    as3rt_set_prop(self,"relatedObject",arg(n,args,3,as3rt_null()));
    as3rt_set_prop(self,"shiftKey",flag(n,args,4));
    as3rt_set_prop(self,"keyCode",arg(n,args,5,as3rt_int(0)));
    as3rt_set_prop(self,"direction",arg(n,args,6,as3rt_make_string("none")));
    as3rt_set_prop(self,"isRelatedObjectInaccessible",as3rt_boolv(false));
    return as3rt_undefined();
}
Atom touch(Atom self,int n,Atom* args) {
    initEvent(self,n,args,true);
    auto number=[&](int i) { return n>i ? as3rt_to_number(args[i]) : double(NAN); };
    as3rt_set_prop(self,"touchPointID",arg(n,args,3,as3rt_int(0)));
    as3rt_set_prop(self,"isPrimaryTouchPoint",flag(n,args,4));
    const char* fields[]={"localX","localY","sizeX","sizeY","pressure"};
    for (int i=0;i<5;++i) as3rt_set_prop(self,fields[i],as3rt_double(number(i+5)));
    as3rt_set_prop(self,"relatedObject",arg(n,args,10,as3rt_null()));
    as3rt_set_prop(self,"ctrlKey",flag(n,args,11));
    as3rt_set_prop(self,"altKey",flag(n,args,12));
    as3rt_set_prop(self,"shiftKey",flag(n,args,13));
    as3rt_set_prop(self,"commandKey",flag(n,args,14));
    as3rt_set_prop(self,"controlKey",flag(n,args,15));
    as3rt_set_prop(self,"isRelatedObjectInaccessible",as3rt_boolv(false));
    return as3rt_undefined();
}
Atom status(Atom self,int n,Atom* args) {
    initEvent(self,n,args,false);
    as3rt_set_prop(self,"info",arg(n,args,3,as3rt_null()));
    return as3rt_undefined();
}
Atom systemCtor(Atom,int,Atom*) {
    return missing("ArgumentError","Error #2012: System class cannot be instantiated.");
}
// A native player has no separate AVM heap. Report committed private
// process memory and keep the 32-bit and Number views consistent.
template<bool Narrow> Atom memory(Atom,int,Atom*) {
    PROCESS_MEMORY_COUNTERS_EX data{};
    data.cb=sizeof(data);
    if (!GetProcessMemoryInfo(GetCurrentProcess(),reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&data),data.cb))
        return as3rt_int(0);
    if constexpr (Narrow) return as3rt_pack(2,uint32_t(data.PrivateUsage));
    return as3rt_double(double(data.PrivateUsage));
}
void notifyStatus(Atom target,const char* code,const char* level="status") {
    auto info=as3rt_new_object("Object");
    as3rt_set_prop(info,"code",as3rt_make_string(code));
    as3rt_set_prop(info,"level",as3rt_make_string(level));
    auto cls=as3rt_domain_get_definition(0,"NetStatusEvent");
    auto event=as3rt_instance_new(cls,{as3rt_make_string("netStatus"),as3rt_boolv(false),
                                      as3rt_boolv(false),info});
    if (!as3rt_exception_pending()) as3rt_call_method(target,"dispatchEvent",{event});
}
Atom netConnection(Atom self,int,Atom*) {
    as3rt_set_prop(self,"client",self);
    as3rt_set_prop(self,"connected",as3rt_boolv(false));
    as3rt_set_prop(self,"uri",as3rt_null());
    as3rt_set_prop(self,"proxyType",as3rt_make_string("none"));
    as3rt_set_prop(self,"maxPeerConnections",as3rt_int(8));
    auto cls=as3rt_domain_get_definition(0,"NetConnection");
    as3rt_set_prop(self,"objectEncoding",as3rt_get_prop(cls,"defaultObjectEncoding"));
    return as3rt_undefined();
}
Atom netClose(Atom self,int,Atom*) {
    if (as3rt_to_bool(as3rt_get_prop(self,"connected"))) {
        as3rt_set_prop(self,"connected",as3rt_boolv(false));
        as3rt_set_prop(self,"uri",as3rt_null());
        notifyStatus(self,"NetConnection.Connect.Closed");
    }
    return as3rt_undefined();
}
Atom netConnect(Atom self,int n,Atom* args) {
    if (!n) return missing("ArgumentError","Error #1063: Missing connection command.");
    netClose(self,0,nullptr);
    if (as3rt_exception_pending()) return as3rt_undefined();
    if (as3rt_tag_of(args[0])==4 || as3rt_tag_of(args[0])==5) {
        // Local playback mode. Listener code can construct a stream
        // synchronously while handling the success notification.
        as3rt_set_prop(self,"uri",as3rt_make_string("null"));
        as3rt_set_prop(self,"connected",as3rt_boolv(true));
        notifyStatus(self,"NetConnection.Connect.Success");
    } else {
        // Never open a remote connection on behalf of a loaded movie.
        notifyStatus(self,"NetConnection.Connect.Failed","error");
    }
    return as3rt_undefined();
}
Atom responder(Atom self,int n,Atom* args) {
    if (n<1 || n>2) return missing("ArgumentError","Error #1063: Invalid Responder arguments.");
    as3rt_set_prop(self,"\x01result",args[0]);
    as3rt_set_prop(self,"\x01status",arg(n,args,1,as3rt_null()));
    return as3rt_undefined();
}

extern "C" uint64_t bvnrt_op_istype(uint64_t,uint64_t);
Atom netStream(Atom self,int n,Atom* args) {
    if (n<1 || n>2) return missing("ArgumentError","Error #1063: Invalid NetStream arguments.");
    if (!as3rt_to_bool(bvnrt_op_istype(args[0],as3rt_domain_get_definition(0,"NetConnection"))) ||
        !as3rt_to_bool(as3rt_get_prop(args[0],"connected")))
        return missing("ArgumentError","Error #2126: NetConnection must be connected.");
    as3rt_set_prop(self,"\x01netConnection",args[0]);
    as3rt_set_prop(self,"client",self);
    for (auto field:{"time","currentFPS","bufferLength","bufferTime","bytesLoaded","bytesTotal"})
        as3rt_set_prop(self,field,as3rt_int(0));
    as3rt_set_prop(self,"checkPolicyFile",as3rt_boolv(false));
    return as3rt_undefined();
}
template<int State> Atom streamPause(Atom self,int,Atom*) {
    bool paused=State<0 ? !as3rt_to_bool(as3rt_get_own_prop(self,"\x01paused")) : State!=0;
    as3rt_set_prop(self,"\x01paused",as3rt_boolv(paused));
    return as3rt_undefined();
}
template<bool Audio> Atom streamReceive(Atom self,int n,Atom* args) {
    if (n!=1) return missing("ArgumentError","Error #1063: Missing receive setting.");
    as3rt_set_prop(self,Audio ? "\x01receiveAudio" : "\x01receiveVideo",flag(n,args,0));
    return as3rt_undefined();
}
Atom streamClose(Atom self,int,Atom*) {
    as3rt_set_prop(self,"\x01paused",as3rt_boolv(false));
    as3rt_set_prop(self,"time",as3rt_double(0));
    as3rt_set_prop(self,"bufferLength",as3rt_double(0));
    return as3rt_undefined();
}
Atom streamPlay(Atom self,int n,Atom*) {
    if (!n) return missing("ArgumentError","Error #1063: A stream name is required.");
    // No external stream decoder. Notify the AS3 error path instead of
    // claiming successful playback or requesting arbitrary remote media.
    notifyStatus(self,"NetStream.Play.StreamNotFound","error");
    return as3rt_undefined();
}
Atom streamTransform(Atom self,int n,Atom* args) {
    auto value=n ? args[0] : as3rt_undefined();
    flashAudioField(self,value,n>0);
    return n ? as3rt_undefined() : value;
}
Atom localConnection(Atom self,int,Atom*) {
    as3rt_set_prop(self,"client",self);
    as3rt_set_prop(self,"domain",as3rt_make_string("localhost"));
    return as3rt_undefined();
}
Atom connect(Atom self,int n,Atom* args) {
    if (!n || as3rt_tag_of(args[0])==4 || as3rt_tag_of(args[0])==5)
        return missing("TypeError","Error #2007: Parameter connectionName must be non-null.");
    auto name=as3rt_to_string(args[0]);
    if (as3rt_exception_pending()) return as3rt_undefined();
    auto& links=FlashApi::active->localConnections;
    if (name.empty() || name.find(':')!=name.npos)
        return missing("ArgumentError","Error #2004: One of the parameters is invalid.");
    if (links.count(name) || std::any_of(links.begin(),links.end(),[&](auto& p){return p.second==self;}))
        return missing("ArgumentError","Error #2082: Connect failed because the object is already connected.");
    links.emplace(std::move(name),self);
    return as3rt_undefined();
}
Atom closeConnection(Atom self,int,Atom*) {
    auto& links=FlashApi::active->localConnections;
    for (auto i=links.begin();i!=links.end();++i) if (i->second==self) {
        links.erase(i);
        return as3rt_undefined();
    }
    return missing("ArgumentError","Error #2083: Close failed because the object is not connected.");
}
} // namespace

#include "events/flash_game_input.inl"

void installPlatformClasses(Atom global) {
    installKeyboard(global);
    installGameInput(global);
    // NativeApplication.exit can also escape as a bound Function in a dialog.
    // Only request shutdown of this player, never terminate the host from AS3.
    auto app=define(global,"flash.desktop","NativeApplication","EventDispatcher",passiveInput);
    method(app,"exit",+[](Atom,int n,Atom* args) {
        if (n>1) return missing("ArgumentError","Error #1063: NativeApplication.exit expects zero or one argument.");
        auto& api=*FlashApi::active;
        api.exitCode=n ? inputIndex(args[0]) : 0;
        api.exitRequested=true;
        return as3rt_undefined();
    });
    auto instance=as3rt_new_object("NativeApplication");
    as3rt_copy_class_methods(instance,app);
    as3rt_set_prop(app,"nativeApplication",instance);
    as3rt_class_read_only(app,"nativeApplication");
    as3rt_class_field(app,"autoExit",As3Field::Boolean);
    as3rt_init_field(instance,"autoExit",as3rt_boolv(true));
    const char* events="flash.events";
    auto active=define(global,events,"ActivityEvent","Event",activity);
    constants(active,{{"ACTIVITY","activity"}});
    auto full=define(global,events,"FullScreenEvent","ActivityEvent",fullScreen);
    constants(full,{{"FULL_SCREEN","fullScreen"},
                    {"FULL_SCREEN_INTERACTIVE_ACCEPTED","fullScreenInteractiveAccepted"}});
    auto change=define(global,events,"FocusEvent","Event",focus);
    constants(change,{{"FOCUS_IN","focusIn"},{"FOCUS_OUT","focusOut"},
                      {"KEY_FOCUS_CHANGE","keyFocusChange"},{"MOUSE_FOCUS_CHANGE","mouseFocusChange"}});
    auto pointer=define(global,events,"TouchEvent","Event",touch);
    constants(pointer,{{"TOUCH_BEGIN","touchBegin"},{"TOUCH_END","touchEnd"},
        {"TOUCH_MOVE","touchMove"},{"TOUCH_TAP","touchTap"},{"TOUCH_OUT","touchOut"},
        {"TOUCH_OVER","touchOver"},{"TOUCH_ROLL_OUT","touchRollOut"},{"TOUCH_ROLL_OVER","touchRollOver"},
        {"PROXIMITY_BEGIN","proximityBegin"},{"PROXIMITY_END","proximityEnd"},
        {"PROXIMITY_MOVE","proximityMove"},{"PROXIMITY_OUT","proximityOut"},
        {"PROXIMITY_OVER","proximityOver"},{"PROXIMITY_ROLL_OUT","proximityRollOut"},
        {"PROXIMITY_ROLL_OVER","proximityRollOver"}});
    auto info=define(global,events,"NetStatusEvent","Event",status);
    constants(info,{{"NET_STATUS","netStatus"}});
    auto displayState=define(global,"flash.display","StageDisplayState","Object");
    constants(displayState,{{"NORMAL","normal"},{"FULL_SCREEN","fullScreen"},
                            {"FULL_SCREEN_INTERACTIVE","fullScreenInteractive"}});
    auto stage=FlashApi::active->stage();
    if (stage) {
        as3rt_set_prop(stage,"displayState",as3rt_make_string("normal"));
        as3rt_set_prop(stage,"focus",as3rt_null());
    }
    auto sys=define(global,"flash.system","System","Object",systemCtor);
    as3rt_set_prop(sys,"useCodePage",as3rt_boolv(false));
    as3rt_class_add_getter(sys,"totalMemory",as3rt_make_host_function("get totalMemory",memory<true>));
    for (auto name:{"totalMemoryNumber","privateMemory"})
        as3rt_class_add_getter(sys,name,as3rt_make_host_function(name,memory<false>));

    auto connection=define(global,"flash.net","NetConnection","EventDispatcher",netConnection);
    as3rt_set_prop(connection,"defaultObjectEncoding",as3rt_int(3));
    method(connection,"connect",netConnect);
    method(connection,"close",netClose);
    define(global,"flash.net","Responder","Object",responder);
    auto stream=define(global,"flash.net","NetStream","EventDispatcher",netStream);
    constants(stream,{{"CONNECT_TO_FMS","connectToFMS"},{"DIRECT_CONNECTIONS","directConnections"}});
    method(stream,"play",streamPlay);
    method(stream,"close",streamClose);
    method(stream,"pause",streamPause<1>);
    method(stream,"resume",streamPause<0>);
    method(stream,"togglePause",streamPause<-1>);
    method(stream,"receiveAudio",streamReceive<true>);
    method(stream,"receiveVideo",streamReceive<false>);
    as3rt_class_add_getter(stream,"soundTransform",as3rt_make_host_function("get soundTransform",streamTransform));
    as3rt_class_add_setter(stream,"soundTransform",as3rt_make_host_function("set soundTransform",streamTransform));

    // Local name ownership is scoped to this player. Never open a remote
    // transport or register a machine-wide listener on behalf of a SWF.
    auto local=define(global,"flash.net","LocalConnection","EventDispatcher",localConnection);
    as3rt_set_prop(local,"isSupported",as3rt_boolv(true));
    method(local,"connect",connect);
    method(local,"close",closeConnection);
}
} // namespace bvn
