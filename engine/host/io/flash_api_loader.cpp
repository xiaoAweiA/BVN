// 真实多 SWF AOT 加载器（第六轮）：Loader.loadBytes → ByteArray 字节 → SHA-256 → AOT sidecar（obj+manifest）
// → 解析 FWS/CWS/ZWS → 定义类/方法/槽位/符号绑定到 LoaderContext 指定的 ApplicationDomain
// → 执行 ABC script init → 创建文档类/内容 → 派发 INIT 与 COMPLETE（来自 Runtime 内部）。
#include "flash/flash_api.hpp"
#include "flash_io.hpp"
#include "flash_loader_info.hpp"
#include "mods/mod_assets.hpp"
#include "mods/mod_gameplay.hpp"
#include "mods/mod_audio.hpp"
#include "pack_index.hpp"
#include "mods/mod_effects.hpp"
#include "mods/mod_particles.hpp"
#include "load_profile.hpp"
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <filesystem>
#include <map>
#include <set>
#include <mutex>
#include <atomic>
#include <string>
#include <vector>

#include "bvn/json.hpp"
#include "bvn/sha256.hpp"
#include "bvn/local_cache.hpp"
#include "bvn/script_methods.hpp"
#include "bvn/slot_traits.hpp"
#include "bvn/swf_reader.hpp"
#include "bvn/swf_timeline.hpp"

namespace bvn {

// flash_api_extra.cpp 提供的 ByteArray 存储访问
bool flashApiGetByteArrayBytes(uint64_t obj, std::vector<uint8_t>& out);

struct LoaderRegistryEntry {
    std::string id;            // embed1..8
    std::string aotDir;        // data/aot/embedded
    std::string manifestPath;  // data/aot/embedded/embedN.json
    std::string gfxpackId;     // bin1..bin8 / title / select / common_ui
    std::string docClass;
};

static std::map<std::string, LoaderRegistryEntry> g_registry;
static bool g_registryLoaded = false;

static Json packHeader(const std::filesystem::path& path) {
    // Read only metadata, even when a pack has thousands of animation frames.
    std::ifstream file(path, std::ios::binary);
    std::string prefix(1024, '\0');
    file.read(prefix.data(), prefix.size());
    prefix.resize(size_t(file.gcount()));
    try {
        return parseJsonThrough(prefix, "id", "swf_sha256");
    } catch (const std::runtime_error&) {
        // Support unusually long paths and older packs with different key order.
        return parseJsonThrough(readTextFile(path.generic_string()), "id", "swf_sha256");
    }
}

static std::string resolveGfxpackIdForSha(const std::string& sha) {
    // 多个 movie 共享索引。每份图形包只需要扫描一次。
    if (auto id=modProfile().pack(sha); !id.empty()) return id;
    static const auto index=packindex::scan("data/gfxpack","data/cache/graphics.idx",packHeader);
    auto it = index.find(sha);
    // Runtime movies publish their compact index after the initial scan.
    if (it==index.end() && sha.size()==64) {
        const auto key="doc_"+sha.substr(0,24);
        std::error_code ec;
        if (std::filesystem::is_regular_file(graphicsPath(key),ec)) return key;
    }
    return it == index.end() ? std::string{} : it->second;
}

// Large CSV collections are mounted by digest. Only prepare a module when
// the loader has received its actual bytes. Neither a movie URL nor script
// input can supply a command line or select an arbitrary compiler.
static std::atomic<unsigned> archiveJobs{0};
bool archivePreparing() { return archiveJobs.load()!=0; }

static void ensureArchiveModule(const std::string& sha, const SwfModuleInfo& info) {
    namespace fs=std::filesystem;
    const auto& mod=modProfile();
    if (!mod.archive) return;
    const auto id=mod.pack(sha);
    if (id.empty()) return;
    const auto aot="data/mod_cache/aot/"+id;
    if (fs::is_regular_file(graphicsPath(id))) {
        if (info.abcBlocks.empty()) return;
        if (fs::is_regular_file(aot+".json") && fs::is_regular_file(aot+".obj")) {
            // Only atypical string pools can have lost identity in an old
            // object. Do not open a second manifest for ordinary movies.
            if (!SlotTraits::hasNoncanonicalText(info) ||
                packHeader(aot+".json").num("abcStringPool")==1) return;
        }
    }
    auto python=fs::absolute(L".venv/Scripts/python.exe");
    if (!fs::is_regular_file(python) || !fs::is_regular_file(L"compiler/mod_archive.py"))
        throw std::runtime_error("首次加载归档人物需要 .venv 和 compiler/mod_archive.py");
    auto cmd=L"\""+python.wstring()+L"\" -B -X utf8 compiler/mod_archive.py --prepare "+
        std::wstring(mod.id.begin(),mod.id.end())+L" "+std::wstring(sha.begin(),sha.end());
    STARTUPINFOW si{};
    si.cb=sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(python.c_str(),cmd.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi))
        throw std::runtime_error("无法启动归档编译器");
    CloseHandle(pi.hThread);
    ++archiveJobs;
    DWORD code=1;
    const auto result=WaitForSingleObject(pi.hProcess,INFINITE);
    GetExitCodeProcess(pi.hProcess,&code);
    --archiveJobs;
    CloseHandle(pi.hProcess);
    if (result!=WAIT_OBJECT_0 || code)
        throw std::runtime_error("归档模块生成失败，详见 data/mod_cache/logs/"+id+".log");
}

#include "runtime_movie.inl"

static bool loadRegistry() {
    if (g_registryLoaded) return true;
    g_registryLoaded = true;
    try {
        Json r = parseJson(readTextFile("data/aot/embedded/registry.json"));
        for (const auto& kv : r.object) {
            LoaderRegistryEntry e;
            e.id = kv.second.str("id");
            e.aotDir = kv.second.str("aotDir");
            e.manifestPath = kv.second.str("manifest");
            e.docClass = kv.second.str("docClass");
            e.gfxpackId = resolveGfxpackIdForSha(kv.first);
            g_registry[kv.first] = e;
        }
        const auto& mod=modProfile();
        if (mod) for (const auto& sha:mod.movies) {
            LoaderRegistryEntry e;
            e.id=e.gfxpackId=mod.pack(sha);
            e.aotDir="data/mod_cache/aot";
            e.manifestPath=e.aotDir+"/"+e.id+".json";
            g_registry[sha]=std::move(e);
        }
        return !g_registry.empty();
    } catch (const std::exception& e) {
        fprintf(stderr, "[loader] registry load failed: %s\n", e.what());
        return false;
    }
}

