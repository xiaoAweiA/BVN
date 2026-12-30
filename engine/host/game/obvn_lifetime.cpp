#include "obvn_lifetime.hpp"
#include "drawing/flash_drawing.hpp"
#include "drawing/flash_pixels.hpp"

#include <algorithm>
#include <functional>
#include <string_view>
#include <unordered_map>

namespace bvn {
// VM traversal reads storage directly. Never invoke AS3 getters, setters,
// listeners, or property hooks as part of tracing.
void flashApiReleaseUnusedBytes(const std::vector<uint8_t>&);
bool flashApiOwnsByteStorage(uint64_t id, void* context);

std::vector<uint64_t> as3rt_dictionary_object_keys(uint64_t dict);
void as3rt_dict_erase(uint64_t dict, uint64_t key);

namespace {
using Atom = uint64_t;

// AS3 objects and classes share the same stable handle table. Arrays and
// functions use separate tables. No release or renumbering of VM handles.
using Trace=StorageTrace;

bool hasNativeListener(const std::vector<DlListener>& entries) {
    return std::any_of(entries.begin(), entries.end(), [](const DlListener& e) {
        return !e.removed && e.host;
    });
}

bool isClass(Atom a, const char* expected) {
    return as3rt_tag_of(a) == 7 && as3rt_object_class_name(a) == expected;
}

// GameRender.remove splices a handler from the vector but leaves the owner
// as a strong dictionary key. SetBtnGroup.destory marks disposal by clearing
// _btns. Keep any group still attached or still owning a render callback.
void forgetClosedDialogs(DisplayList& dl) {
    auto render = as3rt_domain_get_definition(0, "net.play5d.game.obvn.ctrler:GameRender");
    if (!render) return;
    auto callbacks = as3rt_get_prop(render, "_funcs");
    for (auto owner : as3rt_dictionary_object_keys(callbacks)) {
        auto* n = dl.node(owner);
        if (!n || n->stageAtom || !isClass(owner, "net.play5d.game.obvn.ui:SetBtnGroup")) continue;
        auto handlers = as3rt_dict_get(callbacks, owner);
        if (as3rt_tag_of(handlers) == 9 && as3rt_to_number(as3rt_get_prop(handlers, "length")) == 0 &&
            as3rt_tag_of(as3rt_get_prop(owner, "_btns")) == 4)
            as3rt_dict_erase(callbacks, owner);
    }
}
} // namespace

bool ObvnDisplayLifetime::canInspect(FlashApi& api) {
    auto& dl = api.display();
    return FlashApi::active == &api && DisplayList::g_active == &dl && as3rt_can_collect() &&
           api.stage() && !api.dispatchingTimers && !dl.framePrepared_ && !dl.advancing_ && !dl.dispatchDepth_ &&
           !dl.dispatchingError_ && !dl.navigationDepth_ && dl.activeScripts_.empty() &&
           dl.placements_.empty() && dl.pendingScripts_.empty();
}

ObvnDisplayLifetime::Stats ObvnDisplayLifetime::collect(FlashApi& api, const std::vector<Atom>& retain) {
    if (!canInspect(api)) return {};
    trial_.reset();
    retired_.clear();
    pages_.clear();
    auto stats=traceAndCollect(api,retain,nullptr);
    nextTrim_=stats.total+nodeGrowth;
    return stats;
}

void ObvnDisplayLifetime::retainOtherClocks(DisplayList& dl,StorageTrace& trace,
                                               const std::vector<Atom>& sampled) {
    auto retain=[&](Atom a) {
        auto* n=dl.node(a);
        if (!n || n->stageAtom || n->clockDormant) return;
        if (!n->clockCheck || int32_t(uint32_t(dl.frameCount_)-n->clockCheck)<0 ||
            !std::binary_search(sampled.begin(),sampled.end(),a)) trace.push(a);
    };
    for (auto a:dl.frameTargets_) retain(a);
    for (auto a:dl.constructTargets_) retain(a);
    for (auto a:dl.exitTargets_) retain(a);
    for (const auto& entry:dl.detached_) retain(entry.first);
}

ObvnDisplayLifetime::Stats ObvnDisplayLifetime::checkPlayback(
        FlashApi& api, const std::vector<Atom>& retain) {
    auto& dl=api.display();
    if (trialStage_!=dl.stage_ || lastTrialFrame_>dl.frameCount_) {
        trial_.reset();
        retired_.clear();
        pages_.clear();
        nextTrim_=nodeGrowth;
        trialStage_=dl.stage_;
        lastTrialFrame_=nextClockSample_=0;
    }
    if ((!trial_ && !retiring() && dl.frameCount_<nextClockSample_) || !canInspect(api)) return {};
    if (retiring()) return releaseBatch(dl);
    auto advance=[&]() -> Stats {
        lastTrialFrame_=dl.frameCount_;
        const bool placing=dl.nodes_.size()>lastNodeCount_+8;
        lastNodeCount_=dl.nodes_.size();
        if (!finalFrame_) {
            if (trial_->step(1536)) {
                finalFrame_=dl.frameCount_+1;
                size_t count=trial_->objects.size();
                indexKinds_.assign(count+4096,0);
                indexNodes_.resize(count<=dl.nodes_.size()*24 ? count : 0);
            }
            return {};
        }
        // Keep final validation out of a burst of new placements when
        // possible. Never wait indefinitely for an idle frame.
        if (placing && dl.frameCount_<finalFrame_+12) return {};
        nextClockSample_=std::max(nextClockSample_,dl.frameCount_+30);
        return traceAndCollect(api,retain,&candidates_);
    };
    if (trial_) {
        if (lastTrialFrame_==dl.frameCount_) return {};
        return advance();
    }
    nextClockSample_=dl.frameCount_+30;
    const auto now=uint32_t(dl.frameCount_);
    std::vector<Atom> probes;
    bool overdue=false;
    auto consider=[&](Atom atom) {
        auto* n=dl.node(atom);
        if (!n || !n->clockCheck || n->stageAtom || n->clockDormant ||
            int32_t(now-n->clockCheck)<0 || hasNativeListener(n->listeners)) return;
        probes.push_back(atom);
        overdue|=n->clockMissing || int32_t(now-n->clockCheck)>=600;
    };
    for (auto a:dl.frameTargets_) consider(a);
    for (auto a:dl.constructTargets_) consider(a);
    for (auto a:dl.exitTargets_) consider(a);
    for (const auto& entry:dl.detached_) consider(entry.first);
    const bool pressure=dl.nodes_.size()>=nextTrim_;
    if (probes.empty() && !pressure) return {};
    std::sort(probes.begin(),probes.end());
    probes.erase(std::unique(probes.begin(),probes.end()),probes.end());
    // Do not traverse the live graph on routine ticks or just because a
    // single combat effect was moved off stage a few frames ago.
    if (probes.size()<8) {
        if (!overdue && !pressure) return {};
        // Old leftovers must not drag isolated recent removals (for
        // example a single authored driver) into an early batch.
        probes.erase(std::remove_if(probes.begin(),probes.end(),[&](Atom a) {
            auto* n=dl.node(a);
            return !n || (!n->clockMissing && int32_t(now-n->clockCheck)<600);
        }),probes.end());
    }
    trial_=std::make_unique<Trace>();
    if (!trial_->start()) {
        trial_.reset();
        return {};
    }
    candidates_=std::move(probes);
    finalFrame_=0;
    // Pre-warm the VM worklist with visible roots. These are hints only.
    // At the final frame boundary the current host roots and every native
    // edge are checked again, including timers and newly installed listeners.
    for (auto a:retain) trial_->push(a);
    // Keep permanent off-stage drivers (e.g. tweens) and clocks not
    // participating in this observation alive, including their receivers.
    retainOtherClocks(dl,*trial_,candidates_);
    std::vector<Atom> stage{dl.stage_};
    while (!stage.empty()) {
        auto* n=dl.node(stage.back());
        stage.pop_back();
        if (!n) continue;
        trial_->push(n->atom);
        for (const auto& e:n->listeners) if (!e.removed) trial_->push(e.fnAtom);
        for (const auto& p:n->frameScripts) trial_->push(p.second);
        stage.insert(stage.end(),n->children.begin(),n->children.end());
    }
    return advance();
}


ObvnDisplayLifetime::Stats ObvnDisplayLifetime::traceAndCollect(
        FlashApi& api, const std::vector<Atom>& retain, const std::vector<Atom>* clocks) {
    Stats result;
    if (!canInspect(api)) return result;
    auto& dl = api.display();

    auto owner=clocks ? std::move(trial_) : std::make_unique<Trace>();
    auto& trace=*owner;
    if (clocks) trace.finish();
    std::vector<Atom> edges;
    // Probe native companion tables only for handles that have such edges.
    enum : uint8_t { Node=1, Transform=2, Surface=4, Extra=8 };
    struct Index {
        DisplayList& list;
        std::vector<uint8_t>& kinds;
        std::vector<DlNode*>& nodes;
        ~Index() { kinds.clear(); nodes.clear(); }
        DlNode* node(size_t h) const {
            if (h>=kinds.size() || !(kinds[h]&Node)) return nullptr;
            if (h<nodes.size()) return nodes[h];
            auto i=list.nodes_.find(h);
            return i==list.nodes_.end()?nullptr:&i->second;
        }
        void add(uint64_t h,uint8_t kind) { if (h<kinds.size()) kinds[h]|=kind; }
    } index{dl,indexKinds_,indexNodes_};
    index.kinds.resize(trace.objects.size());
    if (!clocks && trace.objects.size()<=dl.nodes_.size()*24) index.nodes.resize(trace.objects.size());
    std::unordered_map<Atom,Atom> transformOwners;
    for (auto* ptr:dl.nodeCache_->all) {
        auto& n=*ptr;
        auto h=as3rt_payload(n.atom);
        index.add(h,Node);
        if (h<index.nodes.size()) index.nodes[h]=&n;
        if (n.transformAtom) {
            index.add(as3rt_payload(n.transformAtom),Transform);
            transformOwners[n.transformAtom]=n.atom;
        }
        if (n.stageAtom || hasNativeListener(n.listeners)) trace.push(n.atom);
    }
    for (auto& item:dl.extraListeners_) {
        index.add(item.first,Extra);
        if (hasNativeListener(item.second)) trace.push(as3rt_pack(7,item.first));
    }
    dl.surfaces.keys([&](Atom a){index.add(as3rt_payload(a),Surface);});

    as3rt_append_roots(edges, [&](uint64_t id, void* context, const char* hook) {
        auto* node=index.node(id);
        if (!hook) return (node && context==node) || flashApiOwnsByteStorage(id,context);
        // flash_text.cpp installs these hooks on TextField instances. An
        // additional registration can be from a tool or another host.
        if (!node || !node->textField) return false;
        static constexpr std::string_view textHooks[] = {
            "text", "htmlText", "width", "height", "defaultTextFormat", "textColor", "autoSize",
            "wordWrap", "multiline", "displayAsPassword", "background", "backgroundColor",
            "border", "borderColor"
        };
        return std::find(std::begin(textHooks), std::end(textHooks), hook) != std::end(textHooks);
    });
    for (auto a : edges) trace.push(a);
    for (auto a : retain) trace.push(a);
    trace.push(api.stage());
    if (clocks) {
        // This is not a sweep. Weakly exposed identities are still visible
        // to ActionScript until an actual collection clears those entries.
        retainOtherClocks(dl,trace,*clocks);
        for (const auto& entry:api.localConnections) trace.push(entry.second);
        for (auto a:persistentStage_) trace.push(a);
        for (auto a:leftTitles_) trace.push(a);
    }
    trace.push(dl.hover_);
    trace.push(dl.pressed_);
    trace.push(dl.hostMethods_);
    trace.push(dl.leafMethods_);
    // A MovieClip created late in the tick may still be waiting for its
    // first frame script without having a display parent or another owner.
    for (auto atom : dl.createdScripts_) trace.push(atom);
    for (const auto& item : api.classSymbols_) trace.push(item.first);
    for (const auto& domain:api.amfAliases)
        for (const auto& item:domain.second) trace.push(item.second);
    // An error payload may be a user object or contain a retained Event.
    for (auto& item : dl.exceptions) trace.push(item.value);
    for (auto& item : dl.navigationErrors) trace.push(item.value);
    for (auto& item : dl.scriptErrors) trace.push(item.value);
    for (auto& entry : dl.labelPrototypes_)
        for (auto a : entry.second) trace.push(a);

    // Asynchronous completions and native timers may be the only reference
    // to an off-stage listener until it is dispatched.
    for (auto& timer : api.timers) {
        trace.push(timer.fn);
        trace.push(timer.timerAtom);
        for (auto a : timer.args) trace.push(a);
    }
    trace.push(api.libraryWarmup.receiver);
    for (auto& item : api.pendingLoads) {
        trace.push(item.loaderAtom);
        trace.push(item.bytesAtom);
    }
    for (auto& item : api.pendingBitmapLoads) trace.push(item.loaderAtom);
    for (auto& item : api.pendingUrlLoads) trace.push(item.loaderAtom);
    for (auto& item : api.urlLoadErrors) trace.push(item.loaderAtom);
    for (auto& item : api.pendingSounds) trace.push(item.soundAtom);
    // A source is the decoded backing store of a Sound, not an AS3 reference.
    // Pending loads, live SoundChannels and all reachable script objects keep
    // their own Sound alive. An idle Sound may still be played or extracted.
    for (const auto& item : api.soundChannels) {
        trace.push(item.first);
        trace.push(item.second);
    }
    for (const auto& item : api.virtualFiles) trace.push(item.second);
    if (api.gameInputs) {
        for (const auto& pad:api.gameInputs->pads) if (pad.device) {
            trace.push(pad.device);
            for (auto control:pad.controls) trace.push(control);
        }
        if (clocks) for (const auto& receiver:api.gameInputs->receivers) trace.push(receiver.object);
    }
    for (auto a : api.audio.activeOwners()) trace.push(a);

    auto followSurface = [&](const DisplayList::Surface& surface) {
        for (auto& layer : surface.layers) {
            trace.push(layer.owner);
            trace.push(layer.shapeMask);
        }
    };
    followSurface(dl.lastCompared);
    auto followListeners = [&](const std::vector<DlListener>& listeners) {
        for (auto& e : listeners) if (!e.removed) trace.push(e.fnAtom);
    };
    size_t walked=0;
    auto walk=[&] {
      for (size_t& i=walked; i<trace.queue.size(); ++i) {
        if (i==trace.scanned) trace.follow(clocks!=nullptr);
        auto a=trace.queue[i];
        if (!api.fileStreams.empty()) {
            auto it=api.fileStreams.find(a);
            if (it!=api.fileStreams.end()) trace.push(it->second.buffer);
        }
        auto h=as3rt_payload(a);
        if (h>=index.kinds.size() || !index.kinds[h]) continue;
        if (as3rt_tag_of(a)!=7 && as3rt_tag_of(a)!=10) continue;
        auto flags=index.kinds[h];
        if (flags & Surface) {
            auto surface=dl.surfaces.find(a);
            if (surface!=dl.surfaces.end()) {
                if (surface->first!=a) trace.push(surface->first);
                else followSurface(surface->second);
            }
        }
        if (flags & Transform) {
            auto owner=transformOwners.find(a);
            if (owner!=transformOwners.end()) trace.push(owner->second);
        }
        if (auto* n=index.node(h)) {
            trace.push(n->parentAtom);
            trace.push(n->rootAtom);
            trace.push(n->maskAtom);
            trace.push(n->hitArea);
            if (n->options)
                for (const auto& item:n->options->values) trace.push(item.second);
            trace.push(n->bitmapData);
            if (n->graphics || n->filters) {
                edges.clear();
                if (n->graphics) graphicsReferences(*n,edges);
                if (n->filters) filterReferences(*n,edges);
                for (auto e:edges) trace.push(e);
            }
            trace.push(n->transformAtom);
            for (auto c : n->children) trace.push(c);
            if (n->tlChildren) for (auto& p : *n->tlChildren) trace.push(p.second);
            for (auto& p : n->frameScripts) trace.push(p.second);
            followListeners(n->listeners);
        }
        if (flags & Extra) {
            auto extra=dl.extraListeners_.find(h);
            if (extra!=dl.extraListeners_.end()) followListeners(extra->second);
        }
      }
    };
    walk();

    if (clocks) {
        // Clock checks leave all weak keys intact. Require separate unreachable samples
        // spanning multiple frames. Reattachment restarts observation.
        result.checked=clocks->size();
        std::vector<Atom> first;
        std::vector<DlNode*> repeat;
        for (auto atom:*clocks) {
            auto* n=dl.node(atom);
            if (!n || n->stageAtom || !n->clockCheck || n->clockDormant ||
                int32_t(uint32_t(dl.frameCount_)-n->clockCheck)<0 ||
                hasNativeListener(n->listeners)) continue;
            if (trace.markedObject(as3rt_payload(atom))) {
                n->clockMissing=false;
                n->clockCheck=uint32_t(dl.frameCount_+300);
                ++result.preserved;
            } else if (!n->clockMissing) {
                n->clockMissing=true;
                n->clockCheck=uint32_t(dl.frameCount_+30);
                first.push_back(atom);
            } else repeat.push_back(n);
        }
        // A driver found missing for the first time still runs. Keep any
        // candidate that its next callback could independently address.
        if (!repeat.empty()) {
            for (auto a:first) trace.push(a);
            walk();
            for (auto* n:repeat) {
                auto atom=n->atom;
                if (trace.markedObject(as3rt_payload(atom))) {
                    n->clockMissing=false;
                    n->clockCheck=uint32_t(dl.frameCount_+30);
                    ++result.preserved;
                    continue;
                }
                n->clockDormant=true;
                n->clockMissing=false;
                dl.frameTargets_.erase(atom);
                dl.constructTargets_.erase(atom);
                dl.exitTargets_.erase(atom);
                if (!dl.renderTargets_.empty()) dl.renderTarget(atom,false);
                dl.updateClock(*n);
                ++result.suspended;
            }
        }
        if (dl.nodes_.size()>=nextTrim_) {
            // Clocks hidden for a liveness test may still execute, or be
            // reattached. Keep them, render listeners and their entire
            // transitive graph. No weak entry is cleared during combat.
            for (auto atom:*clocks) trace.push(atom);
            for (auto atom:dl.renderTargets_) trace.push(atom);
            // Registries not being swept mid-match can still supply a
            // receiver or its backing store. Keep those roots until exit.
            for (const auto& p:api.fileStreams) trace.push(p.first);
            for (const auto& p:api.soundSources) trace.push(p.first);
            for (const auto& p:dl.extraListeners_) trace.push(as3rt_pack(7,p.first));
            dl.surfaces.keys([&](Atom a){trace.push(a);});
            walk();
            pages_.identify(trace);
            const auto& all=dl.nodeCache_->all;
            for (size_t i=0;i<all.size();++i) {
                const auto& n=*all[i];
                if (!n.stageAtom && !trace.markedObject(as3rt_payload(n.atom)))
                    retired_.push_back({i,n.atom});
            }
            auto survivors=all.size()-retired_.size();
            nextTrim_=survivors+std::max(nodeGrowth,survivors/3);
            if (!retired_.empty()) {
                // A detached frame might still be in the previous snapshot.
                dl.timelines_.clear();
                ++dl.treeVersion_;
            }
        }
        result.marked=trace.queue.size();
        return result;
    }


    // Strong values and reachable display objects have now been traced.
    // Weak keys must never be the only reason their objects survive.
    as3rt_clear_weak_keys(trace.objects,trace.arrays,trace.functions);

    // Each listener snapshot holds vector indices. Compact only after all
    // event dispatchers, including nested ones, have returned.
    // Cached listener indices are valid only until vector compaction.
    dl.listenerIndexes_.clear();
    auto compact = [&](std::vector<DlListener>& entries) {
        size_t old = entries.size();
        entries.erase(std::remove_if(entries.begin(), entries.end(),
            [](const DlListener& e) { return e.removed; }), entries.end());
        result.compacted += old - entries.size();
        result.listeners += entries.size();
    };
    for (auto it = dl.extraListeners_.begin(); it != dl.extraListeners_.end();) {
        if (trace.markedObject(it->first)) compact(it->second);
        if (it->second.empty() || !trace.markedObject(it->first)) it = dl.extraListeners_.erase(it);
        else ++it;
    }

    // The playback cache and property hooks contain raw DlNode pointers.
    // Invalidate them before erasing the first unreachable native object.
    dl.timelines_.clear();
    dl.nodeCache_->all.clear();
    ++dl.treeVersion_;
    for (auto it = dl.nodes_.begin(); it != dl.nodes_.end();) {
        auto& n = it->second;
        if (trace.markedObject(it->first)) {
            dl.nodeCache_->all.push_back(&n);
            compact(n.listeners);
            if (n.stageAtom) ++result.onStage;
            ++it;
        } else {
            unlinkNode(dl,n);
            it = dl.nodes_.erase(it);
            ++result.reclaimed;
        }
    }
    for (auto i=api.fileStreams.begin();i!=api.fileStreams.end();) {
        if (!trace.markedObject(as3rt_payload(i->first))) i=api.fileStreams.erase(i);
        else ++i;
    }
    if (api.gameInputs) {
        auto& inputs=api.gameInputs->receivers;
        inputs.erase(std::remove_if(inputs.begin(),inputs.end(),[&](const auto& entry) {
            return !trace.markedObject(as3rt_payload(entry.object));
        }),inputs.end());
    }
    for (auto i=api.localConnections.begin();i!=api.localConnections.end();) {
        if (!trace.markedObject(as3rt_payload(i->second))) i=api.localConnections.erase(i);
        else ++i;
    }
    dl.surfaces.sweep([&](uint64_t key){return trace.markedObject(as3rt_payload(key));});
    for (auto it = dl.surfaces.begin(); it != dl.surfaces.end();) {
        if (!trace.markedObject(as3rt_payload(it->first))) it = dl.surfaces.erase(it);
        else ++it;
    }
    for (auto it = api.soundSources.begin(); it != api.soundSources.end();) {
        const auto id = as3rt_payload(it->first);
        if (as3rt_tag_of(it->first) == 7 && id < trace.objects.size() && !trace.markedObject(id))
            it = api.soundSources.erase(it);
        else ++it;
    }
    flashApiReleaseUnusedBytes(trace.objects);
    result.storage=as3rt_release_storage(trace.objects,trace.arrays,trace.functions);
    result.ran = true;
    result.total = dl.nodes_.size();
    result.detached = dl.detached_.size();
    result.broadcasters = dl.frameTargets_.size();
    for (auto atom : dl.frameTargets_)
        if (auto* n = dl.node(atom); n && !n->stageAtom) ++result.inactiveBroadcasters;
    return result;
}

void ObvnDisplayLifetime::unlinkNode(DisplayList& dl,DlNode& n) {
    dl.frameTargets_.erase(n.atom);
    dl.constructTargets_.erase(n.atom);
    dl.exitTargets_.erase(n.atom);
    if (!dl.renderTargets_.empty()) dl.renderTarget(n.atom,false);
    dl.detached_.erase(n.atom);
    as3rt_clear_prop_hooks(n.atom);
    if (n.transformAtom) as3rt_clear_prop_hooks(n.transformAtom);
    auto id=as3rt_payload(n.atom);
    dl.listenerIndexes_.erase(id);
    auto& entry=dl.nodeCache_->recent[id%dl.nodeSlots];
    if (entry==&n) entry=nullptr;
}

ObvnDisplayLifetime::Stats ObvnDisplayLifetime::releaseBatch(DisplayList& dl) {
    Stats stats;
    auto& all=dl.nodeCache_->all;
    // Only insertion appends to this index between collections. Removing
    // backwards means the swapped tail never changes a pending index.
    for (size_t j=0;j<nodeBatch && !retired_.empty();++j) {
        auto item=retired_.back();
        retired_.pop_back();
        if (item.index>=all.size()) continue;
        auto* n=all[item.index];
        if (n->atom!=item.atom || n->stageAtom) continue;
        unlinkNode(dl,*n);
        all[item.index]=all.back();
        all.pop_back();
        dl.nodes_.erase(as3rt_payload(item.atom));
        ++stats.reclaimed;
    }
    if (retired_.empty()) stats.releasedPages=pages_.release(3);
    stats.total=all.size();
    return stats;
}

void ObvnDisplayLifetime::trackStage(FlashApi& api,bool playing,bool loading,bool changed) {
    auto& dl=api.display();
    auto* stage=dl.node(api.stage());
    if (!stage) return;
    // Some scene managers replace one GameStage with the next directly.
    if (tracking_ && changed && (isClass(scene_, "net.play5d.game.obvn.stage:GameStage") ||
        isClass(scene_,"net.play5d.game.bvn.state:GameState"))) {
        releaseStage(api);
        tracking_=false;
    }
    if (!playing && !loading) {
        if (tracking_) releaseStage(api);
        tracking_=false;
        if (persistentStage_!=stage->children) persistentStage_=stage->children;
        firstListener_=dl.nextListenerId_;
        firstTick_=api.tickCount+1;
        return;
    }
    tracking_=true;
    // Frame code may install a stage listener or an interval without ever
    // adding an overlay. Identify the round's participants by their real
    // loaded documents. Never infer ownership from a class or file name.
    // Inspect slots directly so a sweep cannot trigger script getters.
    if (playing && (changed || api.tickCount%30==0)) {
        auto cls=as3rt_domain_get_definition(0,"net.play5d.game.obvn.ctrler.game_ctrler:GameCtrler");
        auto own=as3rt_get_own_prop;
        auto data=own(own(cls,"_i"),"gameRunData");
        for (auto side:{"p1FighterGroup","p2FighterGroup"}) {
            auto group=own(data,side);
            for (auto slot:{"currentFighter","fighter1","fighter2","fighter3","fuzhu"}) {
                auto* clip=dl.node(own(own(group,slot),"_mainMc"));
                if (!clip || !clip->movieId) continue;
                auto* movie=dl.movie(clip->movieId);
                if (movie && movie->domainId>0) effectDomains_.insert(movie->domainId);
            }
        }
    }
    // Usually just the document and the player's own diagnostics. Remember
    // a domain even if it removes the overlay itself before leaving battle.
    for (auto a:stage->children) {
        auto* child=dl.node(a);
        if (!child || child->stageOwnerDomain<=0) continue;
        if (std::find(persistentStage_.begin(),persistentStage_.end(),a)==persistentStage_.end())
            effectDomains_.insert(child->stageOwnerDomain);
    }
}

void ObvnDisplayLifetime::releaseStage(FlashApi& api) {
    if (effectDomains_.empty()) return;
    auto& dl=api.display();
    auto stage=api.stage();
    // REMOVED and REMOVED_FROM_STAGE run AS3. Give them the live parent and
    // old stage, and allow a handler to remove/reparent other siblings.
    auto siblings=dl.node(stage)->children;
    for (auto atom:siblings) {
        const auto* node=dl.node(atom);
        if (!node || node->parentAtom!=stage || !effectDomains_.count(node->stageOwnerDomain) ||
            std::find(persistentStage_.begin(),persistentStage_.end(),atom)!=persistentStage_.end())
            continue;
        if (!dl.removeChild(stage,atom)) continue;
        if (auto* overlay=dl.node(atom);overlay && !overlay->parentAtom && overlay->kind==2)
            dl.stop(atom);
    }

    // Only callbacks installed by a battle participant or overlay during
    // this round retire with it. Keep earlier handlers and native observers.
    // In particular, do not change Flash's off-stage ENTER_FRAME semantics.
    std::set<Atom> targets{stage};
    for (auto* active:{&dl.frameTargets_,&dl.constructTargets_,&dl.exitTargets_})
        targets.insert(active->begin(),active->end());
    for (auto atom:targets) {
        auto* node=dl.node(atom);
        if (!node || (atom!=stage && node->stageAtom)) continue;
        for (const auto& listener:node->listeners) {
            if (listener.removed || !listener.fnAtom || listener.id<firstListener_ ||
                !effectDomains_.count(listener.ownerDomain)) continue;
            if (atom==stage || listener.type=="enterFrame" ||
                listener.type=="frameConstructed" || listener.type=="exitFrame")
                dl.removeEventListener(atom,listener.type,listener.fnAtom,int(listener.capture));
        }
    }
    for (auto domain:effectDomains_) api.cancelDomainTimers(domain,firstTick_);
    effectDomains_.clear();
}

ObvnDisplayLifetime::Stats ObvnDisplayLifetime::afterTick(FlashApi& api, const ObvnGame& game,
                                                          const std::vector<Atom>& retain) {
    if (!canInspect(api) || !game.ready()) return {};
    const bool pc=game.desktop();
    auto menu = pc?"net.play5d.game.bvn.state:MenuState":"net.play5d.game.obvn.stage:MenuStage";
    auto battle = pc?"net.play5d.game.bvn.state:GameState":"net.play5d.game.obvn.stage:GameStage";
    auto selector = pc?"net.play5d.game.bvn.state:SelectFighterStage":"net.play5d.game.obvn.stage:SelectFighterStage";
    auto loading = pc?"net.play5d.game.bvn.state:GameLoadingState":"net.play5d.game.obvn.stage:LoadingStage";
    auto current = game.scene();
    auto safeScreen = [&] {
        return isClass(current, menu) ||
               isClass(current, selector) ||
               isClass(current, pc?"net.play5d.game.bvn.state:HowToPlayState":"net.play5d.game.obvn.stage:HowToPlayStage");
    };
    if (as3rt_tag_of(current)==7)
        trackStage(api,isClass(current,battle),isClass(current,loading),
                   scene_!=current);
    if (scene_ != current) {
        // The direct tester button can bypass MenuStage.showBtns. A
        // normal menu choice already removes its title render callback.
        if (!pc && isClass(scene_, menu) && (isClass(current, battle) ||
            isClass(current, "net.play5d.game.obvn.stage:LoadingStage")))
            leftTitles_.push_back(scene_);
        // A cancelled fighter selection bypasses GameStage completely. Give
        // the selector's callbacks the same grace period as a completed game.
        const bool cancelled = isClass(scene_, selector) && isClass(current, menu);
        scene_ = current;
        if (isClass(current, battle)) {
            battle_ = true;
            collectAt_ = -1;
        } else if ((battle_ || cancelled) && collectAt_ < 0 && safeScreen()) {
            // Allow pending UI tweens and the old loading screen to release
            // their callbacks. Anything still referenced survives this pass.
            collectAt_ = api.tickCount + 75;
        }
    }
    if (battle_ && (trial_ || retiring() || api.display().frameCount_>=nextClockSample_) && isClass(current,battle)) {
        auto roots=retain;
        roots.push_back(game.document());
        roots.push_back(game.manager_);
        roots.push_back(game.lastCatalogGrid_);
        roots.push_back(current);
        return checkPlayback(api,roots);
    }
    trial_.reset();
    retired_.clear();
    pages_.clear();
    // Fast confirmation can leave the title before the delay elapses.
    // Never run late work during loading, a new battle, or its pause menu.
    if (collectAt_ < 0 || api.tickCount < collectAt_ || !safeScreen()) return {};
    // FighterTester can leave a title before its delayed setup callback.
    // The callback can still register render() after destory(), so wait
    // until this safe screen to unregister the destroyed title's no-op.
    auto render = as3rt_domain_get_definition(0, "net.play5d.game.obvn.ctrler:GameRender");
    for (auto previous : leftTitles_) {
        if (!render || !as3rt_to_bool(as3rt_get_prop(previous, "_destroyed"))) continue;
        auto callback = as3rt_get_prop(previous, "render");
        if (as3rt_tag_of(callback) == 8) as3rt_call_method(render, "remove", {callback});
        if (as3rt_exception_pending()) return {};
    }
    leftTitles_.clear();
    forgetClosedDialogs(api.display());
    auto roots = retain;
    roots.push_back(game.document());
    roots.push_back(game.manager_);
    roots.push_back(current);
    Stats report = collect(api, roots);
    if (report.ran) {
        api.releaseUnusedPreparations();
        collectAt_ = -1;
        battle_ = false;
    }
    return report;
}
} // namespace bvn
