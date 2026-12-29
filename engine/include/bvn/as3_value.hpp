#pragma once
#include <cstdint>
#include <cstring>

namespace bvn {
// Preserve all 64 bits of finite Numbers, including subnormals and -0.
// Reserve one quiet-NaN prefix for tagged values and canonicalize Number NaN payloads.
// ByteArray.writeDouble can observe the sign bit of a NaN.
constexpr uint64_t as3rt_box = 0x7ff9000000000000ull;
constexpr uint64_t as3rt_payload_mask = (1ull << 44) - 1;
inline uint64_t as3rt_pack(int tag, uint64_t payload) {
    return as3rt_box | ((payload & as3rt_payload_mask) << 4) | uint64_t(tag);
}
inline int as3rt_tag_of(uint64_t v) {
    return (v >> 48) == (as3rt_box >> 48) ? int(v & 15) : 0;
}
inline uint64_t as3rt_payload(uint64_t v) { return (v >> 4) & as3rt_payload_mask; }
inline uint64_t as3rt_double(double d) {
    uint64_t bits;
    std::memcpy(&bits, &d, sizeof(bits));
    return (bits & 0x7fffffffffffffffull) > 0x7ff0000000000000ull
        ? (bits & 0x8000000000000000ull) | 0x7ff8000000000000ull : bits;
}
inline uint64_t as3rt_int(int32_t v) { return as3rt_pack(1, uint32_t(v)); }
inline uint64_t as3rt_boolv(bool b) { return as3rt_pack(3, b); }
} // namespace bvn