// 读 ByteArray 对象内容（在 flash_api_extra.cpp 中定义的全局表）
bool flashApiReadBytes(uint64_t obj, std::vector<uint8_t>& out);

// 记录加载请求日志（供验收）
void FlashApi::noteLoadResult(const std::string& line) { loadLog.push_back(line); }

// Precomputed files only accelerate parsing. The original bytes still select
// the AOT manifest. The loader never publishes classes from worker threads.
struct FlashApi::MovieSource {
    std::once_flag once;
    double digestMs=0,scriptMs=0;
    std::unique_ptr<Json> manifest;
    std::vector<uint8_t> image;
    std::string scriptId;
    std::string sha,error;
    size_t length=0;
    SwfModuleInfo info;
    RtSwfTimeline timeline;
    std::unique_ptr<GfxPack> graphics;
    bool disk=false;
    // Only the main thread publishes a timeline to DisplayList.
    bool linked=false;
    bool runtimeAttempted=false;
    double parseMs=0,timelineMs=0,graphicsMs=0;
};

static std::string digest(const uint8_t* p,size_t n) {
    unsigned char bytes[32];
    if (n>ULONG_MAX || BCryptHash(BCRYPT_SHA256_ALG_HANDLE,nullptr,0,const_cast<PUCHAR>(p),
                                  ULONG(n),bytes,sizeof(bytes))<0)
        return sha256Hex(p,n);
    static constexpr char hex[]="0123456789abcdef";
    std::string result;
    result.reserve(64);
    for (auto v:bytes) {result+=hex[v>>4];result+=hex[v&15];}
    return result;
}

static bool readCachedBody(const std::vector<uint8_t>& source,FlashApi::MovieSource& asset,
                           std::vector<uint8_t>& body) {
    if (source.size()<8 || std::getenv("BVN_NO_SWF_CACHE")) return false;
    std::ifstream file;
    auto local=local_cache::directory(local_cache::Kind::Swf);
    if (!local.empty()) file.open(local/(asset.sha+".bvs"),std::ios::binary|std::ios::ate);
    if (!file.is_open()) file.open("data/cache/swf/"+asset.sha+".bvs",std::ios::binary|std::ios::ate);
    if (!file) return false;
    uint32_t size;
    memcpy(&size,source.data()+4,4);
    if (size<8 || size>256u*1024*1024 || file.tellg()!=std::streamoff(68+size)) return false;
    file.seekg(0);
    uint8_t header[68];
    std::vector<uint8_t> raw(size);
    if (!file.read((char*)header,68) || memcmp(header,"BVS1",4) ||
        !file.read((char*)raw.data(),size) || memcmp(raw.data(),"FWS",3) ||
        memcmp(raw.data()+3,source.data()+3,5)) return false;
    auto valid=[](const uint8_t* hash,const std::string& hex) {
        constexpr char digits[]="0123456789abcdef";
        for (int i=0;i<32;++i)
            if (hex[i*2]!=digits[hash[i]>>4] || hex[i*2+1]!=digits[hash[i]&15]) return false;
        return true;
    };
    if (!valid(header+4,asset.sha) || !valid(header+36,digest(raw.data(),size))) return false;
    if (!parseSwfModule(raw.data(),raw.size(),asset.info,body)) return false;
    asset.info.compression.assign((const char*)source.data(),3);
    return true;
}

// LZMA-heavy imported movies may cost several seconds to decompress on
// every process start. Store the same BVS1 layout as prepare_runtime.py.
// An unrecognized movie cannot ask the player to populate this cache.
static void cacheExpandedMovie(const std::vector<uint8_t>& input,const std::string& sha,
                               const std::vector<uint8_t>& body) noexcept {
    if (input.size()<8 || input.front()!='Z' || body.size()<(1u<<20) ||
        body.size()>(256u<<20)-8 || std::getenv("BVN_NO_SWF_CACHE")) return;
    try {
        const auto local=local_cache::directory(local_cache::Kind::Swf);
        if (local.empty() || !modProfile().movies.count(sha)) return;
        uint32_t expected;
        memcpy(&expected,input.data()+4,4);
        if (expected!=body.size()+8) return;
        std::vector<uint8_t> file(68+expected);
        memcpy(file.data(),"BVS1",4);
        auto raw=file.data()+68;
        memcpy(raw,input.data(),8);
        raw[0]='F';
        memcpy(raw+8,body.data(),body.size());
        auto putDigest=[](uint8_t* out,const std::string& hex) {
            auto digit=[](char c){return c<='9' ? c-'0' : c-'a'+10;};
            for (size_t i=0;i<32;++i) out[i]=uint8_t(digit(hex[2*i])*16+digit(hex[2*i+1]));
        };
        putDigest(file.data()+4,sha);
        putDigest(file.data()+36,digest(raw,expected));
        local_cache::store(local/(sha+".bvs"),file.data(),file.size(),1ull<<30);
    } catch (...) {
        // An optional cache cannot turn a valid SWF into a failed load.
    }
}

// Speculative reads use the same allowlisted module ID as the game loader.
// The background worker never runs user code or publishes VM addresses.
static void prepareScript(FlashApi::MovieSource& source) {
    if (source.info.abcBlocks.empty()) return;
    auto id=modProfile().pack(source.sha);
    if (id.empty()) return;
    const auto stem="data/mod_cache/aot/"+id;
    auto manifest=std::make_unique<Json>(parseJson(readTextFile(stem+".json")));
    if (manifest->str("id")!=id || manifest->str("swf_sha256")!=source.sha ||
        manifest->str("obj")!=id+".obj") return;
    std::ifstream f(stem+".obj",std::ios::binary|std::ios::ate);
    if (!f) return;
    const auto n=f.tellg();
    if (n<64 || n>std::streamoff(256ull<<20)) return;
    std::vector<uint8_t> data(static_cast<size_t>(n));
    if (!f.seekg(0).read(reinterpret_cast<char*>(data.data()),n)) return;
    if (manifest->str("obj_sha256")!=digest(data.data(),data.size()))
        throw std::runtime_error("invalid AOT image for "+id);
    source.scriptId=id;
    source.manifest=std::move(manifest);
    source.image=std::move(data);
}

