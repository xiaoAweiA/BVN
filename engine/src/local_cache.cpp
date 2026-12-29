#include "bvn/local_cache.hpp"
#define NOMINMAX
#include <windows.h>
#include <cstdlib>
#include <mutex>
#include <memory>
#include <algorithm>
#include <string>

namespace bvn::local_cache {
namespace fs=std::filesystem;

fs::path directory(Kind kind) noexcept {
    try {
        if (std::getenv("BVN_NO_LOCAL_CACHE")) return {};
        auto home=_wgetenv(L"LOCALAPPDATA");
        if (!home || !*home || !fs::path(home).is_absolute()) return {};
        return fs::path(home)/"BVN"/(kind==Kind::Atlas ? "atlas-v1" : "swf-v1");
    } catch (...) {
        return {};
    }
}

// Only publish new files. A full cache falls back to reading the original.
// Existing user files never participate in automatic cleanup.
namespace {
struct Space {
    std::mutex mutex;
    uint64_t pending=0;
};
Space atlasSpace,swfSpace;

class Reservation {
    Space& space;
    uint64_t bytes=0;
public:
    explicit Reservation(const fs::path& file):space(file.extension()==".bvt" ? atlasSpace : swfSpace) {}
    bool claim(const fs::path& file,size_t length,uint64_t capacity) {
        std::lock_guard guard(space.mutex);
        if (space.pending+length>capacity || fs::exists(file)) return false;
        const auto dir=file.parent_path();
        fs::create_directories(dir);
        if (fs::space(dir).available<(4ull<<30)+length+space.pending) return false;
        auto available=capacity-length-space.pending;
        for (auto& entry:fs::directory_iterator(dir)) {
            if (!entry.is_regular_file() || entry.path().extension()==".tmp") continue;
            const auto size=entry.file_size();
            if (size>available) return false;
            available-=size;
        }
        bytes=length;
        space.pending+=length;
        return true;
    }
    ~Reservation() {
        std::lock_guard guard(space.mutex);
        space.pending-=bytes;
    }
};

template<class Write>
bool publish(const fs::path& file,size_t length,uint64_t capacity,Write write) noexcept {
    if (file.empty() || !length || length>capacity || length>MAXDWORD) return false;
    try {
        Reservation reservation(file);
        if (!reservation.claim(file,length,capacity)) return false;
        auto temp=file;
        temp+=L"."+std::to_wstring(GetCurrentProcessId())+L"."+std::to_wstring(GetCurrentThreadId())+L".tmp";
        HANDLE stream=CreateFileW(temp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,
                                  FILE_ATTRIBUTE_NORMAL,nullptr);
        if (stream==INVALID_HANDLE_VALUE) return false;
        bool ok=write(stream);
        CloseHandle(stream);
        if (ok && MoveFileW(temp.c_str(),file.c_str())) return true;
        DeleteFileW(temp.c_str());
    } catch (...) {
        // Quota, sharing violations and offline volumes are non-fatal.
    }
    return false;
}
} // namespace

void store(const fs::path& file,const uint8_t* data,size_t length,uint64_t capacity) noexcept {
    if (data) publish(file,length,capacity,[&](HANDLE stream) {
        DWORD written=0;
        return WriteFile(stream,data,DWORD(length),&written,nullptr) && written==length;
    });
}

bool copy(const fs::path& file,const fs::path& source,size_t length,uint64_t capacity,
          const std::atomic<bool>& stop) noexcept {
    return publish(file,length,capacity,[&](HANDLE stream) {
        constexpr size_t chunk=2u<<20;
        std::unique_ptr<uint8_t[]> buffer(new(std::nothrow) uint8_t[chunk]);
        if (!buffer) return false;
        HANDLE input=CreateFileW(source.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_DELETE,
                                 nullptr,OPEN_EXISTING,FILE_FLAG_SEQUENTIAL_SCAN,nullptr);
        if (input==INVALID_HANDLE_VALUE) return false;
        size_t copied=0;
        while (copied<length && !stop) {
            DWORD count=DWORD(std::min(chunk,length-copied)),got=0,written=0;
            if (!ReadFile(input,buffer.get(),count,&got,nullptr) || got!=count ||
                !WriteFile(stream,buffer.get(),count,&written,nullptr) || written!=count) break;
            copied+=count;
        }
        CloseHandle(input);
        return copied==length;
    });
}
} // namespace bvn::local_cache
