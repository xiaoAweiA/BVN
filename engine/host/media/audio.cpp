#include "audio.hpp"
#include "io/load_profile.hpp"
#include <windows.h>
#include <xaudio2.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <emmintrin.h>

namespace bvn {
bool decodeAudio(const RtSoundData& sound, AudioClip& out);

AudioGain AudioGain::from(float volume, float pan) {
    volume = std::isfinite(volume) ? std::clamp(volume,0.f,16.f) : 0.f;
    pan = std::isfinite(pan) ? std::clamp(pan,-1.f,1.f) : 0.f;
    return {volume*std::sqrt(1-std::max(0.f,pan)),volume*std::sqrt(1+std::min(0.f,pan))};
}

namespace {
struct Voice {
    Clip clip;
    RtSoundEvent event;
    AudioGain gain;
    uint64_t channel, owner, symbol;
    uint32_t cursor;
    float leftPeak=0,rightPeak=0;
    ChannelInfo info(bool complete=false) const {
        return {channel,cursor/44.1,std::min(leftPeak,1.f),std::min(rightPeak,1.f),complete};
    }
    AudioGain envelope() const {
        if (event.envelope.empty()) return gain;
        uint32_t t=cursor-event.inPoint;
        const RtSoundEnvelope* prev=&event.envelope[0];
        for (const auto& next:event.envelope) {
            if (next.position>=t) {
                if (next.position<=prev->position) break;
                float f=float(t-prev->position)/float(next.position-prev->position);
                return gain*AudioGain{prev->left+f*(next.left-prev->left),prev->right+f*(next.right-prev->right)};
            }
            prev=&next;
        }
        return gain*AudioGain{prev->left,prev->right};
    }
    bool render(float* output, size_t frames) {
        auto state=clip->state.load();
        if (state==AudioClip::Pending) return false;
        auto end=std::min(clip->playableFrames(),event.outPoint);
        if (state!=AudioClip::Ready || event.inPoint>=end || cursor>=end) return true;
        leftPeak=rightPeak=0;
        while (frames) {
            size_t n=std::min(frames,size_t(end-cursor));
            const int16_t* samples=clip->pcm.data()+2*cursor;
            size_t i=0;
            // Constant envelopes are common in StartSound. Accumulate four
            // stereo frames per pass without a branch for every PCM sample.
            if (event.envelope.size()<=1 && n>=4 && !gain.rightToLeft && !gain.leftToRight) {
                auto level=envelope();
                auto factor=_mm_set_ps(level.right,level.left,level.right,level.left);
                factor=_mm_mul_ps(factor,_mm_set1_ps(1.f/32768.f));
                auto peak=_mm_set_ps(rightPeak,leftPeak,rightPeak,leftPeak);
                auto mixPair=[&](__m128i lanes) {
                    auto scaled=_mm_mul_ps(_mm_cvtepi32_ps(lanes),factor);
                    peak=_mm_max_ps(peak,_mm_andnot_ps(_mm_set1_ps(-0.f),scaled));
                    _mm_storeu_ps(output,_mm_add_ps(_mm_loadu_ps(output),scaled));
                    output+=4;
                };
                for (;i+4<=n;i+=4) {
                    auto data=_mm_loadu_si128(reinterpret_cast<const __m128i*>(samples));
                    auto sign=_mm_srai_epi16(data,15);
                    mixPair(_mm_unpacklo_epi16(data,sign));
                    mixPair(_mm_unpackhi_epi16(data,sign));
                    samples+=8;
                }
                cursor+=uint32_t(i);
                peak=_mm_max_ps(peak,_mm_movehl_ps(peak,peak));
                leftPeak=_mm_cvtss_f32(peak);
                rightPeak=_mm_cvtss_f32(_mm_shuffle_ps(peak,peak,0x55));
            }
            for (;i<n;++i,++cursor) {
                AudioGain level=envelope();
                float a=(*samples++)/32768.f,b=(*samples++)/32768.f;
                float l=a*level.left+b*level.rightToLeft, r=b*level.right+a*level.leftToRight;
                leftPeak=std::max(leftPeak,std::abs(l)); rightPeak=std::max(rightPeak,std::abs(r));
                *output++ += l; *output++ += r;
            }
            frames-=n;
            if (cursor==end) {
                if (event.plays<=1) return true;
                --event.plays;
                cursor=event.inPoint;
            }
        }
        return false;
    }
};
constexpr size_t block=256, depth=4, voiceLimit=512, historyFrames=4096;
using Guard=std::lock_guard<std::mutex>;
} // namespace

struct AudioEngine::Impl final : IXAudio2VoiceCallback {
    struct Job {
        Clip clip;
        Source data;
        std::function<Source()> read;
        bool cached=true;
    };
    std::unordered_map<std::string,Clip> cache; // AVM2 thread only
    std::unordered_multimap<size_t,std::pair<Source,Clip>> embedded;
    std::mutex playback;
    AudioGain master;
    AudioStats counters;
    std::vector<Voice> voices;
    // Voice membership changes under playback. Gain/cursor changes do
    // not affect the unique, sorted list needed by display transforms.
    uint64_t ownerRevision=0, cachedRevision=0;
    std::vector<uint64_t> cachedOwners;
    std::vector<ChannelInfo> finished;
    double fraction=0;
    std::mutex decoding;
    std::deque<Job> jobs;
    std::condition_variable pending;
    std::atomic<bool> quitting{false};
    std::thread decoder,pump;
    Microsoft::WRL::ComPtr<IXAudio2> device;
    IXAudio2MasteringVoice* sink=nullptr;
    IXAudio2SourceVoice* source=nullptr;
    HANDLE consumed=nullptr;
    bool coinit=false;
    std::array<std::array<float,block*2>,depth> buffers{};
    std::array<float,2*historyFrames> history{};
    size_t headFrame=0;

