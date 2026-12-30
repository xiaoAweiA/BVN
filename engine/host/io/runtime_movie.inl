// A runtime-generated movie may not exist during the folder scan. Use only
// the compiler distributed with this executable, never a movie path or PATH.
// No SWF, extracted ABC file, or persistent second game cache is produced.
namespace {
struct StreamHandle {
    HANDLE h=nullptr;
    StreamHandle()=default;
    StreamHandle(const StreamHandle&)=delete;
    ~StreamHandle() { close(); }
    void close() { if (h && h!=INVALID_HANDLE_VALUE) CloseHandle(h); h=nullptr; }
};
bool compileMemoryMovie(const SwfModuleInfo& swf,const std::string& sha,
                        std::unique_ptr<Json>& manifest,std::vector<uint8_t>& object,
                        const std::vector<uint8_t>* graphics=nullptr) {
    namespace fs=std::filesystem;
    wchar_t exe[32768];
    auto n=GetModuleFileNameW(nullptr,exe,DWORD(std::size(exe)));
    if (!n || n>=std::size(exe) || swf.abcBlocks.empty() || swf.abcBlocks.size()>65535 ||
        sha.size()!=64 || sha.find_first_not_of("0123456789abcdef")!=std::string::npos) return false;
    auto root=fs::path(exe).parent_path();
    const auto game=root;
    if (root.parent_path().filename()==L"游戏")
        root=root.parent_path().parent_path()/L"runtime";
    auto python=root/L".venv/Scripts/python.exe";
    auto helper=root/L"compiler/runtime_movie.py";
    std::error_code ec;
    if (!fs::is_regular_file(python,ec) || !fs::is_regular_file(helper,ec)) return false;
    size_t total=0;
    for (const auto& block:swf.abcBlocks) {
        if (block.second.empty() || block.second.size()>(128u<<20)-total) {
            fprintf(stderr,"[runtime-abc] invalid block size=%zu\n",block.second.size());
            return false;
        }
        total+=block.second.size();
    }
    if (std::getenv("BVN_HOST_PROFILE"))
        fprintf(stderr,"[runtime-abc] blocks=%zu bytes=%zu\n",swf.abcBlocks.size(),total);
    StreamHandle input,writer,reader,output,process;
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES),nullptr,TRUE};
    if (!CreatePipe(&input.h,&writer.h,&sa,0) || !CreatePipe(&reader.h,&output.h,&sa,0) ||
        !SetHandleInformation(writer.h,HANDLE_FLAG_INHERIT,0) ||
        !SetHandleInformation(reader.h,HANDLE_FLAG_INHERIT,0)) return false;
    STARTUPINFOEXW si{};
    si.StartupInfo.cb=sizeof(si);
    si.StartupInfo.dwFlags=STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput=input.h;
    si.StartupInfo.hStdOutput=output.h;
    // Limit the inherited handles to the two ends of the compiler protocol.
    SIZE_T size=0;
    InitializeProcThreadAttributeList(nullptr,1,0,&size);
    std::vector<uint8_t> storage(size);
    si.lpAttributeList=reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(si.lpAttributeList,1,0,&size)) return false;
    HANDLE list[]={input.h,output.h};
    PROCESS_INFORMATION pi{};
    auto cmd=L"\""+python.wstring()+L"\" -I -B -X utf8 \""+helper.wstring()+L"\" "+
             std::wstring(sha.begin(),sha.end());
    BOOL launched=UpdateProcThreadAttribute(si.lpAttributeList,0,PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                        list,sizeof(list),nullptr,nullptr) &&
        CreateProcessW(python.c_str(),cmd.data(),nullptr,nullptr,TRUE,
            CREATE_NO_WINDOW|EXTENDED_STARTUPINFO_PRESENT,nullptr,game.c_str(),&si.StartupInfo,&pi);
    DeleteProcThreadAttributeList(si.lpAttributeList);
    if (!launched) return false;
    CloseHandle(pi.hThread);
    process.h=pi.hProcess;
    input.close();
    output.close();
    std::string header;
    auto transfer=[&]() {
        auto write=[&](const void* data,DWORD len) {
            DWORD sent=0;
            return WriteFile(writer.h,data,len,&sent,nullptr) && len==sent;
        };
        auto read=[&](void* data,DWORD len) {
            auto at=static_cast<uint8_t*>(data);
            while (len) {
                DWORD got=0;
                if (!ReadFile(reader.h,at,len,&got,nullptr) || !got) return false;
                at+=got;
                len-=got;
            }
            return true;
        };
        uint32_t count=uint32_t(swf.abcBlocks.size());
        if (!write(&count,4)) return false;
        for (const auto& block:swf.abcBlocks) {
            auto bytes=uint32_t(block.second.size());
            if (!write(&bytes,4) || !write(block.second.data(),bytes)) return false;
        }
        uint32_t length=graphics && graphics->size()<=(256u<<20) ? uint32_t(graphics->size()) : 0;
        if (!write(&length,4) || (length && !write(graphics->data(),length))) return false;
        writer.close();
        uint32_t sizes[2]={};
        if (!read(sizes,8)) return false;
        if (!sizes[0] && sizes[1] && sizes[1]<=800) {
            std::string message(sizes[1],0);
            if (read(message.data(),sizes[1])) fprintf(stderr,"[runtime-abc] %s\n",message.c_str());
            return false;
        }
        if (!sizes[0] || sizes[0]>(64u<<20) ||
            !sizes[1] || sizes[1]>(384u<<20)) return false;
        header.resize(sizes[0]);
        object.resize(sizes[1]);
        return read(header.data(),sizes[0]) && read(object.data(),sizes[1]);
    };
    ++archiveJobs;
    bool ok=false;
    try {
        auto pending=std::async(std::launch::async,transfer);
        if (pending.wait_for(std::chrono::seconds(420))!=std::future_status::ready)
            TerminateProcess(process.h,1);
        ok=pending.get();
    } catch (...) { ok=false; }
    --archiveJobs;
    writer.close();
    reader.close();
    DWORD code=1;
    if (WaitForSingleObject(process.h,5000)!=WAIT_OBJECT_0) TerminateProcess(process.h,1);
    if (!GetExitCodeProcess(process.h,&code) || !ok || code) {
        fprintf(stderr,"[runtime-abc] compiler exit=%lu transfer=%d\n",code,int(ok));
        return false;
    }
    try {
        auto meta=std::make_unique<Json>(parseJson(header));
        if (meta->str("swf_sha256")!=sha || meta->str("id")!="doc_"+sha.substr(0,24) ||
            meta->str("obj_sha256")!=sha256Hex(object.data(),object.size()) ||
            meta->num("methods_failed") || meta->num("methods_total")!=meta->num("methods_compiled"))
            return false;
        manifest=std::move(meta);
        return true;
    } catch (...) { return false; }
}
} // namespace
