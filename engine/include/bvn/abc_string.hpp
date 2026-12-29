#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace bvn {
// ABC constant-pool text follows the non-strict AVM2 decoder. Leave the
// overwhelmingly common canonical UTF-8 spans borrowed from the SWF. A
// nonempty return value is the canonical string for an exceptional span.
// Match compiler/avm2/abc_parser.py, including the one-byte recovery boundary.
inline std::string normalizedAbcText(std::string_view bytes) {
    auto* data=reinterpret_cast<const unsigned char*>(bytes.data());
    std::string result;
    std::size_t start=0;
    for (std::size_t i=0;i<bytes.size();) {
        unsigned lead=data[i];
        if (lead<128) { ++i; continue; }
        unsigned n=lead>=0xf0 ? 4 : lead>=0xe0 ? 3 : lead>=0xc0 ? 2 : 1;
        unsigned value=lead & (0x7fu >> n);
        bool ok=n>1 && n<=bytes.size()-i;
        for (unsigned j=1;ok && j<n;++j) {
            unsigned b=data[i+j];
            ok=(b & 0xc0)==0x80;
            value=(value<<6) | (b & 63);
        }
        constexpr unsigned minimum[]={0,0,0x80,0x800,0x10000};
        ok=ok && value>=minimum[n];
        if (ok && value>=0xd800 && value<=0xdfff) {
            ok=value<=0xdbff && bytes.size()-i>=6 && data[i+3]==0xed &&
               (data[i+4] & 0xf0)==0xb0 && (data[i+5] & 0xc0)==0x80;
            if (ok) {
                unsigned low=((data[i+4] & 15)<<6) | (data[i+5] & 63);
                value=0x10000+((value-0xd800)<<10)+low;
                n=6;
            }
        }
        if (ok && n<=4 && value<=0x10ffff && lead<=0xf4) { i+=n; continue; }
        result.append(bytes.data()+start,i-start);
        if (!ok) {
            // Invalid sequences are not all U+FFFD. Each rejected byte
            // denotes its own code point, then decoding starts again.
            result.push_back(char(0xc0 | (lead>>6)));
            result.push_back(char(0x80 | (lead & 63)));
            n=1;
        } else {
            value=0x10000+((value-0x10000) & 0xfffff);
            result.push_back(char(0xf0 | (value>>18)));
            result.push_back(char(0x80 | ((value>>12) & 63)));
            result.push_back(char(0x80 | ((value>>6) & 63)));
            result.push_back(char(0x80 | (value & 63)));
        }
        i+=n;
        start=i;
    }
    if (start) result.append(bytes.data()+start,bytes.size()-start);
    return result;
}
} // namespace bvn
