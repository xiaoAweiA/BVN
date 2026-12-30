// Flash API bindings, stage lifecycle, loader queues and host services.
// AS3 classes run through the same application domain and display list.
#pragma once
#include "app/player_options.hpp"
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <unordered_set>
#include <memory>
#include <string>
#include <vector>

#include "bvn/as3rt.hpp"
#include "bvn/swf_timeline.hpp"
#include "display/display.hpp"
#include "media/audio.hpp"
#include "events/game_input.hpp"

namespace bvn {

// Write at the cursor, preserving a caller-provided buffer's trailing bytes.
bool writeEncodedImage(uint64_t bytes,const std::vector<uint8_t>& image);
// A non-reentrant block transfer at the current ByteArray cursor. Readers
// consume whole ARGB words only, even when the final word is incomplete.
bool consumePixelWords(uint64_t bytes,size_t requested,
                      const std::function<bool(const uint8_t*,size_t,bool)>& consume);
bool appendPixelWords(uint64_t bytes,size_t count,
                      const std::function<void(uint8_t*,bool)>& emit);
// Native subclasses initialize Event fields without replacing their own traits.
void initEvent(uint64_t self,int argc,uint64_t* argv,bool bubbles);
void installPlatformClasses(uint64_t global);

// FlashApi：一个进程/场景共用一个；拥有 DisplayList 与 Flash 内建对象注册。
class ImageReadAhead;
class FlashApi {
public:
    FlashApi();
    ~FlashApi();

    void installGlobalClasses(uint64_t globalObj);
    void installBitmapClasses();
    void setStage(uint64_t stageAtom) { stage_ = stageAtom; }

    DisplayList& display() { return dl_; }
    uint64_t stage() const { return stage_; }

    // 原版启动链：实例化一个 AS3 类（AOT）并绑定 display 节点 / timeline。
    uint64_t instantiateClass(uint64_t clsAtom, const RtSpriteTimeline* timeline, uint64_t parentAtom,
                              std::string* err = nullptr, uint64_t loaderInfo = 0);
    uint64_t createSymbolInstance(uint64_t clsAtom);

    void dispatch(uint64_t target, const std::string& type, int keyCode = 0, bool bubbles = false);
    int tick();

    std::vector<std::string> missingApi;
    std::vector<std::string> callLog;
    int ctorFailures = 0;
    std::vector<std::string> loadErrors;
    void noteMissing(const std::string& name);

