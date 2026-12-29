#pragma once
#include <algorithm>
#include <string>
#include <string_view>

namespace bvn {

// The desktop host mounts the entire game under content/. AIR scripts may
// address the same file through File.url, app:/ or a relative URLRequest.
inline std::string desktopAssetPath(std::string url) {
    const auto suffix=url.find_first_of("?#");
    if (suffix!=std::string::npos) url.resize(suffix);
    if (url.rfind("app:/",0)==0) url.erase(0,5);
    else if (url.rfind("file:///",0)==0) url.erase(0,8);
    else if (url.rfind("//",0)==0 || url.rfind("\\\\",0)==0) return {};
    auto hex=[](char c) {
        return c>='0' && c<='9' ? c-'0' : c>='a' && c<='f' ? c-'a'+10
             : c>='A' && c<='F' ? c-'A'+10 : -1;
    };
    std::size_t used=0;
    for (std::size_t i=0;i<url.size();++i) {
        char ch=url[i];
        if (ch=='%' && i+2<url.size()) {
            int hi=hex(url[i+1]),lo=hex(url[i+2]);
            if (hi>=0 && lo>=0) {
                ch=char(hi*16+lo);
                i+=2;
            }
        }
        if (static_cast<unsigned char>(ch)<32 || ch==':') return {};
        url[used++]=ch=='\\' ? '/' : ch;
    }
    url.resize(used);
    std::string_view path(url);
    auto first=path.find_first_not_of('/');
    if (first==std::string_view::npos) return {};
    path.remove_prefix(first);
    if (path.rfind("content/",0)==0) path.remove_prefix(8);
    std::string result;
    while (!path.empty()) {
        auto next=path.find('/');
        auto segment=path.substr(0,next);
        if (segment=="..") {
            if (result.empty()) return {};
            auto pos=result.rfind('/');
            result.resize(pos==std::string::npos ? 0 : pos);
        } else if (!segment.empty() && segment!=".") {
            if (segment.back()=='.' || segment.back()==' ') return {};
            if (!result.empty()) result+='/';
            result+=segment;
        }
        if (next==std::string_view::npos) break;
        path.remove_prefix(next+1);
    }
    return result;
}

} // namespace bvn
