// AMF streams have three independent reference tables per top-level call.
// Keep Atom identity only while traversing this graph. No pointers into a
// ByteArray survive a native write or a call back into a class constructor.
#include "flash/flash_api.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include "bvn/sha256.hpp"
#include <charconv>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace bvn {
bool flashApiIsByteArray(uint64_t);
void flashApiWriteBytes(uint64_t,const uint8_t*,size_t,size_t);
void flashApiSetBytes(uint64_t,const std::vector<uint8_t>&);

namespace {
using Atom=uint64_t;
using Buffer=std::vector<uint8_t>;
using Fields=std::vector<std::string>;
using Method=Atom (*)(Atom,int,Atom*);
constexpr size_t byteLimit=256u<<20;
constexpr size_t itemLimit=1u<<20;
constexpr int maxDepth=256;
struct StreamError {};
[[noreturn]] void fail(const char* type,const char* message) {
    if (!as3rt_exception_pending()) as3rt_raise_error(type,message);
    throw StreamError{};
}
[[noreturn]] void invalid() {
    fail("RangeError","Error #2006: The supplied index is out of bounds.");
}
[[noreturn]] void eof() {
    fail("Error","Error #2030: End of file was encountered.");
}
void checkScript() {
    if (as3rt_exception_pending()) throw StreamError{};
}
void checkSize(size_t n) {
    if (n>itemLimit) fail("MemoryError","AMF collection exceeds the item limit.");
}
void checkDepth(int d) {
    if (d>maxDepth) fail("Error","Error #1023: Stack overflow occurred.");
}
Atom systemClass(const char* name) { return as3rt_domain_get_definition(0,name); }
Atom field(Atom a,const char* key) { return as3rt_get_prop(a,key); }
uint32_t uintField(Atom a,const char* key) {
    const auto n=as3rt_to_number(field(a,key));
    return n>=0 && n<=UINT32_MAX ? uint32_t(n) : 0;
}
bool nullish(Atom a) { return as3rt_tag_of(a)==4 || as3rt_tag_of(a)==5; }

template<class F> bool eachAlias(F test) {
    auto* api=FlashApi::active;
    if (!api) return false;
    for (int d=as3rt_domain_current();d>=0;d=as3rt_domain_parent(d)) {
        auto it=api->amfAliases.find(d);
        if (it!=api->amfAliases.end() && test(it->second)) return true;
    }
    return false;
}
Atom resolveAlias(const std::string& name) {
    Atom result=0;
    if (!name.empty()) eachAlias([&](const auto& m) {
        auto it=m.find(name);
        if (it==m.end()) return false;
        result=it->second;
        return true;
    });
    return result;
}
std::string aliasFor(Atom cls) {
    std::string name;
    if (as3rt_tag_of(cls)==10) eachAlias([&](const auto& m) {
        for (const auto& item:m) if (item.second==cls) { name=item.first; return true; }
        return false;
    });
    return name;
}
Atom registerAlias(Atom,int n,Atom* args) {
    if (n!=2) as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
    else if (nullish(args[0]) || nullish(args[1]))
        as3rt_raise_error("TypeError","Error #2007: Parameter must be non-null.");
    else if (as3rt_tag_of(args[1])!=10)
        as3rt_raise_error("TypeError","Error #1034: Expected a Class.");
    else if (auto* api=FlashApi::active) {
        const auto name=as3rt_to_string(args[0]);
        auto& map=api->amfAliases[as3rt_domain_current()];
        for (auto p=map.begin();p!=map.end();)
            if (p->second==args[1]) p=map.erase(p); else ++p;
        map[name]=args[1];
    }
    return as3rt_undefined();
}
Atom getAlias(Atom,int n,Atom* args) {
    if (n!=1) as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
    else if (nullish(args[0])) as3rt_raise_error("TypeError","Error #2007: Parameter must be non-null.");
    else {
        const auto name=as3rt_to_string(args[0]);
        if (auto cls=resolveAlias(name)) return cls;
        as3rt_raise_error("ReferenceError","Error #1014: Class "+name+" could not be found.");
    }
    return as3rt_undefined();
}

struct Schema {
    std::string alias;
    Fields fields;
    bool dynamic=false;
};
bool byteArray(Atom a) {
    if (as3rt_tag_of(a)!=7) return false;
    return as3rt_object_class_name(a)=="ByteArray" || flashApiIsByteArray(a);
}
Schema schemaFor(Atom a,bool bytes) {
    Schema s;
    s.alias=aliasFor(as3rt_class_atom_value(a));
    if (bytes) {
        // AMF0 writes the native trait order, which changed across AIR builds.
        if (as3rt_legacy_air()) s.fields={"length","position","objectEncoding","endian","shareable"};
        else s.fields={"length","position","shareable","objectEncoding","endian"};
        return s;
    }
    auto cls=as3rt_object_class_name(a);
    const bool plain=cls.empty() || cls=="Object";
    // A dynamic subclass still has fixed public fields, including inherited
    // ones. AMF3 describes both parts in the same trait descriptor.
    s.dynamic=plain || as3rt_has_dynamic_traits(a);
    if (!plain) {
        s.fields=as3rt_class_instance_var_names(a);
        std::unordered_set<std::string> seen;
        s.fields.erase(std::remove_if(s.fields.begin(),s.fields.end(),[&](const std::string& name) {
            return name.empty() || name.front()=='\1' || !seen.insert(name).second;
        }),s.fields.end());
    }
    return s;
}
bool indexKey(const std::string& key) {
    if (key.empty() || (key.size()>1 && key.front()=='0')) return false;
    uint32_t i=0;
    auto end=key.data()+key.size();
    auto result=std::from_chars(key.data(),end,i);
    return result.ec==std::errc{} && result.ptr==end && i!=UINT32_MAX;
}

struct Writer {
    Buffer data;
    std::unordered_map<Atom,uint32_t> objects;
    std::unordered_map<std::string,uint32_t> strings;
    std::unordered_map<Atom,uint32_t> traits;
    void reserveWrite(size_t n) {
        if (n>byteLimit-data.size()) fail("RangeError","Invalid ByteArray length.");
    }
    void octet(uint8_t x) { reserveWrite(1); data.push_back(x); }
    void word(uint16_t x) { octet(uint8_t(x>>8)); octet(uint8_t(x)); }
    void dword(uint32_t x) { word(uint16_t(x>>16)); word(uint16_t(x)); }
    void number(double x) {
        uint64_t bits;
        std::memcpy(&bits,&x,sizeof x);
        dword(uint32_t(bits>>32)); dword(uint32_t(bits));
    }
    void u29(uint32_t n) {
        if (n>0x1fffffff) invalid();
        if (n>=0x200000) {
            octet(uint8_t((n>>22)|128)); octet(uint8_t((n>>15)|128));
            octet(uint8_t((n>>8)|128)); octet(uint8_t(n));
        } else {
            if (n>=0x4000) octet(uint8_t((n>>14)|128));
            if (n>=128) octet(uint8_t((n>>7)|128));
            octet(n&127);
        }
    }
    void text(const std::string& s,bool amf3,bool longName=false) {
        if (amf3) {
            if (!s.empty()) {
                auto p=strings.emplace(s,uint32_t(strings.size()));
                if (!p.second) { u29(p.first->second<<1); return; }
                checkSize(strings.size());
            }
            if (s.size()>0xfffffff) invalid();
            u29((uint32_t(s.size())<<1)|1);
        } else if (longName) dword(uint32_t(s.size()));
        else {
            if (s.size()>65535) invalid();
            word(uint16_t(s.size()));
        }
        reserveWrite(s.size());
        data.insert(data.end(),s.begin(),s.end());
    }
    bool reference(Atom a,bool amf3,uint8_t marker) {
        if (amf3) octet(marker);
        auto p=objects.emplace(a,uint32_t(objects.size()));
        if (!p.second) {
            if (amf3) u29(p.first->second<<1);
            else {
                if (p.first->second>65535) invalid();
                octet(7); word(uint16_t(p.first->second));
            }
            return true;
        }
        checkSize(objects.size());
        if (!amf3) octet(marker);
        return false;
    }
    void endFields(bool amf3) {
        text("",amf3);
        if (!amf3) octet(9);
    }