// Movie timelines are borrowed by the display list for its entire lifetime.
// Only immutable input and the per-digest preparation records cross threads.
// A cancelled load may finish parsing but cannot link a class or dispatch.
struct FlashApi::MovieCache {
    std::mutex lock;
    std::map<std::string,std::shared_ptr<MovieSource>> movies;
    using Buffer=std::vector<uint8_t>;
    struct Request {
        std::string path;
        uint64_t size=0,stamp=0;
        std::atomic<bool> ready=false;
        std::shared_ptr<Buffer> input;
        std::promise<std::shared_ptr<MovieSource>> finished;
        LoadTask task=finished.get_future().share();
        bool current() const;
    };
    // Only touched from the UI thread. Workers hold individual requests.
    std::map<std::string,std::shared_ptr<Request>> ahead;
    std::shared_ptr<MovieSource> decode(const Buffer& input,bool background,bool byteLoad=false) {
        LoadProfile t;
        auto sha=digest(input.data(),input.size());
        double digestMs=t.lap();
        std::shared_ptr<MovieSource> source;
        {
            std::lock_guard guard(lock);
            auto& entry=movies[sha];
            if (!entry) entry=std::make_shared<MovieSource>();
            source=entry;
        }
        std::call_once(source->once,[&] {
            source->sha=sha;
            source->length=input.size();
            source->digestMs=digestMs;
            try {
                std::vector<uint8_t> body;
                source->disk=readCachedBody(input,*source,body);
                if (!source->disk && !parseSwfModule(input.data(),input.size(),source->info,body)) {
                    source->error="swf parse failed: "+source->info.error;
                    return;
                }
                if (background && !source->disk) cacheExpandedMovie(input,sha,body);
                source->parseMs=t.lap();
                std::string err;
                RtBitmapIndex embedded;
                if (!parseSwfTimeline(body,source->timeline,&err,&embedded)) {
                    source->error="timeline parse failed: "+err;
                    return;
                }
                source->timelineMs=t.lap();
                ensureArchiveModule(sha,source->info);
                auto id=resolveGfxpackIdForSha(sha);
                if (!id.empty()) {
                    auto pack=std::make_unique<GfxPack>();
                    if (pack->load(graphicsPath(id),true,sha,background ? &source->timeline : nullptr) && pack->id==id) {
                        if (background) atlas::warm(*pack);
                        source->graphics=std::move(pack);
                    }
                }
                // Keep standalone JPEGs available to partial pack sets such as
                // the portrait renderer. Packed lossless/dual-stream images
                // need no second compressed copy.
                for (const auto& [cid,range]:embedded)
                    if (range.tag==6 || range.tag==21 || !source->graphics ||
                        !source->graphics->bitmaps.count(cid))
                        source->timeline.retainBitmap(body,cid,range);
                source->graphicsMs=t.lap();
                if (background) prepareScript(*source);
                // Only real loadBytes requests may start the compiler.
                // Keep UI/input alive and commit objects on the VM thread.
                if (byteLoad && background && !source->manifest && !g_registry.count(sha) &&
                    std::any_of(source->info.abcBlocks.begin(),source->info.abcBlocks.end(),
                                [](const auto& block){return !block.second.empty();})) {
                    source->runtimeAttempted=true;
                    if (compileMemoryMovie(source->info,sha,source->manifest,source->image,id.empty()?&input:nullptr))
                        source->scriptId=source->manifest->str("id");
                }
                source->scriptMs=t.lap();
            } catch (const std::exception& e) { source->error=e.what(); }
        });
        return source;
    }
};

#include "movie_prefetch.inl"

void FlashApi::reapPreparations() {
    // Keep a reference until the worker exits. Closing a Loader or changing
    // the current selection must not join a worker on the AS3 thread.
    preparing_.erase(std::remove_if(preparing_.begin(),preparing_.end(),[](const LoadTask& task) {
        return task.wait_for(std::chrono::seconds(0))==std::future_status::ready;
    }),preparing_.end());
}

void FlashApi::releaseUnusedPreparations() {
    if (!movieSources_) return;
    reapPreparations();
    // Only retire speculative work after the loader and its continuation
    // finish. An outstanding loadBytes keeps its own immutable snapshot.
    if (!preparing_.empty() || !pendingLoads.empty() || !pendingUrlLoads.empty() ||
        libraryWarmup.receiver || libraryWarmup.pending()) return;
    libraryWarmup.jobs.clear();
    movieSources_->ahead.clear();
    // A linked timeline remains borrowed by DisplayList even if no instance
    // is currently on stage. Its class can still create a child by linkage.
    std::lock_guard guard(movieSources_->lock);
    auto& movies=movieSources_->movies;
    for (auto it=movies.begin();it!=movies.end();) {
        if (it->second.use_count()==1 && !it->second->linked) it=movies.erase(it);
        else ++it;
    }
}

FlashApi::LoadTask FlashApi::prepare(std::shared_ptr<const std::vector<uint8_t>> bytes,bool background) {
    if (!movieSources_) movieSources_=std::make_shared<MovieCache>();
    if (background) reapPreparations();
    if (background) for (auto& [path,request]:movieSources_->ahead) {
        // Pin input up to this point. A mutation before loadBytes must have
        // detached from the original data, even after FileStream.close().
        if (request->ready.load() && request->input && request->input==bytes) {
            request->input.reset();
            return request->task;
        }
    }
    // Registry publication precedes any asynchronous read.
    if (background) loadRegistry();
    auto decode=[snapshot=std::move(bytes),cache=movieSources_,background]() mutable {
        auto owner=std::move(snapshot);
        return cache->decode(*owner,background,true);
    };
    if (background) {
        try {
            auto task=std::async(std::launch::async,decode).share();
            preparing_.push_back(task);
            return task;
        } catch (const std::system_error&) {}
    }
    return std::async(std::launch::deferred,std::move(decode)).share();
}

