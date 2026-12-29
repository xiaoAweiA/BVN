// Read-ahead for the local, read-only images listed in an imported library.
// All Loader tickets, objects and events stay on the AS3 thread. Consumption
// never blocks behind disk IO and a miss goes through ordinary Loader.load.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <memory>
#include <vector>
#include <cstring>
#include <windows.h>
#include <zlib.h>

namespace bvn {
// Optional output of compiler.mods.mod_library.pack_portraits. The cache
// contains no disk paths. A source is always selected by the mounted URL.
// Bad/missing entries are ordinary misses, never executable input.
class PortraitStream {
    std::ifstream in_;
    struct Record { uint64_t offset=0,stamp=0; uint32_t bytes=0,crc=0; };
    std::unordered_map<std::string,Record> entries_;
    uint64_t position_=0;
    template<class T> bool read(T& v) {
        return bool(in_.read(reinterpret_cast<char*>(&v),sizeof(v)));
    }
    bool index(size_t count) {
        char magic[8];
        uint32_t n=0,start=0;
        if (!read(magic) || std::memcmp(magic,"BVNIMG02",8) || !read(n) || n!=count ||
            !read(start) || start<16 || start>(64u<<20) || n>(start-16)/20) return false;
        position_=start;
        uint64_t offset=start,header=16;
        for (size_t i=0;i<n;++i) {
            uint32_t length=0;
            Record r;
            if (!read(length) || !read(r.bytes) || !read(r.stamp) || !read(r.crc) ||
                length>32768 || r.bytes>(12u<<20) || (header+=20+length)>start) return false;
            std::string key(length,'\0');
            if (!in_.read(key.data(),length)) return false;
            r.offset=offset;
            offset+=r.bytes;
            if (!entries_.emplace(std::move(key),r).second) return false;
        }
        return header==start;
    }
public:
    PortraitStream(const std::string& path,size_t count) {
        if (path.empty()) return;
        in_.open(std::filesystem::u8path(path),std::ios::binary);
        if (!index(count)) {entries_.clear();in_.close();}
    }
    bool fetch(const std::string& url,const std::string& path,std::vector<uint8_t>& out,size_t limit) {
        auto it=entries_.find(url);
        if (it==entries_.end()) return false;
        auto& r=it->second;
        if (!r.bytes || r.bytes>limit) return false;
        WIN32_FILE_ATTRIBUTE_DATA status{};
        auto file=std::filesystem::u8path(path);
        if (!GetFileAttributesExW(file.c_str(),GetFileExInfoStandard,&status) ||
            status.nFileSizeHigh || status.nFileSizeLow!=r.bytes ||
            (uint64_t(status.ftLastWriteTime.dwHighDateTime)<<32 |
             status.ftLastWriteTime.dwLowDateTime)!=r.stamp) return false;
        if (r.offset!=position_) in_.seekg(std::streamoff(r.offset));
        std::vector<uint8_t> bytes(r.bytes);
        if (!in_.read(reinterpret_cast<char*>(bytes.data()),r.bytes)) {
            in_.clear(); position_=0;
            return false;
        }
        position_=r.offset+r.bytes;
        if (crc32(0,bytes.data(),r.bytes)!=r.crc) return false;
        auto starts=[&](const char* s,size_t n) {return bytes.size()>=n && !std::memcmp(bytes.data(),s,n);};
        if (!starts("\x89PNG\r\n\x1a\n",8) && !starts("\xff\xd8\xff",3) &&
            !starts("GIF87a",6) && !starts("GIF89a",6)) return false;
        out=std::move(bytes);
        return true;
    }
};

class ImageReadAhead {
public:
    struct Request { std::string url,path; };
    explicit ImageReadAhead(std::vector<Request> files,size_t capacity=64u<<20,std::string pack={})
        : files_(std::move(files)),limit_(capacity),pack_(std::move(pack)) {
        for (auto& file:files_) requested_.emplace(file.url,&file);
        total_=requested_.size();
        try {
            worker_=std::thread([this]{ run(); });
        } catch (const std::system_error&) {
            stopped_=true;
        }
    }
    ImageReadAhead(const ImageReadAhead&)=delete;
    ImageReadAhead& operator=(const ImageReadAhead&)=delete;
    ~ImageReadAhead() {
        stop();
        if (worker_.joinable()) worker_.join();
    }

