#include "mod_effects.hpp"
#include "mod_cooldown.hpp"
#include "flash/flash_api.hpp"
#include "mod_assets.hpp"
#include <algorithm>
#include <array>
#include <utility>

namespace bvn {
extern "C" uint64_t bvnrt_construct_call(uint64_t, int32_t, uint64_t*);
extern "C" uint64_t bvnrt_applytype(uint64_t, int32_t, uint64_t*);
namespace {
using Atom = uint64_t;

bool object(Atom value) { return as3rt_tag_of(value) == 7; }
Atom prop(Atom owner, const char* name) {
    return object(owner) ? as3rt_get_prop(owner, name) : as3rt_undefined();
}
std::string string(Atom value) {
    return as3rt_tag_of(value) == 6 ? as3rt_to_string(value) : std::string{};
}
int number(Atom value) {
    return as3rt_tag_of(value) == 1 ? int(as3rt_to_number(value)) : 0;
}
Atom singleton(const char* name) {
    auto cls = as3rt_domain_get_definition(0, name);
    return as3rt_tag_of(cls) == 10 ? as3rt_get_prop(cls, "I") : as3rt_undefined();
}
Atom bucket(Atom owner, const std::string& field, const char* type = "Object") {
    auto child = as3rt_host_data(owner, field);
    if (!object(child)) {
        child = as3rt_new_object(type);
        as3rt_set_host_data(owner, field, child);
    }
    return child;
}

// Context is scoped to synchronous controller calls. A nested fighter gets
// its own scope, including a zero movie for fighters without a library.
// Only the exact expected class can reach a replacement factory.
enum class Asset { None, Graphic, Sound };
struct Scope {
    FlashApi* api = FlashApi::active;
    int movie;
    Asset type;
    std::string expected;
    Scope* previous;
    bool claimed = false;
    static thread_local Scope* top;