void FlashApi::PendingLoad::useContext(uint64_t context) {
    // Capture the caller before asynchronous completion or a reentrant
    // progress handler can change the active domain or LoaderContext.
    domainId=as3rt_domain_current();
    implicitDomain=true;
    if (as3rt_tag_of(context)!=7) return;
    auto ad=as3rt_get_prop(context,"applicationDomain");
    if (as3rt_tag_of(ad)!=7) return;
    auto id=as3rt_get_own_prop(ad,"__domainId");
    if (as3rt_tag_of(id)==5) return;
    domainId=int(as3rt_to_number(id));
    implicitDomain=false;
}

// Pin a copy-on-write source for LoaderInfo.bytes. Resolving the property
// on demand avoids expanding every movie a second time on the loading path.
static void attachMovieSource(uint64_t info,const std::shared_ptr<std::vector<uint8_t>>& bytes) {
    auto data=as3rt_new_object("ByteArray");
    as3rt_copy_class_methods(data,as3rt_class_get("ByteArray"));
    FlashApi::byteArrayCtorHost(data,0,nullptr);
    if (flashApiShareFullBytes(data,bytes)) as3rt_set_prop(info,"__info_stream",data);
}

void FlashApi::enqueueLoad(PendingLoad load) {
    if (!load.ticket) load.ticket=beginResourceRequest(load.loaderAtom);
    // Keep a read-only snapshot even if AS3 clears, resizes, uncompresses
    // or rewrites the same ByteArray before the load completes.
    auto snapshot=load.inlineBytes.empty() && load.bytesAtom
        ? flashApiSnapshotBytes(load.bytesAtom) : nullptr;
    const auto& data=snapshot ? *snapshot : load.inlineBytes;
    load.length=data.size();
    if (data.size()>=8 && data[1]=='W' && data[2]=='S' &&
        (data[0]=='F'||data[0]=='C'||data[0]=='Z')) {
        if (snapshot && observeByteMovie)
            observeByteMovie(as3rt_domain_current(),data);
        // A byte-backed movie reports both progress events inline. The
        // listener may overwrite its ByteArray, unload, or start another
        // request on this very Loader, so pin bytes and recheck the ticket.
        if (snapshot && load.bytesAtom &&
            !reportLoaderProgress(dl_,load.loaderAtom,load.ticket,load.length)) return;
        if (!snapshot) snapshot=std::make_shared<std::vector<uint8_t>>(std::move(load.inlineBytes));
        auto info=as3rt_get_prop(load.loaderAtom,"contentLoaderInfo");
        if (as3rt_tag_of(info)==7)
            attachMovieSource(info,std::const_pointer_cast<std::vector<uint8_t>>(snapshot));
        load.prepared=prepare(std::move(snapshot),backgroundLoads);
    } else if (isLoaderImage(data.data(),data.size())) {
        // Share the immutable ByteArray snapshot through the pending
        // request, BitmapData and uploader. Writes detach in ByteArray.
        load.imageBytes=snapshot ? std::move(snapshot) :
            std::make_shared<const std::vector<uint8_t>>(std::move(load.inlineBytes));
    } else if (snapshot) load.inlineBytes=*snapshot;
    pendingLoads.push_back(std::move(load));
}

uint64_t FlashApi::loadSwfBytes(const std::vector<uint8_t>& bytes,int domainId,const std::string& embedField,
                                std::string* err,const std::string& manifestPath) {
    auto task=prepare(std::make_shared<const std::vector<uint8_t>>(bytes),false);
    // The stage and its application root share one LoaderInfo, even during
    // the root constructor. Never replace that binding for child loaders.
    uint64_t rootInfo=0;
    if (stage_ && domainId==0 && embedField=="launch.swf" && !manifestPath.empty()) {
        rootInfo=newLoaderInfo(0);
        as3rt_set_prop(stage_,"__loaderInfo",rootInfo);
        attachMovieSource(rootInfo,std::make_shared<std::vector<uint8_t>>(bytes));
    }
    return linkMovie(task,domainId,embedField,err,manifestPath,rootInfo);
}

