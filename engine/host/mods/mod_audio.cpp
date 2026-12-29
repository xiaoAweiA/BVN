#include "mod_audio.hpp"
#include "flash/flash_api.hpp"
#include "media/flash_audio.hpp"

#include <algorithm>
#include <memory>

namespace bvn {
namespace {
constexpr const char* legacyController = "net.play5d.game.bvn.ctrl:SoundCtrl";
constexpr const char* gameController = "net.play5d.game.obvn.ctrler:SoundCtrler";

uint64_t soundController() {
    auto cls = as3rt_domain_get_definition(0, gameController);
    return cls ? as3rt_get_prop(cls, "I") : as3rt_undefined();
}

uint64_t backgroundPlayer() {
    // Always use the application's existing AS3 player, never a fighter's
    // class with the same short name. It owns volume, looping and track state.
    auto controller = soundController();
    return as3rt_tag_of(controller) == 7 ? as3rt_get_prop(controller, "_bgSound") : as3rt_undefined();
}

uint64_t pauseBGM(uint64_t self, int, uint64_t*) {
    auto* api = FlashApi::active;
    auto player = backgroundPlayer();
    if (!api || as3rt_tag_of(player) != 7) return as3rt_undefined();
    auto channel = as3rt_get_prop(player, "_channel");
    if (!api->soundChannels.count(channel)) return as3rt_undefined();

    // KyoBGSounder.pause saves its own position and stops only this channel.
    // Setting SoundCtrler._bgmPaused instead would block a scene's next BGM
    // request if the fighter disappeared before its resume frame.
    as3rt_call_method(player, "pause", {});
    if (!as3rt_exception_pending()) as3rt_set_prop(self, "__pausedChannel", channel);
    return as3rt_undefined();
}

uint64_t resumeBGM(uint64_t self, int, uint64_t*) {
    auto* api = FlashApi::active;
    auto channel = as3rt_get_own_prop(self, "__pausedChannel");
    if (!api || as3rt_tag_of(channel) != 7) return as3rt_undefined();
    as3rt_set_prop(self, "__pausedChannel", as3rt_null());

    // Ignore duplicate calls and late frames from a previous track.
    auto player = backgroundPlayer();
    if (as3rt_tag_of(player) == 7 && as3rt_get_prop(player, "_channel") == channel &&
        !api->soundChannels.count(channel))
        as3rt_call_method(player, "resume", {});
    return as3rt_undefined();
}

// A mod can mute all audio, then be unloaded before its restore frame.
// Check the game's scene only after frame scripts have run. A MovieClip
// can be removed and reattached in one tick without ending a battle.
struct BattleMixer {
    FlashApi* api;
    uint64_t main, battle, mixer;

    // DisplayList copies listeners during dispatch. The snapshot belongs
    // to this stage's listener, never to a process-wide static.
    struct Snapshot { uint64_t scene = 0; MixerSnapshot transform; };
    std::shared_ptr<Snapshot> saved = std::make_shared<Snapshot>();