    void named(Atom a,bool a3,int depth,const Fields& keys,bool array) {
        checkSize(keys.size());
        for (const auto& key:keys) {
            if (key.empty() || key[0]=='\1' || (array && indexKey(key))) continue;
            if (!as3rt_property_is_enumerable(a,key)) continue;
            auto val=as3rt_get_prop(a,key);
            checkScript();
            if (as3rt_tag_of(val)==8) continue;
            text(key,a3);
            value(val,a3,depth+1);
        }
    }
    void array(Atom a,bool a3,int depth) {
        auto n=uintField(a,"length");
        checkSize(n);
        Atom element=0;
        bool vector=as3rt_vector_element(a,element);
        if (a3 && vector) {
            uint8_t m=element==systemClass("int") ? 13 : element==systemClass("uint") ? 14 :
                      element==systemClass("Number") ? 15 : 16;
            if (reference(a,true,m)) return;
            u29(n*2+1);
            octet(as3rt_to_bool(field(a,"fixed")) ? 1 : 0);
            if (m==16) text(aliasFor(element),true);
            for (uint32_t i=0;i<n;++i) {
                auto v=as3rt_get_prop(a,std::to_string(i));
                if (m==16) value(v,true,depth+1);
                else if (m==15) number(as3rt_to_number(v));
                else dword(uint32_t(int64_t(as3rt_to_number(v))));
            }
            return;
        }
        if (reference(a,a3,a3 ? 9 : 8)) return;
        if (a3) {
            u29(n*2+1);
            named(a,true,depth,as3rt_array_named_keys(a),true);
            endFields(true);
        } else dword(n);
        for (uint32_t i=0;i<n;++i) {
            auto key=std::to_string(i);
            if (!a3) text(key,false);
            value(as3rt_get_prop(a,key),a3,depth+1);
        }
        if (!a3) {
            named(a,false,depth,as3rt_array_named_keys(a),true);
            endFields(false);
        }
    }
    void object(Atom a,bool a3,int depth) {
        const auto name=as3rt_object_class_name(a);
        if (name=="Date") {
            if (reference(a,a3,a3 ? 8 : 11)) return;
            if (a3) u29(1);
            number(as3rt_to_number(field(a,"time")));
            if (!a3) word(uint16_t(int(as3rt_to_number(field(a,"timezoneOffset")))));
            return;
        }
        if (name=="XML" || name=="XMLDocument") {
            if (reference(a,a3,a3 ? (name=="XML" ? 11 : 7) : 15)) return;
            auto s=as3rt_to_string(as3rt_call_method(a,"toXMLString",{}));
            checkScript();
            if (s.size()>0xfffffff) invalid();
            if (a3) u29(uint32_t(s.size())*2+1);
            else dword(uint32_t(s.size()));
            reserveWrite(s.size());
            data.insert(data.end(),s.begin(),s.end());
            return;
        }
        if (a3 && name=="Dictionary") {
            if (reference(a,true,17)) return;
            const auto keys=as3rt_dictionary_keys(a);
            checkSize(keys.size());
            u29(uint32_t(keys.size())*2+1);
            octet(as3rt_dictionary_is_weak(a) ? 1 : 0);
            for (auto key:keys) {
                value(key,true,depth+1);
                value(as3rt_dict_get(a,key),true,depth+1);
            }
            return;
        }
        bool bytes=byteArray(a);
        if (a3 && bytes) {
            if (reference(a,true,12)) return;
            auto src=flashApiSnapshotBytes(a);
            if (!src || src->size()>0xfffffff) invalid();
            u29(uint32_t(src->size())*2+1);
            reserveWrite(src->size());
            data.insert(data.end(),src->begin(),src->end());
            return;
        }
        const Schema s=schemaFor(a,bytes);
        const bool aliased=!s.alias.empty();
        if (reference(a,a3,a3 ? 10 : aliased ? 16 : 3)) return;
        checkSize(s.fields.size());
        if (a3) {
            auto p=traits.emplace(as3rt_class_atom_value(a),uint32_t(traits.size()));
            if (p.second) {
                u29((uint32_t(s.fields.size())<<4)|(s.dynamic ? 11 : 3));
                text(s.alias,true);
                for (const auto& key:s.fields) text(key,true);
            } else u29((p.first->second<<2)|1);
        } else if (aliased) text(s.alias,false);
        for (const auto& key:s.fields) {
            if (!a3) text(key,false);
            auto v=as3rt_get_prop(a,key);
            checkScript();
            if (bytes && key=="shareable" && as3rt_tag_of(v)==5) v=as3rt_boolv(false);
            value(v,a3,depth+1);
        }
        if (s.dynamic) named(a,a3,depth,as3rt_object_keys(a),false);
        if (!a3 || s.dynamic) endFields(a3);
    }
    void value(Atom a,bool a3,int depth) {
        checkDepth(depth);
        switch (as3rt_tag_of(a)) {
        case 0: case 1: case 2: {
            double n=as3rt_to_number(a);
            if (a3 && n>=-268435456. && n<=268435455. && std::trunc(n)==n &&
                !(n==0 && std::signbit(n))) {
                octet(4); u29(uint32_t(int32_t(n))&0x1fffffff);
            } else { octet(a3 ? 5 : 0); number(n); }
            break;
        }
        case 3:
            if (a3) octet(as3rt_to_bool(a) ? 3 : 2);
            else { octet(1); octet(as3rt_to_bool(a) ? 1 : 0); }
            break;
        case 4: octet(a3 ? 1 : 5); break;
        case 6: {
            auto s=as3rt_to_string(a);
            octet(a3 ? 6 : s.size()>65535 ? 12 : 2);
            text(s,a3,s.size()>65535);
            break;
        }
        case 7: case 10: object(a,a3,depth); break;
        case 9: array(a,a3,depth); break;
        default: octet(a3 ? 0 : 6); break;
        }
    }
};

struct Reader {
    const Buffer& data;
    size_t pos;
    size_t remaining=itemLimit;
    std::vector<Atom> objects,legacy;
    Fields strings;
    std::deque<Schema> traits;

