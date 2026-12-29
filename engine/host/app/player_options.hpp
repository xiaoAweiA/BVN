#pragma once
#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

namespace bvn {

// Player preferences belong to the loaded application. Generic SWFs, AIR
// comparisons and raw bytecode tests retain their own quality and sound APIs.
struct PlayerOptions {
    enum class Quality { Low, Medium, High };
    bool enabled=false;
    Quality quality=Quality::Medium;
    int renderWidth() const {
        if (!enabled || quality==Quality::High) return 0; // native framebuffer
        return quality==Quality::Low ? 800 : 1024;
    }
    void bind(uint64_t cls, const std::string& owner,
              const std::vector<std::tuple<std::string,int,uint64_t>>& methods);
};

} // namespace bvn
