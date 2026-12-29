#pragma once
#include <array>
#include <cstdint>

namespace bvn {
// A native snapshot stores the already quantized SoundMixer matrix by value.
// It survives script object collection and is never exposed to ActionScript.
class MixerSnapshot {
    std::array<double,5> levels_{};
public:
    static MixerSnapshot capture(uint64_t mixer);
    void restore(uint64_t mixer) const;
};
} // namespace bvn
