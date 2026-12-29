#include "flash/flash_api.hpp"
#include "flash_audio.hpp"
#include "io/flash_io.hpp"
#include "io/load_profile.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstring>
#include <limits>

namespace bvn {
const uint8_t* flashApiByteRange(uint64_t obj,size_t offset,size_t length);
void flashApiWriteBytes(uint64_t obj,const uint8_t* p,size_t n,size_t off);
void flashApiSetBytes(uint64_t obj,const std::vector<uint8_t>& bytes);

namespace {
const std::string transformSlot="__soundTransform";
constexpr const char* matrixFields[]={"volume","leftToLeft","rightToLeft","leftToRight","rightToRight"};
FlashApi& api() { return *FlashApi::active; }
double number(uint64_t value,double fallback=0) {
    auto n=as3rt_to_number(value);
    return std::isfinite(n)?n:fallback;
}
uint64_t symbolKey(int movie,int symbol) {
    return (uint64_t(uint32_t(movie))<<32)|uint32_t(symbol);
}
uint64_t setPan(uint64_t self,int n,uint64_t* v) {
    double pan=n?as3rt_to_number(v[0]):0.;
    as3rt_set_prop(self,"leftToLeft",as3rt_double(std::sqrt(1-pan)));
    as3rt_set_prop(self,"rightToRight",as3rt_double(std::sqrt(1+pan)));
    as3rt_set_prop(self,"leftToRight",as3rt_double(0));
    as3rt_set_prop(self,"rightToLeft",as3rt_double(0));
    return as3rt_undefined();
}
uint64_t getPan(uint64_t self,int,uint64_t*) {
    if (as3rt_get_number_prop(self,"leftToRight")!=0 || as3rt_get_number_prop(self,"rightToLeft")!=0)
        return as3rt_double(0);
    auto left=as3rt_get_number_prop(self,"leftToLeft");
    return as3rt_double(1-left*left);
}
AudioGain gain(uint64_t transform) {
    if (as3rt_tag_of(transform)!=7) return {};
    auto read=[&](const char* field,double fallback) {
        auto n=as3rt_get_number_prop(transform,field);
        return std::isfinite(n)?n:fallback;
    };
    auto volume=std::clamp(read("volume",1),0.,16.);
    auto level=[&](const char* field,double fallback=0) {
        double value=read(field,fallback);
        return float(std::clamp(value*volume,-16.,16.));
    };
    return {level("leftToLeft",1),level("rightToRight",1),level("rightToLeft"),level("leftToRight")};
}
AudioGain parentGain(const DlNode& node) {
    AudioGain result;
    for (auto p=&node; p; p=api().display().node(p->parentAtom)) {
        auto value=as3rt_get_own_prop(p->atom,transformSlot);
        if (as3rt_tag_of(value)==7) result=gain(value)*result;
        if (!p->parentAtom) break;
    }
    return result;
}
// A free SoundTransform retains double precision. Display objects, sound
// channels and the mixer store signed integer hundredths. AIR maps any
// invalid conversion to INT32_MIN, including infinities and NaN.
double storedLevel(double value) {
    constexpr auto minimum=std::numeric_limits<int32_t>::min();
    const double scaled=value*100;
    return (scaled>=minimum && scaled<-double(minimum) ? int32_t(scaled) : minimum)/100.;
}
enum class Transfer { Read, Store };
uint64_t transformCopy(uint64_t value,Transfer mode=Transfer::Read) {
    auto cls=as3rt_domain_get_definition(0,"SoundTransform");
    if (as3rt_tag_of(value)!=7) return as3rt_instance_new(cls,{});
    if (as3rt_class_atom_value(value)==cls) {
        // AIR copies a final SoundTransform by value. Pan is derived from
        // the matrix, so copying it and then all four entries repeats work.
        // Keep a fresh instance and run its ordinary identity constructor.
        auto copy=as3rt_instance_new(cls,{});
        auto field=[&](const char* name,double initial) {
            auto x=as3rt_get_number_prop(value,name);
            if (mode==Transfer::Store) x=storedLevel(x);
            if (x!=initial || std::signbit(x)) as3rt_set_prop(copy,name,as3rt_double(x));
        };
        field("volume",1);
        field("leftToLeft",1);
        field("rightToLeft",0);
        field("leftToRight",0);
        field("rightToRight",1);
        return copy;
    }
    auto copy=as3rt_instance_new(cls,{as3rt_get_prop(value,"volume"),as3rt_get_prop(value,"pan")});
    for (auto field:{"leftToLeft","rightToLeft","leftToRight","rightToRight"}) {
        auto coeff=as3rt_get_prop(value,field);
        if (as3rt_tag_of(coeff)!=5) as3rt_set_prop(copy,field,coeff);
    }
    return copy;
}
uint64_t getTransform(uint64_t self,int,uint64_t*) {
    return transformCopy(as3rt_get_prop(self,transformSlot));
}
// Volume changes are common on newly spawned clips. When many unrelated
// sounds are playing, a bounded walk of a small subtree can rule them all
// out. If in doubt, retain the original owner order and parent traversal.
bool mayOwnSound(const DlNode& root,const std::vector<uint64_t>& owners) {
    if (owners.empty()) return false;
    std::array<const DlNode*,16> pending;
    pending[0]=&root;
    size_t count=1, limit=std::min(pending.size(),owners.size());
    for (size_t i=0;i<count;++i) {
        const auto* node=pending[i];
        if (!node || node->unlistedChild || node->children.size()>limit-count ||
            std::binary_search(owners.begin(),owners.end(),node->atom)) return true;
        for (auto child:node->children) pending[count++]=api().display().node(child);
    }
    return false;
}
uint64_t setTransform(uint64_t self,int n,uint64_t* v) {
    auto value=transformCopy(n?v[0]:0,Transfer::Store);
    as3rt_set_prop(self,transformSlot,value);
    if (as3rt_tag_of(self)==10) api().audio.setMaster(gain(value));
    else if (auto* target=api().display().node(self)) {
        // A fighter often changes its outer Sprite's volume after nested
        // MovieClips have already started sounds. Only visit active owners.
        auto owners=api().audio.activeOwners();
        if (!mayOwnSound(*target,owners)) return as3rt_undefined();
        for (auto id:owners) {
            auto node=api().display().node(id);
            for (auto p=node;p;p=api().display().node(p->parentAtom)) {
                if (p->atom==self) { api().audio.setOwnerGain(id,parentGain(*node)); break; }
                if (!p->parentAtom) break;
            }
        }
    } else api().audio.setGain(self,gain(value));
    return as3rt_undefined();
}
void setInfo(uint64_t sound,const Clip& clip) {
    auto bytes=as3rt_double(clip?double(clip->bytes.load()):0);
    as3rt_set_prop(sound,"bytesLoaded",bytes);
    as3rt_set_prop(sound,"bytesTotal",bytes);
}
uint64_t soundBuffering(uint64_t self,int,uint64_t*) {
    auto it=api().soundSources.find(self);
    return as3rt_boolv(it!=api().soundSources.end() && it->second && it->second->state==AudioClip::Pending);
}
uint64_t soundStop(uint64_t,int,uint64_t*);
double loadId(uint64_t self) {
    return number(as3rt_get_own_prop(self,"__soundLoadId"));
}
uint64_t soundClose(uint64_t self,int,uint64_t*) {
    auto& pending=api().pendingSounds;
    pending.erase(std::remove_if(pending.begin(),pending.end(),
                  [&](const auto& item){return item.soundAtom==self;}),pending.end());
    as3rt_set_prop(self,"__soundLoadId",as3rt_double(loadId(self)+1));
    if (as3rt_to_bool(soundBuffering(self,0,nullptr))) {
        soundStop(self,0,nullptr);
        api().soundSources.erase(self);
    }
    return as3rt_undefined();
}
void queueSound(uint64_t self,const std::string& url,const Clip& clip) {
    api().soundSources[self]=clip;
    as3rt_set_prop(self,"__extractAt",as3rt_int(0));
    setInfo(self,clip);
    api().pendingSounds.push_back({self,url,clip});
}
uint64_t soundLoad(uint64_t self,int n,uint64_t* v) {
    if (!n) return as3rt_undefined();
    soundClose(self,0,nullptr);
    auto url=as3rt_to_string(as3rt_tag_of(v[0])==7?as3rt_get_prop(v[0],"url"):v[0]);
    as3rt_set_prop(self,"url",as3rt_make_string(url));
    // The worker only sees a copy of the URL. No AVM2 object or display
    // node crosses into the I/O or audio thread.
    auto clip=api().audio.load("url:"+url,[url]() -> AudioEngine::Source {
        std::string bytes;
        if (!readLocalAsset(url,bytes)) return {};
        auto data=std::make_shared<RtSoundData>();
        data->bytes.assign(bytes.begin(),bytes.end());
        return data;
    },api().backgroundLoads);
    queueSound(self,url,clip);
    return as3rt_undefined();
}
constexpr size_t byteLimit=256u*1024*1024;
size_t bytePosition(uint64_t array) {
    return size_t(std::clamp(number(as3rt_get_prop(array,"position")),0.,double(UINT32_MAX)));
}
void setPosition(uint64_t array,size_t value) {
    as3rt_set_prop(array,"position",as3rt_double(double(value)));
}
bool littleEndian(uint64_t array) {
    return as3rt_to_string(as3rt_get_prop(array,"endian"))=="littleEndian";
}
float readSample(const uint8_t* p,bool little) {
    uint8_t data[4];
    for (int i=0;i<4;++i) data[i]=p[little?i:3-i];
    float value;
    std::memcpy(&value,data,4);
    return value;
}
void writeSample(uint8_t* p,bool little,float value) {
    uint8_t data[4];
    std::memcpy(data,&value,4);
    for (int i=0;i<4;++i) p[little?i:3-i]=data[i];
}
template<bool pcm>
uint64_t soundLoadBytes(uint64_t self,int n,uint64_t* v) {
    if (n<2) return as3rt_undefined();
    auto pos=bytePosition(v[0]);
    auto count=size_t(std::clamp(number(v[1]),0.,double(UINT32_MAX)));
    bool little=littleEndian(v[0]);
    auto data=std::make_shared<RtSoundData>();
    size_t sampleBytes=1, length=count;
    if constexpr (pcm) {
        auto type=n>2?as3rt_to_string(v[2]):"float";
        auto rate=n>4?number(v[4]):44100.;
        if ((type!="float" && type!="short") || rate<4000 || rate>192000 ||
            count>44100u*600u || double(count)>rate*600.) {
            as3rt_raise_error("ArgumentError","Unsupported PCM format, sample rate or length.");
            return as3rt_undefined();
        }
        sampleBytes=type=="float"?4:2;
        data->format=3;
        data->bits=16;
        data->channels=n<=3 || as3rt_to_bool(v[3])?2:1;
        data->rate=int(rate);
        data->sampleCount=uint32_t(count);
        length=count*data->channels*sampleBytes;
    }
    auto src=flashApiByteRange(v[0],pos,length);
    if (!src || length>byteLimit) {
        as3rt_raise_error("EOFError","Insufficient sound data in ByteArray.");
        return as3rt_undefined();
    }
    if constexpr (pcm) {
        data->bytes.resize(count*data->channels*2);
        for (size_t i=0;i<length/sampleBytes;++i,src+=sampleBytes) {
            int value;
            if (sampleBytes==4) {
                float f=readSample(src,little);
                value=std::isfinite(f)?int(std::clamp(f*32768.f,-32768.f,32767.f)):0;
            } else value=src[little?0:1]|(src[little?1:0]<<8);
            data->bytes[2*i]=uint8_t(value);
            data->bytes[2*i+1]=uint8_t(uint16_t(value)>>8);
        }
    } else data->bytes.assign(src,src+length);
    setPosition(v[0],pos+length);
    soundClose(self,0,nullptr);
    as3rt_set_prop(self,"url",as3rt_null());
    auto clip=api().audio.prepare("",data);
    clip->bytes=length;
    queueSound(self,"bytes",clip);
    return as3rt_undefined();
}
uint64_t soundExtract(uint64_t self,int n,uint64_t* v) {
    auto it=api().soundSources.find(self);
    if (n<2 || as3rt_tag_of(v[0])!=7 || it==api().soundSources.end() || !it->second)
        return as3rt_double(0);
    auto clip=it->second;
    auto frames=clip->playableFrames();
    if (!frames) return as3rt_double(0);
    auto start=n>2?number(v[2],-1):-1;
    if (start<0) start=number(as3rt_get_own_prop(self,"__extractAt"));
    size_t offset=size_t(std::clamp(start,0.,double(frames)));
    size_t count=size_t(std::clamp(number(v[1]),0.,double(frames-offset)));
    size_t pos=bytePosition(v[0]);
    if (pos>byteLimit || count>(byteLimit-pos)/8) {
        as3rt_raise_error("RangeError","Extracted samples exceed ByteArray capacity.");
        return as3rt_double(0);
    }
    bool little=littleEndian(v[0]);
    std::array<uint8_t,8192> chunk;
    for (size_t i=0;i<count;) {
        auto len=std::min(count-i,chunk.size()/8);
        auto src=clip->pcm.data()+2*(offset+i);
        for (size_t j=0;j<len*2;++j) writeSample(chunk.data()+j*4,little,src[j]/32768.f);
        flashApiWriteBytes(v[0],chunk.data(),len*8,pos+i*8);
        i+=len;
    }
    setPosition(v[0],pos+count*8);
    as3rt_set_prop(self,"__extractAt",as3rt_double(double(offset+count)));
    return as3rt_double(double(count));
}
uint64_t soundCtor(uint64_t self,int n,uint64_t* v) {
    as3rt_set_prop(self,"url",as3rt_null());
    as3rt_set_prop(self,"isURLInaccessible",as3rt_boolv(false));
    as3rt_set_prop(self,"isPlaying",as3rt_boolv(false));
    if (n && (as3rt_tag_of(v[0])==7 || as3rt_tag_of(v[0])==6)) return soundLoad(self,n,v);
    auto& symbols=api().classSymbols_;
    auto it=symbols.find(as3rt_class_atom_value(self));
    Clip clip;
    if (it!=symbols.end()) {
        clip=api().movieSound(it->second.first,it->second.second);
        api().soundSources[self]=clip;
    }
    setInfo(self,clip);
    return as3rt_undefined();
}
uint64_t soundLength(uint64_t self,int,uint64_t*) {
    auto it=api().soundSources.find(self);
    return as3rt_double(it!=api().soundSources.end() && it->second?it->second->duration():0);
}
uint64_t soundPlay(uint64_t self,int n,uint64_t* v) {
    auto it=api().soundSources.find(self);
    if (it==api().soundSources.end() || !it->second || it->second->state==AudioClip::Failed)
        return as3rt_null();
    RtSoundEvent event;
    auto offset=n?uint32_t(std::clamp(number(v[0])*44.1,0.,double(UINT32_MAX))):0;
    // In the bundled AIR player loops counts total passes. Both 0 and 1
    // play once, and subsequent passes resume at the supplied startTime.
    if (n>1) event.plays=uint32_t(std::clamp(number(v[1]),1.,double(INT_MAX)));
    auto channel=as3rt_instance_new(as3rt_class_get("SoundChannel"),{});
    auto transform=transformCopy(n>2?v[2]:0,Transfer::Store);
    uint64_t symbol=0;
    auto binding=api().classSymbols_.find(as3rt_class_atom_value(self));
    if (binding!=api().classSymbols_.end()) symbol=symbolKey(binding->second.first,binding->second.second);
    if (!api().audio.play(it->second,event,gain(transform),channel,0,offset,symbol)) return as3rt_null();
    as3rt_set_prop(channel,transformSlot,transform);
    as3rt_set_prop(self,"isPlaying",as3rt_boolv(true));
    api().soundChannels[channel]=self;
    return channel;
}
// A Sound COMPLETE listener can synchronously build a new AS3 scene.
// Time that work separately from the worker's file read and PCM conversion.
template<class Fire>
void soundEvent(const char* event,size_t bytes,Fire&& fire) {
    LoadProfile timing;
    fire();
    const double ms=timing.lap();
    if (ms>=5.) printf("[audio-dispatch] tick=%d event=%s ms=%.2f bytes=%zu\n",api().tickCount,event,ms,bytes);
}
void retire(const ChannelInfo& info) {
    auto& channels=api().soundChannels;
    auto it=channels.find(info.channel);
    if (it==channels.end()) return;
    auto sound=it->second;
    channels.erase(it);
    as3rt_set_prop(info.channel,"__position",as3rt_double(info.position));
    if (std::none_of(channels.begin(),channels.end(),[&](const auto& item){return item.second==sound;}))
        as3rt_set_prop(sound,"isPlaying",as3rt_boolv(false));
    if (info.completed)
        soundEvent("soundComplete",0,[&]{ api().dispatch(info.channel,"soundComplete"); });
}
uint64_t channelStop(uint64_t self,int,uint64_t*) {
    auto info=api().audio.channelInfo(self);
    if (!info.channel) {
        info.channel=self;
        info.position=number(as3rt_get_own_prop(self,"__position"));
    }
    info.completed=false;
    api().audio.stop(self);
    retire(info);
    return as3rt_undefined();
}
uint64_t soundStop(uint64_t self,int,uint64_t*) {
    std::vector<uint64_t> matching;
    for (auto [id,sound]:api().soundChannels) if (sound==self) matching.push_back(id);
    for (auto id:matching) channelStop(id,0,nullptr);
    return as3rt_undefined();
}
uint64_t stopAll(uint64_t,int,uint64_t*) {
    while (!api().soundChannels.empty()) {
        auto id=api().soundChannels.begin()->first;
        auto info=api().audio.channelInfo(id);
        if (!info.channel) info.position=number(as3rt_get_own_prop(id,"__position"));
        info.channel=id;
        info.completed=false;
        retire(info);
    }
    api().audio.stopAll();
    return as3rt_undefined();
}
template<int field>
uint64_t channelField(uint64_t self,int,uint64_t*) {
    auto info=api().audio.channelInfo(self);
    if constexpr (field==0) return as3rt_double(info.channel ? info.position : number(as3rt_get_own_prop(self,"__position")));
    return as3rt_double(field==1 ? info.leftPeak : info.rightPeak);
}

uint64_t contextCtor(uint64_t self,int n,uint64_t* v) {
    as3rt_set_prop(self,"bufferTime",as3rt_double(n?number(v[0],1000):1000));
    as3rt_set_prop(self,"checkPolicyFile",as3rt_boolv(n>1 && as3rt_to_bool(v[1])));
    return as3rt_undefined();
}

// Use the post-mix stereo signal and calculate spectra on demand on the
// AVM2 thread. The audio pump only maintains a small sample history.
void fft(std::array<std::complex<float>,512>& x) {
    for (size_t i=1,j=0;i<x.size();++i) {
        auto bit=x.size()/2;
        while (j&bit) { j^=bit; bit>>=1; }
        j^=bit;
        if (i<j) std::swap(x[i],x[j]);
    }
    for (size_t len=2;len<=x.size();len*=2) {
        auto step=std::polar(1.f,-6.28318530718f/float(len));
        for (size_t begin=0;begin<x.size();begin+=len) {
            std::complex<float> phase=1.f;
            for (size_t k=begin;k<begin+len/2;++k) {
                auto a=x[k], b=x[k+len/2]*phase;
                x[k]=a+b;
                x[k+len/2]=a-b;
                phase*=step;
            }
        }
    }
}
uint64_t computeSpectrum(uint64_t,int n,uint64_t* v) {
    if (!n || as3rt_tag_of(v[0])!=7) return as3rt_undefined();
    bool frequency=n>1 && as3rt_to_bool(v[1]);
    size_t stride=size_t(1)<<(n>2?unsigned(std::clamp(number(v[2]),0.,3.)):0);
    std::array<float,1024> samples;
    api().audio.snapshot(samples.data(),frequency?512:256,stride);
    bool little=littleEndian(v[0]);
    std::vector<uint8_t> output(512*4);
    for (int channel=0;channel<2;++channel) {
        std::array<std::complex<float>,512> spectrum;
        if (frequency) {
            for (size_t i=0;i<spectrum.size();++i) spectrum[i]=samples[2*i+channel];
            fft(spectrum);
        }
        for (int i=0;i<256;++i) {
            float value=frequency?std::min(1.f,std::abs(spectrum[i])/(i?256.f:512.f)):samples[2*i+channel];
            writeSample(output.data()+4*(channel*256+i),little,value);
        }
    }
    flashApiSetBytes(v[0],output);
    setPosition(v[0],0);
    return as3rt_undefined();
}
} // namespace

MixerSnapshot MixerSnapshot::capture(uint64_t mixer) {
    MixerSnapshot snapshot;
    static_assert(std::size(matrixFields)==std::tuple_size_v<decltype(snapshot.levels_)>);
    auto value=as3rt_get_prop(mixer,transformSlot);
    for (size_t i=0;i<snapshot.levels_.size();++i)
        snapshot.levels_[i]=as3rt_get_number_prop(value,matrixFields[i]);
    return snapshot;
}

void MixerSnapshot::restore(uint64_t mixer) const {
    // Assigning through the AS3 setter again would truncate e.g. 1.14
    // to 1.13. Restore the five stored values, including cross-channel gains.
    auto value=transformCopy(0);
    for (size_t i=0;i<levels_.size();++i)
        as3rt_set_prop(value,matrixFields[i],as3rt_double(levels_[i]));
    as3rt_set_prop(mixer,transformSlot,value);
    api().audio.setMaster(gain(value));
}

bool flashAudioField(uint64_t atom,uint64_t& value,bool write) {
    if (!FlashApi::active) return false;
    if (write) setTransform(atom,1,&value);
    else value=getTransform(atom,0,nullptr);
    return true;
}

Clip FlashApi::movieSound(int movieId,int symbol) {
    auto movie=dl_.movie(movieId);
    if (!movie || !movie->timeline) return {};
    auto it=movie->timeline->sounds.find(symbol);
    if (it==movie->timeline->sounds.end()) return {};
    auto key=movie->swfSha.empty()?std::to_string(movieId):movie->swfSha;
    return audio.prepare(key+"#"+std::to_string(symbol),it->second,true);
}
void FlashApi::prepareMovieSounds(int movieId) {
    const auto* movie=dl_.movie(movieId);
    if (audio.hasDevice() && movie && movie->timeline)
        for (const auto& s:movie->timeline->sounds) movieSound(movieId,s.first);
}
void FlashApi::playFrameSound(const DlNode& node,const RtSoundEvent& event) {
    int movieId=node.movieId;
    int symbol=event.id;
    if (!event.className.empty()) {
        auto* mv=dl_.movie(movieId);
        if (!mv || !mv->timeline) return;
        auto it=mv->timeline->classToSymbol.find(event.className);
        if (it!=mv->timeline->classToSymbol.end()) symbol=it->second;
        else {
            auto cls=as3rt_domain_get_definition(mv->domainId,event.className);
            auto binding=classSymbols_.find(cls);
            if (binding==classSymbols_.end()) return;
            movieId=binding->second.first;
            symbol=binding->second.second;
        }
    }
    auto clip=movieSound(movieId,symbol);
    if (clip) audio.play(clip,event,parentGain(node),0,node.atom,0,symbolKey(movieId,symbol));
}
void FlashApi::processPendingSounds() {
    // A progress or completion handler may close another Sound, or even
    // reload the same URL from the cache. Only complete the original load.
    std::vector<std::pair<PendingSound,double>> ready;
    pendingSounds.erase(std::remove_if(pendingSounds.begin(),pendingSounds.end(),[&](PendingSound& item) {
        if (item.clip && item.clip->state==AudioClip::Pending) return false;
        auto id=loadId(item.soundAtom);
        ready.emplace_back(std::move(item),id);
        return true;
    }),pendingSounds.end());
    for (auto& [item,id]:ready) {
        auto sound=item.soundAtom;
        if (loadId(sound)!=id) continue;
        setInfo(sound,item.clip);
        if (item.clip && item.clip->state==AudioClip::Ready) {
            const auto bytes=size_t(item.clip->bytes.load());
            if (item.url!="bytes")
                soundEvent("open",bytes,[&]{ dispatch(sound,"open"); });
            if (loadId(sound)!=id) continue;
            soundEvent("progress",bytes,[&]{ dispatchProgress(dl_,sound,bytes,bytes); });
            if (loadId(sound)==id)
                soundEvent("complete",bytes,[&]{ dispatch(sound,"complete"); });
        } else {
            if (getenv("BVN_HOST_PROFILE"))
                fprintf(stderr,"[audio] cannot load %s\n",item.url.c_str());
            soundEvent("ioError",0,[&]{ dispatchIoError(dl_,sound,2032,"Unable to load sound "+item.url); });
        }
    }
    auto finished=audio.takeFinished();
    // Persist all final positions before a soundComplete callback can stop
    // another channel which ended in this same block.
    for (auto& ch:finished) as3rt_set_prop(ch.channel,"__position",as3rt_double(ch.position));
    for (auto& ch:finished) retire(ch);
}

void flashApiInstallAudio(uint64_t global) {
    auto bind=[global](const char* name,const char* base) {
        auto cls=as3rt_class_get(name);
        if (as3rt_tag_of(cls)!=10) cls=as3rt_define_class(name,base,{});
        as3rt_set_prop(global,name,cls);
        as3rt_set_prop(global,std::string("flash.media:")+name,cls);
        as3rt_set_prop(global,std::string("flash.media.")+name,cls);
        as3rt_set_package_class(std::string("flash.media.")+name,cls);
        return cls;
    };
    auto sound=bind("Sound","EventDispatcher");
    auto channel=bind("SoundChannel","EventDispatcher");
    auto mixer=bind("SoundMixer","Object");
    auto transform=bind("SoundTransform","Object");
    auto context=bind("SoundLoaderContext","Object");
    as3rt_class_set_ctor(context,as3rt_make_host_function("SoundLoaderContext",contextCtor));
    as3rt_class_add_getter(transform,"pan",as3rt_make_host_function("pan",getPan));
    as3rt_class_add_setter(transform,"pan",as3rt_make_host_function("pan",setPan));
    as3rt_class_set_ctor(sound,as3rt_make_host_function("Sound",soundCtor));
    as3rt_class_add_method(sound,"load",as3rt_make_host_function("load",soundLoad));
    as3rt_class_add_method(sound,"loadCompressedDataFromByteArray",
                           as3rt_make_host_function("loadCompressedDataFromByteArray",soundLoadBytes<false>));
    as3rt_class_add_method(sound,"loadPCMFromByteArray",
                           as3rt_make_host_function("loadPCMFromByteArray",soundLoadBytes<true>));
    as3rt_class_add_method(sound,"extract",as3rt_make_host_function("extract",soundExtract));
    as3rt_class_add_method(sound,"close",as3rt_make_host_function("close",soundClose));
    as3rt_class_add_method(sound,"play",as3rt_make_host_function("play",soundPlay));
    as3rt_class_add_method(sound,"stop",as3rt_make_host_function("stop",soundStop));
    as3rt_class_add_getter(sound,"length",as3rt_make_host_function("length",soundLength));
    as3rt_class_add_getter(sound,"isBuffering",as3rt_make_host_function("isBuffering",soundBuffering));
    as3rt_class_add_method(channel,"stop",as3rt_make_host_function("stop",channelStop));
    as3rt_class_add_getter(channel,"position",as3rt_make_host_function("position",channelField<0>));
    as3rt_class_add_getter(channel,"leftPeak",as3rt_make_host_function("leftPeak",channelField<1>));
    as3rt_class_add_getter(channel,"rightPeak",as3rt_make_host_function("rightPeak",channelField<2>));
    for (auto cls:{channel,mixer,as3rt_class_get("Sprite"),as3rt_class_get("MovieClip"),as3rt_class_get("SimpleButton")}) {
        as3rt_class_add_getter(cls,"soundTransform",as3rt_make_host_function("soundTransform",getTransform));
        as3rt_class_add_setter(cls,"soundTransform",as3rt_make_host_function("soundTransform",setTransform));
    }
    as3rt_set_prop(mixer,transformSlot,transformCopy(0));
    as3rt_set_prop(mixer,"bufferTime",as3rt_int(1000));
    as3rt_set_prop(mixer,"computeSpectrum",as3rt_make_host_function("computeSpectrum",computeSpectrum));
    as3rt_set_prop(mixer,"areSoundsInaccessible",as3rt_make_host_function("areSoundsInaccessible",
                   [](uint64_t,int,uint64_t*) {return as3rt_boolv(false);}));
    as3rt_set_prop(mixer,"stopAll",as3rt_make_host_function("stopAll",stopAll));
    as3rt_set_prop(as3rt_class_get("Event"),"SOUND_COMPLETE",as3rt_make_string("soundComplete"));
    as3rt_set_prop(as3rt_class_get("Event"),"OPEN",as3rt_make_string("open"));
}
} // namespace bvn
