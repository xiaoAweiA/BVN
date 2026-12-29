#pragma once
#include "bvn/swf_timeline.hpp"
#include <cstdint>

namespace bvn {
// A source-less Video is a non-interactive leaf with intrinsic dimensions
// but no painted pixels. Keep it distinct from bitmap and container nodes.
inline constexpr int videoDisplayKind = 4;
uint64_t installVideoClass();
RtBounds videoBounds(uint64_t atom);
}
