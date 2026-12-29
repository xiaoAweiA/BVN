#pragma once

#include "obvn_game.hpp"
#include "bvn/as3rt_storage.hpp"
#include <vector>
#include <set>

namespace bvn {

// Optional, app-specific lifetime tracking. Only call after api.tick() has
// returned. Native code retaining a detached object must supply a root.
struct ObvnDisplayLifetime {
    struct Stats {
        bool ran = false;
        StorageRelease storage;
        uint64_t reclaimed = 0, compacted = 0, listeners = 0, releasedPages = 0;
        uint64_t detached = 0, broadcasters = 0, inactiveBroadcasters = 0;
        uint64_t total = 0, onStage = 0;
        // These count a clock check, not a storage reclamation pass.
        uint64_t checked = 0, preserved = 0, suspended = 0, marked = 0;
    };
    Stats collect(FlashApi& api, const std::vector<uint64_t>& retain = {});
    Stats checkPlayback(FlashApi& api, const std::vector<uint64_t>& retain = {});
    Stats afterTick(FlashApi& api, const ObvnGame& game, const std::vector<uint64_t>& retain = {});

private:
    static bool canInspect(FlashApi& api);
    Stats traceAndCollect(FlashApi& api, const std::vector<uint64_t>& retain,
                          const std::vector<uint64_t>* clocks);
    // While a match is running, retain all clocks and weak keys. Only
    // reclaim unreachable display nodes and entirely dead VM pages.
    // Keep handle identity and perform full VM collection at a safe screen.
    static constexpr size_t nodeBatch=192, nodeGrowth=6144;
    size_t nextTrim_=nodeGrowth;
    struct Retired { size_t index; uint64_t atom; };
    std::vector<Retired> retired_;
    StoragePages pages_;
    bool retiring() const { return !retired_.empty() || !pages_.empty(); }
    static void unlinkNode(DisplayList& list,DlNode& node);
    Stats releaseBatch(DisplayList& list);
    uint64_t nextClockSample_ = 0;
    uint64_t lastTrialFrame_ = 0;
    uint64_t finalFrame_ = 0;
    uint64_t trialStage_ = 0;
    size_t lastNodeCount_ = 0;
    std::unique_ptr<StorageTrace> trial_;
    std::vector<uint64_t> candidates_;
    std::vector<uint8_t> indexKinds_;
    std::vector<DlNode*> indexNodes_;
    static void retainOtherClocks(DisplayList&,StorageTrace&,const std::vector<uint64_t>&);
    // GameStage owns transient overlays added outside its own subtree.
    // Keep pre-existing overlays and the main document alive across rounds.
    void trackStage(FlashApi& api, bool playing, bool loading, bool changed);
    void releaseStage(FlashApi& api);
    std::vector<uint64_t> persistentStage_;
    std::set<int> effectDomains_;
    uint64_t firstListener_ = 1;
    int firstTick_ = 0;
    bool tracking_ = false;
    uint64_t scene_ = 0;
    std::vector<uint64_t> leftTitles_;
    bool battle_ = false;
    int collectAt_ = -1;
};

} // namespace bvn
