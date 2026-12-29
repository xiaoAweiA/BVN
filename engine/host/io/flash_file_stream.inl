// Included by flash_api_net.cpp in the bvn namespace. AIR's synchronous
// IDataInput/IDataOutput use the same encoding, EOF and AMF rules as
// ByteArray. Only a stream's cursor and access mode are per open handle.
// Writes are scoped to this FlashApi. They never modify a source file.
bool flashApiReadBytes(uint64_t obj,std::vector<uint8_t>& out);
void flashApiSetBytes(uint64_t obj,const std::vector<uint8_t>& data);

namespace stream_io {
using Atom=uint64_t;
constexpr auto limit=256u*1024u*1024u;

static Atom fail(const char* type,const char* message) {
    as3rt_raise_error(type,message);
    return as3rt_undefined();
}
static Atom unavailable() { return fail("Error","Error #2029: This URLStream object is not open."); }

static std::string key(std::string path) {
    std::replace(path.begin(),path.end(),'\\','/');
    for (const auto& root:assetRoots()) {
        if (path.rfind(root,0)==0) {
            path.erase(0,root.size());
            while (!path.empty() && path[0]=='/') path.erase(0,1);
            break;
        }
    }
    constexpr std::string_view storage="app-storage:/";
    bool local=path.rfind(storage,0)==0;
    if (local) path.erase(0,storage.size());
    else if (path.rfind("app:/",0)==0) path.erase(0,5);
    if (path.empty() || path[0]=='/' || path.find(':')!=std::string::npos ||
        path.find('\0')!=std::string::npos) return {};
    std::string result;
    for (size_t i=0;i<path.size();) {
        auto pos=path.find('/',i);
        auto part=path.substr(i,pos-i);
        if (part=="..") return {};
        if (part!="." && !part.empty()) {
            if (!result.empty()) result+='/';
            result+=part;
        }
        if (pos==std::string::npos) break;
        i=pos+1;
    }
    if (result.empty()) return {};
    return local ? "app-storage:/"+result : result;
}

static Atom pathOf(Atom file) {
    return as3rt_get_prop(file,"nativePath");
}
static Atom virtualFile(Atom file) {
    auto& files=FlashApi::active->virtualFiles;
    if (files.empty()) return 0;
    auto it=files.find(key(as3rt_to_string(pathOf(file))));
    return it==files.end() ? 0 : it->second;
}
static size_t length(Atom buffer) { return size_t(as3rt_to_number(as3rt_get_prop(buffer,"length"))); }

static Atom storageDirectory(Atom,int,Atom*) {
    return as3rt_instance_new(as3rt_domain_get_definition(0,"File"),{as3rt_make_string("app-storage:/")});
}
static Atom construct(Atom self,int,Atom*) {
    as3rt_init_field(self,"endian",as3rt_make_string("bigEndian"));
    as3rt_init_field(self,"objectEncoding",as3rt_int(3));
    return as3rt_undefined();
}
// Only the host can choose a destination. Publish complete files atomically
// so a failed update never truncates the last good save.
static bool commit(const FlashApi::OpenFile& state) {
    if (state.destination.empty()) return true;
    std::vector<uint8_t> bytes;
    if (length(state.buffer)>limit || !flashApiReadBytes(state.buffer,bytes)) return false;
    namespace fs=std::filesystem;
    auto dest=fs::u8path(state.destination);
    std::error_code ec;
    if (!dest.parent_path().empty()) fs::create_directories(dest.parent_path(),ec);
    if (ec) return false;
    auto temp=dest;
    temp+=L".tmp."+std::to_wstring(GetCurrentProcessId())+L"."+std::to_wstring(GetTickCount64());
    HANDLE file=CreateFileW(temp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (file==INVALID_HANDLE_VALUE) return false;
    DWORD written=0;
    bool ok=bytes.empty() || (WriteFile(file,bytes.data(),DWORD(bytes.size()),&written,nullptr) && written==bytes.size());
    if (!CloseHandle(file)) ok=false;
    if (ok && MoveFileExW(temp.c_str(),dest.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)) return true;
    DeleteFileW(temp.c_str());
    return false;
}
static Atom close(Atom self,int,Atom*) {
    auto& streams=FlashApi::active->fileStreams;
    auto it=streams.find(self);
    if (it!=streams.end()) {
        bool saved=commit(it->second);
        streams.erase(it);
        if (!saved) return fail("IOError","Error #3005: Cannot save application data.");
    }
    return as3rt_undefined();
}
static Atom open(Atom self,int argc,Atom* args) {
    if (argc!=2) return fail("ArgumentError","Error #1063: FileStream.open expects a file and mode.");
    if (as3rt_tag_of(args[0])!=7) return fail("TypeError","Error #2007: Parameter file must be non-null.");
    auto path=key(as3rt_to_string(pathOf(args[0])));
    auto mode=as3rt_to_string(args[1]);
    auto& api=*FlashApi::active;
    close(self,0,nullptr);
    if (as3rt_exception_pending()) return as3rt_undefined();
    if (mode!="read" && mode!="write" && mode!="append" && mode!="update")
        return fail("ArgumentError","Error #2004: Invalid open mode.");
    if (path.empty()) return fail("SecurityError","Error #2048: File outside the application.");
    auto it=api.virtualFiles.find(path);
    Atom buffer=0;
    if (it!=api.virtualFiles.end()) {
        buffer=it->second;
        if (mode=="write") as3rt_call_method(buffer,"clear",{});
    } else {
        std::shared_ptr<std::vector<uint8_t>> source;
        if (mode!="write" && path.rfind("app-storage:/",0)!=0) {
            source=api.warmFile(importedPath(path));
            if (!source) {
                auto bytes=std::make_shared<std::vector<uint8_t>>();
                if (readLocalInto(path,*bytes)) source=std::move(bytes);
            }
        }
        if (!source && mode=="read") return fail("Error","Error #3003: File or directory does not exist.");
        buffer=as3rt_instance_new(as3rt_domain_get_definition(0,"ByteArray"),{});
        if (as3rt_exception_pending()) return as3rt_undefined();
        if (source && !flashApiShareFullBytes(buffer,source))
            flashApiWriteBytes(buffer,source->data(),source->size(),0);
        if (mode!="read") api.virtualFiles.emplace(path,buffer);
    }
    auto& state=api.fileStreams[self];
    state={buffer,mode=="append" ? length(buffer) : 0,
           mode=="read" || mode=="update",mode!="read",mode=="append"};
    if (state.writable) {
        auto destination=api.persistentFiles.find(path);
        if (destination!=api.persistentFiles.end()) state.destination=destination->second;
    }
    return as3rt_undefined();
}
static Atom getPosition(Atom self,int,Atom*) {
    auto& streams=FlashApi::active->fileStreams;
    auto it=streams.find(self);
    return it==streams.end() ? unavailable() : as3rt_double(double(it->second.position));
}
static Atom setPosition(Atom self,int argc,Atom* args) {
    auto& streams=FlashApi::active->fileStreams;
    auto it=streams.find(self);
    if (it==streams.end()) return unavailable();
    if (it->second.append) return fail("Error","Error #2037: Cannot change position in append mode.");
    double pos=as3rt_to_number(nArg(argc,args,0));
    if (!(pos>=0 && pos<=limit)) return fail("ArgumentError","Error #2006: Invalid file position.");
    it->second.position=size_t(pos);
    return as3rt_undefined();
}
static Atom available(Atom self,int,Atom*) {
    auto& streams=FlashApi::active->fileStreams;
    auto it=streams.find(self);
    if (it==streams.end() || !it->second.readable) return unavailable();
    auto end=length(it->second.buffer);
    return as3rt_pack(2,end>it->second.position ? end-it->second.position : 0);
}
static Atom truncate(Atom self,int,Atom*) {
    auto& streams=FlashApi::active->fileStreams;
    auto it=streams.find(self);
    if (it==streams.end() || !it->second.writable) return unavailable();
    auto& stream=it->second;
    if (stream.position<length(stream.buffer))
        as3rt_set_prop(stream.buffer,"length",as3rt_int(int(stream.position)));
    return as3rt_undefined();
}

struct Operation { const char* name; int required,maximum; };
constexpr Operation operations[]={
    {"readBoolean",0,0},{"readByte",0,0},{"readUnsignedByte",0,0},
    {"readShort",0,0},{"readUnsignedShort",0,0},{"readInt",0,0},
    {"readUnsignedInt",0,0},{"readFloat",0,0},{"readDouble",0,0},
    {"readUTF",0,0},{"readUTFBytes",1,1},{"readBytes",1,3},{"readObject",0,0},
    {"writeBoolean",1,1},{"writeByte",1,1},{"writeShort",1,1},
    {"writeInt",1,1},{"writeUnsignedInt",1,1},{"writeFloat",1,1},
    {"writeDouble",1,1},{"writeUTF",1,1},{"writeUTFBytes",1,1},
    {"writeBytes",1,3},{"writeObject",1,1}
};
template<size_t I> static Atom transfer(Atom self,int argc,Atom* args) {
    constexpr auto op=operations[I];
    if (argc<op.required || argc>op.maximum)
        return fail("ArgumentError","Error #1063: FileStream argument count mismatch.");
    auto& streams=FlashApi::active->fileStreams;
    auto it=streams.find(self);
    if (it==streams.end()) return unavailable();
    auto state=it->second;
    if (op.name[0]=='r' ? !state.readable : !state.writable) return unavailable();
    auto pos=state.append ? length(state.buffer) : state.position;
    as3rt_set_prop(state.buffer,"position",as3rt_int(int(pos)));
    as3rt_set_prop(state.buffer,"endian",as3rt_get_prop(self,"endian"));
    as3rt_set_prop(state.buffer,"objectEncoding",as3rt_get_prop(self,"objectEncoding"));
    if (as3rt_exception_pending()) return as3rt_undefined();
    std::vector<Atom> values;
    if (argc) values.assign(args,args+argc);
    auto value=as3rt_call_method(state.buffer,op.name,values);
    // An AMF callback can close or replace the stream.
    auto live=streams.find(self);
    if (!as3rt_exception_pending() && live!=streams.end() && live->second.buffer==state.buffer)
        live->second.position=size_t(as3rt_to_number(as3rt_get_prop(state.buffer,"position")));
    return value;
}

template<size_t... I> static void install(Atom cls,std::index_sequence<I...>) {
    using Fn=Atom(*)(Atom,int,Atom*);
    auto method=[&](const char* name,Fn fn) {
        as3rt_class_add_method(cls,name,as3rt_make_host_function(name,fn));
    };
    as3rt_class_set_ctor(cls,as3rt_make_host_function("FileStream",construct));
    method("open",open);
    method("close",close);
    method("truncate",truncate);
    as3rt_class_add_getter(cls,"position",as3rt_make_host_function("get position",getPosition));
    as3rt_class_add_setter(cls,"position",as3rt_make_host_function("set position",setPosition));
    as3rt_class_add_getter(cls,"bytesAvailable",as3rt_make_host_function("get bytesAvailable",available));
    (method(operations[I].name,transfer<I>),...);
}
} // namespace stream_io

bool FlashApi::mountUserFile(const std::string& name,const std::string& path,std::string& error) {
    if (path.empty() || name.empty() || stream_io::key(name)!=name || virtualFiles.count(name) ||
        persistentFiles.count(name)) {
        error="Invalid or duplicate application file binding";
        return false;
    }
    std::error_code ec;
    auto file=std::filesystem::u8path(path);
    bool exists=std::filesystem::exists(file,ec);
    if (ec) { error="Cannot inspect application data"; return false; }
    if (exists) {
        std::vector<uint8_t> data;
        if (!readBinaryFile(path,data)) { error="Cannot read application data"; return false; }
        auto buffer=as3rt_instance_new(as3rt_domain_get_definition(0,"ByteArray"),{});
        if (as3rt_exception_pending()) { error="Cannot allocate application data"; return false; }
        flashApiSetBytes(buffer,data);
        virtualFiles[name]=buffer;
    }
    persistentFiles.emplace(name,path);
    return true;
}