    Reader(const Buffer& data,size_t pos) : data(data),pos(pos) {}
    void charge(size_t n) {
        if (n>remaining) fail("MemoryError","AMF collection exceeds the item limit.");
        remaining-=n;
    }
    const uint8_t* take(size_t n) {
        if (pos>data.size() || n>data.size()-pos) eof();
        auto* p=data.data()+pos;
        pos+=n;
        return p;
    }
    uint8_t octet() { return *take(1); }
    uint16_t word() {
        auto* p=take(2);
        return uint16_t(p[0]*256+p[1]);
    }
    uint32_t dword() {
        auto* p=take(4);
        return uint32_t(p[0])<<24 | uint32_t(p[1])<<16 | uint32_t(p[2])<<8 | p[3];
    }
    double number() {
        uint64_t bits=0;
        auto* p=take(8);
        for (int i=0;i<8;++i) bits=(bits<<8)|p[i];
        double value;
        std::memcpy(&value,&bits,sizeof bits);
        return value;
    }
    uint32_t u29() {
        uint32_t x=0;
        for (int i=0;i<3;++i) {
            auto v=octet();
            x=(x<<7)|(v&0x7f);
            if (!(v&0x80)) return x;
        }
        return (x<<8)|octet();
    }
    std::string raw(size_t n) {
        auto* p=take(n);
        return std::string(reinterpret_cast<const char*>(p),n);
    }
    std::string text(bool a3) {
        if (!a3) return raw(word());
        auto h=u29();
        if (!(h&1)) {
            if ((h>>1)>=strings.size()) invalid();
            return strings[h>>1];
        }
        if (h==1) return {};
        checkSize(strings.size()+1);
        strings.emplace_back(raw(h>>1));
        return strings.back();
    }
    Atom construct(Atom cls,const std::vector<Atom>& args={}) {
        if (as3rt_tag_of(cls)!=10) invalid();
        auto obj=as3rt_instance_new(cls,args);
        checkScript();
        return obj;
    }
    Atom remember(Atom a,bool a3) {
        auto& refs=a3 ? objects : legacy;
        checkSize(refs.size()+1);
        refs.push_back(a);
        return a;
    }
    Atom instance(const std::string& alias,bool a3) {
        auto cls=resolveAlias(alias);
        return remember(cls ? construct(cls) : as3rt_new_object("Object"),a3);
    }
    void set(Atom a,const std::string& k,Atom val) {
        if (as3rt_tag_of(a)==9 && indexKey(k)) {
            uint32_t index=0;
            std::from_chars(k.data(),k.data()+k.size(),index);
            checkSize(size_t(index)+1);
        }
        as3rt_set_prop(a,k,val);
        checkScript();
    }
    void named(Atom a,bool a3,int depth) {
        for (;;) {
            auto key=text(a3);
            if (a3 && key.empty()) return;
            int marker=a3 ? -1 : octet();
            if (!a3 && marker==9 && key.empty()) return;
            // AIR emits the complete length-prefixed key but AMF0 resolves
            // property names as zero-terminated strings on input.
            if (!a3) {
                const auto end=key.find('\0');
                if (end!=std::string::npos) key.resize(end);
            }
            charge(1);
            set(a,key,value(a3,depth+1,marker));
        }
    }
    const Schema& schema(uint32_t h) {
        if (!(h&2)) {
            if ((h>>2)>=traits.size()) invalid();
            return traits[h>>2];
        }
        if (h&4) fail("ArgumentError","Error #2173: Unsupported externalizable class.");
        checkSize(traits.size()+1);
        Schema s;
        s.alias=text(true);
        s.dynamic=(h&8)!=0;
        charge(h>>4);
        for (uint32_t i=0;i<(h>>4);++i) s.fields.push_back(text(true));
        traits.emplace_back(std::move(s));
        return traits.back();
    }
    Atom complex3(int marker,int depth) {
        auto h=u29();
        auto n=h>>1;
        if (!(h&1)) {
            if (n>=objects.size()) invalid();
            return objects[n];
        }
        switch (marker) {
        case 7: case 11:
            return remember(construct(systemClass("XML"),{as3rt_make_string(raw(n))}),true);
        case 8: return remember(construct(systemClass("Date"),{as3rt_double(number())}),true);
        case 9: {
            charge(n);
            auto a=remember(as3rt_new_array(),true);
            named(a,true,depth);
            for (uint32_t i=0;i<n;++i) set(a,std::to_string(i),value(true,depth+1));
            return a;
        }
        case 10: {
            const auto& s=schema(h);
            auto a=instance(s.alias,true);
            for (const auto& k:s.fields) set(a,k,value(true,depth+1));
            if (s.dynamic) named(a,true,depth);
            return a;
        }
        case 12: {
            auto* p=take(n);
            auto a=remember(construct(systemClass("ByteArray")),true);
            flashApiWriteBytes(a,p,n,0);
            checkScript();
            return a;
        }
        case 13: case 14: case 15: case 16: {
            charge(n);
            auto fixed=as3rt_boolv(octet()!=0);
            auto element=marker==13 ? systemClass("int") : marker==14 ? systemClass("uint") :
                marker==15 ? systemClass("Number") : resolveAlias(text(true));
            if (!element) element=systemClass("Object");
            auto a=remember(construct(as3rt_vector_class(element),{as3rt_int(n),fixed}),true);
            for (uint32_t i=0;i<n;++i) {
                auto v=marker==13 ? as3rt_int(int32_t(dword())) :
                       marker==14 ? as3rt_double(dword()) :
                       marker==15 ? as3rt_double(number()) : value(true,depth+1);
                set(a,std::to_string(i),v);
            }
            return a;
        }
        case 17: {
            charge(n);
            auto a=remember(construct(systemClass("Dictionary"),{as3rt_boolv(octet()!=0)}),true);
            for (uint32_t i=0;i<n;++i) {
                auto key=value(true,depth+1);
                auto val=value(true,depth+1);
                as3rt_dict_set(a,key,val);
                checkScript();
            }
            return a;
        }
        default: invalid();
        }
    }
    Atom value(bool a3,int depth,int marker=-1) {
        checkDepth(depth);
        if (marker<0) marker=octet();
        if (a3) {
            switch (marker) {
            case 0: return as3rt_undefined();
            case 1: return as3rt_null();
            case 2: case 3: return as3rt_boolv(marker==3);
            case 4: {
                auto v=u29();
                return as3rt_int((v&0x10000000) ? int32_t(v)-0x20000000 : int32_t(v));
            }
            case 5: return as3rt_double(number());
            case 6: return as3rt_make_string(text(true));
            default:
                if (marker>17) invalid();
                return complex3(marker,depth);
            }
        }
        switch (marker) {
        case 0: return as3rt_double(number());
        case 1: return as3rt_boolv(octet()!=0);
        case 2: return as3rt_make_string(text(false));
        case 3: case 16: {
            auto a=instance(marker==16 ? text(false) : "",false);
            named(a,false,depth);
            return a;
        }
        case 5: return as3rt_null();
        case 7: {
            auto index=word();
            if (index>=legacy.size()) invalid();
            return legacy[index];
        }
        case 8: case 10: {
            auto n=dword();
            charge(n);
            auto a=remember(as3rt_new_array(),false);
            if (marker==8) {
                set(a,"length",as3rt_int(n));
                named(a,false,depth);
            } else {
                for (uint32_t i=0;i<n;++i) as3rt_array_push(a,value(false,depth+1));
            }
            return a;
        }
        case 11: {
            auto n=number();
            word();
            return remember(construct(systemClass("Date"),{as3rt_double(n)}),false);
        }
        case 12: return as3rt_make_string(raw(dword()));
        case 15: return remember(construct(systemClass("XML"),{as3rt_make_string(raw(dword()))}),false);
        case 17: return value(true,depth+1);
        default: return as3rt_undefined();
        }
    }
};

Atom readObject(Atom self,int argc,Atom*) {
    if (argc!=0) {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
        return as3rt_undefined();
    }
    auto data=flashApiSnapshotBytes(self);
    if (!data) return as3rt_undefined();
    Reader stream(*data,uintField(self,"position"));
    Atom result=as3rt_undefined();
    try {
        result=stream.value(uintField(self,"objectEncoding")!=0,0);
    } catch (StreamError&) {
    } catch (const std::bad_alloc&) {
        as3rt_raise_error("MemoryError","AMF allocation failed.");
    }
    as3rt_set_prop(self,"position",as3rt_double(double(stream.pos)));
    return result;
}
Atom writeObject(Atom self,int argc,Atom* argv) {
    if (argc!=1) {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
        return as3rt_undefined();
    }
    try {
        size_t pos=uintField(self,"position");
        Writer stream;
        stream.value(argv[0],uintField(self,"objectEncoding")!=0,0);
        checkScript();
        if (pos>byteLimit || stream.data.size()>byteLimit-pos)
            fail("RangeError","Invalid ByteArray length.");
        flashApiWriteBytes(self,stream.data.data(),stream.data.size(),pos);
        checkScript();
        as3rt_set_prop(self,"position",as3rt_double(double(pos+stream.data.size())));
    } catch (StreamError&) {
    } catch (const std::bad_alloc&) {
        as3rt_raise_error("MemoryError","AMF allocation failed.");
    }
    return as3rt_undefined();
}
// Local storage lives under the imported game. The script name and
// localPath are keys, never file paths. Keep live objects on the class so
// references participate in the ordinary AVM2 lifetime and reset.
static std::filesystem::path sharedPath(Atom self) {
    const auto id=as3rt_to_string(as3rt_get_own_prop(self,"__localId"));
    if (id.size()!=64 || id.find_first_not_of("0123456789abcdef")!=std::string::npos) return {};
    return std::filesystem::path("data")/"local"/(id+".amf");
}
static Atom flushLocal(Atom self,int,Atom*) {
    auto path=sharedPath(self);
    if (path.empty()) return as3rt_undefined();
    try {
        Writer writer;
        writer.value(as3rt_get_prop(self,"data"),true,0);
        checkScript();
        if (writer.data.size()>byteLimit) fail("RangeError","SharedObject is too large.");
        std::filesystem::create_directories(path.parent_path());
        auto tmp=path;tmp+=".tmp";
        std::ofstream out(tmp,std::ios::binary|std::ios::trunc);
        out.write(reinterpret_cast<const char*>(writer.data.data()),writer.data.size());
        out.close();
        if (out) {
            std::filesystem::rename(tmp,path);
            return as3rt_make_string("flushed");
        }
    } catch (StreamError&) { return as3rt_undefined(); }
      catch (const std::exception&) {}
    as3rt_raise_error("IOError","Cannot save local shared object.");
    return as3rt_undefined();
}
static Atom clearLocal(Atom self,int,Atom*) {
    std::error_code ec;
    auto file=sharedPath(self);
    if (!file.empty()) std::filesystem::remove(file,ec);
    as3rt_set_prop(self,"data",as3rt_new_object("Object"));
    return as3rt_undefined();
}
static Atom getLocal(Atom,int argc,Atom* argv) {
    if (!argc) {
        as3rt_raise_error("ArgumentError","Error #1063: SharedObject.getLocal requires a name.");
        return as3rt_undefined();
    }
    auto key=as3rt_to_string(argv[0]);
    if (argc>1 && as3rt_tag_of(argv[1])!=4 && as3rt_tag_of(argv[1])!=5)
        key+='\0'+as3rt_to_string(argv[1]);
    const auto id=sha256Hex(reinterpret_cast<const uint8_t*>(key.data()),key.size());
    auto cls=systemClass("SharedObject");
    auto cached=as3rt_get_own_prop(cls,"__so_"+id);
    if (as3rt_tag_of(cached)==7) return cached;
    auto obj=as3rt_new_object("SharedObject");
    as3rt_copy_class_methods(obj,cls);
    as3rt_set_prop(obj,"__localId",as3rt_make_string(id));
    Atom contents=as3rt_new_object("Object");
    std::ifstream in(sharedPath(obj),std::ios::binary|std::ios::ate);
    if (in && in.tellg()>0 && in.tellg()<=std::streamoff(byteLimit)) {
        std::vector<uint8_t> raw(static_cast<size_t>(in.tellg()));
        if (in.seekg(0).read(reinterpret_cast<char*>(raw.data()),raw.size())) {
            try { Reader stream(raw,0); contents=stream.value(true,0); }
            catch (StreamError&) { return as3rt_undefined(); }
        }
    }
    as3rt_set_prop(obj,"data",contents);
    as3rt_set_prop(cls,"__so_"+id,obj);
    return obj;
}
} // namespace

