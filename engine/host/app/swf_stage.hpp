#pragma once

#include "flash/flash_api.hpp"
#include "render/render_cmd.hpp"
#include "io/timeline_prefetch.hpp"
#include <set>

namespace bvn {

// A single Flash stage drives the active scene. Inactive clips keep their instances
// and pause timeline playback while detached.
class SwfStage {
public:
    void init();
    uint64_t load(GfxPack& pack, const std::string& symbol);
    int loadBitmapLibrary(const std::string& path);
    uint64_t bitmap(int movieId, const std::string& name, float width, float height);
    void show(uint64_t clip, uint64_t world = 0);
    void advance(double seconds);
    bool draw(D3DRenderer& renderer);
    void drawLayer(D3DRenderer& renderer, uint64_t layer, float cameraX, float cameraY, float zoom);
    DisplayList& display() { return api_.display(); }
    FlashApi& api() { return api_; }
    size_t drawDocument(D3DRenderer& renderer);
    const std::vector<RenderCommand>& lastCommands() const { return commands_; }
    void prepareDocument(D3DRenderer& renderer,bool prefetch,int participants=0);

private:
    FlashApi api_;
    std::map<std::string, GfxPack*> packs_;
    std::vector<RenderCommand> commands_;
    // Multiple Loaders can reference one pack, even in separate domains.
    size_t preparedMovies_=0,scheduledMovies_=0;
    bool warming_=false;
    D3DRenderer::LoadBudget loadBudget_;
    std::set<std::string> loadingPacks_;
    std::map<std::string,bool> scheduledPacks_;
    struct Stream { const GfxPack* pack=nullptr; const RtSwfTimeline* movie=nullptr; };
    std::vector<Stream> streaming_;
    TimelinePrefetch forecast_;
    std::vector<uint64_t> walk_;
    void prefetchPlaying(D3DRenderer& renderer);
    uint64_t current_ = 0;
    uint64_t world_ = 0;
    double frameDuration_ = 1.0 / 30.0;
    double elapsed_ = 0;
};

} // namespace bvn
