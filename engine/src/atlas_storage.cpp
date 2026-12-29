// Optional, bounded cache of compressed BVT archives. Only data pages use
// this cache. The original index is always authoritative and each page is
// checked against its original CRC by TexturePage::read.
#include "atlas_storage.hpp"
#include "bvn/local_cache.hpp"
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <filesystem>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <mutex>
#include <thread>

namespace bvn::atlas {
namespace {
namespace fs=std::filesystem;
constexpr uint64_t capacity=2ull<<30;
constexpr size_t streamThreshold=64u<<20;

fs::path cacheDirectory(const fs::path& source) {
    if (std::getenv("BVN_ATLAS_PATH")) return {};
    auto local=local_cache::directory(local_cache::Kind::Atlas);
    if (local.empty()) return {};
    // A separate fast drive matters when the game lives on external
    // storage. Avoid duplicate copies on single-volume installations.
    std::error_code ec;
    auto volume=fs::absolute(source,ec).root_name();
    if (ec || !local.is_absolute() || !_wcsicmp(local.root_name().c_str(),volume.c_str())) return {};
    return local;
}

ArchiveBytes mapArchive(const fs::path& path,size_t length) {
    HANDLE file=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_DELETE,
                            nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (file==INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER size{};
    HANDLE mapping=GetFileSizeEx(file,&size) && size.QuadPart==int64_t(length)
        ? CreateFileMappingW(file,nullptr,PAGE_READONLY,0,0,nullptr) : nullptr;
    CloseHandle(file);
    if (!mapping) return {};
    auto view=static_cast<const uint8_t*>(MapViewOfFile(mapping,FILE_MAP_READ,0,0,length));
    CloseHandle(mapping);
    if (!view) return {};
    std::shared_ptr<const uint8_t> data(view,[](const uint8_t* p){ UnmapViewOfFile(p); });
    return std::make_shared<Archive>(Archive{std::move(data),length,true});
}

struct Job {
    std::string source;
    fs::path mirror;
    size_t length;
    PublishArchive publish;
    ArchiveBytes view;
};

// Copy large archives in the background during the first load. Use one
// sequential stream, favour the latest two selections and allow cancellation
// at chunk boundaries on shutdown. The normal page reader remains available.
class Reader {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Job> pending;
    std::string current;
    std::atomic<bool> stopping{false};
    std::thread worker;
public:
    Reader():worker([this]{run();}) {}
    ~Reader() {
        {
            std::lock_guard guard(mutex);
            stopping=true;
        }
        changed.notify_all();
        worker.join();
    }
    void push(Job job) {
        std::lock_guard guard(mutex);
        if (current==job.source) return;
        for (auto& waiting:pending) if (waiting.source==job.source) return;
        if (pending.size()==2) pending.pop_front();
        pending.push_back(std::move(job));
        changed.notify_one();
    }
private:
    // When no fast mirror is available, hint the OS about upcoming reads.
    // No private copy or page locking. Back off under pressure and let a
    // newer selection preempt this speculative work at a chunk boundary.
    void prefetch(const Job& job) {
        if (!job.view || job.length>(768u<<20)) return;
        constexpr size_t chunk=4u<<20;
        MEMORYSTATUSEX memory{sizeof(memory)};
        for (size_t i=0; i<job.length; i+=chunk) {
            if ((i%(32u<<20))==0 && (!GlobalMemoryStatusEx(&memory) ||
                memory.ullAvailPhys < (2ull<<30)+2ull*(job.length-i))) break;
            {
                std::lock_guard guard(mutex);
                if (stopping || !pending.empty()) break;
            }
            WIN32_MEMORY_RANGE_ENTRY range{const_cast<uint8_t*>(job.view->data()+i),
                                           (std::min)(chunk,job.length-i)};
            if (!PrefetchVirtualMemory(GetCurrentProcess(),1,&range,0)) break;
        }
    }
    void run() {
        for (;;) {
            Job job;
            {
                std::unique_lock lock(mutex);
                current.clear();
                changed.wait(lock,[this]{return stopping || !pending.empty();});
                if (stopping) return;
                job=std::move(pending.front());
                pending.pop_front();
                current=job.source;
            }
            try {
                if (!job.mirror.empty() && local_cache::copy(job.mirror,fs::u8path(job.source),job.length,capacity,stopping)) {
                    if (auto mapped=mapArchive(job.mirror,job.length))
                        job.publish(job.source,std::move(mapped));
                } else prefetch(job);
            } catch (const std::exception&) {
                // A read-only or full cache directory must not affect play.
            }
        }
    }
};
} // namespace

void prepareArchive(const std::string& source,size_t length,uint32_t stamp,PublishArchive publish) {
    try {
        const auto original=fs::u8path(source);
        const auto dir=length>=(1u<<20) ? cacheDirectory(original) : fs::path{};
        fs::path mirror;
        if (!dir.empty()) {
            mirror=dir/(original.stem().wstring()+L"-"+std::to_wstring(stamp)+L".bvt");
            if (auto cached=mapArchive(mirror,length)) {
                publish(source,std::move(cached));
                return;
            }
        }
        if (length>=streamThreshold) {
            // An immediate read-only view works even below the RAM budget
            // for a whole file. Slow volumes gain a fast mirror in parallel.
            auto mapped=mapArchive(original,length);
            if (mapped) publish(source,mapped);
            if (!mirror.empty() || mapped) {
                static Reader reader;
                reader.push({source,mirror,length,publish,std::move(mapped)});
            }
            return;
        }
        // Small archives use an immutable snapshot so a subsequent import
        // can safely replace them without disturbing the active movie.
        std::ifstream file(original,std::ios::binary);
        if (!file) return;
        std::shared_ptr<uint8_t> data(new uint8_t[length],std::default_delete<uint8_t[]>());
        if (!file.read(reinterpret_cast<char*>(data.get()),length)) return;
        publish(source,std::make_shared<Archive>(Archive{data,length,false}));
        if (!mirror.empty()) local_cache::store(mirror,data.get(),length,capacity);
    } catch (const std::exception&) {
        // Page-by-page reads and PNG fallback still work without readahead.
    }
}
} // namespace bvn::atlas
