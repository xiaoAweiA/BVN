// Flash API 兼容层（P0 #4 扩展）：Dictionary、ByteArray、XML/XMLList 占位、EmbeddedMovieClip、ApplicationDomain、
// Loader/LoaderInfo、TextField/TextFormat、SimpleButton、Graphics、TweenLite 等最小真实实现（接入原版启动链）。
// 目标：让 FighterTester.initialize → MainGame.initlize → ResUtils.initalize 的调用链能真实跑到缺什么报什么。
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "flash_api.hpp"
#include "bvn/domain_memory.hpp"
#include "io/flash_io.hpp"
#include "mods/mod_assets.hpp"
#include "io/flash_loader_info.hpp"
#include "drawing/flash_drawing.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <map>
#include <vector>
#include <zlib.h>

namespace bvn {

static uint64_t argAt(int argc, uint64_t* argv, int i) { return (argv && i < argc) ? argv[i] : as3rt_undefined(); }
static std::string argStr(int argc, uint64_t* argv, int i) { return as3rt_to_string(argAt(argc, argv, i)); }
static double argNum(int argc, uint64_t* argv, int i) { return as3rt_to_number(argAt(argc, argv, i)); }

// ---- Dictionary ----
uint64_t FlashApi::dictionaryCtorHost(uint64_t self,int n,uint64_t* args) {
    as3rt_dictionary_weak(self,n && as3rt_to_bool(args[0]));
    return as3rt_undefined();
}
uint64_t FlashApi::dictSetHost(uint64_t self, int argc, uint64_t* argv) {
    as3rt_dict_set(self, argAt(argc, argv, 0), argAt(argc, argv, 1));
    return as3rt_undefined();
}
uint64_t FlashApi::dictGetHost(uint64_t self, int argc, uint64_t* argv) {
    return as3rt_dict_get(self, argAt(argc, argv, 0));
}
uint64_t FlashApi::objectGetHost(uint64_t, int, uint64_t* argv) { (void)argv; return as3rt_undefined(); }

// ---- ByteArray ----
static constexpr size_t byteArrayLimit=256u*1024*1024;
static uint32_t asUint(uint64_t value) {
    const auto n=as3rt_to_number(value);
    return std::isfinite(n) ? uint32_t(int64_t(std::fmod(n,4294967296.))) : 0;
}
struct ByteStorage {
    // AIR retains bytes above a shortened length within the same buffer.
    // Keep the high-water mark in bytes->size(), never in uninitialized capacity.
    // A Loader keeps the exact bytes it received. Cursor, endian and length
    // remain independent even when multiple buffers share a large SWF.
    std::shared_ptr<std::vector<uint8_t>> bytes=std::make_shared<std::vector<uint8_t>>();
    const std::vector<uint8_t>& view() const { return *bytes; }
    bool writable() {
        if (bytes.use_count()==1) return true;
        try { bytes=std::make_shared<std::vector<uint8_t>>(*bytes); }
        catch (const std::bad_alloc&) {
            as3rt_raise_error("MemoryError","Cannot copy ByteArray storage");
            return false;
        }
        return true;
    }
    bool share(const std::shared_ptr<std::vector<uint8_t>>& source,size_t n) {
        if (n<4096 || n>byteArrayLimit || source->size()!=n || bytes->size()>n) return false;
        const bool grows=n>length;
        bytes=source;
        length=n;
        if (grows && position>n) position=n;
        return true;
    }
    size_t length=0,position=0;
    bool littleEndian=false;
    uint32_t encoding=3;
    size_t available() const { return position<length ? length-position : 0; }

