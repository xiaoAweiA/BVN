// Flash API 兼容层实现（P0 #4）。
// 目标：让原版 SWF 的 AS3 类（title stg_title 等）经 AOT 真实执行（构造器 → addFrameScript → 帧脚本
// stop/dispatchEvent(new Event(Event.COMPLETE))），并把显示对象接入 DisplayList。
#include "flash_api.hpp"
#include "bvn/domain_memory.hpp"
#include "events/event_state.hpp"
#include "display/display_twips.hpp"
#include "media/flash_video.hpp"
#include "mods/mod_assets.hpp"
#include "io/load_profile.hpp"
#include "render/image_read_ahead.hpp"
#include "drawing/flash_drawing.hpp"
#include "display/flash_matrix3d.hpp"
#include "display/flash_transform.hpp"
#include "io/flash_loader_info.hpp"
#include "io/flash_io.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <cstdio>

namespace bvn {

FlashApi* FlashApi::active = nullptr;

static uint64_t hostNoop(uint64_t, int, uint64_t*) { return as3rt_undefined(); }
// Keep propagation flags on the event until the listener returns.
static uint64_t eventStopPropagationHost(uint64_t self, int, uint64_t*) {
    eventState::add(self,eventState::Stop);
    return as3rt_undefined();
}
static uint64_t eventStopImmediateHost(uint64_t self, int, uint64_t*) {
    eventState::add(self,eventState::Stop|eventState::Immediate);
    return as3rt_undefined();
}

#include "events/flash_event_fields.inl"

void initEvent(uint64_t self,int argc,uint64_t* argv,bool bubbles) {
    if (as3rt_tag_of(self)!=7) return;
    as3rt_init_field(self,"type",argc ? argv[0] : as3rt_make_string(""));
    as3rt_init_field(self,"bubbles",as3rt_boolv(argc>=2 ? as3rt_to_bool(argv[1])!=0 : bubbles));
    as3rt_init_field(self,"cancelable",as3rt_boolv(argc>=3 && as3rt_to_bool(argv[2])));
    as3rt_init_field(self,"eventPhase",as3rt_int(2));
    as3rt_init_field(self,"target",as3rt_null());
    as3rt_init_field(self,"currentTarget",as3rt_null());
}
static uint64_t preventDefault(uint64_t self,int,uint64_t*) {
    if (as3rt_to_bool(as3rt_get_prop(self,"cancelable")))
        eventState::add(self,eventState::Canceled);
    return as3rt_undefined();
}
static uint64_t isDefaultPrevented(uint64_t self,int,uint64_t*) {
    return as3rt_boolv(eventState::canceled(self));
}
static uint64_t eventClone(uint64_t self,int,uint64_t*) {
    auto type=as3rt_object_class_name(self);
    if (type!="KeyboardEvent" && type!="MouseEvent" && type!="TimerEvent" &&
        type!="TouchEvent" && type!="ActivityEvent" && type!="FullScreenEvent" && type!="FocusEvent" && type!="NetStatusEvent")
        type="Event";
    auto obj=as3rt_new_object(type);
    as3rt_copy_class_methods(obj,as3rt_class_get(type));
    uint64_t values[]={as3rt_get_prop(self,"type"),as3rt_get_prop(self,"bubbles"),as3rt_get_prop(self,"cancelable")};
    initEvent(obj,3,values,false);
    if (type!="Event") {
        for (const char* key:{"keyCode","charCode","keyLocation","ctrlKey","altKey","shiftKey","controlKey",
                              "commandKey","localX","localY","relatedObject","buttonDown","delta","clickCount",
                              "touchPointID","isPrimaryTouchPoint","sizeX","sizeY","pressure",
                              "activating","fullScreen","interactive","direction","isRelatedObjectInaccessible","info"}) {
            auto value=as3rt_get_own_prop(self,key);
            if (as3rt_tag_of(value)!=5) {
                if (!strcmp(key,"isRelatedObjectInaccessible")) value=as3rt_boolv(false);
                as3rt_init_field(obj,key,value);
            }
        }
    }
    return obj;
}
static uint64_t eventCtorHost(uint64_t self, int argc, uint64_t* argv) {
    initEvent(self,argc,argv,false);
    return as3rt_undefined();
}
static uint64_t keyEventCtorHost(uint64_t self, int argc, uint64_t* argv) {
    initEvent(self,argc,argv,true);
    static constexpr const char* fields[]={"charCode","keyCode","keyLocation","ctrlKey","altKey",
                                           "shiftKey","controlKey","commandKey"};
    for (int i=3;i<11;++i)
        as3rt_set_prop(self,fields[i-3],argc>i ? argv[i] : (i<6?as3rt_int(0):as3rt_boolv(false)));
    return as3rt_undefined();
}
static uint64_t mouseEventCtorHost(uint64_t self, int argc, uint64_t* argv) {
    initEvent(self,argc,argv,true);
    as3rt_init_field(self,"isRelatedObjectInaccessible",as3rt_boolv(false));
    static constexpr const char* fields[]={"localX","localY","relatedObject","ctrlKey","altKey","shiftKey",
                                           "buttonDown","delta","commandKey","controlKey","clickCount"};
    for (int i=3;i<14;++i) {
        auto fallback=i<5 ? as3rt_double(NAN) : i==5 ? as3rt_null() :
                      i==10 || i==13 ? as3rt_int(0) : as3rt_boolv(false);
        as3rt_set_prop(self,fields[i-3],argc>i ? argv[i] : fallback);
    }
    return as3rt_undefined();
}

static uint64_t flashConstructHook(uint64_t clsAtom, int argc, uint64_t* argv) {
    (void)argc; (void)argv;
    if (!FlashApi::active) return 0;
    return FlashApi::active->createSymbolInstance(clsAtom);
}
FlashApi::FlashApi() {
    active = this;
    as3rt_set_construct_hook(&flashConstructHook);
    dl_.soundEvent = [this](const DlNode& n,const RtSoundEvent& e) { playFrameSound(n,e); };
    dl_.onSymbolLink=[this](int movie,int symbol,uint64_t cls) {
        // A child may supply a timeline for a public class from its
        // parent. Never replace a timeline that is already bound.
        classSymbols_.try_emplace(cls,movie,symbol);
    };
}
FlashApi::~FlashApi() { if (active == this) active = nullptr; }

template<bool stop>
static uint64_t unloadContent(uint64_t loader, int, uint64_t*) {
    auto* api = FlashApi::active;
    if (!api) return as3rt_undefined();
    auto cancel = [&](auto& requests) {
        requests.erase(std::remove_if(requests.begin(), requests.end(), [loader](const auto& item) {
            return item.loaderAtom == loader;
        }), requests.end());
    };
    cancelResourceRequest(loader);
    cancel(api->pendingLoads); cancel(api->pendingBitmapLoads); cancel(api->urlLoadErrors);
    auto& dl = api->display();
    uint64_t content = as3rt_get_prop(loader, "content");
    uint64_t info = as3rt_get_prop(loader, "contentLoaderInfo");
    auto root = dl.node(content);
    if (root && root->parentAtom == loader) {
        if (stop) {
            std::vector<uint64_t> stack{content};
            while (!stack.empty()) {
                auto atom = stack.back(); stack.pop_back();
                if (auto n = dl.node(atom)) {
                    dl.stop(atom);
                    stack.insert(stack.end(), n->children.begin(), n->children.end());
                }
            }
        }
        dl.removeChild(loader, content);
    }
    as3rt_set_prop(loader,"content",as3rt_null());
    as3rt_set_prop(loader,"__content",as3rt_null());
    if (as3rt_tag_of(info) == 7) {
        resetLoaderInfo(info);
        if (root) api->dispatch(info,"unload");
    }
    return as3rt_undefined();
}

void FlashApi::noteMissing(const std::string& name) {
    if (std::find(missingApi.begin(), missingApi.end(), name) == missingApi.end()) missingApi.push_back(name);
}

static void bindClassToGlobal(uint64_t globalObj, const std::string& plain, const std::string& pkg, uint64_t cls) {
    if (!globalObj) return;
    as3rt_set_prop(globalObj, plain, cls);
    as3rt_set_prop(globalObj, pkg + ":" + plain, cls);
    as3rt_set_prop(globalObj, pkg + "." + plain, cls);
    as3rt_set_package_class(pkg + "." + plain, cls);   // 包对象树 flash.events.Event
}
static uint64_t hostToString(uint64_t self, int, uint64_t*) {
    // Object.prototype.toString is shared, so call/apply can supply a
    // different receiver. Do not recursively invoke that receiver's method.
    const auto tag=as3rt_tag_of(self);
    if (tag==4 || tag==5 || (tag==7 && self==as3rt_get_global_object()))
        return as3rt_make_string("[object global]");
    auto name=tag==10 ? as3rt_class_qname(self) : as3rt_object_class_name(self);
    auto dot=name.find_last_of(".:");
    if (dot!=std::string::npos) name.erase(0,dot+1);
    return as3rt_make_string((tag==10 ? "[class " : "[object ")+name+"]");
}
static void addClassMethod(uint64_t clsAtom, const std::string& name, uint64_t fnAtom) {
    as3rt_class_add_method(clsAtom, name, fnAtom);
    // 也挂到类对象上（方法引用/静态调用路径）
    as3rt_set_prop((clsAtom & ~0xFull) | 7u, name, fnAtom);
}

namespace {
using TimerAtom = uint64_t;
constexpr const char* kDelay = "__timerDelay";
constexpr const char* kRepeat = "__timerRepeat";
constexpr const char* kCount = "__timerCount";
constexpr const char* kRunning = "__timerRunning";

TimerAtom timerArgumentError() {
    as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
    return as3rt_undefined();
}
int32_t timerInt(double n) {
    if (!std::isfinite(n)) return 0;
    auto r=std::fmod(std::trunc(n),4294967296.);
    if (r>=2147483648.) r-=4294967296.;
    if (r< -2147483648.) r+=4294967296.;
    return int32_t(r);
}
bool validDelay(double delay) {
    if (std::isfinite(delay) && delay>=0.) return true;
    as3rt_raise_error("RangeError","Error #2066: The Timer delay specified is out of range.");
    return false;
}
double timerDelay(double delay) {
    // AIR keeps the public Number and schedules with a millisecond counter.
    return std::fmod(std::trunc(delay),4294967296.);
}
int timerCount(TimerAtom self) { return timerInt(as3rt_to_number(as3rt_get_own_prop(self,kCount))); }
int timerRepeat(TimerAtom self) { return timerInt(as3rt_to_number(as3rt_get_own_prop(self,kRepeat))); }
bool timerRunning(TimerAtom self) { return as3rt_to_bool(as3rt_get_own_prop(self,kRunning)); }
double timerPeriod(TimerAtom self) { return timerDelay(as3rt_to_number(as3rt_get_own_prop(self,kDelay))); }
bool timerDone(TimerAtom self) {
    int repeat=timerRepeat(self);
    return repeat!=0 && timerCount(self)>=repeat;
}

template<class Predicate>
void cancelTimers(FlashApi& api, Predicate matches) {
    auto& q=api.timers;
    if (api.dispatchingTimers) {
        // During callbacks the original indices must survive cancellation.
        for (auto& t:q) if (matches(t)) t={};
    } else {
        q.erase(std::remove_if(q.begin(),q.end(),matches),q.end());
    }
}
TimerAtom stopTimer(TimerAtom self,int argc,TimerAtom*) {
    if (argc) return timerArgumentError();
    if (auto* api=FlashApi::active)
        cancelTimers(*api,[self](const auto& t){return t.timerAtom==self;});
    as3rt_set_prop(self,kRunning,as3rt_boolv(false));
    return as3rt_undefined();
}
TimerAtom startTimer(TimerAtom self,int argc,TimerAtom*) {
    if (argc) return timerArgumentError();
    auto* api=FlashApi::active;
    if (api && !timerRunning(self)) {
        const double period=timerPeriod(self);
        api->timers.push_back({0,api->nowMs()+period,0,{},self,period,true,
                               as3rt_domain_current(),api->tickCount});
        as3rt_set_prop(self,kRunning,as3rt_boolv(true));
    }
    return as3rt_undefined();
}
TimerAtom resetTimer(TimerAtom self,int argc,TimerAtom*) {
    if (argc) return timerArgumentError();
    stopTimer(self,0,nullptr);
    as3rt_set_prop(self,kCount,as3rt_int(0));
    return as3rt_undefined();
}
TimerAtom timerCtor(TimerAtom self,int argc,TimerAtom* v) {
    if (argc<1 || argc>2) return timerArgumentError();
    double delay=as3rt_to_number(v[0]);
    if (!validDelay(delay)) return as3rt_undefined();
    as3rt_set_prop(self,kDelay,as3rt_double(delay));
    as3rt_set_prop(self,kRepeat,as3rt_int(argc>1?timerInt(as3rt_to_number(v[1])):0));
    as3rt_set_prop(self,kCount,as3rt_int(0));
    as3rt_set_prop(self,kRunning,as3rt_boolv(false));
    return as3rt_undefined();
}
TimerAtom timerSetDelay(TimerAtom self,int argc,TimerAtom* v) {
    double delay=argc?as3rt_to_number(v[0]):0;
    if (!validDelay(delay)) return as3rt_undefined();
    bool running=timerRunning(self);
    if (running) stopTimer(self,0,nullptr);
    as3rt_set_prop(self,kDelay,as3rt_double(delay));
    if (running) startTimer(self,0,nullptr);
    return as3rt_undefined();
}
TimerAtom timerSetRepeat(TimerAtom self,int argc,TimerAtom* v) {
    auto repeat=argc?timerInt(as3rt_to_number(v[0])):0;
    as3rt_set_prop(self,kRepeat,as3rt_int(repeat));
    if (timerRunning(self) && timerDone(self)) stopTimer(self,0,nullptr);
    return as3rt_undefined();
}
TimerAtom timerReadOnly(TimerAtom,int,TimerAtom*) {
    as3rt_raise_error("ReferenceError","Error #1074: Illegal write to read-only property on flash.utils.Timer.");
    return as3rt_undefined();
}
TimerAtom timerEventString(TimerAtom self,int,TimerAtom*) {
    return eventText(self,"TimerEvent");
}
void installTimerClasses() {
    auto event=as3rt_class_get("TimerEvent");
    as3rt_set_prop(event,"TIMER",as3rt_make_string("timer"));
    as3rt_set_prop(event,"TIMER_COMPLETE",as3rt_make_string("timerComplete"));
    as3rt_class_set_ctor(event,as3rt_make_host_function("TimerEvent",+[](TimerAtom s,int argc,TimerAtom* v){
        return argc<1 || argc>3 ? timerArgumentError() : eventCtorHost(s,argc,v);
    }));
    as3rt_class_add_method(event,"toString",as3rt_make_host_function("toString",timerEventString));
    as3rt_class_add_method(event,"updateAfterEvent",as3rt_make_host_function("updateAfterEvent",updateAfterEvent));
    auto timer=as3rt_class_get("Timer");
    as3rt_class_set_ctor(timer,as3rt_make_host_function("Timer",timerCtor));
    as3rt_class_add_method(timer,"start",as3rt_make_host_function("start",startTimer));
    as3rt_class_add_method(timer,"stop",as3rt_make_host_function("stop",stopTimer));
    as3rt_class_add_method(timer,"reset",as3rt_make_host_function("reset",resetTimer));
    using Method=TimerAtom(*)(TimerAtom,int,TimerAtom*);
    auto bind=[&](const char* field,Method read,Method write){
        as3rt_class_add_getter(timer,field,as3rt_make_host_function(field,read));
        as3rt_class_add_setter(timer,field,as3rt_make_host_function(field,write));
    };
    bind("delay",[](TimerAtom s,int,TimerAtom*){return as3rt_get_own_prop(s,kDelay);},timerSetDelay);
    bind("repeatCount",[](TimerAtom s,int,TimerAtom*){return as3rt_get_own_prop(s,kRepeat);},timerSetRepeat);
    bind("currentCount",[](TimerAtom s,int,TimerAtom*){return as3rt_get_own_prop(s,kCount);},timerReadOnly);
    bind("running",[](TimerAtom s,int,TimerAtom*){return as3rt_get_own_prop(s,kRunning);},timerReadOnly);
}
} // namespace
#include "flash_constants.inl"

void FlashApi::installGlobalClasses(uint64_t globalObj) {
    if (installed_) return;
    installed_ = true;

    // ---- Event 类（静态常量 + 构造器 + 实例方法） ----
    {
        // Subclasses (including TimerEvent) already point at the system
        // class atoms created at VM startup. Install traits on those atoms.
        uint64_t ev = as3rt_domain_get_definition(0,"Event");
        auto strings=[](uint64_t cls,std::initializer_list<std::pair<const char*,const char*>> fields) {
            for (auto [name,text]:fields) {
                as3rt_set_prop(cls,name,as3rt_make_string(text));
                as3rt_class_read_only(cls,name);
            }
        };
        strings(ev,{
            {"ACTIVATE","activate"},{"ADDED","added"},{"ADDED_TO_STAGE","addedToStage"},{"CANCEL","cancel"},
            {"CHANGE","change"},{"CHANNEL_MESSAGE","channelMessage"},{"CHANNEL_STATE","channelState"},
            {"CLEAR","clear"},{"CLOSE","close"},{"CLOSING","closing"},{"COMPLETE","complete"},
            {"CONNECT","connect"},{"CONTEXT3D_CREATE","context3DCreate"},{"COPY","copy"},{"CUT","cut"},
            {"DEACTIVATE","deactivate"},{"DISPLAYING","displaying"},{"ENTER_FRAME","enterFrame"},
            {"EXITING","exiting"},{"EXIT_FRAME","exitFrame"},{"FRAME_CONSTRUCTED","frameConstructed"},
            {"FRAME_LABEL","frameLabel"},{"FULLSCREEN","fullScreen"},
            {"HTML_BOUNDS_CHANGE","htmlBoundsChange"},{"HTML_DOM_INITIALIZE","htmlDOMInitialize"},
            {"HTML_RENDER","htmlRender"},{"ID3","id3"},{"INIT","init"},{"LOCATION_CHANGE","locationChange"},
            {"MOUSE_LEAVE","mouseLeave"},{"NETWORK_CHANGE","networkChange"},{"OPEN","open"},{"PASTE","paste"},
            {"PREPARING","preparing"},{"REMOVED","removed"},{"REMOVED_FROM_STAGE","removedFromStage"},
            {"RENDER","render"},{"RESIZE","resize"},{"SCROLL","scroll"},{"SELECT","select"},
            {"SELECT_ALL","selectAll"},{"SOUND_COMPLETE","soundComplete"},
            {"STANDARD_ERROR_CLOSE","standardErrorClose"},{"STANDARD_INPUT_CLOSE","standardInputClose"},
            {"STANDARD_OUTPUT_CLOSE","standardOutputClose"},{"SUSPEND","suspend"},
            {"TAB_CHILDREN_CHANGE","tabChildrenChange"},{"TAB_ENABLED_CHANGE","tabEnabledChange"},
            {"TAB_INDEX_CHANGE","tabIndexChange"},{"TEXTURE_READY","textureReady"},
            {"TEXT_INTERACTION_MODE_CHANGE","textInteractionModeChange"},{"UNLOAD","unload"},
            {"USER_IDLE","userIdle"},{"USER_PRESENT","userPresent"},{"VIDEO_FRAME","videoFrame"},
            {"WORKER_STATE","workerState"},{"CLICK","click"},{"DOUBLE_CLICK","doubleClick"},
            {"MOUSE_DOWN","mouseDown"},{"MOUSE_MOVE","mouseMove"},{"MOUSE_OUT","mouseOut"},
            {"MOUSE_OVER","mouseOver"},{"MOUSE_UP","mouseUp"},{"KEY_DOWN","keyDown"},{"KEY_UP","keyUp"}});
        as3rt_class_set_ctor(ev, as3rt_make_host_function("EventCtor", eventCtorHost));
        as3rt_class_add_method(ev,"toString",as3rt_make_host_function("Event.toString",
            +[](uint64_t self,int,uint64_t*) { return eventText(self,"Event"); }));
        as3rt_class_add_method(as3rt_class_get("EventDispatcher"),"toString",
            as3rt_make_host_function("EventDispatcher.toString",hostToString));
        addClassMethod(ev, "stopPropagation", as3rt_make_host_function("stopPropagation", eventStopPropagationHost));
        addClassMethod(ev, "stopImmediatePropagation", as3rt_make_host_function("stopImmediatePropagation", eventStopImmediateHost));
        addClassMethod(ev,"preventDefault",as3rt_make_host_function("preventDefault",preventDefault));
        addClassMethod(ev,"isDefaultPrevented",as3rt_make_host_function("isDefaultPrevented",isDefaultPrevented));
        addClassMethod(ev,"clone",as3rt_make_host_function("clone",eventClone));
        addClassMethod(ev,"hasOwnProperty",as3rt_make_host_function("hasOwnProperty",as3rt_call_has_own));

        uint64_t me = as3rt_domain_get_definition(0,"MouseEvent");
        strings(me,{
            {"CLICK","click"},{"CONTEXT_MENU","contextMenu"},{"DOUBLE_CLICK","doubleClick"},
            {"MIDDLE_CLICK","middleClick"},{"MIDDLE_MOUSE_DOWN","middleMouseDown"},
            {"MIDDLE_MOUSE_UP","middleMouseUp"},{"MOUSE_DOWN","mouseDown"},{"MOUSE_MOVE","mouseMove"},
            {"MOUSE_OUT","mouseOut"},{"MOUSE_OVER","mouseOver"},{"MOUSE_UP","mouseUp"},
            {"MOUSE_WHEEL","mouseWheel"},{"RELEASE_OUTSIDE","releaseOutside"},{"RIGHT_CLICK","rightClick"},
            {"RIGHT_MOUSE_DOWN","rightMouseDown"},{"RIGHT_MOUSE_UP","rightMouseUp"},{"ROLL_OUT","rollOut"},
            {"ROLL_OVER","rollOver"}});
        as3rt_class_set_ctor(me, as3rt_make_host_function("MouseEventCtor", mouseEventCtorHost));

        uint64_t ke = as3rt_domain_get_definition(0,"KeyboardEvent");
        strings(ke,{{"KEY_DOWN","keyDown"},{"KEY_UP","keyUp"}});
        as3rt_class_set_ctor(ke, as3rt_make_host_function("KeyboardEventCtor", keyEventCtorHost));
        // 全局对象 & 包树绑定（findpropstrict/getproperty 用 qname 字符串 "flash.events:Event"）
        uint64_t g = globalObj ? globalObj : as3rt_get_global_object();
        bindClassToGlobal(g, "Event", "flash.events", ev);
        bindClassToGlobal(g, "MouseEvent", "flash.events", me);
        bindClassToGlobal(g, "KeyboardEvent", "flash.events", ke);
    }

    // ---- 其它内建类：Dictionary/ByteArray/ApplicationDomain/Loader/LoaderInfo/TextField/Sprite/MovieClip/SimpleButton/XML/TweenLite ----
    {
        uint64_t g = globalObj ? globalObj : as3rt_get_global_object();
        auto cls = [&](const char* name) { uint64_t c = as3rt_class_get(name); return c; };
        auto bindClass = [&](const char* plain, const char* pkg, uint64_t c) { bindClassToGlobal(g, plain, pkg, c); };

        uint64_t dict = cls("Dictionary");
        if (dict) {
            as3rt_class_set_ctor(dict, as3rt_make_host_function("DictionaryCtor", dictionaryCtorHost));
            addClassMethod(dict, "setProperty", as3rt_make_host_function("dictSet", dictSetHost));
            addClassMethod(dict, "getProperty", as3rt_make_host_function("dictGet", dictGetHost));
            bindClass("Dictionary", "flash.utils", dict);
        }
        uint64_t ba = cls("ByteArray");
        if (ba) {
            as3rt_class_set_ctor(ba, as3rt_make_host_function("ByteArrayCtor", byteArrayCtorHost));
            struct BM { const char* n; uint64_t (*f)(uint64_t, int, uint64_t*); };
            static const BM bm[] = {
                {"writeBytes", byteArrayWriteBytes}, {"readBytes", byteArrayReadBytes},
                {"writeMultiByte", byteArrayWriteMultiByte}, {"readMultiByte", byteArrayReadMultiByte},
                {"writeUTF", byteArrayWriteUTF}, {"writeUTFBytes", byteArrayWriteUTFBytes},
                {"readUTF", byteArrayReadUTF}, {"writeInt", byteArrayWriteInt}, {"readInt", byteArrayReadInt},
                {"writeShort", byteArrayWriteShort}, {"readShort", byteArrayReadShort}, {"writeByte", byteArrayWriteByte},
                {"readByte", byteArrayReadByte}, {"readUTFBytes", byteArrayReadUTFBytes}, {"clear", byteArrayClear},
                {"readUnsignedByte", byteArrayReadUnsignedByte}, {"readUnsignedShort", byteArrayReadUnsignedShort},
                {"readUnsignedInt", byteArrayReadUnsignedInt}, {"writeUnsignedInt", byteArrayWriteInt},
                {"readBoolean", byteArrayReadBoolean}, {"writeBoolean", byteArrayWriteBoolean},
                {"readFloat", byteArrayReadFloat}, {"writeFloat", byteArrayWriteFloat},
                {"readDouble", byteArrayReadDouble}, {"writeDouble", byteArrayWriteDouble},
                {"toString", byteArrayToString}, {"compress", byteArrayCompress},
                {"deflate", byteArrayDeflate}, {"inflate", byteArrayInflate},
                {"uncompress", byteArrayUncompress},
            };
            for (auto& b : bm) addClassMethod(ba, b.n, as3rt_make_host_function(b.n, b.f));
            as3rt_set_prop(ba, "defaultObjectEncoding", as3rt_int(3));
            bindClass("ByteArray", "flash.utils", ba);
            installObjectStreams(g,ba);
            // ByteArray 的 length、position、endian 和数字索引由原生存储统一维护。
        }
        auto endian=cls("Endian");
        as3rt_set_prop(endian,"BIG_ENDIAN",as3rt_make_string("bigEndian"));
        as3rt_set_prop(endian,"LITTLE_ENDIAN",as3rt_make_string("littleEndian"));
        for (auto name:{"Endian","Proxy","IDataInput","IDataOutput"})
            bindClass(name,"flash.utils",cls(name));
        for (auto name:{"Accessibility","AccessibilityProperties","AccessibilityImplementation"})
            bindClass(name,"flash.accessibility",cls(name));
        bindClass("IBitmapDrawable","flash.display",cls("IBitmapDrawable"));
        bindClass("IEventDispatcher","flash.events",cls("IEventDispatcher"));
        for (auto name:{"IDataInput","IDataOutput","IBitmapDrawable","IEventDispatcher"}) {
            as3rt_set_class_attributes(cls(name),5,0x16);
            as3rt_class_set_ctor(cls(name),as3rt_make_host_function("interface",+[](uint64_t,int,uint64_t*) {
                as3rt_raise_error("VerifyError","Error #1001: The method is not implemented.");
                return as3rt_undefined();
            }));
        }
        auto access=cls("Accessibility");
        as3rt_set_prop(access,"active",as3rt_boolv(false));
        as3rt_class_set_ctor(access,as3rt_make_host_function("Accessibility",+[](uint64_t,int,uint64_t*) {
            as3rt_raise_error("ArgumentError","Error #2012: Accessibility class cannot be instantiated.");
            return as3rt_undefined();
        }));
        as3rt_class_set_ctor(cls("AccessibilityProperties"),as3rt_make_host_function("AccessibilityProperties",
            +[](uint64_t self,int,uint64_t*) {
                for (auto k:{"name","description","shortcut"}) as3rt_set_prop(self,k,as3rt_make_string(""));
                for (auto k:{"silent","forceSimple","noAutoLabeling"}) as3rt_set_prop(self,k,as3rt_boolv(false));
                return as3rt_undefined();
            }));
        uint64_t ad = cls("ApplicationDomain");
        if (ad) {
            as3rt_class_set_ctor(ad, as3rt_make_host_function("ApplicationDomainCtor", applicationDomainCtorHost));
            addClassMethod(ad, "getDefinition", as3rt_make_host_function("adGetDefinition", appDomainGetDefinitionHost));
            addClassMethod(ad, "hasDefinition", as3rt_make_host_function("adHasDefinition", appDomainHasDefinitionHost));
            installDomainMemory(ad);
            bindClass("ApplicationDomain", "flash.system", ad);
            // AIR creates a fresh wrapper for each read. The underlying domain
            // belongs to the currently executing method, including closures.
            as3rt_class_add_getter(ad,"currentDomain",as3rt_make_host_function("currentDomain",+[](uint64_t,int,uint64_t*) {
                auto obj=as3rt_new_object("ApplicationDomain");
                as3rt_copy_class_methods(obj,as3rt_class_get("flash.system:ApplicationDomain"));
                as3rt_set_prop(obj,"__domainId",as3rt_int(as3rt_domain_current()));
                return obj;
            }));
            as3rt_class_add_getter(ad,"parentDomain",as3rt_make_host_function("parentDomain",+[](uint64_t self,int,uint64_t*) {
                int id=int(as3rt_to_number(as3rt_get_own_prop(self,"__domainId")));
                auto pid=as3rt_domain_parent(id);
                if (pid<0) return as3rt_null();
                auto obj=as3rt_new_object("ApplicationDomain");
                as3rt_copy_class_methods(obj,as3rt_class_get("flash.system:ApplicationDomain"));
                as3rt_set_prop(obj,"__domainId",as3rt_int(pid));
                if (!as3rt_domain_initialized(id)) as3rt_set_prop(obj,"__pendingDomain",as3rt_boolv(true));
                return obj;
            }));
        }
        uint64_t ld = cls("Loader");
        if (ld) {
            as3rt_class_set_ctor(ld, as3rt_make_host_function("LoaderCtor", loaderCtorHost));
            addClassMethod(ld, "loadBytes", as3rt_make_host_function("loadBytes", loaderLoadBytesHost));
            addClassMethod(ld, "load", as3rt_make_host_function("load", loaderLoadHost));
            addClassMethod(ld, "unload", as3rt_make_host_function("unload", unloadContent<false>));
            addClassMethod(ld, "unloadAndStop", as3rt_make_host_function("unloadAndStop", unloadContent<true>));
            as3rt_class_add_getter(ld, "numChildren", as3rt_make_host_function("numChildren", DisplayList::hostNumChildren));
            as3rt_class_add_getter(ld, "width", as3rt_make_host_function("width", DisplayList::hostGetWidth));
            as3rt_class_add_getter(ld, "height", as3rt_make_host_function("height", DisplayList::hostGetHeight));
            as3rt_class_add_setter(ld, "width", as3rt_make_host_function("setWidth", DisplayList::hostSetWidth));
            as3rt_class_add_setter(ld, "height", as3rt_make_host_function("setHeight", DisplayList::hostSetHeight));
            bindClass("Loader", "flash.display", ld);
        }
        uint64_t li = cls("LoaderInfo");
        if (li) {
            addClassMethod(li, "get applicationDomain", as3rt_make_host_function("liGetAppDomain", loaderInfoGetAppDomainHost));
            addClassMethod(li, "getAppDomain", as3rt_make_host_function("liGetAppDomain2", loaderInfoGetAppDomainHost));
            bindClass("LoaderInfo", "flash.display", li);
        }
        uint64_t lc = cls("LoaderContext");
        if (lc) {
            as3rt_class_set_ctor(lc, as3rt_make_host_function("LoaderContextCtor", loaderContextCtorHost));
            bindClass("LoaderContext", "flash.system", lc);
        }
        if (auto morph=cls("MorphShape")) {
            as3rt_set_class_attributes(morph,3,0x16);
            bindClass("MorphShape","flash.display",morph);
        }
        if (auto fixedText=cls("StaticText")) {
            as3rt_set_class_attributes(fixedText,3,0x16);
            bindClass("StaticText","flash.text",fixedText);
        }
        uint64_t tfc = cls("TextField");
        if (tfc) {
            as3rt_class_set_ctor(tfc, as3rt_make_host_function("TextFieldCtor", textFieldCtorHost));
            bindClass("TextField", "flash.text", tfc);
        }
        uint64_t sbc = cls("SimpleButton");
        if (sbc) {
            as3rt_class_set_ctor(sbc, as3rt_make_host_function("SimpleButtonCtor", simpleButtonCtorHost));
            bindClass("SimpleButton", "flash.display", sbc);
        }
        uint64_t spc = cls("Sprite");
        if (spc) {
            // The native Sprite itself is sealed. MovieClip and authored
            // subclasses use their own instance flags, even in child domains.
            as3rt_set_class_attributes(spc,1,0x16);
            as3rt_class_set_ctor(spc, as3rt_make_host_function("SpriteCtor", spriteCtorHost));
            // DisplayObject 基础几何属性：Sprite/MovieClip 继承链均可读取 width/height（避免 GameCamera 取 stageSize 得 NaN）
            as3rt_class_add_getter(spc, "width", as3rt_make_host_function("doWidth", DisplayList::hostGetWidth));
            as3rt_class_add_getter(spc, "height", as3rt_make_host_function("doHeight", DisplayList::hostGetHeight));
            as3rt_class_add_setter(spc, "width", as3rt_make_host_function("setWidth", DisplayList::hostSetWidth));
            as3rt_class_add_setter(spc, "height", as3rt_make_host_function("setHeight", DisplayList::hostSetHeight));
            // AS3 里 numChildren 是只读 getter：原版 MapMain.initFloor / normalizeLayer 等直接当属性读
            as3rt_class_add_getter(spc, "numChildren", as3rt_make_host_function("doNumChildren", DisplayList::hostNumChildren,true));
            as3rt_class_add_getter(spc, "transform", as3rt_make_host_function("doTransform", DisplayList::hostGetTransform));
            as3rt_class_add_method(spc, "getBounds", as3rt_make_host_function("doGetBounds", DisplayList::hostGetBounds));
            as3rt_class_add_method(spc, "getRect", as3rt_make_host_function("doGetRect", DisplayList::hostGetRect));
            bindClass("Sprite", "flash.display", spc);
        }
        uint64_t mc = cls("MovieClip");
        if (mc) {
            as3rt_class_set_ctor(mc, as3rt_make_host_function("MovieClipCtor", movieClipCtorHost));
            // 帧属性 getter（动态读 DisplayList 节点；类链 getter 查找兜底使 AOT 子类实例也可用）
            as3rt_class_add_getter(mc, "currentFrame", as3rt_make_host_function("mcCurrentFrame", DisplayList::hostGetCurrentFrame));
            as3rt_class_add_getter(mc, "totalFrames", as3rt_make_host_function("mcTotalFrames", DisplayList::hostGetTotalFrames));
            as3rt_class_add_getter(mc, "currentFrameLabel", as3rt_make_host_function("mcCurrentFrameLabel", DisplayList::hostGetCurrentFrameLabel));
            auto labels=as3rt_make_host_function("mcCurrentLabels",DisplayList::hostGetCurrentLabels);
            as3rt_class_add_getter(mc,"currentLabels",labels);
            as3rt_set_label_query(labels,[](uint64_t atom,const std::string& name) {
                return as3rt_boolv(DisplayList::hasCurrentLabel(atom,name));
            });
            as3rt_class_add_getter(mc,"currentScene",as3rt_make_host_function("mcCurrentScene",DisplayList::hostGetCurrentScene));
            as3rt_class_add_getter(mc,"scenes",as3rt_make_host_function("mcScenes",DisplayList::hostGetScenes));
            as3rt_class_add_method(mc,"nextScene",as3rt_make_host_function("mcNextScene",DisplayList::hostNextScene));
            as3rt_class_add_method(mc,"prevScene",as3rt_make_host_function("mcPrevScene",DisplayList::hostPrevScene));
            for (auto* name:{"Scene","FrameLabel"}) if (auto type=cls(name)) {
                bindClass(name,"flash.display",type);
                as3rt_class_set_ctor(type,as3rt_make_host_function(name,+[](uint64_t self,int argc,uint64_t* v) {
                    bool scene=as3rt_object_class_name(self)=="Scene";
                    if (argc) as3rt_set_prop(self,"name",v[0]);
                    if (argc>1) as3rt_set_prop(self,scene?"labels":"frame",v[1]);
                    if (argc>2 && scene) as3rt_set_prop(self,"numFrames",v[2]);
                    return as3rt_undefined();
                }));
            }
            as3rt_class_add_getter(mc, "currentLabel", as3rt_make_host_function("mcCurrentLabel", DisplayList::hostGetCurrentLabel));
            as3rt_class_add_getter(mc, "framesLoaded", as3rt_make_host_function("mcFramesLoaded", DisplayList::hostGetFramesLoaded));
            as3rt_class_add_getter(mc, "isPlaying", as3rt_make_host_function("mcIsPlaying", +[](uint64_t self, int, uint64_t*) {
                auto* n = active ? active->display().node(self) : nullptr;
                return as3rt_boolv(n && n->explicitPlay && n->playing && n->timeline && n->timeline->frameCount() > 1);
            }));
            as3rt_class_add_method(mc, "nextFrame", as3rt_make_host_function("mcNextFrame", DisplayList::hostNextFrame));
            as3rt_class_add_method(mc, "prevFrame", as3rt_make_host_function("mcPrevFrame", DisplayList::hostPrevFrame));
            bindClass("MovieClip", "flash.display", mc);
        }
        uint64_t xm = cls("XML");
        if (xm) {
            as3rt_class_set_ctor(xm, as3rt_make_host_function("XMLCtor", xmlCtorHost));
            bindClass("XML", "XML", xm);   // 顶层命名空间：直接 global["XML"] 已绑定
        }
        uint64_t xl = cls("XMLList");
        if (xl) bindClassToGlobal(g, "XMLList", "XMLList", xl);
        // Stage 构造（测试/initStage 自行创建，host 防止 new Stage() 时未注册）
        uint64_t stc = cls("Stage");
        if (stc) {
            as3rt_class_set_ctor(stc, as3rt_make_host_function("StageCtor", hostNoop));
            as3rt_set_class_attributes(stc,1,0x16);
            // The host creates the Stage before the global classes are installed.
            if (stage() && !as3rt_is_sealed(stage())) as3rt_copy_class_methods(stage(),stc);
        }
        auto shape = cls("Shape");
        as3rt_class_set_ctor(shape, as3rt_make_host_function("Shape", simpleButtonCtorHost));
        bindClass("Shape", "flash.display", shape);
        installBitmapClasses();
        bindClass("Video","flash.media",installVideoClass());
        bindClass("Bitmap", "flash.display", cls("Bitmap"));
        bindClass("BitmapData", "flash.display", cls("BitmapData"));
        // TweenLite（com.greensock）
        uint64_t tw = as3rt_define_class("com.greensock:TweenLite", "Object", {});
        as3rt_set_prop(tw, "to", as3rt_make_host_function("TweenLiteTo", tweenLiteToHost));
        as3rt_set_prop(g, "com.greensock:TweenLite", tw);
        as3rt_set_package_class("com.greensock.TweenLite", tw);
        // 通用 Object 方法：hasOwnProperty / toString
        uint64_t objC = cls("Object");
        if (objC) {
            addClassMethod(objC, "toString", as3rt_make_host_function("toString", hostToString));
            addClassMethod(objC, "hasOwnProperty", as3rt_make_host_function("hasOwnProperty", as3rt_call_has_own));
            addClassMethod(objC, "propertyIsEnumerable", as3rt_make_host_function("propertyIsEnumerable",as3rt_call_is_enumerable));
            addClassMethod(objC, "setPropertyIsEnumerable", as3rt_make_host_function("setPropertyIsEnumerable",as3rt_call_set_enumerable));
        }
    }

    // ---- 全局函数：trace / getTimer / setTimeout / describeType / setInterval ----
    flashApiInstallExtras(globalObj ? globalObj : as3rt_get_global_object());
    flashApiInstallMatrix3D(globalObj ? globalObj : as3rt_get_global_object());
    flashApiInstallTransform(globalObj ? globalObj : as3rt_get_global_object());
    installLoaderInfoClasses(globalObj ? globalObj : as3rt_get_global_object());
    installDrawingClasses(globalObj ? globalObj : as3rt_get_global_object());
    installTimerClasses();
    installPlatformClasses(globalObj ? globalObj : as3rt_get_global_object());
    installEventFields(as3rt_class_get("Event"),as3rt_class_get("KeyboardEvent"),
                       as3rt_class_get("MouseEvent"),as3rt_class_get("TouchEvent"));
    as3rt_class_add_method(as3rt_class_get("Stage"),"invalidate",as3rt_make_host_function("invalidate",invalidateStage));
    flashApiInstallGlobals(globalObj ? globalObj : as3rt_get_global_object());
    installLiteralClasses(globalObj ? globalObj : as3rt_get_global_object());
    as3rt_class_add_method(as3rt_class_get("ContextMenuEvent"),"toString",
        as3rt_make_host_function("toString",+[](uint64_t self,int,uint64_t*) {
            return eventText(self,"ContextMenuEvent",{"mouseTarget","contextMenuOwner"});
        }));
    as3rt_class_add_method(as3rt_class_get("IMEEvent"),"toString",
        as3rt_make_host_function("toString",+[](uint64_t self,int,uint64_t*) {
            return eventText(self,"IMEEvent",{"text","imeClient"});
        }));
    as3rt_set_prop(as3rt_class_get("Event"),"BROWSER_ZOOM_CHANGE",as3rt_make_string("browserZoomChange"));
    if (as3rt_air_major()>=51) {
        as3rt_set_prop(as3rt_class_get("DataEvent"),"WEBVIEW_MESSAGE",as3rt_make_string("webViewMessage"));
        as3rt_set_prop(as3rt_class_get("MouseEvent"),"MOUSE_WHEEL_HORIZONTAL",as3rt_make_string("mouseWheelHorizontal"));
        as3rt_set_prop(as3rt_class_get("SecurityErrorEvent"),"CERTIFICATE_ERROR",as3rt_make_string("certificateError"));
        auto keyboard=as3rt_class_get("Keyboard");
        as3rt_set_prop(keyboard,"F24",as3rt_pack(2,135));
        as3rt_set_prop(keyboard,"FUNCTION",as3rt_pack(2,14));
        as3rt_set_prop(keyboard,"KEYNAME_PLAYPAUSE",as3rt_make_string("PlayPause"));
    }
}

// ---- 全局函数 host ----
uint64_t FlashApi::traceHost(uint64_t, int argc, uint64_t* argv) {
    std::string s;
    for (int i = 0; i < argc; i++) { if (i) s += " "; s += as3rt_to_string(argv[i]); }
    if (active) active->callLog.push_back("trace: " + s);
    return as3rt_undefined();
}
double FlashApi::nowMs() const {
    if (!clockMs) return elapsedMs;
    const double t = clockMs();
    return std::isfinite(t) ? std::max(t, elapsedMs) : elapsedMs;
}
uint64_t FlashApi::getTimerHost(uint64_t, int, uint64_t*) {
    if (!active) return as3rt_int(0);
    auto t=active->replayClockMs>=0 ? active->replayClockMs : int64_t(active->nowMs()+1e-7);
    return as3rt_int(t & 0x7fffffff);
}
static uint64_t scheduleCallback(int argc,uint64_t* argv,bool repeat) {
    auto* api=FlashApi::active;
    if (!api) return as3rt_int(0);
    if (argc<2) return timerArgumentError();
    auto kind=as3rt_tag_of(argv[0]);
    if (kind!=8 && kind!=4 && kind!=5) {
        as3rt_raise_error("TypeError","Error #1034: Type Coercion failed. Expected Function.");
        return as3rt_undefined();
    }
    auto delay=as3rt_to_number(argv[1]);
    if (!validDelay(delay)) return as3rt_undefined();
    // setTimeout and setInterval use one public ID sequence. A Timer object
    // can only be stopped or reset through the object itself.
    auto id=api->nextTimerId++;
    if (!api->nextTimerId) ++api->nextTimerId;
    auto period=timerDelay(delay);
    api->timers.push_back({id,api->nowMs()+period,argv[0],{argv+2,argv+argc},0,period,repeat,
                           as3rt_domain_current(),api->tickCount});
    return as3rt_pack(2,id);
}
uint64_t FlashApi::setTimeoutHost(uint64_t,int argc,uint64_t* argv) {
    return scheduleCallback(argc,argv,false);
}
uint64_t FlashApi::setIntervalHost(uint64_t,int argc,uint64_t* argv) {
    return scheduleCallback(argc,argv,true);
}
uint64_t FlashApi::clearTimeoutHost(uint64_t,int argc,uint64_t* argv) {
    if (argc!=1) return timerArgumentError();
    if (active) {
        auto id=uint32_t(timerInt(as3rt_to_number(argv[0])));
        if (id) cancelTimers(*active,[id](const auto& t){return !t.timerAtom && t.id==id;});
    }
    return as3rt_undefined();
}
// AIR checks long delays only on frame pulses. The idle cutoff follows the
// current stage rate even for timers started before a rate change.
static double timerLimitMs(const FlashApi& api,FlashApi::TimerPulse phase) {
    return phase==FlashApi::TimerPulse::Idle ? 1000.0/api.frameRate() :
        std::numeric_limits<double>::infinity();
}
double FlashApi::nextTimerDelayMs(TimerPulse phase) const {
    const double limit=timerLimitMs(*this,phase);
    double due=std::numeric_limits<double>::infinity();
    for (const auto& t:timers)
        if ((t.timerAtom || t.fn) && t.delayMs<=limit) due=std::min(due,t.dueMs);
    return due-nowMs();
}
void FlashApi::cancelDomainTimers(int domain,int since) {
    if (domain<=0) return;
    cancelTimers(*this,[&](const TimerEntry& entry) {
        if (entry.ownerDomain!=domain || entry.startTick<since) return false;
        if (entry.timerAtom) as3rt_set_prop(entry.timerAtom,kRunning,as3rt_boolv(false));
        return true;
    });
}
void FlashApi::pumpTimers(TimerPulse phase) {
    if (dispatchingTimers || timers.empty()) return;
    const double limit=timerLimitMs(*this,phase);
    struct Pulse {
        FlashApi& api;
        ~Pulse() {
            auto& q=api.timers;
            q.erase(std::remove_if(q.begin(),q.end(),[](auto& t){return !t.timerAtom && !t.fn;}),q.end());
            api.dispatchingTimers=false;
        }
    } pulse{*this};
    dispatchingTimers=true;
    // AIR processes due entries in registration order. A callback can cancel
    // later entries or append new ones, which wait for the following pulse.
    const double now=nowMs();
    // A fixed-step replay has no idle pulses between its ideal frame
    // boundaries. Retain the original deadline on that synthetic clock.
    auto deadline=[&](double due,double interval) {
        if (clockMs) return now+interval;
        auto missed=std::floor(std::max(0.,now+1e-7-due)/interval);
        return due+interval*(1.+missed);
    };
    const size_t count=timers.size();
    for (size_t i=0;i<count;++i) {
        if (timers[i].delayMs>limit || timers[i].dueMs>now+1e-7) continue;
        if (auto self=timers[i].timerAtom) {
            auto next=uint32_t(timerCount(self))+1u;
            as3rt_set_prop(self,kCount,as3rt_int(int32_t(next)));
            timers[i].dueMs=deadline(timers[i].dueMs,std::max(1.,timers[i].delayMs));
            dispatch(self,"timer");
            // A final TIMER listener still sees running=true and may reset,
            // stop or extend the timer before TIMER_COMPLETE is determined.
            if (timerDone(self)) {
                if (timers[i].timerAtom==self) {
                    timers[i]={};
                    as3rt_set_prop(self,kRunning,as3rt_boolv(false));
                } else if (timerRunning(self)) stopTimer(self,0,nullptr);
                dispatch(self,"timerComplete");
            }
        } else if (timers[i].fn) {
            auto item=timers[i];
            if (item.repeating) timers[i].dueMs=deadline(item.dueMs,std::max(1.,item.delayMs));
            else timers[i]={};
            if (as3rt_tag_of(item.fn)==8) as3rt_aot_call(item.fn,0,int(item.args.size()),item.args.data());
            else as3rt_raise_error("TypeError","Error #1009: Cannot access a property or method of a null object reference.");
            if (as3rt_exception_pending()) dl_.reportException("timer",as3rt_exception_take());
        }
    }
}

// ---- 真实启动链：实例化原版 AS3 类（AOT） ----
// 创建对象 → 设置类 → 复制方法链 → 绑定 display 方法 → 如提供 timeline 则按 MovieClip 建立节点 → 调构造器。
uint64_t FlashApi::instantiateClass(uint64_t clsAtom, const RtSpriteTimeline* timeline, uint64_t parentAtom,
                                    std::string* err, uint64_t loaderInfo) {
    if (as3rt_tag_of(clsAtom) != 10) { if (err) *err = "instantiate: not a class"; return as3rt_undefined(); }
    if (as3rt_materialize_definition(clsAtom)!=clsAtom) {
        std::string message="class initialization failed: "+as3rt_class_qname(clsAtom);
        if (as3rt_exception_pending()) {
            const auto e=as3rt_exception_take();
            message+=" "+as3rt_describe_error(e);
            dl_.reportException("cinit",e);
        }
        if (err) *err=message;
        return as3rt_undefined();
    }
    std::string qname = as3rt_class_qname(clsAtom);
    uint64_t obj = as3rt_new_object(qname);
    as3rt_set_object_class(obj, qname);
    as3rt_copy_class_methods(obj, clsAtom);
    if (loaderInfo) as3rt_set_prop(obj,"__loaderInfo",loaderInfo);

    // 显示对象节点：未显式传 timeline 时按类符号绑定查找（由 Loader 注册的 class→symbol）
    if (!timeline) timeline = timelineForClass(clsAtom);
    int symMovie = 0;
    const bool loading=loaderInfo && as3rt_tag_of(as3rt_get_own_prop(loaderInfo,"loader"))==7;
    if (timeline) {
        auto it = classSymbols_.find(clsAtom);
        if (it != classSymbols_.end()) symMovie = it->second.first;
        dl_.attachObject(obj, 2, timeline, timeline->symbolId, symMovie);
        dl_.markDocument(obj);
        if (loading) dl_.initializeScriptSymbol(obj);
        else dl_.applyFirstFrame(obj);
    } else {
        dl_.attachObject(obj, 2, nullptr, 0);
        dl_.markDocument(obj);
    }
    // 注入 stage/root 属性（AS3 代码常读 this.stage；文档类构造时 stage 为空 → 走 ADDED_TO_STAGE 监听）
    // Flash 语义：文档类构造期间 stage 尚未挂载（stage=null），之后加入 stage 派发 ADDED_TO_STAGE。
    if (timeline) {
        as3rt_set_prop(obj, "totalFrames", as3rt_int(timeline->reportedFrames()));
        as3rt_set_prop(obj, "currentFrame", as3rt_int(1));
    }

    // 调构造器（AOT）
    uint64_t r = as3rt_call_ctor(obj, clsAtom, 0, nullptr);
    if (as3rt_exception_pending()) {
        uint64_t e = as3rt_exception_take();
        if (err) *err = "constructor exception: " + as3rt_describe_error(e);
        ctorFailures++;
        dl_.reportException("ctor", e);
        return as3rt_undefined();
    }
    (void)r;
    if (loading) {
        // AIR dispatches the document's own ADDED before publishing it as
        // Loader.content. Linking it to the Loader dispatches ADDED again.
        if (dl_.hasEventListener(obj,"added")) {
            DlEvent event;
            event.target=event.currentTarget=obj;
            event.type="added";
            event.bubbles=true;
            dl_.dispatchEvent(obj,event);
        }
    } else if (timeline) dl_.runInitialScript(obj);

    // 构造完成后加入父容器/stage：触发 ADDED_TO_STAGE（FighterTester 在此执行 initialize()）
    // addChild 负责同步 stage 并派发 addedToStage，包括子树。重复派发会重新初始化文档。
    if (parentAtom) dl_.addChild(parentAtom, obj);
    callLog.push_back("instantiate " + qname + " timeline=" + (timeline ? std::to_string(timeline->frameCount()) + "f" : "none"));
    return obj;
}

// AS3 `new symbolClass()` 的对象创建（宿主构造挂钩）：有符号时间轴绑定的类 → 创建对象并挂接真实时间轴+首帧；
// 非显示符号类返回 0 走默认路径。注意：构造器由运行时在方法拷贝/槽默认值之后调用。
uint64_t FlashApi::createSymbolInstance(uint64_t clsAtom) {
    if (as3rt_tag_of(clsAtom) != 10) return 0;
    auto it = classSymbols_.find(clsAtom);
    if (it == classSymbols_.end()) return 0;
    const RtSpriteTimeline* tl = timelineForClass(clsAtom);
    if (!tl) return 0; // BitmapData/Sound/ByteArray use their own native constructors.
    std::string qname = as3rt_class_qname(clsAtom);
    uint64_t obj = as3rt_new_object(qname);
    as3rt_set_object_class(obj, qname);
    as3rt_copy_class_methods(obj, clsAtom);
    int symMovie = it->second.first;
    dl_.attachObject(obj, 2, tl, it->second.second, symMovie);
    dl_.initializeScriptSymbol(obj);
    as3rt_set_prop(obj, "totalFrames", as3rt_int(tl->reportedFrames()));
    as3rt_set_prop(obj, "currentFrame", as3rt_int(1));
    return obj;
}

void FlashApi::dispatch(uint64_t target, const std::string& type, int keyCode, bool bubbles) {
    DlEvent ev;
    ev.type = type; ev.target = target; ev.currentTarget = target; ev.keyCode = keyCode; ev.bubbles = bubbles;
    dl_.dispatchEvent(target, ev);
}

double FlashApi::frameRate() const {
    double fps = stage_ ? as3rt_to_number(as3rt_get_prop(stage_, "frameRate")) : 0;
    return (fps >= 0.01 && fps <= 1000.) ? fps : 30.0;
}

int FlashApi::tick() {
    LoadProfile timing;
    tickCount++;
    // A clip instantiated by a due timer or a Loader completion has just
    // entered frame one. It cannot take a second step on that same tick.
    dl_.beginFrame();
    const double previous = elapsedMs;
    elapsedMs = clockMs ? nowMs() : previous + 1000.0 / frameRate();
    audio.advance(elapsedMs - previous);
    if (gameInputs) gameInputs->poll(elapsedMs);
    double timerMs=0;
    processPendingLoads(LoadPhase::BeforeFrame);
    double loadMs=timing.lap();
    processPendingUrlLoads();
    double urlMs=timing.lap();
    processPendingSounds();
    double audioMs=timing.lap();
    // A serial COMPLETE handler issues the next request. Preserve the order
    // and avoid recursive dispatch. When input is already warm spend spare
    // time on a larger batch, while bounding work on the UI thread.
    bool warm=imageReadAhead && imageReadAhead->active();
    LoadProfile budget(warm);
    processPendingBitmapLoads();
    if (modProfile()) for (int i=1;i<(warm?64:16) && !pendingBitmapLoads.empty();++i) {
        if (warm && i%4==0 &&
            LoadProfile::Millis(LoadProfile::Clock::now()-budget.last).count()>=8) break;
        processPendingBitmapLoads();
    }
    double bitmapMs=timing.lap();
    double linkMs=0;
    auto count=dl_.advanceFrame([&] {
        LoadProfile timeTimers(timing.enabled());
        pumpTimers();
        timerMs=timeTimers.lap();
        if (!pendingLoads.empty()) {
            processPendingLoads(LoadPhase::AfterEnter);
            linkMs=timeTimers.lap();
        }
    });
    double advanceMs=std::max(0.,timing.lap()-timerMs-linkMs);
    loadMs+=linkMs;
    if (!loadedMovies_.empty()) {
        processPendingLoads(LoadPhase::AfterFrame);
        loadMs+=timing.lap();
    }
    static const bool allTicks=std::getenv("BVN_TICK_ALL")!=nullptr;
    if (timing.enabled() && (allTicks || timerMs+loadMs+urlMs+audioMs+bitmapMs+advanceMs>10))
        printf("[tick] %d timers=%.2f load=%.2f url=%.2f sound=%.2f bmp=%.2f advance=%.2f\n",
               tickCount,timerMs,loadMs,urlMs,audioMs,bitmapMs,advanceMs);
    as3rt_finish_profile(tickCount);
    return count;
}

} // namespace bvn
