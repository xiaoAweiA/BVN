// Field order matches the desktop AIR transport API.
#include "flash_io.hpp"
#include "flash/flash_api.hpp"

namespace bvn {
namespace {
using Atom=uint64_t;
extern "C" int32_t bvnrt_to_int(Atom);
auto get=as3rt_get_prop;
auto set=as3rt_set_prop;
auto str=as3rt_make_string;
enum class Kind { Text, Error, Progress, Menu, IME };
template<Kind k>
Atom eventCtor(Atom self,int argc,Atom* argv) {
    initEvent(self,argc,argv,false);
    if constexpr (k==Kind::Menu) {
        set(self,"mouseTarget",argc>3 ? argv[3] : as3rt_null());
        set(self,"contextMenuOwner",argc>4 ? argv[4] : as3rt_null());
        set(self,"isMouseTargetInaccessible",as3rt_boolv(false));
        return as3rt_undefined();
    }
    if constexpr (k==Kind::IME) set(self,"imeClient",as3rt_null());
    if constexpr (k==Kind::Progress) {
        set(self,"bytesLoaded",as3rt_double(argc>3 ? as3rt_to_number(argv[3]) : 0.));
        set(self,"bytesTotal",as3rt_double(argc>4 ? as3rt_to_number(argv[4]) : 0.));
    } else {
        set(self,"text",argc>3 ? argv[3] : str(""));
        if constexpr (k==Kind::Error)
            set(self,"errorID",argc>4 ? as3rt_int(bvnrt_to_int(argv[4])) : as3rt_int(0));
    }
    return as3rt_undefined();
}
template<Kind k>
Atom eventClone(Atom self,int,Atom*) {
    auto name=as3rt_object_class_name(self);
    std::vector<Atom> args{get(self,"type"),get(self,"bubbles"),get(self,"cancelable")};
    if constexpr (k==Kind::Menu) {
        // AIR resets isMouseTargetInaccessible in clone().
        args.push_back(get(self,"mouseTarget"));
        args.push_back(get(self,"contextMenuOwner"));
    } else if constexpr (k==Kind::Progress) {
        args.push_back(get(self,"bytesLoaded"));
        args.push_back(get(self,"bytesTotal"));
    } else {
        args.push_back(get(self,"text"));
        if constexpr (k==Kind::Error) args.push_back(get(self,"errorID"));
    }
    auto copy=as3rt_instance_new(as3rt_class_get(name),args);
    if constexpr (k==Kind::IME) set(copy,"imeClient",get(self,"imeClient"));
    return copy;
}
template<Kind k>
Atom install(Atom global,const char* name,const char* parent,const char* field,const char* type) {
    auto cls=as3rt_class_get(name);
    if (as3rt_tag_of(cls)!=10) cls=as3rt_define_class(name,parent,{});
    set(global,name,cls);
    set(global,std::string("flash.events:")+name,cls);
    as3rt_set_package_class(std::string("flash.events.")+name,cls);
    as3rt_class_set_ctor(cls,as3rt_make_host_function(name,eventCtor<k>));
    as3rt_class_add_method(cls,"clone",as3rt_make_host_function("clone",eventClone<k>));
    set(cls,field,str(type));
    return cls;
}
void notify(DisplayList& dl,Atom target,const char* type,Atom object) {
    DlEvent event;
    event.type=type;
    event.target=event.currentTarget=target;
    event.object=object;
    dl.dispatchEvent(target,event);
}
}

void installResourceEvents(Atom g) {
    auto te=install<Kind::Text>(g,"TextEvent","Event","LINK","link");
    set(te,"TEXT_INPUT",str("textInput"));
    auto ime=install<Kind::IME>(g,"IMEEvent","TextEvent","IME_COMPOSITION","imeComposition");
    set(ime,"IME_START_COMPOSITION",str("imeStartComposition"));
    auto menu=install<Kind::Menu>(g,"ContextMenuEvent","Event","MENU_SELECT","menuSelect");
    set(menu,"MENU_ITEM_SELECT",str("menuItemSelect"));
    as3rt_class_field(menu,"isMouseTargetInaccessible",As3Field::Boolean);
    auto de=install<Kind::Text>(g,"DataEvent","TextEvent","DATA","data");
    set(de,"UPLOAD_COMPLETE_DATA",str("uploadCompleteData"));
    as3rt_class_add_getter(de,"data",as3rt_make_host_function("data",+[](Atom self,int,Atom*){
        return get(self,"text");
    }));
    as3rt_class_add_setter(de,"data",as3rt_make_host_function("data",+[](Atom self,int n,Atom* a){
        if (n) set(self,"text",a[0]);
        return as3rt_undefined();
    }));
    install<Kind::Error>(g,"ErrorEvent","TextEvent","ERROR","error");
    auto io=install<Kind::Error>(g,"IOErrorEvent","ErrorEvent","IO_ERROR","ioError");
    set(io,"STANDARD_ERROR_IO_ERROR",str("standardErrorIoError"));
    set(io,"STANDARD_INPUT_IO_ERROR",str("standardInputIoError"));
    set(io,"STANDARD_OUTPUT_IO_ERROR",str("standardOutputIoError"));
    set(io,"DISK_ERROR",str("diskError"));
    set(io,"NETWORK_ERROR",str("networkError"));
    set(io,"VERIFY_ERROR",str("verifyError"));
    install<Kind::Error>(g,"SecurityErrorEvent","ErrorEvent","SECURITY_ERROR","securityError");
    auto pe=install<Kind::Progress>(g,"ProgressEvent","Event","PROGRESS","progress");
    set(pe,"SOCKET_DATA",str("socketData"));
    set(pe,"STANDARD_ERROR_DATA",str("standardErrorData"));
    set(pe,"STANDARD_INPUT_PROGRESS",str("standardInputProgress"));
    set(pe,"STANDARD_OUTPUT_DATA",str("standardOutputData"));
}
void dispatchProgress(DisplayList& dl,Atom target,size_t done,size_t total) {
    if (!dl.hasEventListener(target,"progress")) return;
    auto f=as3rt_boolv(false);
    notify(dl,target,"progress",as3rt_instance_new(as3rt_class_get("ProgressEvent"),
        {str("progress"),f,f,as3rt_double(double(done)),as3rt_double(double(total))}));
}
void dispatchIoError(DisplayList& dl,Atom target,int code,const std::string& detail) {
    auto f=as3rt_boolv(false);
    auto text="Error #"+std::to_string(code);
    if (!detail.empty()) text+=": "+detail;
    notify(dl,target,"ioError",as3rt_instance_new(as3rt_class_get("IOErrorEvent"),
        {str("ioError"),f,f,str(text),as3rt_int(code)}));
}
Atom beginResourceRequest(Atom loader) {
    auto old=as3rt_get_own_prop(loader,"__loadTicket");
    auto next=as3rt_int(as3rt_tag_of(old)==5 ? 1 : int32_t(uint32_t(as3rt_payload(old))+1));
    set(loader,"__loadTicket",next);
    return next;
}
bool currentResourceRequest(Atom loader,Atom ticket) {
    // Tests and synchronous host-only callers can enqueue a load directly.
    return !ticket || as3rt_get_own_prop(loader,"__loadTicket")==ticket;
}
void cancelResourceRequest(Atom loader) {
    beginResourceRequest(loader);
}
bool reportLoaderProgress(DisplayList& dl,Atom loader,Atom ticket,size_t total) {
    if (!currentResourceRequest(loader,ticket)) return false;
    auto info=get(loader,"contentLoaderInfo");
    if (as3rt_tag_of(info)!=7) return false;
    if (as3rt_tag_of(as3rt_get_own_prop(loader,"__requestURL"))==6) {
        notify(dl,info,"open",0);
        if (!currentResourceRequest(loader,ticket)) return false;
    }
    set(info,"bytesLoaded",as3rt_int(0));
    set(info,"bytesTotal",as3rt_double(double(total)));
    dispatchProgress(dl,info,0,total);
    if (!currentResourceRequest(loader,ticket)) return false;
    set(info,"bytesLoaded",as3rt_double(double(total)));
    dispatchProgress(dl,info,total,total);
    return currentResourceRequest(loader,ticket);
}
}
