#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>
namespace bvn {
inline bool isLoaderImage(const void* bytes,size_t length) {
    if (!bytes) return false;
    return (length>=4 && !std::memcmp(bytes,"\x89PNG",4)) ||
           (length>=3 && !std::memcmp(bytes,"\xff\xd8\xff",3)) ||
           (length>=6 && (!std::memcmp(bytes,"GIF87a",6) || !std::memcmp(bytes,"GIF89a",6)));
}
struct DlNode;
void installLoaderInfoClasses(uint64_t globalObject);
uint64_t newLoaderInfo(uint64_t owner);
void resetLoaderInfo(uint64_t info);
void setLoaderMetadata(uint64_t info,int domain,const std::string& url,size_t length,
                       int width,int height,int version,double frameRate,const char* contentType);
uint64_t displayLoaderInfo(const DlNode& node);
std::vector<uint64_t> uncaughtPath(uint64_t firstInfo);
} // namespace bvn
