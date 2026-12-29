#pragma once
#include <cstdint>
#include <memory>
#include <string>

namespace bvn::atlas {
// Compressed atlas bytes. A mapped view reserves address space, but only
// the pages touched by the decoder are faulted in by Windows.
struct Archive {
    std::shared_ptr<const uint8_t> bytes;
    size_t length=0;
    bool mapped=false;
    size_t size() const { return length; }
    const uint8_t* data() const { return bytes.get(); }
    size_t cost() const { return mapped ? (1u<<20) : length; }
};
using ArchiveBytes=std::shared_ptr<const Archive>;
using PublishArchive=void (*)(const std::string&,ArchiveBytes);
void prepareArchive(const std::string& source,size_t length,uint32_t stamp,PublishArchive publish);
} // namespace bvn::atlas