    bool active() const { return !stopped_.load(); }
    // Only Loader.load on the VM thread consumes a request. The worker
    // merely supplies bytes, so speculative reads never advance the meter.
    size_t requested() const { return hits_+misses_+indexed_; }
    size_t total() const { return total_; }

    bool take(const std::string& url,std::vector<uint8_t>& bytes) {
        if (stopped_.load()) return false;
        std::unique_lock<std::mutex> guard(mutex_);
        auto query=requested_.find(url);
        if (query==requested_.end()) return false;
        const Request* file=query->second;
        requested_.erase(query);
        auto it=loaded_.find(url);
        if (it==loaded_.end()) {
            // Object enumeration may request a map well ahead of its
            // neighbours. The VM's stream never waits on the worker lock.
            wake_.notify_one();
            guard.unlock();
            if (!fallback_ && !pack_.empty())
                fallback_=std::make_unique<PortraitStream>(pack_,files_.size());
            if (fallback_ && fallback_->fetch(url,file->path,bytes,limit_)) {
                ++indexed_;
                return true;
            }
            ++misses_;
            return false;
        }
        ++hits_;
        resident_-=it->second.size();
        transferred_+=it->second.size();
        bytes=std::move(it->second);
        loaded_.erase(it);
        wake_.notify_one();
        return true;
    }

    void stop() {
        std::lock_guard<std::mutex> guard(mutex_);
        if (stopped_.exchange(true)) return;
        fallback_.reset();
        loaded_.clear();
        requested_.clear();
        if (std::getenv("BVN_HOST_PROFILE"))
            std::printf("[read-ahead] hits=%zu misses=%zu bytes=%zu peak=%zu packed=%zu indexed=%zu\n",
                        hits_,misses_,transferred_,peak_,packed_,indexed_);
        wake_.notify_one();
    }

private:
    void run() {
        PortraitStream pack(pack_,files_.size());
        for (auto& file:files_) {
            if (stopped_.load()) return;
            bool wanted=false;
            {
                std::lock_guard<std::mutex> guard(mutex_);
                wanted=requested_.count(file.url)!=0;
            }
            std::vector<uint8_t> content;
            if (!wanted) continue;
            bool packed=pack.fetch(file.url,file.path,content,limit_);
            std::ifstream in;
            size_t bytes=content.size();
            if (!packed) {
                in.open(std::filesystem::u8path(file.path),std::ios::binary|std::ios::ate);
                auto length=in.tellg();
                if (!in || length<=0 || length>std::streamoff(12u<<20) ||
                    length>std::streamoff(limit_)) continue;
                bytes=size_t(length);
            }
            {
                std::unique_lock<std::mutex> guard(mutex_);
                wake_.wait(guard,[&]{
                    return stopped_.load() || !requested_.count(file.url) || resident_+bytes<=limit_;
                });
                if (stopped_.load()) return;
                if (!requested_.count(file.url)) continue;
            }
            if (!packed) {
                content.resize(bytes);
                if (!in.seekg(0).read(reinterpret_cast<char*>(content.data()),bytes)) continue;
            }
            std::lock_guard<std::mutex> guard(mutex_);
            if (stopped_.load()) return;
            if (!requested_.count(file.url)) continue;
            if (loaded_.emplace(file.url,std::move(content)).second) {
                if (packed) ++packed_;
                resident_+=bytes;
                if (resident_>peak_) peak_=resident_;
            }
        }
    }
    std::vector<Request> files_;
    size_t limit_,total_=0,resident_=0,peak_=0,transferred_=0,hits_=0,misses_=0;
    std::string pack_;
    size_t packed_=0,indexed_=0;
    std::unique_ptr<PortraitStream> fallback_;
    std::atomic<bool> stopped_{false};
    std::unordered_map<std::string,std::vector<uint8_t>> loaded_;
    std::unordered_map<std::string,const Request*> requested_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::thread worker_;
};
} // namespace bvn
