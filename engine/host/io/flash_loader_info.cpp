// A Loader's own
// loaderInfo describes its containing movie. contentLoaderInfo belongs to
// the loaded document, even before INIT and after a retained root unloads.
#include "flash_loader_info.hpp"
#include "flash/flash_api.hpp"
#include <algorithm>
#include "bvn/swf_reader.hpp"

namespace bvn {
namespace {
using Atom=uint64_t;
Atom make(const char* name) {
    auto value=as3rt_new_object(name);
    as3rt_copy_class_methods(value,as3rt_class_get(name));
    return value;
}
constexpr const char* names[]={"width","height","frameRate","swfVersion","actionScriptVersion"};
template<int i>
Atom metadata(Atom self,int,Atom*) {
    auto value=as3rt_get_own_prop(self,std::string("__info_")+names[i]);
    if (as3rt_tag_of(value)==5)
        as3rt_raise_error("Error","Error #2099: The loading object is not sufficiently loaded.");
    return value;
}
Atom loaderBytes(Atom self,int,Atom*) {
    auto data=as3rt_get_own_prop(self,"__info_stream");
    if (as3rt_tag_of(data)!=7) return as3rt_null();
    auto bytes=flashApiSnapshotBytes(data);
    if (!bytes) return as3rt_null();
    auto result=make("ByteArray");
    FlashApi::byteArrayCtorHost(result,0,nullptr);
    if (bytes->size()>=8 && (*bytes)[0]!='F') {
        auto payload=std::make_shared<std::vector<uint8_t>>();
        if (decompressSwf(bytes->data(),bytes->size(),nullptr,nullptr,*payload)) {
            payload->insert(payload->begin(),bytes->begin(),bytes->begin()+8);
            (*payload)[0]='F';
            flashApiShareFullBytes(result,payload);
            return result;
        }
    }
    flashApiShareFullBytes(result,std::const_pointer_cast<std::vector<uint8_t>>(bytes));
    return result;
}
Atom loaderURL(Atom self,int,Atom*) {
    auto url=as3rt_get_own_prop(self,"__info_loaderURL");
    if (as3rt_tag_of(url)==6) return url;
    auto loader=as3rt_get_own_prop(self,"loader");
    if (as3rt_tag_of(loader)==7) {
        auto parent=as3rt_get_prop(loader,"loaderInfo");
        if (as3rt_tag_of(parent)==7) return as3rt_get_prop(parent,"url");
    }
    return as3rt_null();
}
Atom errorEventCtor(Atom self,int argc,Atom* a) {
    Atom args[]={argc ? a[0] : as3rt_make_string("uncaughtError"),
                 argc>1 ? a[1] : as3rt_boolv(true),
                 argc>2 ? a[2] : as3rt_boolv(true)};
    initEvent(self,3,args,true);
    as3rt_set_prop(self,"error",argc>3 ? a[3] : as3rt_null());
    as3rt_set_prop(self,"text",as3rt_make_string(""));
    as3rt_set_prop(self,"errorID",as3rt_int(0));
    return as3rt_undefined();
}
Atom uncaughtClone(Atom self,int,Atom*) {
    return as3rt_instance_new(as3rt_class_get("UncaughtErrorEvent"),
        {as3rt_get_prop(self,"type"),as3rt_get_prop(self,"bubbles"),
         as3rt_get_prop(self,"cancelable"),as3rt_get_prop(self,"error")});
}
}

void installLoaderInfoClasses(Atom globalObject) {
    auto info=as3rt_class_get("LoaderInfo");
    as3rt_class_add_getter(info,"bytes",as3rt_make_host_function("bytes",loaderBytes));
    as3rt_class_add_getter(info,"loaderURL",as3rt_make_host_function("loaderURL",loaderURL));
    auto add=[&](int i,auto fn) {
        as3rt_class_add_getter(info,names[i],as3rt_make_host_function(names[i],fn));
    };
    add(0,metadata<0>); add(1,metadata<1>); add(2,metadata<2>); add(3,metadata<3>); add(4,metadata<4>);
    auto bind=[&](const char* name,const char* base) {
        auto cls=as3rt_class_get(name);
        if (as3rt_tag_of(cls)!=10) cls=as3rt_define_class(name,base,{});
        as3rt_set_prop(globalObject,std::string("flash.events:")+name,cls);
        as3rt_set_prop(globalObject,name,cls);
        as3rt_set_package_class(std::string("flash.events.")+name,cls);
        return cls;
    };
    bind("UncaughtErrorEvents","EventDispatcher");
    bind("TextEvent","Event");
    bind("ErrorEvent","TextEvent");
    auto event=bind("UncaughtErrorEvent","ErrorEvent");
    as3rt_class_set_ctor(event,as3rt_make_host_function("UncaughtErrorEvent",errorEventCtor));
    as3rt_class_add_method(event,"clone",as3rt_make_host_function("uncaughtClone",uncaughtClone));
    as3rt_set_prop(event,"UNCAUGHT_ERROR",as3rt_make_string("uncaughtError"));
}

void resetLoaderInfo(Atom info) {
    for (auto key:names) as3rt_set_prop(info,std::string("__info_")+key,as3rt_undefined());
    for (auto key:{"content","contentType","url","applicationDomain","__info_stream"})
        as3rt_set_prop(info,key,as3rt_null());
    for (auto key:{"bytesLoaded","bytesTotal"}) as3rt_set_prop(info,key,as3rt_int(0));
}
Atom newLoaderInfo(Atom owner) {
    auto info=make("LoaderInfo");
    resetLoaderInfo(info);
    as3rt_set_prop(info,"loader",owner ? owner : as3rt_null());
    as3rt_set_prop(info,"sharedEvents",make("EventDispatcher"));
    as3rt_set_prop(info,"uncaughtErrorEvents",make("UncaughtErrorEvents"));
    as3rt_set_prop(info,"parameters",as3rt_new_object("Object"));
    as3rt_set_prop(info,"__info_loaderURL",as3rt_null());
    if (owner) {
        as3rt_set_prop(owner,"uncaughtErrorEvents",make("UncaughtErrorEvents"));
        as3rt_set_prop(owner,"contentLoaderInfo",info);
        as3rt_set_prop(owner,"content",as3rt_null());
    }
    return info;
}

void setLoaderMetadata(Atom info,int domain,const std::string& url,size_t length,
                       int width,int height,int version,double fps,const char* mime) {
    auto ad=make("ApplicationDomain");
    as3rt_set_prop(ad,"__domainId",as3rt_int(domain));
    as3rt_set_prop(info,"applicationDomain",ad);
    if (!url.empty() && url!="undefined") as3rt_set_prop(info,"url",as3rt_make_string(url));
    auto loader=as3rt_get_own_prop(info,"loader");
    auto parentInfo=as3rt_tag_of(loader)==7 ? as3rt_get_prop(loader,"loaderInfo") : info;
    if (as3rt_tag_of(parentInfo)==7) as3rt_set_prop(info,"__info_loaderURL",as3rt_get_prop(parentInfo,"url"));
    as3rt_set_prop(info,"contentType",as3rt_make_string(mime));
    auto bytes=as3rt_int(uint32_t(length));
    as3rt_set_prop(info,"bytesLoaded",bytes);
    as3rt_set_prop(info,"bytesTotal",bytes);
    Atom values[]={as3rt_int(width),as3rt_int(height),as3rt_double(fps),as3rt_int(version),as3rt_int(3)};
    for (int i=0;i<5;++i) as3rt_set_prop(info,std::string("__info_")+names[i],values[i]);
}

Atom displayLoaderInfo(const DlNode& node) {
    if (node.atom==node.stageAtom) {
        auto info=as3rt_get_own_prop(node.atom,"__loaderInfo");
        if (as3rt_tag_of(info)==7) return info;
    }
    if (node.rootAtom) {
        auto info=as3rt_get_own_prop(node.rootAtom,"__loaderInfo");
        if (as3rt_tag_of(info)==7) return info;
    }
    return as3rt_null();
}

// Loader errors travel along a path of LoaderInfo -> Loader -> LoaderInfo.
// The listener tables belong to separate UncaughtErrorEvents dispatchers.
std::vector<Atom> uncaughtPath(Atom first) {
    std::vector<Atom> path;
    for (auto info=first;as3rt_tag_of(info)==7;) {
        if (std::find(path.begin(),path.end(),info)!=path.end()) break;
        path.push_back(info);
        auto loader=as3rt_get_own_prop(info,"loader");
        if (as3rt_tag_of(loader)!=7) break;
        path.push_back(loader);
        info=as3rt_get_prop(loader,"loaderInfo");
    }
    return path;
}
} // namespace bvn
