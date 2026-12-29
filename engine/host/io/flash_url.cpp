// Local URLLoader, URLRequest and URLVariables. See TransportProbe.as.
#include "flash/flash_api.hpp"
#include "flash_io.hpp"
#include <algorithm>
#include <string_view>

namespace bvn {
void flashApiAppendBytes(uint64_t obj,const uint8_t* p,size_t n);

namespace {
using Atom=uint64_t;
auto set=as3rt_set_prop;
auto get=as3rt_get_prop;
auto str=as3rt_make_string;

int hexValue(unsigned char c) {
    if (c>='0' && c<='9') return c-'0';
    if (c>='a' && c<='f') return c-'a'+10;
    if (c>='A' && c<='F') return c-'A'+10;
    return -1;
}
std::string decodeField(std::string_view src) {
    std::string out;
    for (size_t i=0;i<src.size();++i) {
        if (src[i]=='+') out+=' ';
        else if (src[i]!='%') out+=src[i];
        else {
            // AIR consumes the first malformed hex digit and resumes there.
            if (++i>=src.size()) break;
            int hi=hexValue(src[i]);
            if (hi<0) continue;
            if (++i>=src.size()) break;
            int lo=hexValue(src[i]);
            if (lo>=0) out+=char((hi<<4)|lo);
        }
    }
    return out;
}
std::string encodeField(const std::string& src) {
    constexpr char hex[]="0123456789ABCDEF";
    std::string out;
    for (unsigned char ch:src) {
        if ((ch>='A' && ch<='Z') || (ch>='a' && ch<='z') || (ch>='0' && ch<='9') ||
            ch=='-' || ch=='_' || ch=='.') out+=char(ch);
        else { out+='%'; out+=hex[ch>>4]; out+=hex[ch&15]; }
    }
    return out;
}
Atom decode(Atom self,int n,Atom* a) {
    if (!n || as3rt_tag_of(a[0])==4 || as3rt_tag_of(a[0])==5) return as3rt_undefined();
    const auto text=as3rt_to_string(a[0]);
    std::string_view remaining(text);
    for (;;) {
        auto end=remaining.find('&');
        auto part=remaining.substr(0,end);
        auto equals=part.find('=');
        if (equals==part.npos) {
            as3rt_raise_error("Error","Error #2101: The String passed to URLVariables.decode() must be a URL-encoded query string containing name/value pairs.");
            break;
        }
        std::string key=decodeField(part.substr(0,equals));
        auto val=str(decodeField(part.substr(equals+1)));
        auto prev=as3rt_get_own_prop(self,key);
        if (as3rt_tag_of(prev)==5) set(self,key,val);
        else {
            if (as3rt_tag_of(prev)!=9) {
                auto many=as3rt_new_array();
                as3rt_array_push(many,prev);
                set(self,key,many);
                prev=many;
            }
            as3rt_array_push(prev,val);
        }
        if (end==remaining.npos) break;
        remaining.remove_prefix(end+1);
    }
    return as3rt_undefined();
}
Atom encode(Atom self,int,Atom*) {
    std::string out;
    for (const auto& key:as3rt_object_keys(self)) {
        auto value=as3rt_get_own_prop(self,key);
        const auto encoded=encodeField(key);
        auto append=[&](Atom v) {
            if (!out.empty()) out+='&';
            out+=encoded;
            out+='=';
            out+=encodeField(as3rt_to_string(v));
        };
        if (as3rt_tag_of(value)==9) {
            for (const auto& index:as3rt_object_keys(value)) append(get(value,index));
        } else append(value);
    }
    return str(out);
}
}

uint64_t installUrlVariables(Atom global) {
    auto cls=as3rt_define_class("URLVariables","Object",{});
    as3rt_class_set_ctor(cls,as3rt_make_host_function("URLVariables",decode));
    as3rt_class_add_method(cls,"decode",as3rt_make_host_function("decode",decode));
    as3rt_class_add_method(cls,"toString",as3rt_make_host_function("toString",encode));
    set(global,"URLVariables",cls);
    set(global,"flash.net:URLVariables",cls);
    as3rt_set_package_class("flash.net.URLVariables",cls);
    return cls;
}

Atom FlashApi::urlRequestCtor(Atom self,int n,Atom* a) {
    set(self,"url",n ? a[0] : as3rt_null());
    set(self,"method",str("GET"));
    set(self,"contentType",as3rt_null());
    set(self,"data",as3rt_null());
    set(self,"requestHeaders",as3rt_new_array());
    return as3rt_undefined();
}
Atom FlashApi::urlLoaderCtor(Atom self,int n,Atom* a) {
    set(self,"data",as3rt_undefined());
    set(self,"bytesLoaded",as3rt_int(0));
    set(self,"bytesTotal",as3rt_int(0));
    set(self,"dataFormat",str("text"));
    if (n && as3rt_tag_of(a[0])==7) return urlLoaderLoad(self,n,a);
    return as3rt_undefined();
}
Atom FlashApi::urlLoaderLoad(Atom self,int n,Atom* a) {
    if (!active || !n || as3rt_tag_of(a[0])!=7) return as3rt_undefined();
    auto url=as3rt_to_string(get(a[0],"url"));
    auto ticket=beginResourceRequest(self);
    set(self,"__urlActive",as3rt_boolv(true));
    set(self,"bytesLoaded",as3rt_int(0));
    set(self,"bytesTotal",as3rt_int(0));
    set(self,"data",as3rt_undefined());
    active->pendingUrlLoads.push_back({self,url,ticket});
    return as3rt_undefined();
}
Atom FlashApi::urlLoaderClose(Atom self,int,Atom*) {
    if (!as3rt_to_bool(as3rt_get_own_prop(self,"__urlActive"))) {
        as3rt_raise_error("Error","Error #2029: This URLStream object does not have a stream opened.");
        return as3rt_undefined();
    }
    cancelResourceRequest(self);
    set(self,"__urlActive",as3rt_boolv(false));
    return as3rt_undefined();
}
void FlashApi::processPendingUrlLoads() {
    std::vector<PendingUrlLoad> pending;
    pending.swap(pendingUrlLoads);
    for (const auto& item:pending) {
        const auto target=item.loaderAtom;
        auto current=[&]{return currentResourceRequest(target,item.ticket);};
        if (!current()) continue;
        std::string bytes;
        auto format=as3rt_to_string(get(target,"dataFormat"));
        if (!readLocalAsset(item.url,bytes)) {
            set(target,"__urlActive",as3rt_boolv(false));
            set(target,"data",format=="binary" ? as3rt_instance_new(as3rt_class_get("ByteArray"),{}) : str(""));
            dispatchIoError(dl_,target,2032,"cannot load "+item.url);
            continue;
        }
        dispatch(target,"open");
        if (!current()) continue;
        auto size=bytes.size();
        set(target,"bytesLoaded",as3rt_int(int32_t(size)));
        set(target,"bytesTotal",as3rt_int(int32_t(size)));
        dispatchProgress(dl_,target,size,size);
        if (!current()) continue;
        set(target,"__urlActive",as3rt_boolv(false));
        Atom data;
        if (format=="binary") {
            data=as3rt_instance_new(as3rt_class_get("ByteArray"),{});
            if (size) flashApiAppendBytes(data,reinterpret_cast<const uint8_t*>(bytes.data()),size);
        } else {
            if (bytes.rfind("\xef\xbb\xbf",0)==0) bytes.erase(0,3);
            data=str(bytes);
            if (format=="variables") {
                data=as3rt_instance_new(as3rt_class_get("URLVariables"),{data});
                if (as3rt_exception_pending()) {
                    auto err=as3rt_exception_take();
                    dl_.reportException("URLVariables.decode",err);
                    continue;
                }
            }
        }
        set(target,"data",data);
        dispatch(target,"complete");
    }
}
}
