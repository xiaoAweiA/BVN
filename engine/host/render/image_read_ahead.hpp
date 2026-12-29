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
#include <unordered_set>
#include <vector>

namespace bvn {
class ImageReadAhead {
public:
    struct Request { std::string url,path; };
    explicit ImageReadAhead(std::vector<Request> files,size_t capacity=64u<<20)
        : files_(std::move(files)),limit_(capacity) {
        for (auto& file:files_) requested_.insert(file.url);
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

    bool take(const std::string& url,std::vector<uint8_t>& bytes) {
        if (stopped_.load()) return false;
        std::lock_guard<std::mutex> guard(mutex_);
        if (!requested_.erase(url)) return false;
        auto it=loaded_.find(url);
        if (it==loaded_.end()) {
            ++misses_;
            wake_.notify_one();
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
        loaded_.clear();
        requested_.clear();
        if (std::getenv("BVN_HOST_PROFILE"))
            std::printf("[read-ahead] hits=%zu misses=%zu bytes=%zu peak=%zu\n",
                        hits_,misses_,transferred_,peak_);
        wake_.notify_one();
    }

private:
    void run() {
        for (auto& file:files_) {
            if (stopped_.load()) return;
            {
                std::lock_guard<std::mutex> guard(mutex_);
                if (!requested_.count(file.url)) continue;
            }
            std::ifstream in(std::filesystem::u8path(file.path),std::ios::binary|std::ios::ate);
            auto length=in.tellg();
            if (!in || length<=0 || length>std::streamoff(12u<<20) ||
                length>std::streamoff(limit_)) continue;
            size_t bytes=size_t(length);
            {
                std::unique_lock<std::mutex> guard(mutex_);
                wake_.wait(guard,[&]{
                    return stopped_.load() || !requested_.count(file.url) || resident_+bytes<=limit_;
                });
                if (stopped_.load()) return;
                if (!requested_.count(file.url)) continue;
            }
            std::vector<uint8_t> content(bytes);
            if (!in.seekg(0).read(reinterpret_cast<char*>(content.data()),length)) continue;
            std::lock_guard<std::mutex> guard(mutex_);
            if (stopped_.load()) return;
            if (!requested_.count(file.url)) continue;
            if (loaded_.emplace(file.url,std::move(content)).second) {
                resident_+=bytes;
                if (resident_>peak_) peak_=resident_;
            }
        }
    }
    std::vector<Request> files_;
    size_t limit_,resident_=0,peak_=0,transferred_=0,hits_=0,misses_=0;
    std::atomic<bool> stopped_{false};
    std::unordered_map<std::string,std::vector<uint8_t>> loaded_;
    std::unordered_set<std::string> requested_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::thread worker_;
};
} // namespace bvn