    Impl() { voices.reserve(voiceLimit); finished.reserve(voiceLimit); }
    ~Impl() {
        { Guard lock(decoding); quitting=true; }
        pending.notify_one();
        if (consumed) SetEvent(consumed);
        if (pump.joinable()) pump.join();
        if (decoder.joinable()) decoder.join();
        if (source) source->DestroyVoice();
        if (sink) sink->DestroyVoice();
        if (device) device.Reset();
        if (consumed) CloseHandle(consumed);
        if (coinit) CoUninitialize();
    }
    void STDMETHODCALLTYPE OnBufferEnd(void*) override { SetEvent(consumed); }
    void STDMETHODCALLTYPE OnVoiceError(void*,HRESULT) override { SetEvent(consumed); }
    void STDMETHODCALLTYPE OnBufferStart(void*) override {}
    void STDMETHODCALLTYPE OnStreamEnd() override {}
    void STDMETHODCALLTYPE OnLoopEnd(void*) override {}
    void STDMETHODCALLTYPE OnVoiceProcessingPassEnd() override {}
    void STDMETHODCALLTYPE OnVoiceProcessingPassStart(UINT32) override {}

    void decode(Job& job,bool background=false) {
        LoadProfile timing;
        double readMs=0;
        bool ok=false;
        try {
            if (job.read) {
                job.data=job.read();
                readMs=timing.lap();
                if (job.data) job.clip->bytes=job.data->bytes.size();
            }
            if (job.data) ok=decodeAudio(*job.data,*job.clip);
        } catch (const std::exception&) {
            // Failed file conversion or allocation is reported as a load
            // failure on the AVM2 thread. Never unwind a decoder thread.
        }
        job.clip->state.store(ok?AudioClip::Ready:AudioClip::Failed);
        if (timing.active) {
            const auto decodeMs=timing.lap();
            if (readMs+decodeMs>=5.)
                printf("[audio-decode] worker=%d bytes=%zu read=%.2f decode=%.2f pcmKB=%zu ok=%d\n",
                       int(background),size_t(job.clip->bytes.load()),readMs,decodeMs,
                       job.clip->pcm.size()*sizeof(int16_t)/1024,int(ok));
        }
        Guard lock(playback);
        if (ok) {
            ++counters.decoded;
            if (job.cached) counters.pcmBytes+=job.clip->pcm.size()*sizeof(int16_t);
        } else ++counters.failed;
    }
    void enqueue(Job job, bool background=false) {
        // Keep synchronous frame-clock symbols and explicit synchronous
        // calls deterministic even after the first asynchronous URL.
        if (!background && !pump.joinable()) { decode(job); return; }
        if (!decoder.joinable()) {
            try { decoder=std::thread(&Impl::worker,this); }
            catch (const std::system_error&) { decode(job); return; }
        }
        {
            Guard lock(decoding);
            jobs.push_back(std::move(job));
        }
        pending.notify_one();
    }
    void prioritize(const Clip& clip) {
        Guard lock(decoding);
        auto it=std::find_if(jobs.begin(),jobs.end(),[&](const Job& job){return job.clip==clip;});
        if (it!=jobs.end() && it!=jobs.begin()) std::rotate(jobs.begin(),it,it+1);
    }
    void worker() {
        for (;;) {
            Job job;
            {
                std::unique_lock<std::mutex> lock(decoding);
                pending.wait(lock,[&] { return quitting || !jobs.empty(); });
                if (quitting) return;
                job=std::move(jobs.front()); jobs.pop_front();
            }
            decode(job,true);
        }
    }
    void stream(AudioEngine* engine) {
        size_t head=0;
        bool started=false;
        while (!quitting) {
            XAUDIO2_VOICE_STATE state{};
            source->GetState(&state,XAUDIO2_VOICE_NOSAMPLESPLAYED);
            if (started && !state.BuffersQueued) {
                Guard lock(playback);
                ++counters.underruns;
            }
            for (size_t i=state.BuffersQueued;i<depth && !quitting;++i) {
                auto& buffer=buffers[head++%depth];
                engine->mix(buffer.data(),block);
                XAUDIO2_BUFFER xb{};
                xb.AudioBytes=sizeof(buffer);
                xb.pAudioData=reinterpret_cast<const BYTE*>(buffer.data());
                if (FAILED(source->SubmitSourceBuffer(&xb))) return;
            }
            if (!started) { source->Start(); started=true; }
            WaitForSingleObject(consumed,50);
        }
    }
};

AudioEngine::AudioEngine():impl(std::make_unique<Impl>()) {}
AudioEngine::~AudioEngine() = default;
bool AudioEngine::hasDevice() const { return impl->pump.joinable(); }

bool AudioEngine::startDevice(bool silent) {
    auto& d=*impl;
    if (hasDevice()) return true;
    if (d.device || d.consumed) return false;
    d.coinit=SUCCEEDED(CoInitializeEx(nullptr,COINIT_MULTITHREADED));
    d.consumed=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    if (!d.consumed || FAILED(XAudio2Create(&d.device)) ||
        FAILED(d.device->CreateMasteringVoice(&d.sink))) return false;
    WAVEFORMATEX fmt{WAVE_FORMAT_IEEE_FLOAT,2,44100,44100*8,8,32,0};
    if (FAILED(d.device->CreateSourceVoice(&d.source,&fmt,0,1.f,&d))) return false;
    if (silent && FAILED(d.source->SetVolume(0))) return false;
    if (!d.decoder.joinable()) d.decoder=std::thread(&Impl::worker,&d);
    d.pump=std::thread(&Impl::stream,&d,this);
    return true;
}
Clip AudioEngine::cached(const std::string& key) const {
    auto it=impl->cache.find(key);
    return it!=impl->cache.end()?it->second:Clip{};
}
Clip AudioEngine::prepare(const std::string& key, Source data, bool embedded) {
    auto& d=*impl;
    if (!key.empty()) if (auto existing=cached(key)) return existing;
    if (!data) return {};
    size_t hash=0;
    if (embedded && !data->bytes.empty()) {
        std::string_view encoded(reinterpret_cast<const char*>(data->bytes.data()),data->bytes.size());
        hash=std::hash<std::string_view>{}(encoded);
        auto range=d.embedded.equal_range(hash);
        for (auto it=range.first;it!=range.second;++it) {
            auto& old=*it->second.first;
            if (old.format!=data->format || old.rate!=data->rate || old.channels!=data->channels ||
                old.bits!=data->bits || old.sampleCount!=data->sampleCount ||
                old.seekSamples!=data->seekSamples || old.bytes!=data->bytes) continue;
            auto clip=it->second.second;
            d.cache.emplace(key,clip);
            Guard lock(d.playback);
            ++d.counters.shared;
            return clip;
        }
    }
    auto clip=std::make_shared<AudioClip>();
    clip->bytes=data->bytes.size();
    if (!key.empty()) d.cache.emplace(key,clip);
    if (embedded && !data->bytes.empty()) d.embedded.emplace(hash,std::make_pair(data,clip));
    Impl::Job job{clip,std::move(data),{},!key.empty()};
    if (key.empty()) d.decode(job); // Sound.extract may follow a ByteArray load immediately.
    else d.enqueue(std::move(job));
    return clip;
}
Clip AudioEngine::load(const std::string& key,std::function<Source()> read,bool background) {
    if (auto clip=cached(key);clip && clip->state!=AudioClip::Failed) return clip;
    auto clip=std::make_shared<AudioClip>();
    auto& d=*impl;
    d.cache[key]=clip;
    d.enqueue({clip,{},std::move(read)},background);
    return clip;
}

bool AudioEngine::play(Clip clip,const RtSoundEvent& e,AudioGain gain,uint64_t channel,uint64_t owner,
                       uint32_t start,uint64_t symbol) {
    auto& d=*impl;
    if (clip && !e.stop && clip->state==AudioClip::Pending) d.prioritize(clip);
    Guard lock(d.playback);
    auto& voices=d.voices;
    if (!clip || clip->state.load()==AudioClip::Failed) { ++d.counters.refused; return false; }
    auto same=[&](const Voice& v){return v.clip==clip && v.symbol==symbol;};
    if (e.stop) {
        voices.erase(std::remove_if(voices.begin(),voices.end(),[&](const Voice& v) {
            if (!same(v)) return false;
            if (v.owner) ++d.ownerRevision;
            if (v.channel) d.finished.push_back(v.info(false));
            return true;
        }),voices.end());
        return true;
    }
    if (e.noMultiple && std::any_of(voices.begin(),voices.end(),same)) return false;
    // A valid position in the unplayed tail still creates a channel and
    // reports soundComplete, even if there are no samples left to mix.
    uint32_t begin=std::max(e.inPoint,start);
    if (voices.size()>=voiceLimit || begin>=e.outPoint ||
        (clip->state==AudioClip::Ready && begin>=clip->frames())) {
        ++d.counters.refused;
        return false;
    }
    voices.push_back({std::move(clip),e,gain,channel,owner,symbol,begin});
    voices.back().event.inPoint=begin;
    if (owner) ++d.ownerRevision;
    ++d.counters.played;
    d.counters.peakVoices=std::max(d.counters.peakVoices,voices.size());
    return true;
}
void AudioEngine::stop(uint64_t channel) {
    if (!channel) return;
    Guard lock(impl->playback);
    auto& v=impl->voices;
    v.erase(std::remove_if(v.begin(),v.end(),[&](const Voice& a){
        if (a.channel!=channel) return false;
        if (a.owner) ++impl->ownerRevision;
        return true;
    }),v.end());
    auto& done=impl->finished;
    done.erase(std::remove_if(done.begin(),done.end(),[&](const ChannelInfo& a){return a.channel==channel;}),done.end());
}
void AudioEngine::stopAll() {
    Guard lock(impl->playback);
    impl->voices.clear();
    ++impl->ownerRevision;
    impl->finished.clear();
    impl->history.fill(0);
}
void AudioEngine::setGain(uint64_t channel,AudioGain gain) {
    Guard lock(impl->playback);
    for (auto& v:impl->voices) if (v.channel==channel) v.gain=gain;
}
void AudioEngine::setOwnerGain(uint64_t owner,AudioGain gain) {
    Guard lock(impl->playback);
    for (auto& v:impl->voices) if (v.owner==owner) v.gain=gain;
}
std::vector<uint64_t> AudioEngine::activeOwners() const {
    std::vector<uint64_t> owners;
    uint64_t revision;
    {
        Guard lock(impl->playback);
        revision=impl->ownerRevision;
        if (impl->cachedRevision==revision) return impl->cachedOwners;
        owners.reserve(impl->voices.size());
        for (auto& v:impl->voices) if (v.owner) owners.push_back(v.owner);
    }
    std::sort(owners.begin(),owners.end());
    owners.erase(std::unique(owners.begin(),owners.end()),owners.end());
    // Keep sorting off the audio thread and outside the playback lock.
    // A concurrently completed voice invalidates this snapshot for reuse.
    {
        Guard lock(impl->playback);
        if (revision==impl->ownerRevision) {
            impl->cachedOwners=owners;
            impl->cachedRevision=revision;
        }
    }
    return owners;
}
void AudioEngine::setMaster(AudioGain gain) { Guard lock(impl->playback); impl->master=gain; }
ChannelInfo AudioEngine::channelInfo(uint64_t channel) const {
    Guard lock(impl->playback);
    for (auto& v:impl->voices) if (v.channel==channel) return v.info();
    for (auto& v:impl->finished) if (v.channel==channel) return v;
    return {};
}
std::vector<ChannelInfo> AudioEngine::takeFinished() {
    Guard lock(impl->playback);
    auto result=impl->finished;
    impl->finished.clear();
    return result;
}
AudioStats AudioEngine::stats() const {
    Guard lock(impl->playback);
    auto stats=impl->counters;
    stats.active=impl->voices.size();
    stats.cached=impl->cache.size();
    return stats;
}
void AudioEngine::advance(double ms) {
    if (hasDevice() || ms<=0 || !std::isfinite(ms)) return;
    if (ms>=double(SIZE_MAX)/44.1) return;
    impl->fraction+=ms*44.1;
    size_t frames=size_t(std::floor(impl->fraction+1e-7));
    impl->fraction-=frames;
    std::array<float,2*block> scratch;
    while (frames) {
        if (frames>=historyFrames) {
            Guard lock(impl->playback);
            if (impl->voices.empty()) { impl->history.fill(0); return; }
        }
        size_t n=std::min(block,frames);
        mix(scratch.data(),n);
        frames-=n;
    }
}
void AudioEngine::mix(float* output,size_t frames) {
    if (!frames) return;
    std::fill_n(output,frames*2,0.f);
    auto& d=*impl;
    Guard lock(d.playback);
    auto remember=[&] {
        size_t n=std::min(frames,historyFrames);
        auto p=output+2*(frames-n);
        size_t first=std::min(n,historyFrames-d.headFrame);
        std::copy_n(p,first*2,d.history.data()+2*d.headFrame);
        std::copy_n(p+first*2,(n-first)*2,d.history.data());
        d.headFrame=(d.headFrame+n)%historyFrames;
    };
    if (d.voices.empty()) { remember(); return; }
    auto done=std::remove_if(d.voices.begin(),d.voices.end(),[&](Voice& v){
        if (!v.render(output,frames)) return false;
        if (v.owner) ++d.ownerRevision;
        bool complete=v.clip->state==AudioClip::Ready &&
                      v.event.inPoint<std::min(v.clip->frames(),v.event.outPoint);
        if (complete) ++d.counters.finished;
        else ++d.counters.refused;
        if (v.channel) d.finished.push_back(v.info(complete));
        return true;
    });
    d.voices.erase(done,d.voices.end());
    d.counters.mixed+=frames;
    for (size_t i=0;i<frames;++i) {
        float& left=output[i*2]; float& right=output[i*2+1];
        float a=left,b=right;
        left=std::clamp(a*d.master.left+b*d.master.rightToLeft,-1.f,1.f);
        right=std::clamp(b*d.master.right+a*d.master.leftToRight,-1.f,1.f);
        float peak=std::max(std::abs(left),std::abs(right));
        d.counters.peak=std::max(d.counters.peak,peak);
        d.counters.audibleFrames+=peak>1e-6f;
    }
    remember();
}
void AudioEngine::snapshot(float* out,size_t frames,size_t stride) const {
    auto& d=*impl;
    Guard lock(d.playback);
    for (size_t i=0;i<frames;++i) {
        size_t ago=frames-1-i;
        if (stride && ago<=(historyFrames-1)/stride) {
            auto pos=(d.headFrame+historyFrames-1-ago*stride)%historyFrames;
            out[i*2]=d.history[pos*2];
            out[i*2+1]=d.history[pos*2+1];
        } else out[i*2]=out[i*2+1]=0.f;
    }
}
} // namespace bvn