uint64_t FlashApi::linkMovie(const LoadTask& task,int domainId,const std::string& embedField,
                            std::string* err,const std::string& manifestPath,uint64_t loaderInfo) {
    int requestId=++requestSeq_;
    LoadProfile timing;
    auto source=task.get();
    if (!source) {
        if (err) *err="failed to prepare movie input";
        return as3rt_undefined();
    }
    double waitMs=timing.lap();
    if (!source->error.empty()) {
        if (err) *err=source->error;
        noteLoadResult("request="+std::to_string(requestId)+" field="+embedField+" status=error swf_parse");
        return as3rt_undefined();
    }
    const auto& sha=source->sha;
    const auto& info=source->info;
    auto* timeline=&source->timeline;
    if (!loaderInfo) loaderInfo=newLoaderInfo(0);
    auto owner=as3rt_get_own_prop(loaderInfo,"loader");
    auto request=as3rt_tag_of(owner)==7 ? as3rt_get_own_prop(owner,"__requestURL") : as3rt_undefined();
    setLoaderMetadata(loaderInfo,domainId,as3rt_tag_of(request)==6 ? as3rt_to_string(request) : embedField,
                      source->length,info.stageWidth,info.stageHeight,info.version,info.frameRate,
                      "application/x-shockwave-flash");
    if (source->graphics) {
        dl_.cacheGraphics(std::move(*source->graphics));
        source->graphics.reset();
        if (timing.enabled()) printf("[prepare] %s cached=%d swf=%.2f tl=%.2f gfx=%.2f digest=%.2f script=%.2f\n",
            resolveGfxpackIdForSha(sha).c_str(),int(source->disk),source->parseMs,source->timelineMs,source->graphicsMs,source->digestMs,source->scriptMs);
    }
    // An artwork-only companion can retain blank DoABC tags. Keep its
    // original block numbers and symbols, but there is no ABC to link.
    bool hasAbc = std::any_of(info.abcBlocks.begin(),info.abcBlocks.end(),
                              [](const auto& block) { return !block.second.empty(); });
    bool inRegistry = hasAbc && (!manifestPath.empty() || (loadRegistry() && g_registry.count(sha)));
    if (!inRegistry && !hasAbc) {
        // 纯显示资源 SWF（如地图 Forest.swf：无 DoABC）：不需要 AOT sidecar，注册时间轴并返回根 MovieClip
        source->linked=true;
        int movieId = dl_.addMovie("res_" + sha.substr(0, 12), resolveGfxpackIdForSha(sha), sha, timeline, domainId);
        dl_.registerExports(movieId,info.symbolClasses);
        prepareMovieSounds(movieId);
        uint64_t content = dl_.makeMovieClip(dl_.rootTimeline(movieId), 0, "res_root", movieId);
        as3rt_set_prop(content,"__loaderInfo",loaderInfo);
        dl_.markDocument(content);
        as3rt_set_prop(loaderInfo,"content",content);
        noteLoadResult("request=" + std::to_string(requestId) + " field=" + embedField + " sha=" + sha +
                       " domain=" + std::to_string(domainId) + " module=resource_only");
        return content;
    }
    const bool dynamic=!inRegistry && manifestPath.empty() &&
        (source->runtimeAttempted ? bool(source->manifest) :
            compileMemoryMovie(info,sha,source->manifest,source->image));
    if (!inRegistry && !dynamic) {
        std::string msg = "no AOT sidecar for SWF sha256=" + sha;
        noteLoadResult("request=" + std::to_string(requestId) + " field=" + embedField + " sha=" + sha +
                       " status=error (" + msg + ")");
        if (err) *err = msg;
        return as3rt_undefined();
    }
    LoaderRegistryEntry ent;
    if (dynamic) {
        source->scriptId=ent.id=source->manifest->str("id");
        ent.gfxpackId=resolveGfxpackIdForSha(sha);
    } else if (manifestPath.empty()) {
        ent = g_registry.at(sha);
    } else {
        std::filesystem::path path(manifestPath);
        ent.id = path.stem().string();
        ent.manifestPath = manifestPath;
        ent.aotDir = path.parent_path().generic_string();
        ent.gfxpackId = resolveGfxpackIdForSha(sha);
    }
    double indexMs = timing.lap();
    // 读 AOT manifest + 加载 obj
    const bool staged=manifestPath.empty() && source->scriptId==ent.id && source->manifest;
    Json mf;
    try {
        if (staged) {
            mf=std::move(*source->manifest);
            source->manifest.reset();
        } else mf=parseJson(readTextFile(ent.manifestPath));
    } catch (const std::exception& e) {
        if (err) *err = std::string("manifest read failed: ") + e.what();
        noteLoadResult("request=" + std::to_string(requestId) + " field=" + embedField + " status=error manifest");
        return as3rt_undefined();
    }
    if (mf.str("swf_sha256") != sha) {
        if (err) *err = "stale AOT sidecar (swf hash mismatch)";
        noteLoadResult("request=" + std::to_string(requestId) + " field=" + embedField + " status=error stale");
        return as3rt_undefined();
    }
    if (ent.id.rfind("mod_",0)==0 && (mf.str("id")!=ent.id || mf.str("obj")!=ent.id+".obj" ||
        mf.num("methods_total")!=mf.num("methods_compiled") || mf.num("methods_failed"))) {
        if (err) *err="incomplete imported AOT module: "+ent.id;
        return as3rt_undefined();
    }
    std::string objPath = (std::filesystem::path(ent.aotDir) / mf.str("obj", "")).generic_string();
    double manifestMs = timing.lap();
    std::string aotErr;
    // Repeated battles import the same linked code into new AS3 domains.
    // ELF functions are shared by module ID. Keep the per-domain class,
    // script initializer, symbols and timeline registration below.
    const bool mapped = manifestPath.empty() && std::any_of(dl_.movies().begin(), dl_.movies().end(),
        [&](const DisplayList::MovieDef& m) { return m.idStr == ent.id && m.swfSha == sha; });
    std::vector<uint8_t> image;
    if (staged) image.swap(source->image);
    if (!mapped && !(staged ? as3rt_link_aot_image(image,&aotErr) : as3rt_load_aot(objPath, &aotErr))) {
        if (err) *err = "aot load failed: " + aotErr;
        noteLoadResult("request=" + std::to_string(requestId) + " field=" + embedField + " status=error aot:" + aotErr);
        return as3rt_undefined();
    }
    double aotMs = timing.lap();
    // Embed-generated ByteArray subclasses may be constructed during static init.
    for (const auto& data : info.binaryData) {
        for (const auto& sc : info.symbolClasses) {
            if (sc.id == data.id) flashApiRegisterEmbeddedBytes(sc.name, data.data, domainId);
        }
    }
    // 注册电影到 DisplayList（真实资源字典隔离：同一 charId 在不同 movie 下互不混淆）
    source->linked=true;
    int movieId = dl_.addMovie(ent.id, ent.gfxpackId, sha, timeline, domainId);
    prepareMovieSounds(movieId);
    std::string docName = info.documentClass.empty() ? ent.docClass : info.documentClass;
    // 定义类到指定域（先切域：AOT 函数原子在此捕获所属域，newclass 才能在目标域找到类）
    as3rt_domain_enter(domainId);
    std::string prefix = mf.str("prefix");
    int abcIndex = (int)mf.num("abcIndex", 0);
    struct ClsDef {
        std::string name, super;
        int index = -1, ctor = -1, cinit = -1;
        uint64_t atom = 0;
        std::vector<std::string> ifaces;
        const Json* publicVars = nullptr;
        std::vector<std::pair<std::string, std::string>> numericSlots;
        std::vector<std::pair<std::string,int>> traits;  // name/kind/methodIndex packed below
        std::vector<std::tuple<std::string,int,uint64_t>> traitAtoms, staticAtoms;
        std::vector<std::tuple<std::string,int,int,std::string,double>> slots, staticSlots;
    };
    SlotTraits slotTraits(mf,info);
    as3rt_register_arities(prefix,slotTraits.arities(),info.version);
    for (const auto& scope:slotTraits.scopes())
        as3rt_register_scope(prefix,scope.methods,scope.namespaces);
    std::vector<ClsDef> defs;
    for (const auto& cj : mf.at("classes").array) {
        ClsDef d;
        d.name = cj.str("name"); d.super = cj.str("super");
        d.index = (int)cj.num("index", -1); d.ctor = (int)cj.num("ctor", -1); d.cinit = (int)cj.num("cinit", -1);
        for (const auto& i : cj.at("interfaces").array) d.ifaces.push_back(i.string);
        if (cj.at("publicVars").isArray()) d.publicVars = &cj.at("publicVars");
        for (const auto& t : cj.at("traits").array) {
            if (!(t.isArray() && t.array.size() >= 4)) continue;
            int mi = (int)t.array[2].number;
            std::string fn = prefix + "m" + std::to_string(mi);
            uint64_t addr = as3rt_aot_func(fn);
            if (!addr) continue;
            as3rt_trace_method(addr,d.name,t.array[0].string,false,int(t.array[1].number));
            d.traitAtoms.emplace_back(t.array[0].string, (int)t.array[1].number, as3rt_aot_fn_atom(addr, fn));
        }
        for (const auto& t : cj.at("staticTraits").array) {
            if (!(t.isArray() && t.array.size() >= 4)) continue;
            int mi = (int)t.array[2].number;
            std::string fn = prefix + "m" + std::to_string(mi);
            uint64_t addr = as3rt_aot_func(fn);
            if (!addr) continue;
            as3rt_trace_method(addr,d.name,t.array[0].string,true,int(t.array[1].number));
            d.staticAtoms.emplace_back(t.array[0].string, (int)t.array[1].number, as3rt_aot_fn_atom(addr, fn));
        }
        for (const auto& s : cj.at("slots").array) {
            if (s.array.size()<2) continue;
            auto slot=slotTraits.read(s);
            if (slot.type=="Number" || slot.type=="int" || slot.type=="uint")
                d.numericSlots.emplace_back(slot.name,slot.type);
            d.slots.emplace_back(slot.name,slot.slot,slot.vkind,slot.str,slot.num);
        }
        for (const auto& s : cj.at("staticSlots").array) {
            if (s.array.size()<2) continue;
            auto slot=slotTraits.read(s);
            d.staticSlots.emplace_back(slot.name,slot.slot,slot.vkind,slot.str,slot.num);
        }
        defs.push_back(std::move(d));
    }
    std::set<int> imports;
    for (auto& d : defs) {
        const auto attributes=slotTraits.attributes(d.index);
        // A public class already exported by this domain or a parent wins.
        // Keep the ABC index without installing a second constructor, symbol,
        // initializer or trait table on the original class.
        if (attributes.namespaceKind==0x16) {
            if (auto prior=as3rt_domain_exported_class(domainId,d.name)) {
                as3rt_domain_bind_class_index(domainId,abcIndex,d.index,prior);
                d.atom=prior;
                imports.insert(d.index);
                continue;
            }
        }
        if (ent.id.rfind("mod_",0)==0 && d.name.rfind("net.play5d.game.bvn.",0)==0 &&
            slotTraits.isDeclaration(d.index,info)) {
            auto publicName=d.name;
            std::replace(publicName.begin(),publicName.end(),':','.');
            if (publicName!=docName && !timeline->classToSymbol.count(publicName)) {
                if (auto host=linkApiDeclaration(domainId,d.name,abcIndex,d.index)) {
                    const auto& imported=attributes;
                    if (imported.fields.size()==d.slots.size()) {
                        for (size_t i=0;i<d.slots.size();++i)
                            if (imported.fields[i].publicVar && imported.fields[i].type=="*")
                                as3rt_domain_import_wildcard(domainId,host,std::get<0>(d.slots[i]));
                    }
                    d.atom=host;
                    imports.insert(d.index);
                    continue;
                }
            }
        }
        uint64_t cls = as3rt_define_aot_class(domainId, d.name, d.super, d.ifaces, d.traitAtoms, d.staticAtoms,
                                              d.slots, d.staticSlots, abcIndex, d.index);
        d.atom=cls;
        as3rt_set_class_attributes(cls,attributes.flags,attributes.namespaceKind);
        if (attributes.reflection) as3rt_register_reflection(cls,attributes.reflection);
        as3rt_set_member_access(cls,attributes.nonPublic,attributes.constants);
        if (domainId == 0 && ent.id == "FighterTester") {
            if (modProfile()) mod_gameplay::bind(cls,d.name,d.slots,d.staticSlots);
            bindModEffects(cls,d.name,d.traitAtoms);
            player.bind(cls,d.name,d.traitAtoms);
        }
        // Read declared types from the matching DoABC, including TypeName
        // arguments that legacy manifests store as an unparameterized Vector.
        if (attributes.fields.size()==d.slots.size()) {
            for (size_t i=0;i<d.slots.size();++i)
                as3rt_set_slot_type(cls,std::get<0>(d.slots[i]),attributes.fields[i].type,false,false);
        } else {
            for (const auto& slot : d.numericSlots) as3rt_set_numeric_slot(cls, slot.first, slot.second);
        }
        if (attributes.staticFields.size()==d.staticSlots.size()) {
            for (size_t i=0;i<d.staticSlots.size();++i) {
                const auto& field=attributes.staticFields[i];
                as3rt_set_slot_type(cls,std::get<0>(d.staticSlots[i]),field.type,true,field.publicVar);
            }
        }
        if (d.publicVars) {
            std::vector<std::string> names;
            for (const auto& v : d.publicVars->array) names.push_back(v.string);
            as3rt_set_public_vars(cls, std::move(names));
        }
        // ctor
        if (d.ctor >= 0) {
            std::string fn = prefix + "m" + std::to_string(d.ctor);
            uint64_t addr = as3rt_aot_func(fn);
            if (addr) {
                as3rt_trace_method(addr,d.name,{});
                as3rt_domain_set_class_ctor(domainId, d.name, as3rt_aot_fn_atom(addr, fn));
            }
        }
        // 类符号 ↔ 时间轴绑定（符号类名 vs timeline.cls；名称分隔符 `:` 与 `.` 归一）
        std::string norm = d.name;
        std::replace(norm.begin(), norm.end(), ':', '.');
        // 文档类 → 根时间轴（symbol 0）
        if (!docName.empty()) {
            std::string dn = docName;
            std::replace(dn.begin(), dn.end(), ':', '.');
            if (norm == dn) classSymbols_[cls] = {movieId, 0};
        }
    }
    dl_.registerExports(movieId,info.symbolClasses);
    if (ent.id.rfind("mod_",0)==0) {
        // All superclasses have now been registered, including forward
        // declarations. Only movie symbols with the legacy protocol qualify.
        for (const auto& def:defs) {
            if (imports.count(def.index)) continue;
            auto name=def.name;
            std::replace(name.begin(),name.end(),':','.');
            if (timeline->classToSymbol.count(name))
                bindLegacyFighterClass(def.atom,def.traitAtoms);
        }
        bindLegacyControllers(domainId);
        bindModAudio(*this,domainId,movieId);
        bindModParticles(*this,domainId,movieId);
    }
    if (!bindScriptMethods(mf,domainId,aotErr)) {
        if (err) *err=aotErr;
        as3rt_domain_leave();
        noteLoadResult("request="+std::to_string(requestId)+" status=error "+aotErr);
        return as3rt_undefined();
    }
    double bindMs = timing.lap();
    // Publish all the names before executing any ABC. Type linkage must be
    // possible even when the defining script has not run yet.
    const uint64_t g=as3rt_domain_get_global(domainId);
    // Keep the original DoABC/class_info order here as well. Publishing
    // through a name-keyed map reordered definitions and collapsed entries.
    for (const auto& d:defs) {
        as3rt_set_prop(g,d.name,d.atom);
        std::string n=d.name;
        std::replace(n.begin(),n.end(),':','.');
        if (n!=d.name) as3rt_set_package_class(n,d.atom);
    }
    auto functionAtom=[&](int method) -> uint64_t {
        if (method<0) return 0;
        const auto name=prefix+"m"+std::to_string(method);
        auto addr=as3rt_aot_func(name);
        return addr ? as3rt_aot_fn_atom(addr,name) : 0;
    };
    using Initializer=std::pair<uint64_t,uint64_t>; // class, static initializer
    std::map<int,Initializer> classes;
    for (const auto& d:defs)
        if (!imports.count(d.index))
            classes.emplace(d.index,Initializer{d.atom,functionAtom(d.cinit)});
    const auto& scripts=mf.at("scripts").array;
    std::vector<uint64_t> startup;
    for (size_t i=0;i<scripts.size();++i) {
        const auto& sc=scripts[i];
        auto init=functionAtom(int(sc.num("init",-1)));
        std::vector<Initializer> members;
        for (const auto& index:sc.at("classes").array) {
            auto it=classes.find(int(index.number));
            if (it!=classes.end()) {
                members.push_back(it->second);
                classes.erase(it);
            }
        }
        if (members.empty()) {
            // An imported declaration is already materialized by the
            // defining host script. It must not reset the host singleton.
            if (!sc.at("classes").array.empty() && !imports.empty() &&
                std::all_of(sc.at("classes").array.begin(),sc.at("classes").array.end(),
                            [&](const auto& item){return imports.count(int(item.number));}) &&
                sc.at("slots").array.empty() && sc.at("methods").array.empty()) continue;
            // Scripts exporting only functions or package slots have no
            // newclass opcode at which the VM can attach an initializer.
            if (init) startup.push_back(init);
            continue;
        }
        as3rt_defer_script(init,g,members);
        // A non-lazy DoABC executes its last script when the tag is read.
        const auto block=slotTraits.scriptBlock(i);
        const bool last=i+1==scripts.size() || slotTraits.scriptBlock(i+1)!=block;
        if (last && block<info.abcFlags.size() && !(info.abcFlags[block]&1))
            startup.push_back(members.front().first);
    }
    // Older authoring tools can reference an internal class solely through
    // newclass. Its static initializer is still associated with that class.
    for (const auto& item:classes) as3rt_defer_script(0,g,{item.second});
    for (auto entry:startup) {
        if (as3rt_tag_of(entry)==10) as3rt_materialize_definition(entry);
        else as3rt_aot_call(entry,g,0,nullptr);
        if (as3rt_exception_pending()) {
            uint64_t e = as3rt_exception_take();
            std::string msg = "script init exception: " + as3rt_describe_error(e);
            dl_.reportException("scriptInit", e);
            if (err) *err = msg;
            as3rt_domain_leave();
            noteLoadResult("request=" + std::to_string(requestId) + " field=" + embedField + " status=error " + msg);
            return as3rt_undefined();
        }
    }
    // 文档类实例：§八 #6 缺失文档类不得回退为裸 MovieClip 并宣称成功 → 明确失败（不派发 COMPLETE）
    uint64_t content = as3rt_undefined();
    std::string docClass = docName;
    // A BVN library may export a playable MovieClip in place of a stage
    // class. Keep the actual symbol timeline, not the empty library stage.
    if (docClass.empty() && ent.id.rfind("mod_",0)==0) {
        const auto& exports=modProfile().exports;
        auto hint=exports.find(sha);
        if (hint!=exports.end() && timeline->classToSymbol.count(hint->second))
            docClass=hint->second;
    }
    if (docClass.empty()) {
        // 资源型 SWF（无文档类：地图/内置 UI 资源）：本身不是可执行游戏入口；返回根时间轴内容
        // 仅在明确是资源型（无 DoABC 或 docClass 为空且无 documentClass 引用）时允许根 MovieClip。
        content = dl_.makeMovieClip(dl_.rootTimeline(movieId), 0, ent.id + "_root", movieId);
        as3rt_set_prop(content,"__loaderInfo",loaderInfo);
        dl_.markDocument(content);
    } else {
        uint64_t dcls = as3rt_domain_get_definition(domainId, docClass);
        if (!dcls) {
            std::string msg = "document class not found: [" + docClass + "] module=" + ent.id;
            if (err) *err = msg;
            as3rt_domain_leave();
            noteLoadResult("request=" + std::to_string(requestId) + " field=" + embedField + " sha=" + sha +
                           " status=error doc_class_missing (" + msg + ")");
            return as3rt_undefined();
        }
        const RtSpriteTimeline* tl = timelineForClass(dcls);
        std::string ierr;
        content = instantiateClass(dcls, tl, 0, &ierr,loaderInfo);
        if (as3rt_tag_of(content) != 7) {
            std::string msg = "document class instantiate failed: [" + docClass + "] " + ierr;
            if (err) *err = msg;
            as3rt_domain_leave();
            noteLoadResult("request=" + std::to_string(requestId) + " field=" + embedField + " sha=" + sha +
                           " status=error doc_class_failed (" + msg + ")");
            return as3rt_undefined();
        }
    }
    as3rt_set_prop(loaderInfo,"content",content);
    if (ent.id.rfind("mod_",0)==0) bindLegacyFighter(content);
    if (getenv("BVN_RT_DBG")) {
        fprintf(stderr, "[loader] %s content cls=%s doc=[%s] setAssistCtrler=%d%c", ent.id.c_str(), as3rt_object_class_name(content).c_str(), docClass.c_str(), (int)as3rt_has_method(content, "setAssistCtrler"), 10);
    }
    as3rt_domain_leave();
    noteLoadResult("request=" + std::to_string(requestId) + " field=" + embedField + " sha=" + sha +
                   " domain=" + std::to_string(domainId) + " module=" + ent.id + " doc=" + docClass);
    if (timing.enabled()) printf("[load] %s wait=%.2f index=%.2f json=%.2f aot=%.2f bind=%.2f init=%.2f\n",
        ent.id.c_str(),waitMs,indexMs,manifestMs,aotMs,bindMs,timing.lap());
    return content;
}

