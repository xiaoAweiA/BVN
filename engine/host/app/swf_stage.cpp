#include "swf_stage.hpp"
#include "io/load_profile.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>

namespace bvn {

void SwfStage::init() {
    api_.setStage(display().initStage(800, 600));
    api_.installGlobalClasses(as3rt_get_global_object());
}

uint64_t SwfStage::load(GfxPack& pack, const std::string& symbol) {
    std::ifstream file(pack.swf, std::ios::binary);
    if (!file) {
        fprintf(stderr, "[stage] cannot open %s for %s\n", pack.swf.c_str(), symbol.c_str());
        return 0;
    }
    std::vector<uint8_t> bytes(std::istreambuf_iterator<char>(file), {});
    std::string error;
    uint64_t root = api_.loadSwfBytes(bytes, 0, pack.id, &error);
    auto* node = display().node(root);
    const auto* movie = node ? display().movie(node->movieId) : nullptr;
    if (!movie || movie->gfxpackId != pack.id) {
        fprintf(stderr, "[stage] %s: %s\n", pack.id.c_str(), error.empty() ? "SWF/texture pack mismatch" : error.c_str());
        return 0;
    }
    uint64_t clip = root;
    if (!symbol.empty()) {
        uint64_t cls = as3rt_domain_get_definition(0, symbol);
        auto binding = api_.classSymbols_.find(cls);
        if (binding == api_.classSymbols_.end() || binding->second.first != movie->id) {
            fprintf(stderr, "[stage] %s: missing symbol %s\n", pack.id.c_str(), symbol.c_str());
            return 0;
        }
        clip = api_.instantiateClass(cls, nullptr, 0, &error);
        if (!display().node(clip)) {
            fprintf(stderr, "[stage] %s: %s\n", symbol.c_str(), error.c_str());
            return 0;
        }
    }
    packs_[pack.id] = &pack;
    printf("[stage] %s %s frames=%d\n", pack.id.c_str(), symbol.c_str(), display().totalFrames(clip));
    return clip;
}

int SwfStage::loadBitmapLibrary(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return 0;
    std::vector<uint8_t> bytes(std::istreambuf_iterator<char>(file), {});
    std::string error;
    auto root = api_.loadSwfBytes(bytes, as3rt_domain_new(0), path, &error);
    auto* node = display().node(root);
    if (!node) fprintf(stderr, "[stage] %s: %s\n", path.c_str(), error.c_str());
    return node ? node->movieId : 0;
}

uint64_t SwfStage::bitmap(int movieId, const std::string& name, float width, float height) {
    const auto* movie = display().movie(movieId);
    const auto* tl = movie ? movie->timeline : nullptr;
    if (!tl) return 0;
    auto symbol = tl->classToSymbol.find(name);
    if (symbol == tl->classToSymbol.end() || !tl->bitmapBounds.count(symbol->second)) return 0;
    auto bounds = tl->boundsOf(symbol->second);
    uint64_t atom = as3rt_new_object("Bitmap");
    display().attachObject(atom, 0, nullptr, symbol->second, movieId);
    as3rt_set_prop(atom, "name", as3rt_make_string(name));
    as3rt_set_prop(atom, "scaleX", as3rt_double(width / bounds.width()));
    as3rt_set_prop(atom, "scaleY", as3rt_double(height / bounds.height()));
    return atom;
}

void SwfStage::show(uint64_t clip, uint64_t world) {
    if (current_ == clip && world_ == world) return;
    if (current_) display().removeChild(api_.stage(), current_);
    if (world_) display().removeChild(api_.stage(), world_);
    current_ = clip;
    world_ = world;
    elapsed_ = 0;
    if (!clip && !world) return;
    if (world) display().addChild(api_.stage(), world);
    if (clip) display().addChild(api_.stage(), clip);
    const auto* movie = display().movie(display().node(clip ? clip : world)->movieId);
    const double fps = movie->timeline->frameRate;
    frameDuration_ = 1.0 / (fps > 0 ? fps : 30.0);
}

void SwfStage::advance(double seconds) {
    if (!current_ && !world_) return;
    elapsed_ += seconds;
    while (elapsed_ >= frameDuration_) {
        elapsed_ -= frameDuration_;
        api_.tick();
    }
}

bool SwfStage::draw(D3DRenderer& renderer) {
    if (!current_) return false;
    commands_.clear();
    buildRenderCommands(display(), packs_, commands_, current_, &renderer);
    drawRenderCommands(renderer, "", commands_);
    return !commands_.empty();
}

void SwfStage::prepareDocument(D3DRenderer& renderer,bool prefetch,int participants) {
    const bool loading=prefetch && participants>0 && !std::getenv("BVN_NO_MATCH_PREFETCH");
    if (warming_!=loading) {
        warming_=loading;
        loadingPacks_.clear();
        if (loading) {
            // One limit for the whole draft, including duplicates, assists
            // and map art. Leave at least half the GPU cache for live play.
            const size_t total=std::min<size_t>(renderer.textureBudget()/2,1024u<<20);
            const size_t png=std::min<size_t>(total/8,64u<<20);
            loadBudget_={total-png,std::min<size_t>((total-png)/participants,384u<<20),
                         png-png/2,png/2};
        }
    }
    if (prefetch && !api_.battleImageHints.empty()) {
        // The selected character's full-size portrait and HUD bitmap can
        // be several megapixels. Decode them during LoadingStage from
        // already completed Loader data. Missing hints use the usual path.
        std::set<std::string> pending(api_.battleImageHints.begin(),api_.battleImageHints.end());
        api_.battleImageHints.clear();
        size_t budget=std::min<size_t>(renderer.textureBudget()/8,64u<<20);
        size_t count=0;
        for (const auto& item:display().surfaces) {
            for (const auto& layer:item.second.layers) {
                if (!layer.image || !pending.erase(layer.imageKey)) continue;
                if (!(layer.imageWidth>0 && layer.imageHeight>0 &&
                      layer.imageWidth<=16384 && layer.imageHeight<=16384)) continue;
                size_t bytes=size_t(layer.imageWidth)*size_t(layer.imageHeight)*4;
                if (!bytes || bytes>budget || bytes>(24u<<20)) continue;
                renderer.prefetchImage(layer.imageKey,layer.image,bytes,true);
                budget-=bytes;
                ++count;
            }
            if (pending.empty()) break;
        }
        if (std::getenv("BVN_TEXTURE_TRACE"))
            std::printf("[portraits] battle=%zu missing=%zu\n",count,pending.size());
    }
    // Registration only appends. Avoid hashing and looking up every SWF
    // once per draw. Prefetch may start after a synchronous loading phase.
    const auto& movies=display().movies();
    for (;preparedMovies_<movies.size();++preparedMovies_) {
        const auto& id=movies[preparedMovies_].gfxpackId;
        if (!id.empty() && !packs_.count(id)) packs_[id]=display().graphicsPack(id);
    }
    if (!prefetch) return;
    for (;scheduledMovies_<movies.size();++scheduledMovies_) {
        const auto& movie=movies[scheduledMovies_];
        const auto& id=movie.gfxpackId;
        auto it=packs_.find(id);
        if (it==packs_.end() || !it->second) continue;
        auto [entry,first]=scheduledPacks_.try_emplace(id,false);
        if (loading ? loadingPacks_.insert(id).second:first)
            entry->second=renderer.prefetch(*it->second,loading?&loadBudget_:nullptr) &&
                                   !std::getenv("BVN_NO_TIMELINE_PREFETCH");
        if (entry->second && movie.timeline && movie.id>0) {
            if (streaming_.size()<=size_t(movie.id)) streaming_.resize(movie.id+1);
            streaming_[movie.id]={it->second,movie.timeline};
        }
    }
}
void SwfStage::prefetchPlaying(D3DRenderer& renderer) {
    if (streaming_.empty()) return;
    auto& dl=display();
    forecast_.reset();
    walk_.clear();
    walk_.push_back(dl.stage());
    while (!walk_.empty()) {
        auto atom=walk_.back();
        walk_.pop_back();
        const auto* n=dl.node(atom);
        if (!n || !n->visible) continue;
        if (n->timeline && n->timeline->frameCount()>1 && size_t(n->movieId)<streaming_.size()) {
            auto& src=streaming_[n->movieId];
            if (src.movie) forecast_.inspect(*src.pack,*src.movie,*n->timeline,n->currentFrame);
        }
        walk_.insert(walk_.end(),n->children.begin(),n->children.end());
    }
    forecast_.order();
    static const bool trace=std::getenv("BVN_TIMELINE_TRACE")!=nullptr;
    if (trace) std::printf("[atlas-window] tick=%d hints=%zu scans=%u reused=%u\n",
                           api_.tickCount,forecast_.hints.size(),forecast_.scans,forecast_.reused);
    renderer.prefetchTimeline(forecast_);
}

size_t SwfStage::drawDocument(D3DRenderer& renderer) {
    LoadProfile timing;
    renderer.stats = {};
    prepareDocument(renderer,api_.backgroundLoads);
    if (api_.backgroundLoads) prefetchPlaying(renderer);
    commands_.clear();
    // The original menu runs at 30 Hz. Always keep its text and portraits
    // at native output resolution, even with a reduced battle target.
    const int cap=api_.player.renderWidth();
    const bool scaled=cap && api_.frameRate()>=59 && renderer.beginScaledStage(cap);
    double packsMs = timing.lap();
    buildRenderCommands(display(), packs_, commands_, 0, &renderer);
    double buildMs = timing.lap();
    drawRenderCommands(renderer, "", commands_);
    if (scaled) renderer.endScaledStage();
    double drawMs = timing.lap();
    const auto& s = renderer.stats;
    if (timing.enabled() && (packsMs+buildMs+drawMs>10 || api_.tickCount%120==0))
        printf("[draw] tick=%d packs=%.2f tree=%.2f submit=%.2f images=%u decode=%.2f upload=%.2f rasters=%u batches=%u\n",
               api_.tickCount,packsMs,buildMs,drawMs,s.images,s.decode,s.upload,s.rasters,s.batches);
    return commands_.size();
}

void SwfStage::drawLayer(D3DRenderer& renderer, uint64_t layer, float cameraX, float cameraY, float zoom) {
    if (!display().node(layer)) return;
    commands_.clear();
    buildRenderCommands(display(), packs_, commands_, layer);
    drawRenderCommands(renderer, "", commands_, cameraX, cameraY, zoom, true);
}

} // namespace bvn
