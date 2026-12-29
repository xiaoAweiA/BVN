#pragma once
#include <cstdint>
#include <cstddef>
#include <string>
#include <functional>
#include <vector>
#include <array>
#include "as3_value.hpp"

namespace bvn {

// The host contributes its own strong roots and edges (display lists,
// asynchronous work and retained native values) between these calls.
bool as3rt_can_collect();
void as3rt_append_roots(std::vector<uint64_t>& out,
                        const std::function<bool(uint64_t, void*, const char*)>& owned);
void as3rt_append_references(uint64_t atom, std::vector<uint64_t>& out);

// Shared VM worklist. The host supplies its roots and native edges.
struct StorageTrace {
    std::vector<uint8_t> objects,arrays,functions;
    std::vector<uint64_t> queue;
    size_t scanned=0;
    // A collision only repeats a table walk. Reuse is exact, bounded,
    // and limited to the current synchronous slice.
    std::array<const void*,512> seenMethods{};
    bool visitMethods(const void* ptr) {
        auto& entry=seenMethods[(reinterpret_cast<uintptr_t>(ptr)>>4) % seenMethods.size()];
        if (entry==ptr) return false;
        entry=ptr;
        return true;
    }
    StorageTrace();
    ~StorageTrace();
    StorageTrace(const StorageTrace&)=delete;
    StorageTrace& operator=(const StorageTrace&)=delete;
    // A trial may extend over several frame boundaries. Every potentially
    // mutated marked record is revisited before any clock decision.
    bool start();
    bool step(size_t budget);
    void finish();
    void touched(int kind,size_t h) {
        auto& bits=kind==8 ? functions : kind==9 ? arrays : objects;
        if (h>=bits.size() || bits[h]!=1) return;
        bits[h]=2;
        dirty.push_back(as3rt_pack(kind,h));
    }
    void push(uint64_t atom) {
        auto h=as3rt_payload(atom);
        auto mark=[&](auto& bits) {
            if (h>=bits.size() || bits[h]) return;
            bits[h]=1;
            queue.push_back(atom);
        };
        switch (as3rt_tag_of(atom)) {
        case 7: case 10: mark(objects); break;
        case 8: mark(functions); break;
        case 9: mark(arrays); break;
        }
    }
    bool markedObject(uint64_t h) const { return h<objects.size() && objects[h]; }
    void follow(bool includeWeakKeys,size_t end=SIZE_MAX);
    size_t revised() const { return dirty.size(); }
private:
    void* runtime=nullptr;
    std::vector<uint64_t> dirty;
    void grow();
    void detach();
};


// A conservative playback collection drops only whole pages that are
// unreachable, including through weak dictionaries. Handles stay monotonic.
// Host clients must supply all their roots and detach dead native bindings
// before draining the page list at an idle frame boundary.
struct StoragePages {
    bool empty() const { return objects.empty() && arrays.empty() && functions.empty(); }
    void clear() { objects.clear(); arrays.clear(); functions.clear(); }
    void identify(const StorageTrace& trace);
    size_t release(size_t maxPages);
private:
    std::vector<size_t> objects, arrays, functions;
    const void* owner=nullptr;
};

// A diagnostic for frame boundaries. Samples only newly issued handles,
// without traversing AS3 properties, invoking callbacks or keeping objects alive.
struct ObjectSample {
    std::string className;
    size_t instances=0, withSlots=0, slotBytes=0, dynamicFields=0, nativeBindings=0;
};
std::vector<ObjectSample> as3rt_sample_objects(size_t first);

struct StorageRelease {
    uint64_t objects=0, arrays=0, closures=0, boundEntries=0;
    // Capacity of vector buffers only. Does not estimate hash node sizes.
    uint64_t vectorBytes=0;
};
StorageRelease as3rt_release_storage(const std::vector<uint8_t>& objects,
                                     const std::vector<uint8_t>& arrays,
                                     const std::vector<uint8_t>& functions);

} // namespace bvn
