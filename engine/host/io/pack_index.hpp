// Persistent accelerator for the built-in graphics manifests. The directory
// is still enumerated on every boot. A changed/missing file invalidates just
// its own entry. The selected manifest is independently checked against the
// actual movie digest when it is opened for drawing.
#pragma once
#include "bvn/json.hpp"
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

namespace bvn {
namespace packindex {
struct Row {
    uint64_t bytes=0,modified=0;
    std::string sha;
};
inline bool validSha(const std::string& value) {
    return value.size()==64 && value.find_first_not_of("0123456789abcdef")==std::string::npos;
}

inline std::map<std::string,Row> load(const std::filesystem::path& file) {
    std::ifstream input(file,std::ios::binary|std::ios::ate);
    std::map<std::string,Row> rows;
    if (!input || input.tellg()>std::streamoff(1<<20)) return rows;
    input.seekg(0);
    std::string version;
    if (!std::getline(input,version) || version!="BVNGFI1") return rows;
    Row row;
    std::string id;
    while (input>>row.bytes>>row.modified>>row.sha && input.get()=='\t' && std::getline(input,id)) {
        if (!validSha(row.sha) || id.empty() || id.size()>512) return {};
        rows.emplace(id,row);
    }
    return rows;
}

inline void save(const std::filesystem::path& file,const std::string& contents) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(),ec);
    if (ec) return;
    auto tmp=file;
    tmp+="."+std::to_string(GetCurrentProcessId())+".tmp";
    std::ofstream output(tmp,std::ios::binary);
    if (!output) return;
    output<<contents;
    output.close();
    if (!output || !MoveFileExW(tmp.c_str(),file.c_str(),MOVEFILE_REPLACE_EXISTING))
        std::filesystem::remove(tmp,ec);
}

template<class Header>
std::map<std::string,std::string> scan(const std::filesystem::path& folder,
        const std::filesystem::path& cache, Header read) {
    const bool cacheable=!std::getenv("BVN_NO_GFX_INDEX");
    auto rows=cacheable ? load(cache) : std::map<std::string,Row>{};
    std::map<std::string,std::string> ids;
    std::ostringstream updated;
    updated<<"BVNGFI1\n";
    size_t hits=0,seen=0;
    WIN32_FIND_DATAW data{};
    auto pattern=folder/L"gfxpack_*.json";
    HANDLE handle=FindFirstFileW(pattern.c_str(),&data);
    if (handle==INVALID_HANDLE_VALUE) return ids;
    do {
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        auto path=folder/data.cFileName;
        auto name=path.filename().u8string();
        if (name.size()<=13 || name.compare(0,8,"gfxpack_") || name.substr(name.size()-5)!=".json") continue;
        auto id=name.substr(8,name.size()-13);
        Row row;
        row.bytes=(uint64_t(data.nFileSizeHigh)<<32) | data.nFileSizeLow;
        row.modified=(uint64_t(data.ftLastWriteTime.dwHighDateTime)<<32) | data.ftLastWriteTime.dwLowDateTime;
        auto found=rows.find(id);
        if (found!=rows.end() && found->second.bytes==row.bytes && found->second.modified==row.modified) {
            row.sha=found->second.sha;
            ++hits;
        } else {
            try {
                auto pack=read(path);
                row.sha=pack.str("swf_sha256");
                if (!validSha(row.sha) || pack.str("id")!=id) continue;
            } catch (const std::exception& err) {
                std::fprintf(stderr,"[loader] %s: %s\n",name.c_str(),err.what());
                continue;
            }
        }
        ++seen;
        ids.emplace(row.sha,id);
        updated<<row.bytes<<' '<<row.modified<<' '<<row.sha<<'\t'<<id<<'\n';
    } while (FindNextFileW(handle,&data));
    FindClose(handle);
    if (cacheable && (hits!=seen || rows.size()!=seen)) save(cache,updated.str());
    if (std::getenv("BVN_HOST_PROFILE"))
        std::printf("[gfx-index] hit=%zu inspected=%zu total=%zu\n",hits,seen-hits,seen);
    return ids;
}
} // namespace packindex
} // namespace bvn
