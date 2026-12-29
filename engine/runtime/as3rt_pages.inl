// Included after the runtime tables and root tracer. Trimming never reuses
// an AS3 handle, relocates a live entry, or walks through script getters.
static size_t pruneMethodCache(Runtime& rt,const std::vector<uint8_t>& marked) {
    size_t removed=0;
    rt.recentBound.fill({});
    for (auto owner=rt.boundCache.begin();owner!=rt.boundCache.end();) {
        auto& entries=owner->second;
        for (auto i=entries.begin();i!=entries.end();) {
            auto h=payload(i->second);
            if (h<marked.size() && marked[h]) { ++i; continue; }
            i=entries.erase(i);
            ++removed;
        }
        if (entries.empty()) owner=rt.boundCache.erase(owner);
        else ++owner;
    }
    return removed;
}

void StoragePages::identify(const StorageTrace& trace) {
    clear();
    auto& rt=RT();
    if (!as3rt_can_collect() || rt.objects.trial || trace.scanned!=trace.queue.size() ||
        trace.objects.size()!=rt.objects.size() || trace.arrays.size()!=rt.arrays.size() ||
        trace.functions.size()!=rt.funcs.size()) return;
    owner=&rt;
    // Nothing may recreate a dead method closure through an identity cache
    // between marking and retirement. An AS3 reference marks the closure,
    // receiver, target and captured data, so its identity is preserved.
    pruneMethodCache(rt,trace.functions);
    static constexpr uint8_t zero[handlePageSize]{};
    auto find=[](const auto& marks,const auto& table,auto& out) {
        for (size_t h=0;h+handlePageSize<=marks.size();h+=handlePageSize)
            if (table.resident(h) && !std::memcmp(marks.data()+h,zero,handlePageSize))
                out.push_back(h);
    };
    find(trace.objects,rt.objects,objects);
    find(trace.arrays,rt.arrays,arrays);
    find(trace.functions,rt.funcs,functions);
}

size_t StoragePages::release(size_t maxPages) {
    auto& rt=RT();
    if (owner!=&rt || !as3rt_can_collect() || rt.objects.trial) return 0;
    size_t released=0;
    auto step=[&](auto& pages,auto drop) {
        while (maxPages && !pages.empty()) {
            const size_t first=pages.back();
            pages.pop_back();
            --maxPages;
            released+=drop(first);
        }
    };
    step(arrays,[&](size_t first) {
        if (first+handlePageSize>rt.arrays.size() || !rt.arrays.resident(first)) return false;
        for (size_t h=first;h<first+handlePageSize;++h) {
            if (!rt.arrayFields.empty()) rt.arrayFields.erase(h);
            if (!rt.arrayWindows.empty()) rt.arrayWindows.erase(h);
        }
        rt.arrays.releasePage(first);
        rt.vectorData.releasePage(first);
        return true;
    });
    step(functions,[&](size_t first) {
        if (first+handlePageSize>rt.funcs.size() || !rt.funcs.resident(first)) return false;
        for (size_t h=first;h<first+handlePageSize;++h) {
            const auto& fn=rt.funcs[h];
            // Native calls and uncaptured method descriptors may also
            // be owned by host dispatch tables.
            if (fn.kind!=2 && (fn.kind!=1 || fn.scopeEnv.empty())) return false;
        }
        if (!rt.functionFields.empty())
            for (size_t h=first;h<first+handlePageSize;++h) rt.functionFields.erase(h);
        rt.funcs.releasePage(first);
        return true;
    });
    step(objects,[&](size_t first) {
        if (first+handlePageSize>rt.objects.size() || !rt.objects.resident(first)) return false;
        for (size_t h=first;h<first+handlePageSize;++h)
            if (rt.native[h].fn || rt.propHooks.count(h) || rt.classHandles.count(h)) return false;
        for (size_t h=first;h<first+handlePageSize;++h) {
            if (rt.hostData.count(h)) rt.hostData.erase(h);
            if (rt.slotNames.count(h)) rt.slotNames.erase(h);
            if (!rt.delegates.empty()) rt.delegates.erase(h);
            if (!rt.dictionaryKeys.empty()) rt.dictionaryKeys.erase(h);
            if (!rt.weakDictionaries.empty()) rt.weakDictionaries.erase(h);
        }
        rt.objects.releasePage(first);
        rt.methods.releasePage(first);
        rt.native.releasePage(first);
        rt.slotArrays.releasePage(first);
        rt.objClass.releasePage(first);
        rt.objClassAtom.releasePage(first);
        rt.binding.releasePage(first);
        return true;
    });
    return released;
}
