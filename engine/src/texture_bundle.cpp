// Optional fallback for the importer's flat ZIP_STORED PNG bundles.
// No paths are extracted or followed. Normal rendering uses the BVT atlas.
#include "bvn/texture_cache.hpp"
#include <array>
#include <filesystem>
#include <fstream>
#include <unordered_map>

namespace bvn {
namespace {
namespace fs = std::filesystem;
uint32_t get16(const uint8_t* p) { return p[0] | (p[1]<<8); }
uint32_t get32(const uint8_t* p) { return get16(p) | (get16(p+2)<<16); }

bool pngName(const std::string& name) {
    return name.size()>=10 && name.size()<=18 && name.compare(0,4,"tex_")==0 &&
           (name[4]=='b' || name[4]=='s') &&
           name.find_first_not_of("0123456789",5)==name.size()-4 &&
           name.compare(name.size()-4,4,".png")==0;
}
struct Entry {uint32_t offset, length, crc;};
struct Directory {
    fs::path path;
    fs::file_time_type modified{};
    uint64_t bytes=0;
    uint32_t start=0;
    std::unordered_map<std::string,Entry> files;
    bool parse(std::ifstream& stream) {
        std::array<uint8_t,22> tail{};
        if (bytes<tail.size() || bytes>UINT32_MAX ||
            !stream.seekg(bytes-tail.size()).read((char*)tail.data(),tail.size()) ||
            get32(&tail[0])!=0x06054b50 || get32(&tail[4])!=0 || get16(&tail[20])!=0 ||
            get16(&tail[8])!=get16(&tail[10])) return false;
        const auto count=get16(&tail[10]), size=get32(&tail[12]);
        start=get32(&tail[16]);
        if (size>8u*1024*1024 || uint64_t(start)+size+22!=bytes || !count) return false;
        std::vector<uint8_t> data(size);
        if (!stream.seekg(start).read((char*)data.data(),size)) return false;
        size_t pos=0;
        for (uint32_t i=0; i<count; ++i) {
            if (pos+46>size) return false;
            const uint8_t* p=data.data()+pos;
            const auto length=get32(p+20), nameSize=get16(p+28);
            if (get32(p)!=0x02014b50 || get16(p+8)!=0 || get16(p+10)!=0 ||
                length!=get32(p+24) || length<32 || length>256u*1024*1024 ||
                pos+46+nameSize>size || get16(p+34)!=0) return false;
            std::string key((const char*)p+46,nameSize);
            if (!pngName(key) || !files.emplace(key,Entry{get32(p+42),length,get32(p+16)}).second)
                return false;
            pos+=46+nameSize+get16(p+30)+get16(p+32);
        }
        return pos==size;
    }
};
} // namespace

bool readBundledTexture(const std::string& path,std::vector<uint8_t>& bytes) {
    fs::path file=fs::u8path(path);
    auto name=file.filename().u8string();
    if (!pngName(name)) return false;
    auto archive=file.parent_path();
    const auto id=archive.filename().u8string();
    if (id.rfind("gfxpack_mod_",0)!=0 && id.rfind("gfxpack_doc_",0)!=0) return false;
    archive+=".zip";
    std::error_code ec;
    const auto mtime=fs::last_write_time(archive,ec);
    if (ec) return false;
    std::ifstream stream(archive,std::ios::binary|std::ios::ate);
    if (!stream || stream.tellg()<0) return false;
    const auto length=uint64_t(stream.tellg());
    static thread_local Directory index;
    if (index.path!=archive || index.modified!=mtime || index.bytes!=length) {
        Directory fresh;
        fresh.path=archive; fresh.modified=mtime; fresh.bytes=length;
        if (!fresh.parse(stream)) return false;
        index=std::move(fresh);
    }
    auto it=index.files.find(name);
    if (it==index.files.end()) return false;
    const auto& e=it->second;
    std::array<uint8_t,30> header{};
    if (!stream.seekg(e.offset).read((char*)header.data(),header.size()) ||
        get32(&header[0])!=0x04034b50 || get32(&header[6])!=0 ||
        get32(&header[14])!=e.crc || get32(&header[18])!=e.length || get32(&header[22])!=e.length ||
        get16(&header[26])!=name.size()) return false;
    std::string recorded(name.size(),0);
    if (!stream.read(recorded.data(),recorded.size()) || name!=recorded) return false;
    uint64_t offset=uint64_t(e.offset)+30+name.size()+get16(&header[28]);
    if (offset+e.length>index.start) return false;
    std::vector<uint8_t> png(e.length);
    if (!stream.seekg(offset).read((char*)png.data(),png.size()) ||
        atlas::checksum(png.data(),png.size())!=e.crc) return false;
    bytes.swap(png);
    return true;
}
} // namespace bvn
