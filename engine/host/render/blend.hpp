#pragma once
#include <algorithm>
#include <string_view>

namespace bvn {
// Internal IDs 0..3 are also used by the older desktop renderer.
// Keep the numeric order in sync with sprite2d_ps.hlsl.
enum Blend { Normal, Add, Multiply, Screen, Subtract, Invert, Lighten, Darken, Difference, Overlay, HardLight, Alpha, Erase };

inline const char* swfBlendName(unsigned code) {
    constexpr const char* names[] = {"normal", "normal", "layer", "multiply", "screen",
        "lighten", "darken", "difference", "add", "subtract", "invert", "alpha",
        "erase", "overlay", "hardlight"};
    return code <= 14 ? names[code] : names[0];
}

inline Blend blendId(std::string_view name) {
    constexpr const char* names[] = {"normal", "add", "multiply", "screen", "subtract",
        "invert", "lighten", "darken", "difference", "overlay", "hardlight", "alpha", "erase"};
    for (int i = 0; i <= Erase; ++i) if (name == names[i]) return Blend(i);
    return Normal;
}

inline float blendChannel(int mode, float dst, float src) {
    switch (mode) {
        case Add: return std::min(255.f, dst + src);
        case Multiply: return dst * src / 255.f;
        case Screen: return dst + src - dst * src / 255.f;
        case Subtract: return std::max(0.f, dst - src);
        case Invert: return 255.f - dst;
        case Lighten: return std::max(dst, src);
        case Darken: return std::min(dst, src);
        case Difference: return std::max(dst, src) - std::min(dst, src);
        case Overlay: case HardLight:
            return (mode == Overlay ? dst : src) < 127.5f ? 2 * src * dst / 255.f :
                255.f - 2 * (255.f - src) * (255.f - dst) / 255.f;
        default: return src;
    }
}
} // namespace bvn
