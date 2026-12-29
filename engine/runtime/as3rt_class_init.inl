// Included in Runtime. Raw class atoms exist at link time so that metadata,
// superclasses, symbol IDs and type checks can be resolved without running
// application code. Script lookup is a separate operation.
struct LazyScript {
    enum Phase : uint8_t { Pending, Running, Complete, Failed };
    uint64_t initializer=0,global=0;
    Phase phase=Pending;
};
struct DeferredClass {
    std::shared_ptr<LazyScript> script;
    uint64_t initializer=0;
    LazyScript::Phase phase=LazyScript::Pending;
};
std::unordered_map<uint64_t,DeferredClass> deferred;
std::vector<uint8_t> classPending;
uint64_t definingClass=0;

void deferScript(uint64_t init,uint64_t global,
                 const std::vector<std::pair<uint64_t,uint64_t>>& definitions) {
    auto script=std::make_shared<LazyScript>();
    script->initializer=init;
    script->global=global;
    for (const auto& [cls,cinit]:definitions) {
        if (tag_of(cls)!=10 || payload(cls)>=objects.size()) continue;
        if (classPending.size()<=payload(cls)) classPending.resize(payload(cls)+1);
        classPending[payload(cls)]=1;
        deferred[cls]={script,cinit};
    }
}
bool awaiting(uint64_t cls) const {
    return tag_of(cls)==10 && payload(cls)<classPending.size() && classPending[payload(cls)];
}
// Called by newclass, at the point chosen by the actual ABC script. Only
// publish the class after its static initializer returns. A failed initializer
// leaves a null slot and does not run again on subsequent accesses.
uint64_t initializeClass(uint64_t cls) {
    if (!awaiting(cls)) return cls;
    auto& entry=deferred.at(cls);
    if (entry.phase!=LazyScript::Pending || hasThrown) return pack(4,0);
    ListenerProbe::reject("class initializer");
    entry.phase=LazyScript::Running;
    auto base=superAtomOf(cls);
    if (awaiting(base) && exposeClass(base)!=base && !hasThrown)
        as3rt_raise_error("TypeError","Error #1009: Invalid superclass reference.");
    // No iterators or references to vector elements across script calls.
    const uint64_t previous=definingClass;
    definingClass=cls;
    if (!hasThrown && tag_of(entry.initializer)==8)
        callFunction(entry.initializer,cls,0,nullptr);
    definingClass=previous;
    if (hasThrown) {
        entry.phase=LazyScript::Failed;
        return pack(4,0);
    }
    classPending[payload(cls)]=0;
    deferred.erase(cls);
    return cls;
}
uint64_t exposeClass(uint64_t cls) {
    if (!awaiting(cls)) return cls;
    return activateClass(cls);
}
uint64_t activateClass(uint64_t cls) {
    if (hasThrown) return pack(4,0);
    const auto& entry=deferred.at(cls);
    // Static methods can refer to their own class from local0. Another
    // initializer re-entering this definition sees an unpublished null.
    if (entry.phase==LazyScript::Running && definingClass==cls) return cls;
    if (entry.phase!=LazyScript::Pending) return pack(4,0);
    auto script=entry.script;
    if (script->phase==LazyScript::Running || script->phase==LazyScript::Failed)
        return pack(4,0);
    if (script->phase==LazyScript::Pending) {
        ListenerProbe::reject("script initializer");
        script->phase=LazyScript::Running;
        if (tag_of(script->initializer)==8)
            callFunction(script->initializer,script->global,0,nullptr);
        script->phase=hasThrown ? LazyScript::Failed : LazyScript::Complete;
        if (hasThrown) return pack(4,0);
    }
    // Compatibility with older compiled objects that omitted newclass for
    // empty scripts. A real newclass has already removed its pending entry.
    return initializeClass(cls);
}
void appendInitializerRoots(std::vector<uint64_t>& out) const {
    for (const auto& [cls,entry]:deferred) {
        out.push_back(cls);
        out.push_back(entry.initializer);
        out.push_back(entry.script->global);
        out.push_back(entry.script->initializer);
    }
}
