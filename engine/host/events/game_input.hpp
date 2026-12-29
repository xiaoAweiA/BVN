#pragma once
#include <array>
#include <cstdint>
#include <deque>
#include <future>
#include <vector>

namespace bvn {
// Plain samples are the only data that can cross the platform polling boundary.
// AS3 handles and events are owned by a single FlashApi on the player thread.
struct GameInputHub {
    struct Sample {
        bool connected=false;
        std::array<float,20> values{};
    };
    using Snapshot=std::array<Sample,4>;
    struct Pad {
        uint64_t device=0;
        std::array<uint64_t,20> controls{};
        std::array<float,20> values{};
        double nextSample=0;
        std::vector<unsigned> channels;
        std::deque<float> samples;
        size_t capacity=0;
        bool caching=false;
    };
    struct Receiver {
        uint64_t object=0;
        std::array<uint64_t,4> observed{};
    };
    std::array<Pad,4> pads{};
    std::vector<Receiver> receivers;
    // XInput can take several milliseconds to probe a vacant USB slot.
    std::future<Snapshot> discovery;
    double nextScan=0;
    bool initialized=false;
    void poll(double now);
    void consume(const Snapshot& state,double now,bool dispatch=true);
};
} // namespace bvn