void installObjectStreams(uint64_t g,uint64_t ba) {
    as3rt_class_add_method(ba,"readObject",as3rt_make_host_function("readObject",readObject));
    as3rt_class_add_method(ba,"writeObject",as3rt_make_host_function("writeObject",writeObject));
    if (auto shared=systemClass("SharedObject")) {
        as3rt_class_add_method(shared,"getLocal",as3rt_make_host_function("getLocal",getLocal));
        as3rt_class_add_method(shared,"flush",as3rt_make_host_function("flush",flushLocal));
        as3rt_class_add_method(shared,"clear",as3rt_make_host_function("clear",clearLocal));
    }
    auto encoding=systemClass("ObjectEncoding");
    if (encoding) {
        as3rt_set_prop(encoding,"AMF0",as3rt_int(0));
        as3rt_set_prop(encoding,"AMF3",as3rt_int(3));
        as3rt_set_prop(encoding,"DEFAULT",as3rt_int(3));
    }
    auto put=[g](const std::string& name,Method method) {
        auto fn=as3rt_make_host_function(name,method);
        as3rt_set_global(name,fn);
        as3rt_set_prop(g,name,fn);
        as3rt_set_prop(g,"flash.net:"+name,fn);
        as3rt_set_package_class("flash.net."+name,fn);
    };
    put("registerClassAlias",registerAlias);
    put("getClassByAlias",getAlias);
}
} // namespace bvn