    void operator()(DlEvent&) const {
        if (FlashApi::active != api) return;
        auto controller = as3rt_get_prop(main, "stageCtrler");
        if (as3rt_tag_of(controller) != 7) return;
        auto scene = as3rt_get_prop(controller, "_curStage");
        if (scene == saved->scene) return;
        if (saved->scene) {
            // Restore the full channel matrix. Leave SoundCtrler's current
            // music and effect levels on their individual channels.
            saved->transform.restore(mixer);
            *saved = {};
        }
        if (as3rt_class_atom_value(scene) == battle)
            *saved = {scene, MixerSnapshot::capture(mixer)};
    }
};

void watchBattleMixer(FlashApi& api) {
    auto* stage = api.display().node(api.stage());
    if (!stage) return;
    for (const auto& listener : stage->listeners)
        if (!listener.removed && listener.host.target<BattleMixer>()) return;
    auto main = as3rt_domain_get_definition(0, "net.play5d.game.obvn:MainGame");
    auto battle = as3rt_domain_get_definition(0, "net.play5d.game.obvn.stage:GameStage");
    auto mixer = as3rt_domain_get_definition(0, "SoundMixer");
    if (main && battle && mixer)
        api.display().addEventListener(api.stage(), "exitFrame", 0, BattleMixer{&api, main, battle, mixer});
}

// Preserve the child domain's actual sound class, optional volume and
// variadic argument list. The AS3 singleton owns loading and mixing.
template<size_t I>
uint64_t playLegacySound(uint64_t, int count, uint64_t* args) {
    constexpr const char* methods[] = {"playSwcSound", "playEffectSound",
                                       "playAssetSound", "playAssetSoundRandom"};
    auto receiver = soundController();
    if (as3rt_exception_pending()) return as3rt_undefined();
    if (as3rt_tag_of(receiver) != 7) {
        as3rt_raise_error("TypeError", "Error #1009: Sound controller is unavailable.");
        return as3rt_undefined();
    }
    std::vector<uint64_t> values;
    if (count > 0) values.assign(args, args + count);
    return as3rt_call_method(receiver, methods[I], values);
}

// The two launcher generations differ here. The older controller selects
// the supplied fighter ID (including its map fallback). The newer smart
// entry calls playStartGameBGM, which selects "map" even for a fighter ID.
// Let the real SoundCtrler own lookup, rate checks and channel replacement.
template<bool Start>
uint64_t legacyFightMusic(uint64_t,int count,uint64_t* args) {
    if (count!=1) {
        as3rt_raise_error("ArgumentError","Error #1063: SoundCtrl expected one fighter ID.");
        return as3rt_undefined();
    }
    auto receiver=soundController();
    if (as3rt_exception_pending()) return as3rt_undefined();
    if (as3rt_tag_of(receiver)!=7) {
        as3rt_raise_error("TypeError","Error #1009: Sound controller is unavailable.");
        return as3rt_undefined();
    }
    if (Start && as3rt_to_bool(as3rt_get_prop(receiver,"_bgmPaused"))) return as3rt_undefined();
    auto key=Start ? as3rt_make_string("map") : args[0];
    as3rt_call_method(receiver,"playFightBGM",{key});
    return as3rt_undefined();
}

void bindLegacyController(int domainId) {
    if (as3rt_domain_has_definition(domainId, legacyController) ||
        as3rt_domain_has_definition(domainId, "SoundCtrl")) return;
    auto cls = as3rt_domain_define_class(domainId, legacyController, "Object", {});
    auto proxy = as3rt_new_object("Object");
    as3rt_make_host_method(proxy, "pauseBGM", pauseBGM);
    as3rt_make_host_method(proxy, "resumeBGM", resumeBGM);
    as3rt_make_host_method(proxy, "playFightBGM", legacyFightMusic<false>);
    as3rt_make_host_method(proxy, "smartPlayGameBGM", legacyFightMusic<true>);
    as3rt_make_host_method(proxy, "playSwcSound", playLegacySound<0>);
    as3rt_make_host_method(proxy, "playEffectSound", playLegacySound<1>);
    as3rt_make_host_method(proxy, "playAssetSound", playLegacySound<2>);
    as3rt_make_host_method(proxy, "playAssetSoundRandom", playLegacySound<3>);
    as3rt_set_prop(cls, "I", proxy);
}

void bindSteel(FlashApi& api, const DisplayList::MovieDef& movie) {
    // The legacy effect library exports the same steel hit under snd_hit11.
    // Require its three corresponding graphic exports to distinguish it from
    // arbitrary fighter sound libraries with similarly numbered symbols.
    auto& timeline = *movie.timeline;
    const auto& exports = timeline.classToSymbol;
    auto hit = exports.find("snd_hit11");
    if (hit == exports.end() || !timeline.sounds.count(hit->second) ||
        !exports.count("XG_kan") || !exports.count("XG_qdj") || !exports.count("XG_mfdj") ||
        exports.count("snd_hit_steel")) return;

    auto cls = as3rt_domain_get_definition(movie.domainId, hit->first);
    auto binding = api.classSymbols_.find(cls);
    if (binding == api.classSymbols_.end() || binding->second.first != movie.id ||
        binding->second.second != hit->second) return;

    // Preserve an authored class in this domain. A parent domain's library
    // may be different, so it must not supply this mod's steel sound.
    auto names = as3rt_domain_class_names(movie.domainId);
    if (std::find(names.begin(), names.end(), "snd_hit_steel") != names.end()) return;
    auto ctor = as3rt_get_prop(as3rt_domain_get_definition(0, "Sound"), "ctor");
    if (as3rt_tag_of(ctor) != 8) return;
    auto alias = as3rt_domain_define_class(movie.domainId, "snd_hit_steel", "Sound", {});
    as3rt_class_set_ctor(alias, ctor);
    api.classSymbols_[alias] = binding->second;
}
} // namespace

void bindLegacyAudioController(int domainId) {
    if (domainId > 0 && domainId == as3rt_domain_current()) bindLegacyController(domainId);
}

void bindModAudio(FlashApi& api, int domainId, int movieId) {
    auto* movie = api.display().movie(movieId);
    if (!movie || !movie->timeline || movie->domainId != domainId ||
        movie->idStr.rfind("mod_", 0) != 0) return;
    watchBattleMixer(api);
    bindLegacyAudioController(domainId);
    bindSteel(api, *movie);
}
} // namespace bvn