    // 异步 Loader.loadBytes/load 完成队列（InsSwf 流程：Loader + LoaderInfo + COMPLETE 事件）
    struct MovieSource;
    using LoadTask=std::shared_future<std::shared_ptr<MovieSource>>;
    // One selection can reference several shared effect libraries. Keep
    // their completion on the VM thread, even when the workers finish late.
    // A replacement selection cancels the old continuation.
    struct LibraryWarmup {
        std::vector<LoadTask> jobs;
        uint64_t receiver=0;
        std::string method;
        bool pending() const;
        bool defer(uint64_t owner,const char* name);
        void poll(DisplayList& display);
    } libraryWarmup;
    struct PendingLoad {
        uint64_t loaderAtom=0,bytesAtom=0;
        int domainId=0;
        std::string embedField;
        std::vector<uint8_t> inlineBytes;
        int readyTick=0;
        LoadTask prepared;
        size_t length=0;
        uint64_t ticket=0;
        std::shared_ptr<const std::vector<uint8_t>> imageBytes;
        bool implicitDomain=false;
        void useContext(uint64_t context);
        bool byteMovie() const { return bytesAtom && prepared.valid(); }
    };
    // Optional offline compiler input. The desktop player only consumes
    // prebuilt, content-addressed packages. No external process is started.
    std::function<void(int,const std::vector<uint8_t>&)> observeByteMovie;
    void enqueueLoad(PendingLoad load);
    void warmMovies(const std::vector<std::string>& files,const std::vector<std::string>& libraries);
    std::shared_ptr<std::vector<uint8_t>> warmFile(const std::string& path);
    bool linkWarmMovie(const std::string& url,int domain,uint64_t& content,std::string& error);
    PlayerOptions player;
    bool backgroundLoads=false;
    std::shared_ptr<ImageReadAhead> imageReadAhead;
    std::vector<std::string> battleImageHints;
    std::unordered_set<std::string> earlyImageKeys;
    size_t earlyImageBudget=64u<<20;
    // The final future keeps pending profile writes alive through shutdown.
    // No worker may access AS3 atoms or the display list.
    std::shared_future<bool> profileWrite;
    std::vector<PendingLoad> pendingLoads;
    int tickCount = 0;
    // Optional wall-clock sample when replaying an independently recorded
    // AIR session. The fixed-step scheduler and sound clock stay separate.
    int64_t replayClockMs = -1;
    struct PendingBitmapLoad {
        uint64_t loaderAtom;
        int domainId;
        std::string url;
        std::shared_ptr<const std::vector<uint8_t>> bytes;
        uint64_t ticket=0;
    };
    std::vector<PendingBitmapLoad> pendingBitmapLoads;
    void processPendingBitmapLoads();
    AudioEngine audio;
    struct PendingSound { uint64_t soundAtom; std::string url; Clip clip; };
    // Class aliases belong to the registering domain, just like other
    // script definitions. Only registered class atoms may be constructed.
    std::map<int,std::map<std::string,uint64_t>> amfAliases;
    std::map<uint64_t, Clip> soundSources;
    std::map<uint64_t, uint64_t> soundChannels;
    Clip movieSound(int movieId,int symbol);
    void prepareMovieSounds(int movieId);
    void playFrameSound(const DlNode& node,const RtSoundEvent& event);
    std::vector<PendingSound> pendingSounds;
    void processPendingSounds();
    struct UrlLoadError { uint64_t loaderAtom; std::string url; std::string message; uint64_t ticket=0; };
    std::vector<UrlLoadError> urlLoadErrors;
    enum class LoadPhase { BeforeFrame, AfterFrame, All, AfterEnter };
    void processPendingLoads(LoadPhase phase=LoadPhase::All);
    static uint64_t loaderLoadHost(uint64_t, int, uint64_t*);
    static uint64_t loaderContextCtorHost(uint64_t, int, uint64_t*);

    // 真实多 SWF 加载（第六轮）：字节 → SHA-256 → AOT sidecar → 域注册 → INIT/COMPLETE
    uint64_t loadSwfBytes(const std::vector<uint8_t>& bytes, int domainId, const std::string& embedField,
                          std::string* err = nullptr, const std::string& manifestPath = {});
    // Load the root SWF through the same class/timeline loader as child movies.
    uint64_t loadDocument(const std::string& path, const std::string& manifest, std::string& error);
    bool resolvePendingLoad(const PendingLoad& ld, std::string* err = nullptr);
    const RtSpriteTimeline* timelineForClass(uint64_t clsAtom) const;
    std::map<uint64_t, std::pair<int,int>> classSymbols_;   // classAtom -> (movieId, symbolId)
    int requestSeq_ = 0;
    std::vector<std::string> loadLog;
    void noteLoadResult(const std::string& line);