uint64_t FlashApi::loadDocument(const std::string& path, const std::string& manifest, std::string& error) {
    error.clear();
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        error = "cannot read document " + path;
        return as3rt_undefined();
    }
    std::vector<uint8_t> bytes(std::istreambuf_iterator<char>(input), {});
    auto root = loadSwfBytes(bytes, 0, path, &error, manifest);
    if (dl_.node(root) && error.empty()) {
        dl_.addChild(stage_, root);
        dl_.finishFrameScripts();
    }
    return error.empty() ? root : as3rt_undefined();
}

const RtSpriteTimeline* FlashApi::timelineForClass(uint64_t clsAtom) const {
    auto it = classSymbols_.find(clsAtom);
    if (it == classSymbols_.end()) return nullptr;
    // symbol 0 = 文档类/根时间轴（SymbolClass id 0 或 SWF documentClass）
    if (it->second.second == 0) return dl_.rootTimeline(it->second.first);
    const DisplayList::MovieDef* mv = dl_.movie(it->second.first);
    if (!mv || !mv->timeline) return nullptr;
    auto sp = mv->timeline->sprites.find(it->second.second);
    return sp == mv->timeline->sprites.end() ? nullptr : &sp->second;
}

// Loader.loadBytes 排队（保持异步；tick 中处理）
bool FlashApi::resolvePendingLoad(const PendingLoad& ld, std::string* err) {
    LoadedMovie linked;
    if (!attachPendingMovie(ld,err,linked)) return false;
    if (linked.content) {
        dl_.finishFrameScripts();
        notifyLoadedMovie(linked);
    }
    return true;
}

