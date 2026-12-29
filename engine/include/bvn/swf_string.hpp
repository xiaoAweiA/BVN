#pragma once
#include "bvn/abc_string.hpp"
#include <cstddef>
#include <cstdint>
#include <string>

namespace bvn {

// SymbolClass, placement names, frame labels and the ABC pool address
// the same AS3 properties. Recover a malformed byte identically on both
// paths so two distinct exports cannot collapse to a single name.
inline std::string swfUtf8(const uint8_t* p, size_t n) {
    if (!n) return {};
    std::string_view raw(reinterpret_cast<const char*>(p),n);
    auto canonical=normalizedAbcText(raw);
    if (canonical.empty()) return std::string(raw);
    return canonical;
}

inline std::string swfCString(const uint8_t* p, size_t n, size_t& at) {
    if (at >= n) return {};
    const size_t start = at;
    while (at < n && p[at]) ++at;
    const size_t length = at - start;
    if (at < n) ++at;
    return swfUtf8(p + start, length);
}

} // namespace bvn