    // 全局函数/内建类 host
    static uint64_t dictionaryCtorHost(uint64_t, int, uint64_t*);
    static uint64_t byteArrayCtorHost(uint64_t, int, uint64_t*);
    static uint64_t xmlCtorHost(uint64_t, int, uint64_t*);
    static uint64_t applicationDomainCtorHost(uint64_t, int, uint64_t*);
    static uint64_t loaderCtorHost(uint64_t, int, uint64_t*);
    static uint64_t embeddedClipCtorHost(uint64_t, int, uint64_t*);
    static uint64_t embeddedClipCtor(uint64_t, int, uint64_t*);
    static uint64_t inputTextCtorHost(uint64_t, int, uint64_t*);
    static uint64_t spriteCtorHost(uint64_t, int, uint64_t*);
    static uint64_t movieClipCtorHost(uint64_t, int, uint64_t*);
    static uint64_t textFieldCtorHost(uint64_t, int, uint64_t*);
    static uint64_t simpleButtonCtorHost(uint64_t, int, uint64_t*);
    static uint64_t loaderLoadBytesHost(uint64_t, int, uint64_t*);
    static uint64_t loaderInfoGetAppDomainHost(uint64_t, int, uint64_t*);
    static uint64_t appDomainGetDefinitionHost(uint64_t, int, uint64_t*);
    static uint64_t appDomainHasDefinitionHost(uint64_t, int, uint64_t*);
    static uint64_t dictSetHost(uint64_t, int, uint64_t*);
    static uint64_t dictGetHost(uint64_t, int, uint64_t*);
    static uint64_t objectGetHost(uint64_t, int, uint64_t*);
    static uint64_t embeddedClipDataHost(uint64_t, int, uint64_t*);
    static uint64_t byteArrayCtor(uint64_t, int, uint64_t*);
    static uint64_t byteArrayWriteBytes(uint64_t, int, uint64_t*);
    static uint64_t byteArrayReadBytes(uint64_t, int, uint64_t*);
    static uint64_t byteArrayWriteUTF(uint64_t, int, uint64_t*);
    static uint64_t byteArrayReadUTF(uint64_t, int, uint64_t*);
    static uint64_t byteArrayWriteInt(uint64_t, int, uint64_t*);
    static uint64_t byteArrayReadInt(uint64_t, int, uint64_t*);
    static uint64_t byteArrayWriteShort(uint64_t, int, uint64_t*);
    static uint64_t byteArrayReadShort(uint64_t, int, uint64_t*);
    static uint64_t byteArrayWriteByte(uint64_t, int, uint64_t*);
    static uint64_t byteArrayReadByte(uint64_t, int, uint64_t*);
    static uint64_t byteArrayReadUnsignedByte(uint64_t, int, uint64_t*);
    static uint64_t byteArrayReadUnsignedShort(uint64_t, int, uint64_t*);
    static uint64_t byteArrayReadUnsignedInt(uint64_t, int, uint64_t*);
    static uint64_t byteArrayWriteMultiByte(uint64_t,int,uint64_t*);
    static uint64_t byteArrayReadMultiByte(uint64_t,int,uint64_t*);
    static uint64_t byteArrayWriteUTFBytes(uint64_t, int, uint64_t*);
    static uint64_t byteArrayReadUTFBytes(uint64_t, int, uint64_t*);
    static uint64_t byteArrayGetLength(uint64_t, int, uint64_t*);
    static uint64_t byteArraySetLength(uint64_t, int, uint64_t*);
    static uint64_t byteArrayClear(uint64_t, int, uint64_t*);
    static uint64_t byteArrayReadBoolean(uint64_t, int, uint64_t*);
    static uint64_t byteArrayWriteBoolean(uint64_t, int, uint64_t*);
    static uint64_t byteArrayReadFloat(uint64_t, int, uint64_t*);
    static uint64_t byteArrayWriteFloat(uint64_t, int, uint64_t*);
    static uint64_t byteArrayReadDouble(uint64_t, int, uint64_t*);
    static uint64_t byteArrayWriteDouble(uint64_t, int, uint64_t*);
    static uint64_t byteArrayToString(uint64_t, int, uint64_t*);
    static uint64_t byteArrayCompress(uint64_t, int, uint64_t*);
    static uint64_t byteArrayDeflate(uint64_t, int, uint64_t*);
    static uint64_t byteArrayInflate(uint64_t, int, uint64_t*);
    static uint64_t byteArrayUncompress(uint64_t, int, uint64_t*);
    static uint64_t tweenLiteToHost(uint64_t, int, uint64_t*);
    // EventDispatcher 通用 host（任意 AS3 对象，无需在显示树上）
    static uint64_t eventDispatcherAddHost(uint64_t, int, uint64_t*);
    static uint64_t eventDispatcherRemoveHost(uint64_t, int, uint64_t*);
    static uint64_t eventDispatcherDispatchHost(uint64_t, int, uint64_t*);
    static uint64_t eventDispatcherHasHost(uint64_t, int, uint64_t*);