    explicit Scope(int id, Asset kind = Asset::None, std::string name = {})
        : movie(id), type(kind), expected(std::move(name)), previous(top) { top = this; }
    ~Scope() { top = previous; }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    static int current() { return top && top->api == FlashApi::active ? top->movie : 0; }
};
thread_local Scope* Scope::top = nullptr;

int loadLibrary(const std::string& url) {
    auto* api = FlashApi::active;
    if (!api || url.empty() || modProfile().asset(url).empty()) return 0;
    auto manager = singleton("net.play5d.game.obvn.ctrler:AssetManager");
    if (!object(manager)) return 0;
    // Store only numeric movie IDs alongside this application's loader. The
    // display list already owns the timelines. Neither a fighter nor a stage
    // is retained here. A failed load is also cached to avoid per-hit retries.
    auto movies = bucket(manager, "effectMovies");
    auto prior = as3rt_get_own_prop(movies, url);
    if (as3rt_tag_of(prior) == 1) return number(prior);
    as3rt_set_prop(movies, url, as3rt_int(0));
    std::string error;
    Scope suspend(0);
    int domain = as3rt_domain_new(0);
    uint64_t root=0;
    if (!api->linkWarmMovie(url,domain,root,error)) {
        std::string data;
        if (!readLocalAsset(url,data) || data.empty()) {
            api->noteLoadResult("bridge=effects status=missing url=" + url);
            return 0;
        }
        std::vector<uint8_t> bytes(data.begin(),data.end());
        root=api->loadSwfBytes(bytes,domain,url,&error);
    }
    auto* node = api->display().node(root);
    auto* movie = node ? api->display().movie(node->movieId) : nullptr;
    if (!movie || movie->domainId != domain || !movie->timeline || !error.empty()) {
        api->noteLoadResult("bridge=effects status=error url=" + url + " " + error);
        return 0;
    }
    int id = movie->id;
    as3rt_set_prop(movies, url, as3rt_int(id));
    api->noteLoadResult("bridge=effects status=ok url=" + url + " movie=" + std::to_string(id));
    return id;
}

int selected(Atom id, bool assist) {
    const auto& profile = modProfile();
    const auto& entries = assist ? profile.effectByAssistant : profile.effectByFighter;
    auto found = entries.find(string(id));
    return found == entries.end() ? 0 : loadLibrary(found->second);
}
// LoadingStage appends the map's music inside the map loader callback,
// after it has decided whether a music queue item is needed. If neither
// fighter supplied a track, the AS3 queue ends with loadMap. In that one
// case enqueue the same SoundCtrler method and the same bound callbacks.
// An empty track list clears stale state when the map is also silent.
void completeMusicQueue(Atom stage) {
    auto queue = prop(stage, "_loadQueue");
    if (as3rt_tag_of(queue) != 9) return;
    int count = int(as3rt_to_number(as3rt_get_prop(queue, "length")));
    if (count <= 0) return;
    auto last = as3rt_get_prop(queue, std::to_string(count - 1));
    auto loader = as3rt_domain_get_definition(0, "net.play5d.game.obvn.ctrler:GameLoader");
    auto mapTask = as3rt_get_prop(loader, "loadMap");
    if (as3rt_tag_of(mapTask) != 8 || as3rt_get_own_prop(last, "func") != mapTask) return;
    auto params = prop(last, "params");
    if (as3rt_tag_of(params) != 9) return;
    auto id = as3rt_get_prop(params, "0");
    auto map = as3rt_call_method(singleton("net.play5d.game.obvn.model:MapModel"), "getMap", {id});
    if (!object(map) || as3rt_exception_pending()) return;
    auto sound = singleton("net.play5d.game.obvn.ctrler:SoundCtrler");
    auto task = as3rt_get_bound_method(sound, "loadFightBGM");
    auto next = as3rt_get_bound_method(stage, "loadNext");
    auto fail = as3rt_get_prop(as3rt_class_atom_value(stage), "loadFail");
    auto progress = as3rt_get_bound_method(stage, "loadProcess");
    if (as3rt_tag_of(task) != 8 || as3rt_tag_of(next) != 8 || as3rt_exception_pending()) return;

    auto tracks = as3rt_new_array();
    auto url = prop(map, "bgm");
    if (!string(url).empty()) {
        auto music = as3rt_new_object("Object");
        as3rt_set_prop(music, "id", as3rt_make_string("map"));
        as3rt_set_prop(music, "url", url);
        as3rt_set_prop(music, "rate", as3rt_int(1));
        as3rt_array_push(tracks, music);
    }
    auto args = as3rt_new_array();
    for (auto value : {tracks, next, fail, progress}) as3rt_array_push(args, value);
    auto entry = as3rt_new_object("Object");
    as3rt_set_prop(entry, "msg", as3rt_make_string("正在加载BGM"));
    as3rt_set_prop(entry, "func", task);
    as3rt_set_prop(entry, "params", args);
    as3rt_array_push(queue, entry);
    as3rt_set_prop(stage, "_loadCount", as3rt_int(count + 1));
    FlashApi::active->noteLoadResult("bridge=mapBGM status=queued map=" + string(id) +
                                     " url=" + string(url));
}

// Look up the same model entries as GameLoader without invoking a fighter,
// initializing an application domain or running loadFin early. Reading the
// queue covers both teams, reserves, assists and the selected map.
void warmSelection(Atom stage) {
    auto* api=FlashApi::active;
    if (!api || !api->backgroundLoads) return;
    auto queue=prop(stage,"_loadQueue");
    if (as3rt_tag_of(queue)!=9) return;
    auto loader=as3rt_domain_get_definition(0,"net.play5d.game.obvn.ctrler:GameLoader");
    if (as3rt_tag_of(loader)!=10) return;
    const auto fighter=as3rt_get_prop(loader,"loadFighter");
    const auto assistant=as3rt_get_prop(loader,"loadAssister");
    const auto map=as3rt_get_prop(loader,"loadMap");
    const auto& profile=modProfile();
    std::vector<std::string> files,libraries;
    api->battleImageHints.clear();
    int length=int(as3rt_to_number(as3rt_get_prop(queue,"length")));
    for (int i=0;i<length && i<24;++i) {
        auto task=as3rt_get_prop(queue,std::to_string(i));
        auto fn=prop(task,"func"),params=prop(task,"params");
        if (as3rt_tag_of(fn)!=8 || as3rt_tag_of(params)!=9) continue;
        auto id=string(as3rt_get_prop(params,"0"));
        if (id.empty()) continue;
        Atom entries=0;
        if (fn==fighter || fn==assistant) {
            auto model=singleton(fn==fighter ? "net.play5d.game.obvn.model:FighterModel" :
                                             "net.play5d.game.obvn.model:AssisterModel");
            entries=prop(model,fn==fighter ? "_fighterObj" : "_assisterObj");
            const auto& lookup=fn==fighter ? profile.effectByFighter : profile.effectByAssistant;
            if (auto it=lookup.find(id);it!=lookup.end()) libraries.push_back(it->second);
        } else if (fn==map) {
            entries=prop(singleton("net.play5d.game.obvn.model:MapModel"),"_mapObj");
        }
        if (!object(entries)) continue;
        auto record=as3rt_get_own_prop(entries,id);
        // Read existing slots only. Do not call script getters, start
        // another Loader, or mutate the class used by a custom fighter.
        if ((fn==fighter || fn==assistant) && object(record)) {
            for (auto field:{"faceCls","faceBarCls","faceBigCls"}) {
                auto key=string(as3rt_get_own_prop(record,field));
                if (!key.empty()) api->battleImageHints.push_back("loader:"+key);
            }
        }
        auto url=string(prop(record,"fileUrl"));
        if (!url.empty()) files.push_back(std::move(url));
    }
    api->warmMovies(files,libraries);
}

void preloadSelected() {
    auto data = singleton("net.play5d.game.obvn.data:GameData");
    for (auto name : {"p1Select", "p2Select"}) {
        auto selection = prop(data, name);
        for (auto key : {"fighter1", "fighter2", "fighter3"})
            selected(prop(selection, key), false);
        selected(prop(selection, "fuzhu"), true);
    }
}
int ownerLibrary(Atom owner) {
    // HitVO.owner is the attacker. Its victim is a separate argument used
    // by the original AS3 for positioning, tint and hit-stop.
    for (int depth = 0; object(owner) && depth < 8; ++depth) {
        auto cls = as3rt_class_qname(as3rt_class_atom_value(owner));
        if (cls == "net.play5d.game.obvn.fighter:FighterMain" ||
            cls == "net.play5d.game.obvn.fighter:Assister")
            return selected(prop(prop(owner, "data"), "id"), cls == "net.play5d.game.obvn.fighter:Assister");
        if (cls == "net.play5d.game.obvn.fighter:FighterAttacker")
            owner = prop(owner, "_owner");
        else if (cls == "net.play5d.game.obvn.fighter:Bullet")
            owner = prop(owner, "owner");
        else break;
    }
    return 0;
}

Atom symbol(int id, const std::string& name, Asset type) {
    auto* api = FlashApi::active;
    if (!api || id <= 0 || name.empty()) return 0;
    auto* movie = api->display().movie(id);
    if (!movie || !movie->timeline) return 0;
    auto cls = as3rt_domain_get_definition(movie->domainId, name);
    auto found = api->classSymbols_.find(cls);
    if (found == api->classSymbols_.end() || found->second.first != id) return 0;
    auto code = found->second.second;
    if (type == Asset::Graphic && movie->timeline->sprites.count(code)) return cls;
    if (type == Asset::Sound && movie->timeline->sounds.count(code)) return cls;
    return 0;
}

// FT's EffectVO cache excludes the final control frame and indexes frame
// labels from one. Match its draw and stepping operations. Keep lightweight
// draw lists even for identical frames. Pixel comparison for deduplication
// would inflate complete atlas pages during a fighter's first attack.
bool cacheFrames(Atom copy, Atom graphic, int movie, const std::string& name) {
    auto rowClass = as3rt_domain_get_definition(0, "net.play5d.game.obvn.vo:BitmapDataCacheVO");
    auto bitmapClass = as3rt_domain_get_definition(0, "BitmapData");
    auto matrixClass = as3rt_domain_get_definition(0, "Matrix");
    auto vectorBase = as3rt_domain_get_definition(0, "Vector");
    for (auto cls : {rowClass, bitmapClass, matrixClass, vectorBase})
        if (as3rt_tag_of(cls) != 10) return false;
    auto vectorClass = bvnrt_applytype(vectorBase, 1, &rowClass);
    auto frames = bvnrt_construct_call(vectorClass, 0, nullptr);
    auto labels = as3rt_new_object("Object");
    // The AVM2 constructor goes through the symbol hook, unlike a bare
    // host-created instance. Only a timeline from this exact movie is valid.
    auto clip = bvnrt_construct_call(graphic, 0, nullptr);
    if (as3rt_exception_pending()) return false;
    auto& display = FlashApi::active->display();
    auto* node = display.node(clip);
    if (as3rt_tag_of(frames) != 9 || !node || !node->timeline || node->movieId != movie) return false;
    int total = node->timeline->frameCount();
    if (total < 2) return false;
    as3rt_call_method(clip, "gotoAndStop", {as3rt_int(1)});
    if (as3rt_exception_pending()) return false;
    int frame = display.currentFrame(clip);
    while (frame > 0 && frame < total) {
        auto label = prop(clip, "currentFrameLabel");
        if (!string(label).empty()) as3rt_set_prop(labels, std::to_string(frame), label);
        auto width = prop(clip, "width"), height = prop(clip, "height");
        auto row = as3rt_null();
        if (as3rt_to_number(width) >= 1 && as3rt_to_number(height) >= 1) {
            auto bitmap = as3rt_instance_new(bitmapClass, {width, height, as3rt_boolv(true), as3rt_int(0)});
            auto bounds = as3rt_call_method(clip, "getBounds", {clip});
            if (as3rt_exception_pending() || !object(bounds)) return false;
            auto x = prop(bounds, "x"), y = prop(bounds, "y");
            auto matrix = as3rt_instance_new(matrixClass,
                {as3rt_int(1), as3rt_int(0), as3rt_int(0), as3rt_int(1),
                 as3rt_double(-as3rt_to_number(x)), as3rt_double(-as3rt_to_number(y))});
            as3rt_call_method(bitmap, "draw", {clip, matrix});
            if (as3rt_exception_pending()) return false;
            row = as3rt_instance_new(rowClass, {});
            as3rt_set_prop(row, "bitmapData", bitmap);
            as3rt_set_prop(row, "offsetX", x);
            as3rt_set_prop(row, "offsetY", y);
        }
        as3rt_array_push(frames, row);
        as3rt_call_method(clip, "nextFrame", {});
        if (as3rt_exception_pending()) return false;
        int next = display.currentFrame(clip);
        if (next <= frame) {
            FlashApi::active->noteLoadResult("bridge=effects status=fallback reason=stalled movie=" +
                                              std::to_string(movie) + " symbol=" + name);
            return false;
        }
        frame = next;
    }
    if (frame != total) return false;
    as3rt_set_prop(copy, "bitmapDataCache", frames);
    as3rt_set_prop(copy, "frameLabelCache", labels);
    return true;
}

Atom variant(Atom manager, Atom original, int movie) {
    if (!object(original) || movie <= 0) return original;
    auto variants = bucket(manager, "effectVariants");
    auto library = bucket(variants, std::to_string(movie));
    auto views = bucket(library, "views", "Dictionary");
    auto cached = as3rt_dict_get(views, original);
    if (object(cached)) return cached;

    auto name = string(prop(original, "className"));
    auto sound = string(prop(original, "sound"));
    auto graphic = symbol(movie, name, Asset::Graphic);
    auto audio = symbol(movie, sound, Asset::Sound);
    if (!graphic && !audio) {
        as3rt_dict_set(views, original, original);
        return original;
    }
    // EffectManager pools by EffectVO identity. A separate clone keeps the
    // native AS3 hit flags and transforms without mutating EffectModel's VO.
    Scope suspend(0);
    auto copy = as3rt_call_method(original, "clone", {});
    if (!object(copy) || copy == original || as3rt_exception_pending()) return original;
    if (graphic) {
        auto frames = bucket(library, "frames");
        auto prior = as3rt_get_own_prop(frames, name);
        if (object(prior)) {
            for (auto key : {"bitmapDataCache", "frameLabelCache"})
                as3rt_set_prop(copy, key, prop(prior, key));
        } else {
            if (!cacheFrames(copy, graphic, movie, name)) {
                if (as3rt_exception_pending()) return original;
                for (auto key : {"bitmapDataCache", "frameLabelCache"})
                    as3rt_set_prop(copy, key, prop(original, key));
            }
            as3rt_set_prop(frames, name, copy);
        }
    }
    if (audio) as3rt_set_host_data(copy, "soundMovie", as3rt_int(movie));
    as3rt_dict_set(views, original, copy);
    return copy;
}

enum class From { FighterController, Buff, Hit, First, Second, QueueMusic, Load, View, Start, Factory, Dispose,
                  Replace, ReplaceLater, Explode, ExplodeLater };
struct Hook { const char* owner; const char* name; From source; };
constexpr auto fighter = "net.play5d.game.obvn.fighter.ctrler:FighterEffectCtrler";
constexpr auto buff = "net.play5d.game.obvn.fighter.ctrler:FighterBuffCtrler";
constexpr auto effects = "net.play5d.game.obvn.ctrler:EffectCtrler";
constexpr auto manager = "net.play5d.game.obvn.utils:EffectManager";
constexpr Hook hooks[] = {
    {fighter, "dash", From::FighterController}, {fighter, "walk", From::FighterController},
    {fighter, "jump", From::FighterController}, {fighter, "jumpAir", From::FighterController},
    {fighter, "touchFloor", From::FighterController}, {fighter, "hitFloor", From::FighterController},
    {buff, "speedUp", From::Buff}, {buff, "attackUp", From::Buff}, {buff, "defenseUp", From::Buff},
    {effects, "doHitEffect", From::Hit}, {effects, "doDefenseEffect", From::Hit},
    {effects, "doSteelHitEffect", From::Hit}, {effects, "assisterEffect", From::First},
    {effects, "bisha", From::First}, {effects, "wanKai", From::First},
    {effects, "replaceSkill", From::Replace}, {effects, "energyExplode", From::Explode},
    {effects, "renderReplaceSkill", From::ReplaceLater}, {effects, "endEnergyExplode", From::ExplodeLater},
    {effects, "ghostStep", From::First}, {effects, "doSpecialEffect", From::Second},
    {effects, "doBuffEffect", From::Second},
    {"net.play5d.game.obvn.stage:LoadingStage", "build", From::QueueMusic},
    {"net.play5d.game.obvn.stage:LoadingStage", "loadFin", From::Load},
    {manager, "getEffectView", From::View}, {manager, "destory", From::Dispose},
    {"net.play5d.game.obvn.views.effects:EffectView", "start", From::Start},
    {"net.play5d.game.obvn.ctrler:AssetManager", "getEffect", From::Factory}
};

Atom dispatch(const Hook& hook, Atom original, Atom self, int count, Atom* args) {
    // Keep a snapshot across nested AS3 calls. Substitution for an effect
    // view must not mutate the caller's arguments array.
    std::array<Atom,8> local;
    std::vector<Atom> overflow;
    auto* values=local.data();
    if (count>int(local.size())) {
        overflow.assign(args,args+count);
        values=overflow.data();
    } else if (count>0) std::copy_n(args,count,values);
    auto arg = [&](int i) { return i < count ? values[i] : as3rt_undefined(); };
    auto call = [&]() { return as3rt_aot_call(original,self,count,count ? values : nullptr); };
    int movie = 0;
    switch (hook.source) {
    case From::QueueMusic: {
        auto result = call();
        if (!as3rt_exception_pending() && !FlashApi::active->player.enabled) completeMusicQueue(self);
        if (!as3rt_exception_pending()) warmSelection(self);
        return result;
    }
    case From::Load:
        // LoadingStage.loadFin has no arguments and returns void. Leave
        // its own AS3 timer in charge of entering the fight. A slow effect
        // archive must not block audio COMPLETE or the loading animation.
        if (as3rt_to_bool(as3rt_get_own_prop(self,"_destroyed"))) return as3rt_undefined();
        if (auto* api=FlashApi::active; api && api->libraryWarmup.defer(self,hook.name))
            return as3rt_undefined();
        preloadSelected();
        break;
    case From::FighterController: movie = ownerLibrary(prop(self, "_target")); break;
    case From::Buff: movie = ownerLibrary(prop(self, "_fighter")); break;
    case From::Replace:
    case From::Explode: {
        // The second frame of these moves is requested on another tick.
        // Keep the numeric source beside this particular AS3 position only.
        int id = ownerLibrary(arg(0));
        Scope context(id);
        auto result = call();
        if (!as3rt_exception_pending()) {
            auto point = prop(self, hook.source == From::Replace ? "_replaceSkillPos" : "_explodeEffectPos");
            if (object(point)) as3rt_set_host_data(point, "effectMovie", as3rt_int(id));
        }
        return result;
    }
    case From::ReplaceLater:
    case From::ExplodeLater: {
        auto point = prop(self, hook.source == From::ReplaceLater ? "_replaceSkillPos" : "_explodeEffectPos");
        movie = number(as3rt_host_data(point, "effectMovie"));
        break;
    }
    case From::Hit: movie = ownerLibrary(prop(arg(0), "owner")); break;
    case From::First: movie = ownerLibrary(arg(0)); break;
    case From::Second: movie = ownerLibrary(arg(1)); break;
    case From::View:
        if (Scope::current() && Scope::top->type == Asset::None && count>0)
            values[0] = variant(self, values[0], Scope::current());
        break;
    case From::Start: {
        auto data = prop(self, "_data");
        auto id = number(as3rt_host_data(data, "soundMovie"));
        Scope start(id, Asset::Sound, string(prop(data, "sound")));
        return call();
    }
    case From::Factory: {
        auto id = Scope::current();
        auto* request = Scope::top;
        if (id && !request->claimed && request->type != Asset::None && string(arg(0)) == request->expected) {
            request->claimed = true;
            auto cls = symbol(id, request->expected, request->type);
            if (cls) {
                Scope suspend(0);
                return bvnrt_construct_call(cls, 0, nullptr);
            }
        }
        return call();
    }
    case From::Dispose:
        as3rt_set_host_data(self, "effectVariants", as3rt_undefined());
        break;
    }
    if (as3rt_exception_pending()) return as3rt_undefined();
    Scope scope(movie);
    return call();
}

template<size_t I> Atom handler(Atom original, Atom self, int count, Atom* args) {
    return dispatch(hooks[I], original, self, count, args);
}
template<size_t... I> constexpr auto handlers(std::index_sequence<I...>) {
    return std::array<HostForwarder,sizeof...(I)>{handler<I>...};
}
constexpr auto routes = handlers(std::make_index_sequence<std::size(hooks)>{});
} // namespace

void bindModEffects(uint64_t cls, const std::string& owner,
                    const std::vector<std::tuple<std::string,int,uint64_t>>& methods) {
    const auto& mod = modProfile();
    if (mod && owner==mod_cooldown::owner) mod_cooldown::bind(cls,methods);
    if (!mod.library) return;
    const bool effects = !mod.effectByFighter.empty() || !mod.effectByAssistant.empty();
    for (size_t i = 0; i < routes.size(); ++i) {
        auto& hook = hooks[i];
        if (owner != hook.owner || (!effects && hook.source != From::QueueMusic)) continue;
        for (const auto& [name, kind, fn] : methods) {
            if (kind != 1 || name != hook.name || as3rt_tag_of(fn) != 8) continue;
            as3rt_class_add_method(cls, name, as3rt_forward_method(name,fn,routes[i]));
        }
    }
}
} // namespace bvn
