#include "mod_particles.hpp"
#include "flash/flash_api.hpp"
#include <cmath>

namespace bvn {
namespace {
constexpr double lifetimeMs = 180.0;
constexpr double initialAlpha = 0.8;

uint64_t particleCtor(uint64_t self, int argc, uint64_t*) {
    auto* api = FlashApi::active;
    if (!api) return as3rt_undefined();
    if (argc != 0) {
        api->noteMissing("Particles: non-empty constructor");
        as3rt_raise_error("ArgumentError", "Particles fallback expects no arguments");
        return as3rt_undefined();
    }
    const auto binding = api->classSymbols_.find(as3rt_class_atom_value(self));
    if (binding == api->classSymbols_.end()) return as3rt_undefined();
    const auto [movieId, shape] = binding->second;
    auto& dl = api->display();
    dl.attachObject(self, 1, nullptr, shape, movieId);
    auto* n = dl.node(self);
    n->mouseEnabled = n->mouseChildren = false;
    n->sx = n->sy = 0.65;
    n->alpha = initialAlpha;
    // The AS3 emitter controls position, rotation and mirroring. This
    // fallback only gives the missing decorative child a short fade.
    dl.addEventListener(self, "enterFrame", 0, [api, born=api->elapsedMs](DlEvent& ev) {
        auto& dl = api->display();
        auto* sprite = dl.node(ev.target);
        if (!sprite) return;
        const auto age = api->elapsedMs - born;
        if (age < lifetimeMs && sprite->parentAtom && sprite->stageAtom) {
            sprite->alpha = initialAlpha * (1.0 - age / lifetimeMs);
            return;
        }
        dl.removeEventListener(ev.target, "enterFrame", 0);
        if (sprite->parentAtom) dl.removeChild(sprite->parentAtom, ev.target);
    });
    return as3rt_undefined();
}

int particleShape(const RtSwfTimeline& movie, const RtSpriteTimeline& emitter) {
    // Inspect the requesting MovieClip, never unrelated symbols or the
    // whole fighter. Use only a single, isolated, centered vector shape.
    // Competing shapes make the intended art ambiguous.
    int candidate = 0;
    for (const auto& frame : emitter.frames) {
        if (frame.ops.size() != 1) continue;
        const auto& op = frame.ops.front();
        if (!op.hasChar || op.hasName || op.clipDepth || !op.visible ||
            movie.symbolClasses.count(op.charId)) continue;
        auto shape = movie.shapeBounds.find(op.charId);
        if (shape == movie.shapeBounds.end()) continue;
        const auto& r = shape->second;
        if (!r.valid || r.xmin >= 0 || r.xmax <= 0 || r.ymin >= 0 || r.ymax <= 0 ||
            r.width() > 16 || r.height() > 16 ||
            std::abs(r.xmin + r.xmax) > 0.1f || std::abs(r.ymin + r.ymax) > 0.1f) continue;
        if (candidate && candidate != op.charId) return 0;
        candidate = op.charId;
    }
    return candidate;
}

uint64_t missingParticles(int domainId, const uint64_t* scope, int count) {
    auto* api = FlashApi::active;
    if (!api || domainId != as3rt_domain_current() || domainId <= 0) return 0;
    auto& dl = api->display();
    for (int i = count - 1; i >= 0; --i) {
        if (as3rt_tag_of(scope[i]) != 7) continue;
        auto* node = dl.node(scope[i]);
        if (!node) continue;
        auto* movie = dl.movie(node->movieId);
        if (!movie || !movie->timeline || movie->domainId != domainId ||
            movie->idStr.rfind("mod_", 0) != 0) return 0;
        const auto& tl = *movie->timeline;
        if (!node->timeline || tl.sprite(node->symbol) != node->timeline ||
            !tl.symbolClasses.count(node->symbol)) return 0;
        auto owner = api->classSymbols_.find(as3rt_class_atom_value(scope[i]));
        if (owner == api->classSymbols_.end() || owner->second.first != movie->id ||
            owner->second.second != node->symbol) return 0;
        int shape = particleShape(tl, *node->timeline);
        if (!shape) {
            api->noteMissing("Particles: no unique shape in " + node->timeline->cls);
            return 0;
        }
        auto cls = as3rt_domain_define_class(domainId, "Particles", "Sprite", {});
        api->classSymbols_[cls] = {movie->id, shape};
        as3rt_class_set_ctor(cls, as3rt_make_host_function("Particles", particleCtor));
        api->noteLoadResult("bridge=Particles reason=undefined domain=" + std::to_string(domainId) +
                            " module=" + movie->idStr + " caller=" + node->timeline->cls +
                            " symbol=" + std::to_string(shape));
        return cls;
    }
    return 0;
}
} // namespace

void bindModParticles(FlashApi& api, int domainId, int movieId) {
    auto* movie = api.display().movie(movieId);
    if (!movie || !movie->timeline || movie->domainId != domainId || domainId <= 0 ||
        movie->idStr.rfind("mod_", 0) != 0 ||
        as3rt_domain_has_definition(domainId, "Particles")) return;
    // Do not synthesize a class at load time. Only an unresolved strict
    // reference from this imported domain can trigger the fallback.
    as3rt_domain_set_resolver(domainId, "Particles", missingParticles);
}
} // namespace bvn
