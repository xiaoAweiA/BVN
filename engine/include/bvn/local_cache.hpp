#pragma once
#include <cstdint>
#include <filesystem>
#include <atomic>

namespace bvn::local_cache {
enum class Kind { Atlas, Swf };
// The caller owns the format and validation. Empty paths disable caching.
std::filesystem::path directory(Kind kind) noexcept;
void store(const std::filesystem::path& file,const uint8_t* data,size_t length,
           uint64_t capacity) noexcept;
bool copy(const std::filesystem::path& file,const std::filesystem::path& source,
          size_t length,uint64_t capacity,const std::atomic<bool>& stop) noexcept;
}
