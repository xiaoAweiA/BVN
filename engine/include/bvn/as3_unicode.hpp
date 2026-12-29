#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace bvn::unicode {
// Host and ABC strings use UTF-8. AVM2 indexes UTF-16 units and permits
// isolated surrogates, e.g. charAt(0) of a supplementary character. Keep
// those units lossless internally and recombine them on concatenation.
inline std::u16string utf16Units(std::string_view bytes) {
    std::u16string units;
    units.reserve(bytes.size());
    for (size_t i=0; i<bytes.size();) {
        uint32_t ch=uint8_t(bytes[i++]);
        if (ch>=0x80) {
            const unsigned n=ch<0xc2 || ch>0xf4 ? 0 : ch<0xe0 ? 1 : ch<0xf0 ? 2 : 3;
            bool valid=n && i+n<=bytes.size();
            ch &= 0x3f >> n;
            for (unsigned j=0; valid && j<n; ++j) {
                const auto b=uint8_t(bytes[i+j]);
                valid=(b&0xc0)==0x80;
                ch=(ch<<6)|(b&0x3f);
            }
            if (!valid || (n==2 && ch<0x800) || (n==3 && ch<0x10000) || ch>0x10ffff)
                ch=0xfffd;
            else i+=n;
        }
        if (ch>=0x10000) {
            ch-=0x10000;
            units.push_back(char16_t(0xd800+(ch>>10)));
            ch=0xdc00+(ch&0x3ff);
        }
        units.push_back(char16_t(ch));
    }
    return units;
}
inline std::string stringBytes(std::u16string_view units) {
    std::string bytes;
    bytes.reserve(units.size());
    for (size_t i=0;i<units.size();++i) {
        uint32_t ch=units[i];
        if (ch>=0xd800 && ch<0xdc00 && i+1<units.size() &&
            units[i+1]>=0xdc00 && units[i+1]<0xe000)
            ch=0x10000+((ch-0xd800)<<10)+(units[++i]-0xdc00);
        if (ch<0x80) { bytes.push_back(char(ch)); continue; }
        if (ch>=0x10000) {
            bytes.push_back(char(0xf0|(ch>>18)));
            bytes.push_back(char(0x80|((ch>>12)&0x3f)));
        } else if (ch>=0x800) bytes.push_back(char(0xe0|(ch>>12)));
        else bytes.push_back(char(0xc0|(ch>>6)));
        if (ch>=0x800) bytes.push_back(char(0x80|((ch>>6)&0x3f)));
        bytes.push_back(char(0x80|(ch&0x3f)));
    }
    return bytes;
}
} // namespace bvn::unicode