    // 第六轮：URLLoader/URLRequest 本地资源加载（tick 中处理）
    struct PendingUrlLoad { uint64_t loaderAtom; std::string url; uint64_t ticket=0; };
    std::vector<PendingUrlLoad> pendingUrlLoads;
    void processPendingUrlLoads();
    static uint64_t urlRequestCtor(uint64_t, int, uint64_t*);
    static uint64_t urlLoaderCtor(uint64_t, int, uint64_t*);
    static uint64_t urlLoaderLoad(uint64_t, int, uint64_t*);
    static uint64_t urlLoaderClose(uint64_t, int, uint64_t*);
    static uint64_t jsonStringifyHost(uint64_t, int, uint64_t*);
    static uint64_t filterCtorHost(uint64_t, int, uint64_t*);
    static std::string fsRootDir();
    // A desktop package can narrow the read-only roots and opt specific
    // virtual filenames into local persistence. SWFs cannot choose a host path.
    std::vector<std::string> applicationRoots;
    std::map<std::string,std::string> persistentFiles;
    bool mountUserFile(const std::string& name,const std::string& path,std::string& error);
    bool exitRequested=false;
    int exitCode=0;
    struct OpenFile {
        uint64_t buffer=0;
        size_t position=0;
        bool readable=false, writable=false, append=false;
        std::string destination;
    };
    // Private per-application writes. A script cannot modify a mounted file.
    std::map<std::string,uint64_t> virtualFiles;
    std::map<uint64_t,OpenFile> fileStreams;
    std::unique_ptr<GameInputHub> gameInputs;
    // Weak registrations are reclaimed with their owning AS3 objects.
    std::map<std::string,uint64_t> localConnections;
    static uint64_t xmlChildren(uint64_t, int, uint64_t*);
    static uint64_t xmlToString(uint64_t, int, uint64_t*);

    struct TimerEntry {
        uint32_t id;
        double dueMs;
        uint64_t fn;
        std::vector<uint64_t> args;
        uint64_t timerAtom = 0; // flash.utils.Timer, otherwise a setTimeout/setInterval callback
        double delayMs = 0; // Also needed for one-shot timeouts during idle waits.
        bool repeating = false;
        int ownerDomain = 0;
        int startTick = 0;
    };
    uint32_t nextTimerId = 1;
    bool dispatchingTimers = false;
    enum class TimerPulse { Frame, Idle };
    void pumpTimers(TimerPulse pulse=TimerPulse::Frame);
    double nextTimerDelayMs(TimerPulse pulse=TimerPulse::Frame) const;
    double elapsedMs = 0;
    // Leave unset for deterministic stepping. A player clock also advances within a frame.
    std::function<double()> clockMs;
    double nowMs() const;
    double frameRate() const;
    std::vector<TimerEntry> timers;
    void cancelDomainTimers(int domain, int since);

    static FlashApi* active;
    static uint64_t traceHost(uint64_t, int, uint64_t*);
    static uint64_t getTimerHost(uint64_t, int, uint64_t*);
    static uint64_t setTimeoutHost(uint64_t, int, uint64_t*);
    static uint64_t setIntervalHost(uint64_t, int, uint64_t*);
    static uint64_t clearTimeoutHost(uint64_t, int, uint64_t*);
    static uint64_t describeTypeHost(uint64_t, int, uint64_t*);

private:
    struct LoadedMovie { uint64_t loader=0,info=0,content=0,ticket=0; };
    std::vector<LoadedMovie> loadedMovies_;
    bool attachPendingMovie(const PendingLoad& load,std::string* error,LoadedMovie& linked);
    void notifyLoadedMovie(const LoadedMovie& movie);
    struct MovieCache;
    std::shared_ptr<MovieCache> movieSources_;
    std::vector<LoadTask> preparing_;
    friend struct ObvnDisplayLifetime;
    void reapPreparations();
    void releaseUnusedPreparations();
    LoadTask prepare(std::shared_ptr<const std::vector<uint8_t>> bytes,bool background);
    uint64_t linkMovie(const LoadTask& task,int domainId,const std::string& embedField,
                       std::string* err,const std::string& manifestPath,uint64_t loaderInfo=0);
    DisplayList dl_;
    uint64_t stage_ = 0;
    bool installed_ = false;
};

std::shared_ptr<const std::vector<uint8_t>> flashApiSnapshotBytes(uint64_t obj);
bool flashApiShareFullBytes(uint64_t obj,const std::shared_ptr<std::vector<uint8_t>>& bytes);
void flashApiInstallExtras(uint64_t globalObj);
void flashApiInstallGlobals(uint64_t globalObj);
void installObjectStreams(uint64_t globalObj,uint64_t byteArray);
void flashApiInstallNet(uint64_t globalObj);
void flashApiInstallAudio(uint64_t globalObj);
bool readLocalAsset(const std::string& url, std::string& out);
#include <vector>
void flashApiRegisterEmbeddedBytes(const std::string& clsName,const std::vector<uint8_t>& bytes,int domainId=0);

} // namespace bvn
