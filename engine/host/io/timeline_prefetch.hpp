#pragma once
#include "bvn/gfx.hpp"
#include "bvn/swf_timeline.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace bvn {
// Estimate texture demand from immutable SWF placements. This does not
// instantiate symbols, navigate a clip, or run code on a predicted frame.
// A seek just changes the next batch of hints. Draws still resolve their
// exact texture synchronously if prediction was wrong or the worker is late.
struct TimelinePrefetch {
    using Page=std::shared_ptr<const TexturePage>;
    struct Hint { int distance; Page page; };
    std::vector<Hint> hints;
    unsigned scans=0, reused=0;
    static constexpr int horizon=32;

    // Creating multiple large textures on workers can still serialize
    // their transfers before the next draw. Pace speculative requests,
    // but never let the first page or an imminent placement starve.
    struct TransferBudget {
        size_t requested=0;
        static constexpr size_t limit=9u<<20;
        bool accept(size_t bytes,int distance) {
            if (distance>2 && requested && (requested>=limit || bytes>limit-requested)) return false;
            requested+=bytes;
            return true;
        }
    };

    void reset() {
        hints.clear();
        scans=reused=0;
        if (++epoch==0) {
            visited.fill({});
            epoch=1;
        }
        remaining=1536;
    }
    void inspect(const GfxPack& pack,const RtSwfTimeline& movie,
                 const RtSpriteTimeline& timeline,int currentFrame) {
        if (currentFrame<0 || currentFrame>=timeline.frameCount() || remaining<=0) return;
        scan(pack,movie,timeline,currentFrame,1,0);
    }
    void order() {
        std::stable_sort(hints.begin(),hints.end(),[](const Hint& a,const Hint& b){
            return a.distance<b.distance;
        });
    }

private:
    int remaining=1536;
    // Forecast only. Identical playheads can share their immutable
    // placement lookahead, never their live children, scripts or seeks.
    // Bounded direct-mapped table: a collision merely causes a re-scan.
    struct Visit {
        const GfxPack* pack;
        const RtSwfTimeline* movie;
        const RtSpriteTimeline* timeline;
        int first,distance,depth;
        unsigned epoch;
    };
    static constexpr size_t tableSize=128;
    std::array<Visit,tableSize> visited{};
    unsigned epoch=1;
    void add(const Page& page,int distance) {
        if (!page) return;
        for (auto& hint:hints)
            if (hint.page==page) {
                hint.distance=std::min(hint.distance,distance);
                return;
            }
        if (hints.size()<128) hints.push_back({distance,page});
    }
    void inspectSymbol(const GfxPack& pack,const RtSwfTimeline& movie,int id,int distance,int depth) {
        auto nested=movie.sprites.find(id);
        if (nested!=movie.sprites.end()) {
            auto* tl=&nested->second;
            scan(pack,movie,*tl,0,distance,depth+1);
            return;
        }
        // Match buildRenderCommands. A baked shape is sampled directly,
        // even if its art originally came from a much larger bitmap fill.
        // Loading the source again delays every other placement on the frame.
        auto shape=pack.shapes.find(id);
        const bool baked=shape!=pack.shapes.end() && shape->second.region.page;
        if (baked) add(shape->second.region.displayPage(),distance);
        auto bitmap=[&](int key) {
            if (auto b=pack.bitmaps.find(key);b!=pack.bitmaps.end()) add(b->second.region.displayPage(),distance);
        };
        if (auto tiles=pack.bitmapTiles.find(id);tiles!=pack.bitmapTiles.end()) {
            for (const auto& tile:tiles->second) {
                if (--remaining<0) break;
                bitmap(tile.bitmapId);
            }
        } else if (!baked) {
            if (auto fill=movie.bitmapFills.find(id);fill!=movie.bitmapFills.end())
                bitmap(fill->second.bitmapId);
            else bitmap(id);
        }
    }
    void scan(const GfxPack& pack,const RtSwfTimeline& movie,const RtSpriteTimeline& timeline,
              int first,int distance,int depth) {
        if (depth>8 || remaining<=0) return;
        const auto key=(uintptr_t(&timeline)>>4)^uintptr_t(unsigned(first)*0x9E3779B9u);
        // Separate root and nested lookups so a recursive placement cannot
        // evict the playhead that led to it.
        constexpr size_t half=tableSize/2;
        auto& last=visited[((key^(key>>8))&(half-1))+(depth ? half : 0)];
        if (last.epoch==epoch && last.timeline==&timeline && last.first==first &&
            last.movie==&movie && last.pack==&pack && last.distance<=distance && last.depth<=depth) {
            ++reused;
            return;
        }
        last={&pack,&movie,&timeline,first,distance,depth,epoch};
        ++scans;
        // Existing children are followed from their actual playheads.
        // Only newly placed symbols start predictions from frame one.
        for (int i=first;i<timeline.frameCount() && distance<=horizon;++i,++distance) {
            if (--remaining<0) return;
            for (const auto& op:timeline.frames[i].ops) {
                if (--remaining<0) return;
                if (op.hasChar && op.charId>0 && (!op.hasVisible || op.visible))
                    inspectSymbol(pack,movie,op.charId,distance,depth);
            }
        }
    }
};
} // namespace bvn