    bool resize(size_t size) {
        if (size>byteArrayLimit) {
            as3rt_raise_error("RangeError","Invalid ByteArray length");
            return false;
        }
        try {
            if (size>bytes->size()) {
                if (!writable()) return false;
                bytes->resize(size);
            }
        }
        catch (const std::bad_alloc&) {
            as3rt_raise_error("MemoryError","Cannot allocate ByteArray storage");
            return false;
        }
        length=size;
        if (position>size) position=size;
        return true;
    }
    bool prepareWrite(size_t count) {
        if (position>byteArrayLimit || count>byteArrayLimit-position) {
            as3rt_raise_error("RangeError","Invalid ByteArray write");
            return false;
        }
        return (position+count<=length || resize(position+count)) && writable();
    }
    bool prepareRead(size_t count) const {
        if (count<=available()) return true;
        as3rt_raise_error("EOFError","Error #2030: End of file was encountered.");
        return false;
    }
    uint64_t writeNumber(uint64_t num,unsigned width) {
        if (prepareWrite(width)) {
            for (unsigned i=0;i<width;++i) {
                auto shift=8*(littleEndian ? i : width-1-i);
                (*bytes)[position++]=uint8_t(num>>shift);
            }
        }
        return as3rt_undefined();
    }
    uint64_t readBits(unsigned width) {
        uint64_t num=0;
        for (unsigned i=0;i<width;++i) {
            auto shift=8*(littleEndian ? i : width-1-i);
            num|=uint64_t(view()[position++])<<shift;
        }
        return num;
    }
    uint64_t readNumber(unsigned width,bool sign) {
        if (!prepareRead(width)) return as3rt_undefined();
        auto num=uint32_t(readBits(width));
        if (sign && width<4 && (num & (1u<<(8*width-1)))) num|=~0u<<(8*width);
        return as3rt_pack(sign ? 1 : 2,num);
    }
    bool utf8BOM(size_t start,size_t count) const {
        const auto& data=view();
        return count>=3 && data[start]==0xef && data[start+1]==0xbb && data[start+2]==0xbf;
    }
    uint64_t readText(size_t count) {
        if (!prepareRead(count)) return as3rt_undefined();
        if (!count) return as3rt_make_string("");
        auto start=position+(utf8BOM(position,count) ? 3 : 0);
        position+=count;
        const auto& data=view();
        auto first=data.begin()+start;
        auto end=std::find(first,data.begin()+position,0);
        return as3rt_make_string(std::string(first,end));
    }
    uint64_t asString() const {
        const auto& data=view();
        if (length>=2 && ((data[0]==0xff && data[1]==0xfe) || (data[0]==0xfe && data[1]==0xff))) {
            std::u16string result;
            result.reserve((length-2)/2);
            for (size_t i=2;i+1<length;i+=2)
                result.push_back(char16_t(data[0]==0xff ? data[i]+256*data[i+1] : 256*data[i]+data[i+1]));
            return as3rt_make_string_utf16(result);
        }
        auto start=utf8BOM(0,length) ? 3 : 0;
        return as3rt_make_string(std::string(data.begin()+start,data.begin()+length));
    }
};
static std::map<uint64_t,ByteStorage> g_ba;
static bool byteArrayField(void* context,std::string_view name,uint64_t& value,bool write) {
    auto& b=*static_cast<ByteStorage*>(context);
    if (name=="objectEncoding") {
        if (write) {
            auto encoding=asUint(value);
            if (encoding==0 || encoding==3) b.encoding=encoding;
            else as3rt_raise_error("ArgumentError","Error #2008: Invalid objectEncoding.");
        } else value=as3rt_int(int(b.encoding));
        return true;
    }
    if (name=="length") {
        if (write) b.resize(asUint(value));
        else value=as3rt_int(int(b.length));
        return true;
    }
    if (name=="bytesAvailable") {
        if (write) as3rt_raise_error("ReferenceError","Error #1074: Illegal write to read-only property bytesAvailable.");
        else value=as3rt_pack(2,b.available());
        return true;
    }
    if (name=="position") {
        if (write) b.position=asUint(value);
        else value=b.position<=0x7fffffff ? as3rt_int(int(b.position)) : as3rt_pack(2,b.position);
        return true;
    }
    if (name=="endian") {
        if (write) {
            auto order=as3rt_to_string(value);
            if (order=="bigEndian" || order=="littleEndian") b.littleEndian=order=="littleEndian";
            else as3rt_raise_error("ArgumentError","Invalid ByteArray endian");
        } else value=as3rt_make_string(b.littleEndian ? "littleEndian" : "bigEndian");
        return true;
    }
    if (name.empty() || name.front()<'0' || name.front()>'9' || (name.size()>1 && name.front()=='0')) return false;
    uint32_t index=0;
    const auto end=name.data()+name.size();
    auto parsed=std::from_chars(name.data(),end,index);
    if (parsed.ec!=std::errc{} || parsed.ptr!=end || index==0xffffffffu) return false;
    if (!write) {
        if (index>=b.length) return false;
        value=as3rt_int(b.view()[index]);
    } else {
        if (index>=b.length && !b.resize(size_t(index)+1)) return true;
        if (b.writable()) (*b.bytes)[index]=uint8_t(asUint(value));
    }
    return true;
}
// Two loaded SWFs can export a ByteArray subclass with the same QName.
static std::map<std::pair<int,std::string>,std::vector<uint8_t>> g_embedBytes;
void flashApiRegisterEmbeddedBytes(const std::string& clsName,const std::vector<uint8_t>& bytes,int domainId) {
    std::string name=clsName;
    std::replace(name.begin(),name.end(),':','.');
    g_embedBytes[{domainId,name}]=bytes;
    // SymbolClass may point at an existing exported class inherited from
    // the parent domain. Its constructor runs in the defining domain.
    // Only associate exact public QNames, never search siblings by tail.
    std::string qname=name;
    const auto dot=qname.rfind('.');
    if (dot!=std::string::npos) qname[dot]=':';
    int owner=-1;
    for (int d=as3rt_domain_parent(domainId), depth=0; d>=0 && depth<32;
         d=as3rt_domain_parent(d),++depth) {
        if (!as3rt_domain_exported_class(d,qname)) break;
        owner=d;
    }
    if (owner>=0) g_embedBytes.try_emplace(std::make_pair(owner,name),bytes);
}
static uint64_t baHandle(uint64_t obj) { return as3rt_tag_of(obj) == 7 ? as3rt_payload(obj) : 0; }
bool flashApiIsByteArray(uint64_t obj) { return g_ba.count(baHandle(obj))!=0; }
std::shared_ptr<const std::vector<uint8_t>> flashApiSnapshotBytes(uint64_t obj) {
    auto it=g_ba.find(baHandle(obj));
    if (it==g_ba.end()) return {};
    const auto& storage=it->second;
    if (storage.length==storage.view().size()) return storage.bytes;
    return std::make_shared<std::vector<uint8_t>>(
        storage.view().begin(),storage.view().begin()+storage.length);
}
bool flashApiShareFullBytes(uint64_t obj,const std::shared_ptr<std::vector<uint8_t>>& bytes) {
    auto it=g_ba.find(baHandle(obj));
    return it!=g_ba.end() && it->second.share(bytes,bytes->size());
}
bool flashApiReadBytes(uint64_t obj, std::vector<uint8_t>& out) {
    uint64_t h = baHandle(obj);
    auto it = g_ba.find(h);
    if (it == g_ba.end()) return false;
    out.assign(it->second.view().begin(),it->second.view().begin()+it->second.length);
    return true;
}
// Borrow for a single native operation only. The next ByteArray write or
// callback into AS3 may invalidate the pointer.
const uint8_t* flashApiByteRange(uint64_t obj, size_t offset, size_t length) {
    auto it=g_ba.find(baHandle(obj));
    if (it==g_ba.end() || !length || offset>it->second.length ||
        length>it->second.length-offset) return nullptr;
    return it->second.view().data()+offset;
}
void flashApiSetBytes(uint64_t obj, const std::vector<uint8_t>& bytes) {
    auto& b=g_ba[baHandle(obj)];
    b.bytes=std::make_shared<std::vector<uint8_t>>(bytes);
    b.length=b.view().size();
    as3rt_set_prop(obj, "length", as3rt_int((int)bytes.size()));
}
void flashApiWriteBytes(uint64_t obj,const uint8_t* p,size_t n,size_t off) {
    if (!n || off>byteArrayLimit || n>byteArrayLimit-off) return;
    auto& b=g_ba[baHandle(obj)];
    if (b.length<off+n && !b.resize(off+n)) return;
    if (b.writable()) std::memcpy(b.bytes->data()+off,p,n);
}
void flashApiAppendBytes(uint64_t obj, const uint8_t* p, size_t n) {
    flashApiWriteBytes(obj,p,n,g_ba[baHandle(obj)].length);
}

uint64_t FlashApi::byteArrayCtorHost(uint64_t self, int argc, uint64_t* argv) {
    auto& buffer=g_ba[baHandle(self)];
    if (!buffer.writable()) return as3rt_undefined();
    auto& v=*buffer.bytes;
    // std::map keeps the storage address stable when other ByteArrays are created.
    as3rt_native_fields(self,&buffer,byteArrayField);
    as3rt_set_prop(self,"objectEncoding",as3rt_get_prop(as3rt_class_get("ByteArray"),"defaultObjectEncoding"));
    as3rt_set_prop(self,"position",as3rt_int(0));
    as3rt_set_prop(self,"endian",as3rt_make_string("bigEndian"));
    if (getenv("BVN_RT_DBG")) fprintf(stderr, "[ba] ctor self cls=[%s] argc=%d embed=%zu%c", as3rt_object_class_name(self).c_str(), argc, g_embedBytes.size(), 10);
    if (argc == 0) {
        // 内嵌 ByteArray 子类（Embed [Embed] 生成的 "...ByteArray" 类）：填充 DefineBinaryData 字节
        std::string cn = as3rt_object_class_name(self);
        std::replace(cn.begin(),cn.end(),':','.');
        auto it=g_embedBytes.find({as3rt_domain_current(),cn});
        if (it != g_embedBytes.end()) {
            v = it->second;
            buffer.length=v.size();
            as3rt_set_prop(self, "length", as3rt_int((int)v.size()));
            return as3rt_undefined();
        }
    }
    if (argc >= 1) {
        uint64_t src = argAt(argc, argv, 0);
        if (g_ba.count(baHandle(src))) flashApiReadBytes(src,v);
        else { std::string s = as3rt_to_string(src); v.assign(s.begin(), s.end()); }
    }
    as3rt_set_prop(self, "length", as3rt_int((int)v.size()));
    return as3rt_undefined();
}
uint64_t FlashApi::byteArrayCtor(uint64_t self, int argc, uint64_t* argv) { return byteArrayCtorHost(self, argc, argv); }
static ByteStorage* byteArrayArgument(uint64_t value) {
    auto type=as3rt_tag_of(value);
    if (type==7) {
        auto it=g_ba.find(baHandle(value));
        if (it!=g_ba.end()) return &it->second;
    }
    if (type==4 || type==5)
        as3rt_raise_error("TypeError","Error #2007: Parameter bytes must be non-null.");
    else as3rt_raise_error("TypeError","Error #1034: Cannot convert value to ByteArray.");
    return nullptr;
}
bool writeEncodedImage(uint64_t bytes,const std::vector<uint8_t>& image) {
    auto* q=byteArrayArgument(bytes);
    if (!q || !q->prepareWrite(image.size())) return false;
    if (!image.empty()) std::memcpy(q->bytes->data()+q->position,image.data(),image.size());
    q->position+=image.size();
    return true;
}
bool consumePixelWords(uint64_t bytes,size_t requested,
                       const std::function<bool(const uint8_t*,size_t,bool)>& consume) {
    auto* q=byteArrayArgument(bytes);
    if (!q) return false;
    size_t count=std::min(requested,q->available()/4);
    if (count && !consume(q->view().data()+q->position,count,q->littleEndian)) return false;
    q->position+=count*4;
    if (count==requested) return true;
    as3rt_raise_error("Error","Error #2030: End of file was encountered.");
    return false;
}
bool appendPixelWords(uint64_t bytes,size_t count,
                      const std::function<void(uint8_t*,bool)>& emit) {
    auto* q=byteArrayArgument(bytes);
    if (!q || !count) return q!=nullptr;
    if (count>byteArrayLimit/4 || !q->prepareWrite(count*4)) return false;
    emit(q->bytes->data()+q->position,q->littleEndian);
    q->position+=count*4;
    return true;
}
uint64_t FlashApi::byteArrayReadBytes(uint64_t self,int argc,uint64_t* argv) {
    auto& src=g_ba[baHandle(self)];
    auto* dst=byteArrayArgument(argAt(argc,argv,0));
    if (!dst) return as3rt_undefined();
    const size_t offset=asUint(argAt(argc,argv,1));
    size_t n=asUint(argAt(argc,argv,2));
    if (!n) n=src.available();
    // AIR checks EOF before growing the target. Even an empty read can
    // extend it to offset. Do not seek the destination's stream cursor.
    if (!src.prepareRead(n)) return as3rt_undefined();
    if (offset>byteArrayLimit || n>byteArrayLimit-offset) {
        as3rt_raise_error("RangeError","Error #2006: The supplied index is out of bounds.");
        return as3rt_undefined();
    }
    if (!offset && !src.position && n==src.length && dst->share(src.bytes,n)) {
        src.position=n;
        return as3rt_undefined();
    }
    if (offset+n>dst->length && !dst->resize(offset+n)) return as3rt_undefined();
    if (n) {
        // The destination may be the source. Resolve pointers after resizing.
        if (!dst->writable()) return as3rt_undefined();
        std::memmove(dst->bytes->data()+offset,src.view().data()+src.position,n);
        src.position+=n;
    }
    return as3rt_undefined();
}
uint64_t FlashApi::byteArrayWriteBytes(uint64_t self,int argc,uint64_t* argv) {
    auto& dst=g_ba[baHandle(self)];
    auto* source=byteArrayArgument(argAt(argc,argv,0));
    if (!source) return as3rt_undefined();
    const size_t offset=asUint(argAt(argc,argv,1));
    size_t n=asUint(argAt(argc,argv,2));
    if (offset>source->length || n>source->length-offset) {
        as3rt_raise_error("RangeError","Error #2006: The supplied index is out of bounds.");
        return as3rt_undefined();
    }
    if (!n) n=source->length-offset;
    if (!offset && !dst.position && n==source->length && dst.share(source->bytes,n)) {
        dst.position=n;
        return as3rt_undefined();
    }
    if (n && dst.prepareWrite(n)) {
        // writeBytes may copy from a range of the same ByteArray.
        std::memmove(dst.bytes->data()+dst.position,source->view().data()+offset,n);
        dst.position+=n;
    }
    return as3rt_undefined();
}
static uint64_t writeText(uint64_t self,const std::string& text,bool prefix) {
    auto& b=g_ba[baHandle(self)];
    if (prefix && text.size()>65535) {
        as3rt_raise_error("RangeError","ByteArray.writeUTF string is too long");
        return as3rt_undefined();
    }
    if (!b.prepareWrite(text.size()+(prefix ? 2 : 0))) return as3rt_undefined();
    if (prefix) b.writeNumber(uint32_t(text.size()),2);
    std::copy(text.begin(),text.end(),b.bytes->begin()+b.position);
    b.position+=text.size();
    return as3rt_undefined();
}
uint64_t FlashApi::byteArrayWriteUTF(uint64_t self,int argc,uint64_t* argv) {
    return writeText(self,argStr(argc,argv,0),true);
}
static UINT stringCodePage(std::string name) {
    for (char& c:name) if (c>='A' && c<='Z') c+=32;
    if (name=="utf-8" || name=="utf8") return CP_UTF8;
    if (name=="gbk" || name=="gb2312" || name=="cp936") return 936;
    if (name=="gb18030") return 54936;
    if (name=="big5") return 950;
    if (name=="shift_jis" || name=="shift-jis") return 932;
    if (name=="ascii" || name=="us-ascii") return 20127;
    if (name=="iso-8859-1") return 28591;
    if (name=="windows-1252") return 1252;
    if (name=="utf-16" || name=="utf-16le" || name=="unicode") return 1200;
    if (name=="utf-16be") return 1201;
    return CP_ACP;
}
static std::string transcodeBytes(const std::string& bytes,UINT from,UINT to) {
    if (from==to || bytes.empty()) return bytes;
    std::wstring wide;
    if (from==1200 || from==1201) {
        wide.resize(bytes.size()/2);
        for (size_t i=0;i<wide.size();++i)
            wide[i]=uint8_t(bytes[2*i+(from==1201)]) | uint8_t(bytes[2*i+(from==1200)])<<8;
    } else {
        int n=MultiByteToWideChar(from,0,bytes.data(),int(bytes.size()),nullptr,0);
        if (n<=0) return {};
        wide.resize(n);
        MultiByteToWideChar(from,0,bytes.data(),int(bytes.size()),wide.data(),n);
    }
    if (to==1200 || to==1201) {
        std::string result(reinterpret_cast<const char*>(wide.data()),wide.size()*2);
        if (to==1201) for (size_t i=0;i<result.size();i+=2) std::swap(result[i],result[i+1]);
        return result;
    }
    int n=WideCharToMultiByte(to,0,wide.data(),int(wide.size()),nullptr,0,nullptr,nullptr);
    if (n<=0) return {};
    std::string result(n,0);
    WideCharToMultiByte(to,0,wide.data(),int(wide.size()),result.data(),n,nullptr,nullptr);
    return result;
}
uint64_t FlashApi::byteArrayWriteMultiByte(uint64_t self,int argc,uint64_t* argv) {
    return writeText(self,transcodeBytes(argStr(argc,argv,0),CP_UTF8,stringCodePage(argStr(argc,argv,1))),false);
}
uint64_t FlashApi::byteArrayReadMultiByte(uint64_t self,int argc,uint64_t* argv) {
    auto& b=g_ba[baHandle(self)];
    const auto count=asUint(argAt(argc,argv,0));
    auto from=stringCodePage(argStr(argc,argv,1));
    if (from==CP_UTF8) return b.readText(count);
    if (!b.prepareRead(count)) return as3rt_undefined();
    auto start=b.view().begin()+b.position;
    b.position+=count;
    return as3rt_make_string(transcodeBytes(std::string(start,start+count),from,CP_UTF8));
}
uint64_t FlashApi::byteArrayWriteUTFBytes(uint64_t self,int argc,uint64_t* argv) {
    return writeText(self,argStr(argc,argv,0),false);
}
uint64_t FlashApi::byteArrayReadUTF(uint64_t self,int,uint64_t*) {
    auto& b=g_ba[baHandle(self)];
    auto count=b.readNumber(2,false);
    return as3rt_exception_pending() ? as3rt_undefined() : b.readText(as3rt_payload(count));
}
uint64_t FlashApi::byteArrayReadUTFBytes(uint64_t self,int argc,uint64_t* argv) {
    return g_ba[baHandle(self)].readText(asUint(argAt(argc,argv,0)));
}
uint64_t FlashApi::byteArrayWriteInt(uint64_t self,int argc,uint64_t* argv) {
    return g_ba[baHandle(self)].writeNumber(asUint(argAt(argc,argv,0)),4);
}
uint64_t FlashApi::byteArrayWriteShort(uint64_t self,int argc,uint64_t* argv) {
    return g_ba[baHandle(self)].writeNumber(asUint(argAt(argc,argv,0)),2);
}
uint64_t FlashApi::byteArrayWriteByte(uint64_t self,int argc,uint64_t* argv) {
    return g_ba[baHandle(self)].writeNumber(asUint(argAt(argc,argv,0)),1);
}
uint64_t FlashApi::byteArrayReadInt(uint64_t self,int,uint64_t*) {
    return g_ba[baHandle(self)].readNumber(4,true);
}
uint64_t FlashApi::byteArrayReadShort(uint64_t self,int,uint64_t*) {
    return g_ba[baHandle(self)].readNumber(2,true);
}
uint64_t FlashApi::byteArrayReadByte(uint64_t self,int,uint64_t*) {
    return g_ba[baHandle(self)].readNumber(1,true);
}
uint64_t FlashApi::byteArrayReadUnsignedInt(uint64_t self,int,uint64_t*) {
    return g_ba[baHandle(self)].readNumber(4,false);
}
uint64_t FlashApi::byteArrayReadUnsignedShort(uint64_t self,int,uint64_t*) {
    return g_ba[baHandle(self)].readNumber(2,false);
}
uint64_t FlashApi::byteArrayReadUnsignedByte(uint64_t self,int,uint64_t*) {
    return g_ba[baHandle(self)].readNumber(1,false);
}
uint64_t FlashApi::byteArrayGetLength(uint64_t self,int,uint64_t*) {
    return as3rt_int(int(g_ba[baHandle(self)].length));
}
uint64_t FlashApi::byteArraySetLength(uint64_t self,int argc,uint64_t* argv) {
    g_ba[baHandle(self)].resize(asUint(argAt(argc,argv,0)));
    return as3rt_undefined();
}
uint64_t FlashApi::byteArrayClear(uint64_t self,int,uint64_t*) {
    auto& b=g_ba[baHandle(self)];
    b.bytes=std::make_shared<std::vector<uint8_t>>();
    b.length=b.position=0;
    return as3rt_undefined();
}
uint64_t FlashApi::byteArrayReadBoolean(uint64_t self,int,uint64_t*) {
    auto& b=g_ba[baHandle(self)];
    return b.prepareRead(1) ? as3rt_boolv(b.readBits(1)!=0) : as3rt_undefined();
}
uint64_t FlashApi::byteArrayWriteBoolean(uint64_t self,int argc,uint64_t* argv) {
    return g_ba[baHandle(self)].writeNumber(as3rt_to_bool(argAt(argc,argv,0)) ? 1 : 0,1);
}
uint64_t FlashApi::byteArrayReadFloat(uint64_t self,int,uint64_t*) {
    auto& b=g_ba[baHandle(self)];
    if (!b.prepareRead(4)) return as3rt_undefined();
    uint32_t bits=uint32_t(b.readBits(4));
    float f;
    std::memcpy(&f,&bits,4);
    return as3rt_double(f);
}
uint64_t FlashApi::byteArrayWriteFloat(uint64_t self,int argc,uint64_t* argv) {
    float f=float(as3rt_to_number(argAt(argc,argv,0)));
    uint32_t bits;
    std::memcpy(&bits,&f,4);
    return g_ba[baHandle(self)].writeNumber(bits,4);
}
uint64_t FlashApi::byteArrayReadDouble(uint64_t self,int,uint64_t*) {
    auto& b=g_ba[baHandle(self)];
    if (!b.prepareRead(8)) return as3rt_undefined();
    uint64_t bits=b.readBits(8);
    double d;
    std::memcpy(&d,&bits,8);
    return as3rt_double(d);
}
uint64_t FlashApi::byteArrayWriteDouble(uint64_t self,int argc,uint64_t* argv) {
    double d=as3rt_to_number(argAt(argc,argv,0));
    uint64_t bits;
    std::memcpy(&bits,&d,8);
    return g_ba[baHandle(self)].writeNumber(bits,8);
}
uint64_t FlashApi::byteArrayToString(uint64_t self,int,uint64_t*) {
    return g_ba[baHandle(self)].asString();
}
static uint64_t packByteArray(uint64_t self,int windowBits) {
    auto& b=g_ba[baHandle(self)];
    auto error=[] {
        as3rt_raise_error("IOError","Error #2058: There was an error compressing the data.");
        return as3rt_undefined();
    };
    z_stream stream{};
    if (b.length>byteArrayLimit ||
        deflateInit2(&stream,Z_DEFAULT_COMPRESSION,Z_DEFLATED,windowBits,8,Z_DEFAULT_STRATEGY)!=Z_OK)
        return error();
    struct End { z_stream& stream; ~End() { deflateEnd(&stream); } } end{stream};
    stream.next_in=b.bytes->data();
    stream.avail_in=uInt(b.length);
    std::vector<uint8_t> out;
    try {
        for (;;) {
            const auto start=out.size();
            out.resize(std::min(start+32768,byteArrayLimit+1));
            stream.next_out=out.data()+start;
            stream.avail_out=uInt(out.size()-start);
            const int status=deflate(&stream,Z_FINISH);
            out.resize(stream.total_out);
            if (out.size()>byteArrayLimit) return error();
            if (status==Z_STREAM_END) break;
            if (status!=Z_OK || out.size()==start) return error();
        }
    } catch (const std::bad_alloc&) {
        return error();
    }
    b.bytes=std::make_shared<std::vector<uint8_t>>(std::move(out));
    b.length=b.position=b.view().size();
    return as3rt_undefined();
}
uint64_t FlashApi::byteArrayDeflate(uint64_t self,int,uint64_t*) {
    return packByteArray(self,-MAX_WBITS);
}
uint64_t FlashApi::byteArrayCompress(uint64_t self,int argc,uint64_t* argv) {
    auto algorithm=argc && as3rt_tag_of(argv[0])!=5 ? argStr(argc,argv,0) : "zlib";
    if (algorithm=="zlib") return packByteArray(self,MAX_WBITS);
    if (algorithm=="deflate") return packByteArray(self,-MAX_WBITS);
    as3rt_raise_error("ArgumentError","Error #2008: Unsupported ByteArray compression algorithm.");
    return as3rt_undefined();
}
static uint64_t unpackByteArray(uint64_t self,int windowBits) {
    // Keep the original bytes and position intact for catch handlers on failure.
    auto& buffer=g_ba[baHandle(self)];
    auto& input=*buffer.bytes;
    auto error=[] {
        as3rt_raise_error("IOError","Error #2058: There was an error decompressing the data.");
        return as3rt_undefined();
    };
    z_stream stream{};
    if (!buffer.length || buffer.length>byteArrayLimit || inflateInit2(&stream,windowBits)!=Z_OK) return error();
    struct End { z_stream& stream; ~End() { inflateEnd(&stream); } } end{stream};
    stream.next_in=input.data();
    stream.avail_in=uInt(buffer.length);
    std::vector<uint8_t> output;
    try {
        for (;;) {
            size_t start=output.size();
            output.resize(std::min(start+32768,byteArrayLimit+1));
            stream.next_out=output.data()+start;
            stream.avail_out=uInt(output.size()-start);
            int status=inflate(&stream,Z_NO_FLUSH);
            output.resize(stream.total_out);
            if (output.size()>byteArrayLimit) return error();
            if (status==Z_STREAM_END) break;
            if (status!=Z_OK || output.size()==start) return error();
        }
    } catch (const std::bad_alloc&) {
        return error();
    }
    buffer.bytes=std::make_shared<std::vector<uint8_t>>(std::move(output));
    as3rt_set_prop(self,"length",as3rt_int(int(buffer.view().size())));
    as3rt_set_prop(self,"position",as3rt_int(0));
    return as3rt_undefined();
}
uint64_t FlashApi::byteArrayInflate(uint64_t self, int, uint64_t*) {
    return unpackByteArray(self,-MAX_WBITS);
}
uint64_t FlashApi::byteArrayUncompress(uint64_t self,int argc,uint64_t* argv) {
    auto algorithm=argc && as3rt_tag_of(argv[0])!=5 ? argStr(argc,argv,0) : "zlib";
    if (algorithm=="zlib") return unpackByteArray(self,MAX_WBITS);
    if (algorithm=="deflate") return unpackByteArray(self,-MAX_WBITS);
    as3rt_raise_error("ArgumentError","Error #2008: Unsupported ByteArray compression algorithm.");
    return as3rt_undefined();
}

// ---- EmbeddedMovieClip ----
uint64_t FlashApi::embeddedClipCtorHost(uint64_t self, int argc, uint64_t* argv) {
    // flash.compiler.embed.EmbeddedMovieClip(bytes, width, height)
    if (as3rt_tag_of(self) == 7) {
        if (argc >= 1) as3rt_set_prop(self, "__movieClipData", argv[0]);
        if (argc >= 2) as3rt_set_prop(self, "width", argv[1]);
        if (argc >= 3) as3rt_set_prop(self, "height", argv[2]);
    }
    return as3rt_undefined();
}
uint64_t FlashApi::embeddedClipCtor(uint64_t, int, uint64_t*) { return as3rt_undefined(); }
uint64_t FlashApi::embeddedClipDataHost(uint64_t self, int, uint64_t*) {
    return as3rt_get_prop(self, "__movieClipData");
}

// ---- ApplicationDomain ----
static uint8_t* borrowDomainBytes(uint64_t atom,bool write,size_t& length) {
    auto it=g_ba.find(baHandle(atom));
    if (it==g_ba.end()) return nullptr;
    auto& storage=it->second;
    length=storage.length;
    if (length<minDomainBytes || (write && !storage.writable())) return nullptr;
    return storage.bytes->data();
}
void installDomainMemory(uint64_t ad) {
    bindDomainBytes(borrowDomainBytes);
    as3rt_set_prop(ad,"MIN_DOMAIN_MEMORY_LENGTH",as3rt_int(int(minDomainBytes)));
    as3rt_class_add_getter(ad,"domainMemory",as3rt_make_host_function("getDomainMemory",+[](uint64_t obj,int,uint64_t*) {
        int id=int(as3rt_to_number(as3rt_get_own_prop(obj,"__domainId")));
        return domainBuffer(id);
    }));
    as3rt_class_add_setter(ad,"domainMemory",as3rt_make_host_function("setDomainMemory",+[](uint64_t obj,int argc,uint64_t* argv) {
        int id=int(as3rt_to_number(as3rt_get_own_prop(obj,"__domainId")));
        auto atom=argAt(argc,argv,0);
        if (as3rt_tag_of(atom)==4 || as3rt_tag_of(atom)==5) setDomainBuffer(id,0);
        else if (auto* buffer=byteArrayArgument(atom)) {
            if (buffer->length<minDomainBytes)
                as3rt_raise_error("Error","Error #1506: The specified range is invalid.");
            else setDomainBuffer(id,atom);
        }
        return as3rt_undefined();
    }));
}

uint64_t FlashApi::applicationDomainCtorHost(uint64_t self, int argc, uint64_t* argv) {
    // A null parent exposes the system definitions alone. The caller's
    // domain is inherited only when supplied explicitly to this constructor.
    int parent = -1;
    if (argc >= 1 && as3rt_tag_of(argAt(argc, argv, 0)) == 7) {
        uint64_t pid = as3rt_get_prop(argAt(argc, argv, 0), "__domainId");
        if (as3rt_tag_of(pid) != 5) parent = (int)as3rt_to_number(pid);
    }
    int id = as3rt_domain_new(parent<0 ? as3rt_system_domain() : parent);
    as3rt_set_prop(self, "__domainId", as3rt_int(id));
    as3rt_set_prop(self, "__isAppDomain", as3rt_boolv(true));
    return as3rt_undefined();
}
uint64_t FlashApi::appDomainGetDefinitionHost(uint64_t self, int argc, uint64_t* argv) {
    int id = (int)as3rt_to_number(as3rt_get_prop(self, "__domainId"));
    std::string nm = argStr(argc, argv, 0);
    if (!as3rt_domain_initialized(id) || as3rt_to_bool(as3rt_get_own_prop(self,"__pendingDomain")))
        return as3rt_null();
    uint64_t v = as3rt_materialize_definition(resolveScriptDefinition(id,nm));
    if (!v) {
        // AS3 语义：公有定义缺失 → 抛 ReferenceError
        as3rt_raise_error("ReferenceError", "Error #1065: Variable " + nm + " is not defined.");
        return as3rt_undefined();
    }
    return v;
}
uint64_t FlashApi::appDomainHasDefinitionHost(uint64_t self, int argc, uint64_t* argv) {
    int id = (int)as3rt_to_number(as3rt_get_prop(self, "__domainId"));
    return as3rt_boolv(as3rt_domain_initialized(id) && !as3rt_to_bool(as3rt_get_own_prop(self,"__pendingDomain")) &&
                       as3rt_materialize_definition(resolveScriptDefinition(id,argStr(argc,argv,0)))!=0);
}

// ---- Loader / LoaderInfo ----
uint64_t FlashApi::loaderContextCtorHost(uint64_t self, int argc, uint64_t* argv) {
    // LoaderContext(checkPolicyFile, applicationDomain, securityDomain)
    if (as3rt_tag_of(self) == 7) {
        if (argc >= 1) as3rt_set_prop(self, "checkPolicyFile", argv[0]);
        if (argc >= 2) as3rt_set_prop(self, "applicationDomain", argv[1]);
        if (argc >= 3) as3rt_set_prop(self, "securityDomain", argv[2]);
        as3rt_set_prop(self, "allowCodeImport", as3rt_boolv(false));
    }
    return as3rt_undefined();
}
uint64_t FlashApi::loaderCtorHost(uint64_t self, int, uint64_t*) {
    newLoaderInfo(self);
    if (FlashApi::active) {
        // 同时把 addEventListener/dispatchEvent 绑定到 Loader 自身（Loader 是 DisplayObjectContainer）
        if (!FlashApi::active->display().node(self)) FlashApi::active->display().attachObject(self, 1, nullptr, 0);
    }
    return as3rt_undefined();
}
uint64_t FlashApi::loaderLoadBytesHost(uint64_t self, int argc, uint64_t* argv) {
    uint64_t bytes = argAt(argc, argv, 0);
    if (as3rt_tag_of(as3rt_get_prop(self,"content"))==7) as3rt_call_method(self,"unload",{});
    as3rt_set_prop(self,"__requestURL",as3rt_null());
    uint64_t ctx = argAt(argc, argv, 1);
    std::string field = as3rt_to_string(as3rt_get_prop(self, "__embedField"));
    if (FlashApi::active) {
        FlashApi::PendingLoad pl;
        pl.loaderAtom = self;
        pl.bytesAtom = bytes;
        pl.useContext(ctx);
        pl.embedField = field;
        // Loader.loadBytes 始终异步：本 tick 发起，最早后续 tick 完成（即使 AOT 缓存命中）
        pl.readyTick = FlashApi::active->tickCount + 1;
        FlashApi::active->enqueueLoad(std::move(pl));
    }
    return as3rt_undefined();
}
uint64_t FlashApi::loaderInfoGetAppDomainHost(uint64_t self, int, uint64_t*) {
    return as3rt_get_prop(self, "applicationDomain");
}

// ---- TextField / Sprite / MovieClip / SimpleButton / XML / TweenLite ----
uint64_t FlashApi::textFieldCtorHost(uint64_t self, int, uint64_t* argv) {
    (void)argv;
    if (as3rt_tag_of(self) == 7 && FlashApi::active) {
        auto& dl = FlashApi::active->display();
        if (!dl.node(self)) dl.attachObject(self, 0, nullptr, 0);
        initTextField(*dl.node(self));
    }
    return as3rt_undefined();
}
uint64_t FlashApi::spriteCtorHost(uint64_t self, int, uint64_t*) {
    if (as3rt_tag_of(self) == 7 && FlashApi::active && !FlashApi::active->display().node(self))
        FlashApi::active->display().attachObject(self, 1, nullptr, 0);
    return as3rt_undefined();
}
uint64_t FlashApi::movieClipCtorHost(uint64_t self, int, uint64_t*) {
    if (as3rt_tag_of(self) == 7 && FlashApi::active && !FlashApi::active->display().node(self))
        FlashApi::active->display().attachObject(self, 2, nullptr, 0);
    return as3rt_undefined();
}
uint64_t FlashApi::simpleButtonCtorHost(uint64_t self, int, uint64_t*) {
    if (as3rt_tag_of(self) == 7 && FlashApi::active && !FlashApi::active->display().node(self))
        FlashApi::active->display().attachObject(self, 0, nullptr, 0);
    return as3rt_undefined();
}
uint64_t FlashApi::inputTextCtorHost(uint64_t, int, uint64_t*) { return as3rt_undefined(); }
uint64_t FlashApi::tweenLiteToHost(uint64_t, int argc, uint64_t* argv) {
    uint64_t target = argAt(argc, argv, 0);
    if (as3rt_tag_of(target) == 7 && argc >= 3 && as3rt_tag_of(argAt(argc, argv, 2)) == 7) {
        auto keys = as3rt_object_keys(argAt(argc, argv, 2));
        for (auto& k : keys) {
            if (k == "onComplete" || k == "ease" || k == "delay") continue;
            as3rt_set_prop(target, k, as3rt_get_prop(argAt(argc, argv, 2), k));
        }
    }
    return as3rt_undefined();
}

void FlashApi::processPendingLoads(LoadPhase phase) {
    if (phase==LoadPhase::AfterFrame) {
        std::vector<LoadedMovie> batch;
        batch.swap(loadedMovies_);
        for (const auto& movie:batch) notifyLoadedMovie(movie);
        return;
    }
    if (phase!=LoadPhase::AfterEnter) {
        libraryWarmup.poll(dl_);
        decltype(urlLoadErrors) errs;
        errs.swap(urlLoadErrors);
        for (auto& ue : errs) {
            if (!currentResourceRequest(ue.loaderAtom,ue.ticket)) continue;
            uint64_t info = as3rt_get_prop(ue.loaderAtom, "contentLoaderInfo");
            uint64_t tgt = as3rt_tag_of(info) == 7 ? info : ue.loaderAtom;
            dispatchIoError(dl_,tgt,2035,ue.message);
            loadLog.push_back("loader load url=" + ue.url + " status=error (" + ue.message + ")");
        }
    }
    if (pendingLoads.empty()) return;
    std::vector<PendingLoad> deferred;
    std::vector<PendingLoad> loads;
    loads.swap(pendingLoads);
    // AIR exposes new content between ENTER_FRAME and FRAME_CONSTRUCTED.
    // A whole batch shares one script phase. INIT and COMPLETE run after
    // EXIT_FRAME in newest-first order, subject to cancellation by AS3.
    if (phase==LoadPhase::AfterEnter) std::reverse(loads.begin(),loads.end());
    for (auto& ld : loads) {
        if (!currentResourceRequest(ld.loaderAtom,ld.ticket)) continue;
        if ((phase!=LoadPhase::All && ld.prepared.valid()!=(phase==LoadPhase::AfterEnter)) ||
            ld.readyTick > tickCount || (ld.prepared.valid() &&
            ld.prepared.wait_for(std::chrono::seconds(0))==std::future_status::timeout)) {
            deferred.push_back(std::move(ld));
            continue;
        }
        uint64_t info = as3rt_get_prop(ld.loaderAtom, "contentLoaderInfo");
        if (as3rt_tag_of(info) != 7) continue;
        std::string err;
        LoadedMovie movie;
        bool ok=phase==LoadPhase::AfterEnter ? attachPendingMovie(ld,&err,movie) : resolvePendingLoad(ld,&err);
        if (ok && movie.content) loadedMovies_.push_back(movie);
        if (!ok) {
            // 真实失败：派发 ioError，不派发 COMPLETE（并记录错误，供宿主/验收查询）
            if (!dl_.hasEventListener(info,"ioError")) loadErrors.push_back(err);
            loadLog.push_back("loader status=error ("+err+")");
            dispatchIoError(dl_,info,2124,err);
        }
    }
    if (phase==LoadPhase::AfterEnter) std::reverse(deferred.begin(),deferred.end());
    if (pendingLoads.empty()) pendingLoads.swap(deferred);
    else if (!deferred.empty()) pendingLoads.insert(pendingLoads.begin(),
        std::make_move_iterator(deferred.begin()),std::make_move_iterator(deferred.end()));
}

// ByteArray installs a raw pointer to its backing store in the VM.
bool flashApiOwnsByteStorage(uint64_t id, void* context) {
    auto i = g_ba.find(id);
    return i != g_ba.end() && context == &i->second;
}

void flashApiReleaseUnusedBytes(const std::vector<uint8_t>& marked) {
    for (auto i = g_ba.begin(); i != g_ba.end();) {
        if (i->first < marked.size() && !marked[i->first]) {
            as3rt_native_fields(as3rt_pack(7, i->first), nullptr, nullptr);
            i = g_ba.erase(i);
        } else ++i;
    }
}

} // namespace bvn