bool FlashApi::attachPendingMovie(const PendingLoad& ld,std::string* err,LoadedMovie& linked) {
    const auto& bytes=ld.imageBytes ? *ld.imageBytes : ld.inlineBytes;
    if (!ld.prepared.valid() && bytes.empty()) {
        if (err) *err = "ByteArray has no bytes";
        return false;
    }
    if (ld.imageBytes) {
        pendingBitmapLoads.push_back({ld.loaderAtom,ld.domainId,"bytes:"+sha256Hex(bytes.data(),bytes.size()),
                                      ld.imageBytes,ld.ticket});
        return true;
    }
    if (!ld.byteMovie() &&
        !reportLoaderProgress(dl_,ld.loaderAtom,ld.ticket,ld.length ? ld.length : bytes.size())) return true;
    uint64_t info=as3rt_get_prop(ld.loaderAtom,"contentLoaderInfo");
    if (as3rt_tag_of(info)!=7) return false;
    auto task=ld.prepared.valid() ? ld.prepared : prepare(std::make_shared<const std::vector<uint8_t>>(bytes),false);
    // Default Loader contexts create a fresh child for each movie. No
    // domain is allocated for a cancelled request or a decoded bitmap.
    int domain=ld.implicitDomain ? as3rt_domain_new(ld.domainId) : ld.domainId;
    auto content=linkMovie(task,domain,ld.embedField,err,{},info);
    if (as3rt_tag_of(content)!=7) return false;
    if (!currentResourceRequest(ld.loaderAtom,ld.ticket)) return true;
    as3rt_set_prop(ld.loaderAtom,"content",content);
    as3rt_set_prop(ld.loaderAtom,"__content",content);
    if (dl_.node(content) && dl_.node(ld.loaderAtom)) dl_.addChild(ld.loaderAtom,content);
    if (currentResourceRequest(ld.loaderAtom,ld.ticket))
        linked={ld.loaderAtom,info,content,ld.ticket};
    return true;
}

void FlashApi::notifyLoadedMovie(const LoadedMovie& movie) {
    const auto [loader,info,content,ticket]=movie;
    // ADDED, frame scripts and INIT can all unload or replace this request.
    auto current=[&] { return currentResourceRequest(loader,ticket) &&
                               as3rt_get_prop(loader,"content")==content; };
    if (!current()) return;
    DlEvent initEv; initEv.type = "init"; initEv.target = info; initEv.currentTarget = info;
    dl_.dispatchEvent(info, initEv);
    if (!current()) return;
    DlEvent compEv; compEv.type = "complete"; compEv.target = info; compEv.currentTarget = info;
    dl_.dispatchEvent(info, compEv);
}

} // namespace bvn
