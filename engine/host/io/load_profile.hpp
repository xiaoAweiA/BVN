#pragma once
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <string>

namespace bvn {
struct LoadProfile {
    using Clock = std::chrono::steady_clock;
    using Millis = std::chrono::duration<double, std::milli>;
    static bool enabled() {
        static const bool on = std::getenv("BVN_HOST_PROFILE") != nullptr;
        return on;
    }
    explicit LoadProfile(bool force=false) : active(force || enabled()),
        last(active?Clock::now():Clock::time_point{}) {}
    bool active;
    Clock::time_point last;
    double lap() {
        if (!active) return 0;
        auto now = Clock::now();
        auto ms = Millis(now-last).count();
        last = now;
        return ms;
    }
};
} // namespace bvn
