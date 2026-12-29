#pragma once
#include "bvn/swf_timeline.hpp"
#include <atomic>
#include <functional>
#include <memory>

namespace bvn {

// Native timeline nodes may have no AS3 class traits to dispatch this field.
bool flashAudioField(uint64_t atom,uint64_t& value,bool write);

// Sound positions, envelope positions and the stereo mix all share SWF's
// 44.1 kHz clock. Decoded samples are immutable after publication.
struct AudioClip {
    enum State { Pending, Ready, Failed };
    std::atomic<State> state{Pending};
    std::vector<int16_t> pcm;
    std::atomic<size_t> bytes{0};
    // AIR can finish before Sound.length when the MP3 has trailing data.
    // The decoder publishes this limit and PCM together by setting Ready.
    uint32_t playbackLimit = UINT32_MAX;
    uint32_t frames() const { return state.load() == Ready ? uint32_t(pcm.size()/2) : 0; }
    uint32_t playableFrames() const {
        if (state.load()!=Ready) return 0;
        const auto n=uint32_t(pcm.size()/2);
        return playbackLimit<n ? playbackLimit : n;
    }
    double duration() const { return frames()/44.1; }
};
using Clip = std::shared_ptr<AudioClip>;

struct AudioGain {
    float left = 1, right = 1;
    float rightToLeft = 0, leftToRight = 0;
    static AudioGain from(float volume, float pan);
    // Apply g first and then this transform. Parent transforms are applied
    // after child transforms, including cross-channel routing.
    AudioGain operator*(AudioGain g) const {
        return {left*g.left+rightToLeft*g.leftToRight, right*g.right+leftToRight*g.rightToLeft,
                left*g.rightToLeft+rightToLeft*g.right, right*g.leftToRight+leftToRight*g.left};
    }
};

struct ChannelInfo {
    uint64_t channel = 0;
    double position = 0;
    float leftPeak = 0, rightPeak = 0;
    bool completed = false;
};

struct AudioStats {
    uint64_t played = 0, mixed = 0, audibleFrames = 0, finished = 0, refused = 0;
    uint64_t decoded = 0, failed = 0, underruns = 0;
    uint64_t shared = 0;
    size_t active = 0, peakVoices = 0, cached = 0, pcmBytes = 0;
    float peak = 0;
};

class AudioEngine {
public:
    AudioEngine();
    ~AudioEngine();
    bool startDevice(bool silent = false);
    bool hasDevice() const;
    using Source = std::shared_ptr<const RtSoundData>;
    // An empty key denotes mutable, caller-owned ByteArray data. A movie's
    // immutable symbols may share decoded storage across multiple SWFs.
    Clip prepare(const std::string& key, Source data, bool embedded = false);
    // A host with asynchronous asset loading may still mix on a frame
    // clock (no XAudio2 endpoint). This opt-in affects URL reads only.
    Clip load(const std::string& key, std::function<Source()> read, bool background = false);
    Clip cached(const std::string& key) const;
    bool play(Clip clip, const RtSoundEvent& event, AudioGain gain = {},
              uint64_t channel = 0, uint64_t owner = 0, uint32_t start = 0,
              uint64_t symbol = 0);
    void stop(uint64_t channel);
    void stopAll();
    void setGain(uint64_t channel, AudioGain gain);
    void setOwnerGain(uint64_t owner, AudioGain gain);
    std::vector<uint64_t> activeOwners() const;
    void setMaster(AudioGain gain);
    ChannelInfo channelInfo(uint64_t channel) const;
    std::vector<ChannelInfo> takeFinished();
    AudioStats stats() const;
    // Headless time and the device use exactly the same mixer. The callback
    // never enters AVM2, opens files or decodes MP3 frames.
    void advance(double ms);
    void mix(float* interleavedStereo, size_t frames);
    void snapshot(float* interleavedStereo, size_t frames, size_t stride) const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
} // namespace bvn
