#include "audio.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#include "../../third_party/minimp3/minimp3.h"

namespace bvn {
namespace {
constexpr size_t maxFrames = 44100u * 60u * 10u;
// DefineSound ADPCM is a single MSB-first bit stream. A packet emits its
// initial predictor and up to 4095 deltas per channel, without byte padding.
bool decodeAdpcm(const RtSoundData& sound,std::vector<int16_t>& raw) {
    static constexpr int steps[]={
        7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,
        50,55,60,66,73,80,88,97,107,118,130,143,157,173,190,209,
        230,253,279,307,337,371,408,449,494,544,598,658,724,796,
        876,963,1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,
        2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,
        7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,
        20350,22385,24623,27086,29794,32767
    };
    static constexpr int indexDelta[4][16]={
        {-1,2}, {-1,-1,2,4}, {-1,-1,-1,-1,2,4,6,8},
        {-1,-1,-1,-1,-1,-1,-1,-1,1,2,4,6,8,10,13,16}
    };
    const auto& bytes=sound.bytes;
    size_t count=sound.sampleCount;
    if (bytes.empty() || !count || count>maxFrames) return false;
    int bits=2+(bytes[0]>>6), sign=1<<(bits-1);
    size_t packets=(count+4095)/4096;
    size_t required=2+sound.channels*(22*packets+(count-packets)*bits);
    if ((required+7)/8>bytes.size()) return false;
    size_t pos=2;
    auto read=[&](int n) {
        int x=0;
        while (n--) {
            x=(x<<1)|((bytes[pos/8]>>(7-pos%8))&1);
            ++pos;
        }
        return x;
    };
    int predictor[2]{}, index[2]{};
    raw.reserve(count*sound.channels);
    for (size_t i=0;i<count;++i) {
        for (int ch=0;ch<sound.channels;++ch) {
            if (i%4096==0) {
                predictor[ch]=int16_t(read(16));
                index[ch]=read(6);
            } else {
                int code=read(bits), magnitude=code&(sign-1);
                int step=steps[index[ch]], difference=0;
                for (int bit=sign>>1;bit;bit>>=1,step>>=1)
                    if (magnitude&bit) difference+=step;
                difference+=step;
                int next=predictor[ch]+((code&sign)?-difference:difference);
                predictor[ch]=std::clamp(next,-32768,32767);
                index[ch]=std::clamp(index[ch]+indexDelta[bits-2][magnitude],0,88);
            }
            raw.push_back(int16_t(predictor[ch]));
        }
    }
    return true;
}

bool decodeMp3(const std::vector<uint8_t>& bytes, std::vector<int16_t>& raw, int& rate, int& channels,
               int& tailSamples) {
    if (bytes.empty() || bytes.size()>INT_MAX) return false;
    mp3dec_t decoder{};
    mp3dec_init(&decoder);
    mp3d_sample_t samples[MINIMP3_MAX_SAMPLES_PER_FRAME];
    size_t pos=0;
    // Ignore embedded artwork. Some ID3v2 pictures contain false frame syncs.
    if (bytes.size()>=10 && !memcmp(bytes.data(),"ID3",3)) {
        size_t n=0;
        for (int i=6;i<10;++i) n=(n<<7)|(bytes[i]&127);
        pos=10+n+((bytes[5]&16)?10:0);
    }
    size_t end=bytes.size();
    // Short SWF sounds sometimes have non-audio bytes after the final
    // complete MPEG frame. Verify the entire header chain first. Feeding
    // this tail to the sync search can reject every frame of a short clip.
    if (pos+4<=end && hdr_valid(bytes.data()+pos)) {
        size_t p=pos;
        int complete=0;
        while (p+4<=end && hdr_compare(bytes.data()+pos,bytes.data()+p)) {
            auto* hdr=bytes.data()+p;
            int size=hdr_frame_bytes(hdr,0)+hdr_padding(hdr);
            if (size<4 || p+size>end) break;
            p+=size;
            ++complete;
        }
        auto hdr=bytes.data()+pos;
        bool nextHeader=p+4<=end && hdr_compare(hdr,bytes.data()+p);
        bool id3v1=end-p==128 && !memcmp(bytes.data()+p,"TAG",3);
        bool resync=false;
        // If more packets follow a damaged region, leave recovery to minimp3.
        if (complete && !nextHeader && !id3v1) {
            for (size_t i=p+1;i+4<=end;++i) {
                if (hdr_compare(hdr,bytes.data()+i)) { resync=true; break; }
            }
        }
        if (complete && !resync) {
            // AIR tests the next four bytes for a sync. A failed check
            // leaves the last packet in Sound.length but out of playback.
            // A single packet without a following header emits no samples.
            if (!nextHeader && (end-p>=4 || complete==1)) tailSamples=hdr_frame_samples(hdr);
            end=p;
            size_t frames=size_t(complete)*hdr_frame_samples(hdr);
            size_t samplesNeeded=frames*(HDR_IS_MONO(hdr)?1:2);
            if (samplesNeeded>maxFrames*2) return false;
            raw.reserve(samplesNeeded);
        }
    }
    bool decoded=false;
    while (pos<end) {
        mp3dec_frame_info_t info{};
        int count=mp3dec_decode_frame(&decoder,bytes.data()+pos,int(end-pos),samples,&info);
        if (info.frame_bytes<=0) break;
        pos+=info.frame_bytes;
        // A cut from a larger MP3 may start with a frame referencing the
        // previous bit reservoir. Keep its time slot silent so every later
        // sample still lines up with SWF seek, envelope and loop positions.
        bool reservoir=!count && info.layer==3 && decoder.header[0]==0xff;
        if (reservoir) count=hdr_frame_samples(decoder.header);
        if (!count) continue;
        if (raw.empty()) { rate=info.hz; channels=info.channels; }
        if (rate!=info.hz || channels!=info.channels || rate<=0 || channels<1 || channels>2) return false;
        if (raw.size()+count*channels>maxFrames*2) return false;
        if (reservoir) raw.resize(raw.size()+count*channels);
        else {
            raw.insert(raw.end(),samples,samples+count*channels);
            decoded=true;
        }
    }
    return decoded;
}
} // namespace

bool decodeAudio(const RtSoundData& sound, AudioClip& out) {
    std::vector<int16_t> raw;
    int rate=sound.rate, channels=sound.channels, tailSamples=0;
    const auto& bytes=sound.bytes;
    if (sound.format==2) {
        if (!decodeMp3(bytes,raw,rate,channels,tailSamples)) return false;
    } else if (channels<1 || channels>2 || rate<4000 || rate>192000) return false;
    else if (sound.format==1) {
        if (!decodeAdpcm(sound,raw)) return false;
    } else if (sound.format==0 || sound.format==3) {
        if (bytes.empty() || (sound.bits!=8 && sound.bits!=16)) return false;
        auto stride=(sound.bits/8)*channels;
        if (bytes.size()%stride || bytes.size()/stride>maxFrames) return false;
        if (sound.bits==16) {
            raw.resize(bytes.size()/2);
            for (size_t i=0;i<raw.size();++i) raw[i]=int16_t(bytes[i*2] | (bytes[i*2+1]<<8));
        } else {
            raw.resize(bytes.size());
            for (size_t i=0;i<raw.size();++i) raw[i]=int16_t((int(bytes[i])-128)*256);
        }
    } else return false;
    if (rate<4000 || rate>192000 || channels<1 || channels>2) return false;
    // Positive MP3 seek discards encoder delay, negative seek pads silence.
    // The SWF sample count excludes decoder padding at the end.
    int64_t available=int64_t(raw.size()/channels);
    int64_t count=available-sound.seekSamples;
    if (sound.sampleCount) count=std::min<int64_t>(count,sound.sampleCount);
    if (count<=0) return false;
    // SWF rate code 0 means one eighth of 44.1 kHz, stored as 5512.
    int scale=rate==5512?8:44100, step=rate==5512?1:rate;
    int64_t frames=(count*scale+step-1)/step;
    if (frames<=0 || frames>int64_t(maxFrames)) return false;
    // Sample-count padding can already cover all or part of the last packet.
    const auto playable=std::clamp<int64_t>(available-sound.seekSamples-tailSamples,0,count);
    out.playbackLimit=uint32_t((playable*scale+step-1)/step);
    // A complete 44.1 kHz stereo decode is already in mixer order. Transfer
    // its allocation, including any silent MP3 reservoir frames. A shortened
    // SWF or a recovered stream with excess capacity still gets a tight copy.
    if (rate==44100 && channels==2 && sound.seekSamples==0 &&
        size_t(frames)*2==raw.size() && raw.size()==raw.capacity()) {
        out.pcm.swap(raw);
        return true;
    }
    out.pcm.resize(size_t(frames)*2);
    if (rate==44100 && channels==2 && sound.seekSamples>=0) {
        std::copy_n(raw.data()+2*sound.seekSamples,out.pcm.size(),out.pcm.data());
        return true;
    }
    for (int64_t dst=0;dst<frames;++dst) {
        int64_t src=dst*step/scale+sound.seekSamples;
        if (src<0 || src>=available) continue;
        auto next=std::min(src+1,count+sound.seekSamples-1);
        int frac=int(dst*step%scale);
        for (int c=0;c<channels;++c) {
            int a=raw[size_t(src)*channels+c], b=raw[size_t(next)*channels+c];
            out.pcm[dst*2+c]=int16_t((a*(scale-frac)+b*frac)/scale);
        }
        if (channels==1) out.pcm[dst*2+1]=out.pcm[dst*2];
    }
    return true;
}
} // namespace bvn
