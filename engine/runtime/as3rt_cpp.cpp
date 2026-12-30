// BVN 原生 AS3 运行时（C++）+ AOT 目标文件加载器。
//
// 与 Python 原型 compiler/avm2/as3rt.py 同构的 tagged value 语义：
//   NaN boxing：0=double 原始位, 1=int32, 2=uint32, 3=bool, 4=null, 5=undefined,
//               6=string, 7=object, 8=function, 9=array, 10=class
// 编译期由 llvm_codegen.py 生成的机器码直接调用本文件导出的 bvnrt_* C 函数。
//
// AOT 加载：llvmlite 0.50 在 Windows 上 emit_object() 产出的是 ELF64 可重定位对象
// （triple 显示 x86_64-pc-windows-msvc-elf）。本加载器解析 ELF 节/符号/重定位
// （R_X86_64_64 / PC32 / GOTOFF64 / GOTPC64 / PC64 / PLT32 / GOTPCRELX），映射到 RW -> RX 内存并按
// 符号表重定位到本运行时的 bvnrt_* 函数或对象内部节。这等同于进程内 AOT 模块加载，
// 不依赖 MCJIT / llvmlite 运行时，也没有 Python 热路径。
#define NOMINMAX
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <chrono>
#include <charconv>
#include <array>
#include <bitset>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <memory>
#include <memory_resource>
#include <type_traits>
#include <algorithm>

#include "bvn/as3rt.hpp"
#include "bvn/domain_memory.hpp"
#include "bvn/as3_unicode.hpp"
#include "as3_math.hpp"
#include "bvn/as3_reflection.hpp"
#include "bvn/as3rt_storage.hpp"

namespace bvn {
namespace {

// ---- 值编码 ---------------------------------------------------------------
inline uint64_t pack(int tag, uint64_t p) { return as3rt_pack(tag, p); }
inline int tag_of(uint64_t v) { return as3rt_tag_of(v); }

using unicode::utf16Units;
using unicode::stringBytes;
inline uint64_t payload(uint64_t v) { return as3rt_payload(v); }
// pushwith changes how a scope is searched, not the object itself. Preserve
// this in a scope-only quiet NaN prefix through newfunction and outer scopes.
// Numbers are never tagged, including -0 and canonical NaN.
inline bool isWithScope(uint64_t v) { return (v >> 48)==0x7ffa; }
inline uint64_t scopeValue(uint64_t v) {
    return isWithScope(v) ? v ^ 0x0003000000000000ull : v;
}
inline uint64_t from_double(double d) { return as3rt_double(d); }
inline double to_double_bits(uint64_t v) { double d; memcpy(&d, &v, 8); return d; }

// ---- ApplicationDomain：独立全局对象与类表；可委托父域查找 ----
static DomainBytes domainBytes = nullptr;
struct Domain {
    uint64_t memory = 0;
    std::vector<uint8_t> scratch;
    // The same local class name may occur in several DoABC scripts.
    std::unordered_map<uint64_t,std::vector<std::string>> scriptClasses;
    int id = 0;
    int parent = -1;
    bool builtinsCopied = false;
    bool initialized = false;
    std::unordered_map<std::string, MissingClassResolver> missingClasses;
    struct MethodAlias { uint64_t host; std::string from, to; };
    std::vector<MethodAlias> methodAliases;
    std::vector<std::pair<uint64_t,int>> wildcardFields;
    uint64_t globalAtom = 0;
    std::unordered_map<std::string, uint64_t> classes;   // class QName -> class atom
    std::unordered_map<uint64_t,uint64_t> indexedClasses;
    std::unordered_map<std::string, uint64_t> resolvedNames;
    uint64_t namesRevision = 0;
    std::unordered_map<std::string, uint64_t> globals;   // 脚本注入的全局绑定
    std::unordered_map<std::string, uint64_t> classMeta; // 类名 -> 不透明元数据(此处存类 atom)
};

// A single AS3 frame performs thousands of property and method lookups.
// Read process switches only once, before running any ActionScript.
static bool debugEnabled = false;
struct LookupProfile {
    static inline bool enabled=false;
    static inline std::unordered_map<std::string,unsigned> counts[14];
    static void mark(int k,const char* name) { if (enabled && name) ++counts[k][name]; }
    static void finish(int tick) {
        if (!enabled || tick%20) return;
        constexpr const char* labels[]={"link","generic","fallback","scope","global","call","read-hit","read-miss","type","dyn-class","dyn-key","getter","method","native"};
        for (int i=0;i<14;++i) {
            auto& m=counts[i];
            unsigned count=0;
            for (const auto& n:m) count+=n.second;
            std::vector<std::pair<std::string,unsigned>> rows(m.begin(),m.end());
            std::sort(rows.begin(),rows.end(),[](auto& a,auto& b){return a.second>b.second;});
            printf("[lookup] tick=%d %s=%u",tick,labels[i],count);
            for (size_t k=0;k<std::min<size_t>(12,rows.size());++k)
                printf(" %s=%u",rows[k].first.c_str(),rows[k].second);
            printf("\n");
            m.clear();
        }
    }
};
struct CallProfile {
    using Clock=std::chrono::steady_clock;
    struct Counts { double ms=0; unsigned calls=0; };
    static inline bool enabled=false;
    static inline CallProfile* parent=nullptr;
    static inline std::unordered_map<std::string,Counts> calls;
    CallProfile* previous;
    const std::string& method;
    Clock::time_point start;
    double children=0;
    explicit CallProfile(const std::string& name):method(name) {
        if (!enabled) return;
        previous=parent;
        parent=this;
        start=Clock::now();
    }
    ~CallProfile() {
        if (!enabled) return;
        parent=previous;
        double ms=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
        auto& entry=calls[method];
        entry.ms+=ms-children;
        entry.calls++;
        if (previous) previous->children+=ms;
    }
};
struct Runtime;
extern Runtime* g_rt;

// Stable, densely indexed handles. On MSVC, deque uses a separate allocation
// for every entry larger than 16 bytes. Larger fixed pages also keep growing
// one arena from relocating all live vectors during a script callback.
static constexpr size_t handlePageSize=1024;
template<class T,int watched=0> class HandleTable {
    static constexpr size_t pageSize=handlePageSize;
    std::vector<std::unique_ptr<T[]>> pages_;
    size_t used_=0;
    // Rehydrating a fully retired page is exceptional. Keep allocation
    // and the array constructor out of every indexed object access.
    __declspec(noinline) T& restore(size_t i) {
        auto& page=pages_[i/pageSize];
        page=std::make_unique<T[]>(pageSize);
        return page[i%pageSize];
    }
public:
    size_t size() const { return used_; }
    bool empty() const { return !used_; }
    StorageTrace* trial=nullptr;
    T& operator[](size_t i) {
        // A mutable reference can subsequently be written through any of
        // the VM's fast paths, including swap or an in-place array update.
        if constexpr(watched) if (trial) trial->touched(watched,i);
        auto* page=pages_[i/pageSize].get();
        return page ? page[i%pageSize] : restore(i);
    }
    const T& operator[](size_t i) const {
        const auto& page=pages_[i/pageSize];
        if (page) return page[i%pageSize];
        static const T emptyValue{};
        return emptyValue;
    }
    bool resident(size_t h) const { return bool(pages_[h/pageSize]); }
    void releasePage(size_t first) { pages_[first/pageSize].reset(); }
    void emplace_back() {
        if (used_%pageSize==0) pages_.push_back(std::make_unique<T[]>(pageSize));
        ++used_;
    }
    template<class... Args> void emplace_back(Args&&... args) {
        emplace_back();
        (*this)[used_-1]=T(std::forward<Args>(args)...);
    }
    template<class U> void push_back(U&& value) {
        emplace_back();
        (*this)[used_-1]=std::forward<U>(value);
    }
};

// Class spellings are immutable and shared in one VM. An object's actual
// class, including its application domain, stays in the separate atom table.
// unordered_set retains references across rehashes. Redirecting or releasing
// one instance never mutates a name observed by a getter or another instance.
class ClassNames {
    HandleTable<const std::string*> refs_;
    std::unordered_set<std::string> names_;
    const std::string* const dictionary_=&*names_.emplace("Dictionary").first;
    std::array<const std::string*,64> recent_{};
    const std::string empty_;
    const std::string* intern(const std::string& name) {
        if (name.empty()) return &empty_;
        const auto key=(name.size() ^ uint8_t(name.front()) ^ (uint8_t(name.back())<<2)) & 63;
        auto& last=recent_[key];
        if (last && *last==name) return last;
        auto it=names_.find(name);
        if (it==names_.end()) it=names_.insert(name).first;
        return last=&*it;
    }
public:
    size_t size() const { return refs_.size(); }
    const std::string& operator[](size_t h) const {
        auto* name=refs_[h];
        return name ? *name : empty_;
    }
    void releasePage(size_t first) { refs_.releasePage(first); }
    bool isDictionary(size_t h) const { return h<refs_.size() && refs_[h]==dictionary_; }
    void push_back(const std::string& name) { refs_.push_back(intern(name)); }
    void set(size_t h,const std::string& name) { refs_[h]=intern(name); }
    void clear(size_t h) { refs_[h]=&empty_; }
};

// Most object handles have no per-instance hooks, aliases or accessors.
// An upper bound skips objects created after the last registration. A
// bounded bitmap handles sparse registrations further down the table.
// A set bit always requires a full lookup, even after owner removal.
template<class T> class OwnerMembers {
    using Fields=std::unordered_map<std::string,T>;
    std::unordered_map<uint64_t,Fields> owners_;
    uint64_t highest_=0;
    std::bitset<8192> seen_;
    bool possible(uint64_t owner) const {
        return owner<=highest_ && seen_[owner % seen_.size()];
    }
public:
    Fields& operator[](uint64_t owner) {
        highest_=std::max(highest_,owner);
        seen_[owner % seen_.size()]=true;
        return owners_[owner];
    }
    // Other handles can share this bit. Never clear it on erase.
    void erase(uint64_t owner) { owners_.erase(owner); }
    size_t count(uint64_t owner) const { return possible(owner) ? owners_.count(owner) : 0; }
    auto find(uint64_t owner) const { return possible(owner) ? owners_.find(owner) : owners_.end(); }
    auto begin() const { return owners_.begin(); }
    auto end() const { return owners_.end(); }
};

// Each instance owns its vector, including activation records retained by
// closures. The VM is single-threaded. Pool short, frequently repeated
// allocations in this VM only. Large vectors still go to the upstream heap.
// Destruction order matters: pages release their vectors before the pool.
class SlotTable {
    using Slots=std::pmr::vector<uint64_t>;
    static constexpr size_t pageSize=handlePageSize;
    std::pmr::unsynchronized_pool_resource pool_{std::pmr::pool_options{256,512}};
    // A live page keeps its full width. Growing this directory
    // moves the vector descriptors, not the Slots observed by a callback.
    // Use a flat directory so indexed reads need only one page lookup.
    using Page=std::pmr::vector<Slots>;
    static_assert(std::is_nothrow_move_constructible_v<Page>);
    std::vector<Page> pages_;
    size_t used_=0;
public:
    size_t size() const { return used_; }
    StorageTrace* trial=nullptr;
    // Only callers taking a mutable reference can invalidate a mark.
    // Indexed reads never expose storage that a script can mutate.
    Slots& writable(size_t i) {
        if (trial) trial->touched(7,i);
        auto& page=pages_[i/pageSize];
        if (page.empty()) page.resize(pageSize);
        return page[i%pageSize];
    }
    const Slots* find(size_t i) const {
        const auto& page=pages_[i/pageSize];
        return page.empty() ? nullptr : &page[i%pageSize];
    }
    const Slots& operator[](size_t i) const {
        if (auto* slots=find(i)) return *slots;
        static const Slots emptySlots;
        return emptySlots;
    }
    void releasePage(size_t first) { Page(&pool_).swap(pages_[first/pageSize]); }
    void emplace_back() {
        if (used_%pageSize==0) {
            // polymorphic_allocator passes the page resource to each Slots.
            pages_.emplace_back(&pool_);
            pages_.back().resize(pageSize);
        }
        ++used_;
    }
};

// An AS3 slot-only instance needs no dynamic hash tables. Share immutable
// native layouts until a script or host adds a per-object member.
class Members {
    using Map=std::unordered_map<std::string,uint64_t>;
    // Enumeration flags follow the lifetime and copy-on-write rules of
    // the properties themselves. Ordinary reads and GC see every value.
    using Names=std::unordered_set<std::string>;
    // A hint points at the cell, never at its current value. A mutation
    // of the key set or a copy-on-write detachment invalidates both hits
    // and misses. AS3 member tables are used on the VM thread only.
    static inline uint64_t nextShape=0;
    struct Storage {
        mutable uint64_t shape=0;
        Map values;
        std::unique_ptr<Names> hidden;
        Storage()=default;
        Storage(const Storage& src):values(src.values) {
            if (src.hidden) hidden=std::make_unique<Names>(*src.hidden);
        }
    };
    std::shared_ptr<Storage> map_;
    static inline const Map empty_{};
    Storage& writable() {
        if (!map_) map_=std::make_shared<Storage>();
        else if (map_.use_count()!=1) map_=std::make_shared<Storage>(*map_);
        return *map_;
    }
public:
    const Map& view() const { return map_?map_->values:empty_; }
    bool empty() const { return !map_ || map_->values.empty(); }
    size_t size() const { return map_?map_->values.size():0; }
    auto begin() const { return view().begin(); }
    auto end() const { return view().end(); }
    auto find(const std::string& name) const { return map_ ? map_->values.find(name) : empty_.end(); }
    size_t count(const std::string& name) const { return map_?map_->values.count(name):0; }
    uint64_t shape() const {
        if (empty()) return 0;
        if (!map_->shape) map_->shape=++nextShape;
        return map_->shape;
    }
    struct Hint {
        uint64_t shape=0;
        const uint64_t* cell=nullptr;
    };
    const uint64_t* cached(const std::string& name,Hint& hint) const {
        if (!map_) return nullptr;
        const auto& storage=*map_;
        if (storage.shape && hint.shape==storage.shape) return hint.cell;
        if (!storage.shape) storage.shape=++nextShape;
        const auto it=storage.values.find(name);
        hint.shape=storage.shape;
        hint.cell=it==storage.values.end() ? nullptr : &it->second;
        return hint.cell;
    }
    uint64_t& operator[](const std::string& name) {
        auto& s=writable();
        auto [it,inserted]=s.values.try_emplace(name);
        if (inserted) s.shape=0;
        return it->second;
    }
    bool set(const std::string& name,uint64_t value) {
        auto& s=writable();
        bool inserted=s.values.insert_or_assign(name,value).second;
        if (inserted) s.shape=0;
        return inserted;
    }
    bool hasHidden() const { return map_ && map_->hidden; }
    bool hidden(const std::string& name) const { return hasHidden() && map_->hidden->count(name); }
    void setEnumerable(const std::string& name,bool value) {
        if (!count(name) || hidden(name)==!value) return;
        auto& flags=writable().hidden;
        if (value) {
            flags->erase(name);
            if (flags->empty()) flags.reset();
        } else {
            if (!flags) flags=std::make_unique<Names>();
            flags->insert(name);
        }
    }
    void erase(const std::string& name) {
        if (!map_) return;
        if (hasHidden()) setEnumerable(name,true);
        auto& s=writable();
        if (s.values.erase(name)) s.shape=0;
    }
};
// A listener is observable unless all executed operations are deterministic
// reads. This proof lives for one synchronous invocation, never across ticks.
// Invalidating at the import boundary also covers setters in nested AOT calls.
struct ListenerProbe {
    static inline bool active=false;
    static inline bool enabled=true;
    static inline bool trace=false;
    static inline unsigned diagnostics=0;
    static inline void reject(const char* op) {
        if (!active) return;
        active=false;
        if (trace && diagnostics++<24) fprintf(stderr,"[observer] rejected %s\n",op);
    }
};

// Handles never change identity or get recycled. After a collection, walk
// only its survivors and the tail allocated since then. Retired handles
// retain a valid (empty) table entry but own no dynamic payload.
struct StorageRange {
    size_t through=0;
    std::vector<uint32_t> live;
    template<class Release>
    void sweep(const std::vector<uint8_t>& marked,Release release) {
        size_t n=0;
        for (auto id:live) {
            if (marked[id]) live[n++]=id;
            else release(id);
        }
        live.resize(n);
        for (size_t i=through;i<marked.size();++i) {
            if (marked[i]) live.push_back(uint32_t(i));
            else release(i);
        }
        through=marked.size();
    }
};

struct Runtime {
    StorageRange objectStorage,arrayStorage,functionStorage;
    ~Runtime() { if (g_rt == this) g_rt = nullptr; }
    // Stable storage keeps references valid when a getter enters AS3 again.
    // Reuse labels and literals without copying them into a second string.
    std::deque<std::string> strings;
    std::unordered_map<std::string_view, uint64_t> shortStrings;
    std::unordered_map<uint64_t,std::u16string> indexedStrings;
    // Repeated errors still have distinct object identities. Only the
    // initial primitive fields may share a Members table until a write.
    struct ErrorFields {
        uint64_t message=0,name=0;
        Members fields;
    } lastError;

    // Spawning a hit effect must not relocate every existing object and
    // method table. Keep handles indexable and references stable across calls.
    HandleTable<Members,7> objects;
    OwnerMembers<uint64_t> hostData;
    struct NativeBinding {
        void* context=nullptr;
        NativeFields fn=nullptr;
        StableFieldRead stable=nullptr,stableMiss=nullptr;
        bool read(std::string_view name,uint64_t& result) const {
            if (!fn) return false;
            if (ListenerProbe::active && !stable) ListenerProbe::reject("native fields");
            const bool handled=fn(context,name,result,false);
            if (handled && ListenerProbe::active && (!stable || !stable(name)))
                ListenerProbe::reject("computed field");
            return handled;
        }
    };
    HandleTable<NativeBinding> native;
    // Most high-water object handles have never had a native binding.
    std::vector<uint32_t> nativeCandidates;
    std::vector<bool> nativeListed;
    ClassNames objClass;
    HandleTable<Members,7> methods;
    HandleTable<std::vector<uint64_t>,9> arrays;
#include "as3rt_vectors.inl"
    // A missing index reads as undefined, but is absent for "in",
    // hasOwnProperty and enumeration. Keep the marker internal to arrays.
    static uint64_t arrayHole() { return pack(5,1); }
    static uint64_t arrayValue(uint64_t atom) { return atom==arrayHole()?pack(5,0):atom; }
    // Arrays are dense in the common case. Allocate named dynamic fields
    // only when one is assigned, e.g. RegExp.exec()'s "input" and "index".
    using ArrayFields=std::unordered_map<std::string,uint64_t>;
    std::unordered_map<size_t,Members> arrayFields;
    static bool arrayIndex(std::string_view name,size_t& index) {
        if (name.empty() || (name.size()>1 && name[0]=='0')) return false;
        auto end=name.data()+name.size();
        auto r=std::from_chars(name.data(),end,index);
        return r.ec==std::errc{} && r.ptr==end && index<0xffffffffu;
    }
    const ArrayFields& namedEntries(size_t h) const {
        static const ArrayFields empty;
        auto it=arrayFields.find(h);
        return it==arrayFields.end()?empty:it->second.view();
    }
    const ArrayFields::value_type* namedEntryAt(size_t h,size_t index) const {
        const auto& entries=namedEntries(h);
        if (index>=entries.size()) return nullptr;
        return &*std::next(entries.begin(),index);
    }
#include "as3rt_array_windows.inl"
    bool resizeArray(size_t h,size_t count) {
        if (count<=256u*1024*1024/sizeof(uint64_t)) {
            try {
                const auto& info=vectorData[h];
                if (info.fixed) { vectorError(1126); return false; }
                arrays[h].resize(count,info.type ? info.type->initial : arrayHole());
                return true;
            } catch (const std::bad_alloc&) {}
        }
        as3rt_raise_error("MemoryError","Array exceeds the native allocation limit");
        return false;
    }
    void writeArrayIndex(size_t h,size_t index,uint64_t value) {
        if (auto* type=vectorData[h].type) {
            if (index>arrays[h].size() || (index==arrays[h].size() && vectorData[h].fixed)) {
                vectorError(1125);
                return;
            }
            value=vectorValue(*type,value);
            if (hasThrown) return;
            if (index>arrays[h].size()) { vectorError(1125); return; }
        }
        if (!vectorData[h].type) arrayPut(h,index,value);
        else if (index<arrays[h].size() || resizeArray(h,index+1)) arrays[h][index]=value;
    }
    void writeArrayField(size_t h,const std::string& name,uint64_t value) {
        size_t index;
        if (vectorData[h].type && name=="fixed") { vectorData[h].fixed=asBool(value); return; }
        if (name=="length") {
            if (vectorData[h].type) { resizeArray(h,uint32_t(asInt(value))); return; }
            double n=asNumber(value);
            if (!(n>=0 && n<=4294967295. && n==std::floor(n)))
                as3rt_raise_error("RangeError","Error #1005: Invalid array length");
            else setArrayLength(h,size_t(n));
        } else if (arrayIndex(name,index)) writeArrayIndex(h,index,value);
        else if (vectorData[h].type) vectorError(vectorIndexName(name) ? 1125 : 1056);
        else {
            if (!prototypeOwners.empty() && prototypeOwners.count(pack(9,h))) prototypeFields.insert(name);
            if (arrays.trial) arrays.trial->touched(9,h);
            arrayFields[h][name]=value;
        }
    }
    uint64_t deleteArrayField(size_t h,const std::string& name) {
        if (name=="length" || (vectorData[h].type && name=="fixed")) return pack(3,0);
        size_t i;
        if (arrayIndex(name,i)) {
            if (!vectorData[h].type) deleteArrayIndex(h,i);
            return pack(3,1);
        }
        auto it=arrayFields.find(h);
        if (it!=arrayFields.end()) {
            it->second.erase(name);
            if (it->second.empty()) arrayFields.erase(it);
        }
        return pack(3,1);
    }
    size_t nextArrayIndex(size_t h,size_t i) const {
        const auto& items=arrays[h];
        while (i<items.size() && items[i]==arrayHole()) ++i;
        if (i<items.size()) return i+1;
        auto fields=arrayFields.find(h);
        if (fields==arrayFields.end()) return 0;
        const auto& named=fields->second;
        auto offset=i-items.size();
        if (offset>=named.size()) return 0;
        if (!named.hasHidden()) return i+1;
        for (auto it=std::next(named.begin(),offset);it!=named.end();++it,++i)
            if (!named.hidden(it->first)) return i+1;
        return 0;
    }
    uint64_t builtinArray=0,builtinDate=0,builtinRegExp=0,builtinFunction=0,builtinClass=0;
    std::array<uint64_t,6> scalarClasses{};
    uint64_t builtinRect=0,builtinPoint=0;
    using NativePtr = uint64_t (*)(uint64_t, int, uint64_t*);
    using FunctionName=std::shared_ptr<const std::string>;
    static FunctionName functionName(std::string_view name) {
        return name.empty() ? FunctionName{} : std::make_shared<const std::string>(name);
    }
    const FunctionName boundName=functionName("bound");
    struct ClosureSymbol { FunctionName name; uint64_t addr; };
    // Only resolved symbols are retained, at most one per linked AOT symbol.
    // The map values own their keys and live closures retain the same immutable
    // names independently of image unloading and other closures' lifetimes.
    std::unordered_map<std::string_view,ClosureSymbol> closureSymbols;
    struct Func {
        // kind 0: host (self, argc, argv)->value ; 1: AOT (self, scope, argc, argv) ; 2: bound(receiver, target)
        // Keep the AOT call metadata together. Ordinary dispatch does not
        // need to load a host callback, a bound receiver or a debug name.
        int kind = 0;
        int domain = 0;
        uint64_t aotAddr = 0;
        int minimumArgs=0, maximumArgs=-1;
        bool pureRead=false;
        bool argumentsMethod=false, argumentsClosure=false;
        bool exportedMethod=false;
        SlotRead read;
        NativePtr direct=nullptr;
        std::vector<uint64_t> scopeEnv;
        uint64_t recv = 0, targetAtom = 0;
        std::unique_ptr<HostFn> host;
        FunctionName name;
        const std::string& label() const {
            static const std::string empty;
            return name ? *name : empty;
        }
    };
    // Calling an AS3 function may register new callbacks. Keep existing entries
    // stable so dispatch need not copy the function and captured scope each time.
    HandleTable<Func,8> funcs;
    uint64_t activeAot=0;
    bool legacyAir=true;
    int airMajor=0;
    struct FrameInfo {
        int swfVersion=0;
        std::string name;
    };
    std::unordered_map<uint64_t,FrameInfo> frameInfo;
    std::unordered_map<uint64_t,std::shared_ptr<const std::vector<std::string>>> methodScopes;
    std::unordered_map<NativePtr, std::unordered_map<std::string, uint64_t>> nativeMethods;
    std::unordered_map<std::string, uint64_t> globalProps;
    uint64_t globalAtom = 0;
    std::vector<Domain> domains;
    int systemDomain=-1;
    std::vector<int> domainStack; // 当前执行域栈（函数调用时压入所属域）
    OwnerMembers<std::function<uint64_t(uint64_t)>> propHooks;
    std::unordered_map<uint64_t, std::unordered_map<uint64_t, uint64_t>> boundCache; // recv -> (method atom -> bound atom)
    // Cache the closure identity, never a method lookup. A later override
    // produces a different target atom even for the same receiver.
    struct Bound { uint64_t receiver=0, target=0, closure=0; };
    std::array<Bound,512> recentBound{};
    struct DictionaryName { uint64_t atom=0; std::string name; Members::Hint location; };
    std::array<DictionaryName,512> dictionaryNames{};
    // Keep the AIR enumeration atom independently of the encoded lookup
    // key. Identity keys must remain objects for weak-key accounting.
    // Iterators hold a 1-based slot in a local. Deletion must not shift
    // later keys, including when a nested loop visits the same dictionary.
    struct DictionaryKeys {
        std::unordered_map<std::string,size_t> slots;
        std::vector<uint64_t> keys;
        std::vector<size_t> free;
        void add(const std::string& name,uint64_t key) {
            size_t i=keys.size();
            if (free.empty()) keys.push_back(key);
            else { i=free.back(); free.pop_back(); keys[i]=key; }
            slots.emplace(name,i);
        }
        void erase(const std::string& name) {
            auto it=slots.find(name);
            if (it==slots.end()) return;
            keys[it->second]=pack(15,0);
            free.push_back(it->second);
            slots.erase(it);
        }
        size_t next(size_t previous) const {
            for (size_t i=previous;i<keys.size();++i)
                if (tag_of(keys[i])!=15) return i+1;
            return 0;
        }
        uint64_t at(size_t index) const {
            return index && index<=keys.size() && tag_of(keys[index-1])!=15 ?
                keys[index-1] : pack(5,0);
        }
    };
    std::unordered_map<uint64_t,DictionaryKeys> dictionaryKeys;
    std::unordered_set<uint64_t> weakDictionaries;
    std::unordered_map<std::string, uint64_t> classes;
    // ---- 类/槽/接口布局 ----
    // §八 #3/#4：类元数据必须以 class atom（类对象 handle）为身份，而不是仅按类名字符串索引。
    // 两个独立域中的同名类（不同 super/接口/slot 布局）各自拥有独立 ClassAtomMeta，is/as、
    // callsuper、slots 都沿各自 class atom 的父链解析，互不覆盖。
    struct SlotType {
        // The scalar tags match the values used by the AOT numeric fast path.
        enum : int { Number=0, Int=1, Uint=2, Boolean=3, String=6, Object=7, Reference=8 };
        int kind,domain;
        uint64_t owner;
        std::string name;
        // The field belongs to its declaring domain. Cache only a resolved
        // class, never a failed lookup or a value supplied by the script.
        mutable uint64_t cachedType=0,cachedRevision=0;
        static int classify(const std::string& type) {
            return type=="Number" ? Number : type=="int" ? Int : type=="uint" ? Uint :
                   type=="Boolean" ? Boolean : type=="String" ? String : type=="Object" ? Object : Reference;
        }
        uint64_t initial() const {
            if (kind==Number) return from_double(std::numeric_limits<double>::quiet_NaN());
            if (kind==Int || kind==Uint || kind==Boolean) return pack(kind,0);
            return pack(4,0);
        }
    };
    struct ClassAtomMeta {
        std::string name, superName;
        mutable uint64_t superAtom = 0;               // 超类 class atom 值（tag 10；可延迟解析）
        std::vector<std::string> interfaces;
        mutable std::vector<uint64_t> interfaceAtoms; // 接口 class atom 值（可含接口继承；可延迟解析）
        std::vector<std::pair<std::string, int>> slots;
        std::vector<std::string> publicVars;
        bool hasPublicVars = false;
        int instanceFlags=-1,namespaceKind=0;
        std::vector<std::pair<std::string,std::string>> nonPublic;
        std::vector<std::string> constants;
        std::unordered_map<int, SlotType> fieldTypes,staticTypes;
        std::vector<std::string> staticVars;
        std::shared_ptr<const ClassReflection> reflection;
        uint64_t controllerContract=0;
        std::unordered_map<std::string,std::pair<int,int>> wrappedSignatures;
        int maxSlot = 0;
        int domainId = 0;                             // 定义/加载该类的 ApplicationDomain
    };
    // Host classes keep their short internal name. Reflection must expose
    // flash.display::Sprite even when a child defines its own Sprite.
    std::unordered_map<uint64_t,std::string> publicNames;
    std::unordered_map<std::string,uint64_t> systemClasses,systemFunctions;
    void registerPackageName(const std::string& path,uint64_t atom) {
        if (curDomain()!=0 || tag_of(atom)!=10 ||
            (path.rfind("flash.",0)!=0 && path!="__AS3__.vec.Vector")) return;
        auto pos=path.rfind('.');
        systemClasses[path]=atom;
        publicNames[atom]=path.substr(0,pos)+"::"+path.substr(pos+1);
    }
    std::unordered_map<uint64_t, ClassAtomMeta> classAtomMeta;   // key = class handle（atom payload）
    // Linked AVM2 traits are shared by all instances of one class atom. A
    // same-named class in another ApplicationDomain has a different table.
    // Only static metadata is cached; getter *results* and slots are always live.
    struct Traits {
        int maxSlot=0;
        int xyFields=0;
        uint64_t revision=0;
        std::unordered_map<std::string,uint64_t> getters, setters, methods;
        std::unordered_map<std::string,int> slots;
        std::vector<const SlotType*> fieldTypes;
        int instanceFlags=-1;
        std::unordered_set<std::string> nonPublic,constants;
        std::vector<uint64_t> initial;
    };
    // Class traits and instance traits have different owners. Keep class
    // methods on the class object for static calls. A colliding instance
    // method needs its own entry, including overrides of a base declaration.
    struct InstanceFunctions {
        uint64_t method=0,getter=0,setter=0;
    };
    using SharedNames=std::unordered_map<std::string,InstanceFunctions>;
    std::unordered_map<uint64_t,SharedNames> staticBindings;
    std::vector<uint64_t> splitFunctions;
    InstanceFunctions instanceFunctions(uint64_t id,const std::string& name) const {
        auto stat=staticBindings.find(id);
        if (stat!=staticBindings.end()) {
            auto hidden=stat->second.find(name);
            if (hidden!=stat->second.end()) return hidden->second;
        }
        auto accessor=[&](const auto& table)->uint64_t {
            auto map=table.find(id);
            if (map==table.end()) return 0;
            auto it=map->second.find(name);
            return it==map->second.end()?0:it->second;
        };
        auto method=methods[id].find(name);
        return {method==methods[id].end()?0:method->second,accessor(getterMap),accessor(setterMap)};
    }
    uint64_t instanceMethod(uint64_t cls,const std::string& key,const std::string& tail) const {
        auto id=payload(cls);
        auto own=instanceFunctions(id,key);
        if (own.method || tail==key) return own.method;
        return instanceFunctions(id,tail).method;
    }
    void linkFunctions(Traits& out,uint64_t id) {
        auto stat=staticBindings.find(id);
        auto append=[&](auto& to,const auto& source) {
            if (stat==staticBindings.end()) {
                to.insert(source.begin(),source.end());
                return;
            }
            for (const auto& item:source)
                if (!stat->second.count(item.first)) to.insert(item);
        };
        auto gi=getterMap.find(id);
        if (gi!=getterMap.end()) append(out.getters,gi->second);
        auto si=setterMap.find(id);
        if (si!=setterMap.end()) append(out.setters,si->second);
        append(out.methods,methods[id].view());
        if (stat==staticBindings.end()) return;
        for (const auto& [key,fn]:stat->second) {
            if (fn.method) out.methods.emplace(key,fn.method);
            if (fn.getter) out.getters.emplace(key,fn.getter);
            if (fn.setter) out.setters.emplace(key,fn.setter);
        }
    }
    uint64_t traitRevision=1;
    uint64_t classRevision=1;
    uint64_t labelsGetter=0;
    uint64_t (*queryLabel)(uint64_t,const std::string&)=nullptr;
    // Closure activations of the same method have the same slot layout,
    // but each invocation owns its own values, including after it returns.
    static constexpr int activationDomain=-2;
    std::unordered_map<std::string,Traits> activationLayouts;
    std::deque<SlotType> activationTypes;
    std::unordered_map<uint64_t,Traits> linked;
    HandleTable<uint64_t> objClassAtom;
    struct Binding { uint64_t revision=0; int domain=-1; const Traits* traits=nullptr; };
    HandleTable<Binding> binding;
    // Slots live on the same stable pages as the other handle tables. An
    // empty vector needs no allocation and represents absent slot storage.
    SlotTable slotArrays;
    void initInstance(uint64_t obj,uint64_t cls) {
        bindInstance(obj,cls);
        auto id=payload(obj);
        auto traits=resolveTraits(id);
        auto& slots=slotArrays.writable(id);
        if (traits) slots.assign(traits->initial.begin(),traits->initial.end());
        else slots.clear();
    }
    uint64_t importedMethod(uint64_t h,const std::string& name) {
        // Shared class caches must never contain a caller's private imports.
        // Look up the current method every time, preserving its receiver,
        // arity, defining domain and any updated class implementation.
        int d=curDomain();
        if (d<=0 || domains[d].methodAliases.empty()) return 0;
        for (const auto& item:domains[d].methodAliases) {
            if (item.host!=objClassAtom[h] || item.from!=name) continue;
            if (objects[h].count(name) || methods[h].count(name)) return 0;
            auto t=resolveTraits(h);
            if (!t || t->slots.count(name) || t->getters.count(name) || t->setters.count(name)) return 0;
            if (auto fn=lookupMember(t->methods,item.to)) return *fn;
        }
        return 0;
    }
    uint64_t classMethod(uint64_t h,const std::string& name) {
        if (!objClassAtom[h]) return 0;
        if (auto traits=resolveTraits(h))
            if (auto target=lookupMember(traits->methods,name)) return *target;
        return importedMethod(h,name);
    }
    const Traits* resolveTraits(uint64_t h) {
        auto& ref=binding[h];
        if (ref.domain==activationDomain) return ref.traits;
        auto owner=objClassAtom[h];
        int d=owner?-1:curDomain();
        if (ref.revision==traitRevision && ref.domain==d) return ref.traits;
        auto cls=owner?owner:findClass(objClass[h]);
        ref={traitRevision,d,nullptr};
        if (!cls || tag_of(cls)!=10) return nullptr;
        auto& out=linked[cls];
        if (out.revision!=traitRevision) {
            out=Traits{};
            out.revision=traitRevision;
            for (int depth=0;cls && depth<32;++depth) {
                auto id=payload(cls);
                // Walk from the derived class to its bases. Slot ids in
                // classSlotDefaults already include the superclass offset.
                auto defaults=classSlotDefaults.find(id);
                if (defaults!=classSlotDefaults.end()) {
                    for (const auto& init:defaults->second) {
                        if (init.slot<0 || init.slot>1048576) continue;
                        auto slot=size_t(init.slot);
                        if (out.initial.size()<=slot) out.initial.resize(slot+1,pack(5,0));
                        if (out.initial[slot]==pack(5,0)) out.initial[slot]=init.value;
                    }
                }
                linkFunctions(out,id);
                auto* meta=atomMeta(cls);
                if (meta) {
                    if (!depth) out.instanceFlags=meta->instanceFlags;
                    for (const auto& field:meta->nonPublic) out.nonPublic.insert(field.first);
                    out.constants.insert(meta->constants.begin(),meta->constants.end());
                    out.slots.insert(meta->slots.begin(),meta->slots.end());
                    out.maxSlot=std::max(out.maxSlot,meta->maxSlot);
                    for (const auto& kv:meta->slots) out.maxSlot=std::max(out.maxSlot,kv.second);
                    for (const auto& [index,type]:meta->fieldTypes) {
                        if (index<0 || index>1048576) continue;
                        if (out.fieldTypes.size()<=size_t(index)) out.fieldTypes.resize(size_t(index)+1);
                        if (!out.fieldTypes[index]) out.fieldTypes[index]=&type;
                    }
                    cls=superAtomOf(cls);
                } else {
                    auto it=findClassMeta(objClass[id]);
                    if (it==classMeta.end()) break;
                    out.slots.insert(it->second.slots.begin(),it->second.slots.end());
                    cls=it->second.super.empty()?0:findClassInDomain(0,it->second.super);
                }
            }
            // Class identity and layout are both required. A new trait
            // revision rechecks the layout, including methods and accessors.
            if (owner && (owner==builtinRect || owner==builtinPoint)) {
                auto plain=[&](int i,const char* field) {
                    auto slot=out.slots.find(field);
                    return slot!=out.slots.end() && slot->second==i && size_t(i)<out.fieldTypes.size() &&
                        out.fieldTypes[i] && out.fieldTypes[i]->kind==SlotType::Number &&
                        !out.getters.count(field) && !out.setters.count(field) &&
                        !out.methods.count(field) && !out.constants.count(field);
                };
                if (plain(1,"x") && plain(2,"y")) {
                    if (owner==builtinPoint) out.xyFields=2;
                    else if (plain(3,"width") && plain(4,"height")) out.xyFields=4;
                }
            }
            if (out.maxSlot>0 && size_t(out.maxSlot)>=out.initial.size())
                out.initial.resize(size_t(out.maxSlot)+1,pack(5,0));
        }
        ref.traits=&out;
        return &out;
    }
    void bindInstance(uint64_t obj,uint64_t cls) {
        auto h=payload(obj);
        if (objClassAtom[h]!=cls) {
            objClassAtom[h]=cls;
            binding[h]={};
        }
    }
    // 旧式按名字索引的元数据（兼容宿主内建类/旧 API）；布局与继承解析已不再依赖它
    struct ClassMeta {
        std::string name, super;
        std::vector<std::string> interfaces;
        std::vector<std::pair<std::string, int>> slots;
        bool initialized = false;
    };
    std::unordered_map<std::string, ClassMeta> classMeta;
    // 按类名/父类链查 ClassMeta：先精确匹配，再按归一化包名（':' <-> '.'）匹配，最后按唯一尾名匹配。
    // 原因：AOT 模块的 super 常写 `flash.display:MovieClip`，而内建类 Meta 以裸名 `MovieClip` 注册；
    // 不解析别名时，superSlotBase/resolveTraits/slotIdFor 与继承 getter/method 沿链查找都会在
    // 第一层 super 处中断（实例槽偏移丢失、numChildren/currentFrame 等继承 getter 丢失）。
    using ClassMetaIt = std::unordered_map<std::string, ClassMeta>::const_iterator;
    using ClassMetaMulIt = std::unordered_map<std::string, ClassMeta>::iterator;
    mutable std::unordered_map<std::string, std::string> metaAliases;
    mutable size_t indexedMetaCount = 0;
    ClassMetaIt findClassMeta(const std::string& nm) const {
        if (nm.empty()) return classMeta.end();
        auto it = classMeta.find(nm);
        if (it != classMeta.end()) return it;
        if (indexedMetaCount != classMeta.size()) {
            metaAliases.clear();
            indexedMetaCount = classMeta.size();
        }
        auto cached = metaAliases.find(nm);
        if (cached != metaAliases.end())
            return cached->second.empty() ? classMeta.end() : classMeta.find(cached->second);
        auto hit = resolveMetaAlias(nm);
        metaAliases.emplace(nm, hit == classMeta.end() ? "" : hit->first);
        return hit;
    }
    ClassMetaIt resolveMetaAlias(const std::string& nm) const {
        std::string norm = nm;
        for (auto& c : norm) if (c == ':') c = '.';
        for (auto& kv : classMeta) {
            std::string n = kv.first;
            for (auto& c : n) if (c == ':') c = '.';
            if (n == norm) return classMeta.find(kv.first);
        }
        auto dot = norm.find_last_of(".:/");
        std::string tail = dot == std::string::npos ? norm : norm.substr(dot + 1);
        auto hitIt = classMeta.end();
        int cnt = 0;
        for (auto& kv : classMeta) {
            auto p = kv.first.find_last_of(".:/");
            std::string kt = p == std::string::npos ? kv.first : kv.first.substr(p + 1);
            if (kt == tail) { hitIt = classMeta.find(kv.first); cnt++; }
        }
        return cnt == 1 ? hitIt : classMeta.end();
    }
    // 类对象（tag 10 的 payload handle）集合：类对象的静态槽只存在于 slotNames，不能回退到 classMeta 实例槽
    // （否则实例槽号与静态槽号重叠时，getlex Class:member 会读到错误的静态槽值，如 GameUI:_ui 读到静态 I=this）。
    std::unordered_set<uint64_t> classHandles;
    // 访问器（AS3 get/set 方法）：handle -> name -> fnAtom
    OwnerMembers<uint64_t> getterMap, setterMap;
    // 对象槽名映射（activation traits / 类 slot traits：名字 -> 1-based slot_id）
    OwnerMembers<int> slotNames;
    // 类 slot 默认值（qname -> [(slot_id, kind, str, num)]）；实例化时写入 slot 数组
    struct SlotDefault { int slot; uint64_t value; };
    // AVM2 SlotIdCalcer：派生类实例槽编号从基类 slotCount 之后开始。
    // 返回 qname 所有祖先（不含自身）的槽总数（即其局部槽号的偏移）。
    int superSlotBase(const std::string& qname) const {
        int base = 0;
        auto mi = findClassMeta(qname);
        if (mi == classMeta.end()) return 0;
        std::string cur = mi->second.super;
        for (int d = 0; d < 32 && !cur.empty() && cur != "Object"; d++) {
            auto ci = findClassMeta(cur);
            if (ci == classMeta.end()) break;
            for (auto& sv : ci->second.slots) base = std::max(base, sv.second);
            cur = ci->second.super;
        }
        return base;
    }
    // class atom 父链解析（与类名无关；同名类各自独立）
    uint64_t superAtomOf(uint64_t clsAtom) {
        if (tag_of(clsAtom) != 10) return 0;
        auto it = classAtomMeta.find(payload(clsAtom));
        if (it == classAtomMeta.end()) return 0;
        ClassAtomMeta& m = const_cast<ClassAtomMeta&>(it->second);
        if (!m.superAtom && !m.superName.empty()) {
            int d = m.domainId >= 0 && m.domainId < (int)domains.size() ? m.domainId : curDomain();
            m.superAtom = findClassInDomain(d, m.superName);
        }
        return m.superAtom;
    }
    const std::vector<uint64_t>& interfaceAtomsOf(uint64_t clsAtom) {
        static const std::vector<uint64_t> empty;
        if (tag_of(clsAtom) != 10) return empty;
        auto it = classAtomMeta.find(payload(clsAtom));
        if (it == classAtomMeta.end()) return empty;
        ClassAtomMeta& m = const_cast<ClassAtomMeta&>(it->second);
        if (m.interfaceAtoms.empty() && !m.interfaces.empty()) {
            int d = m.domainId >= 0 && m.domainId < (int)domains.size() ? m.domainId : curDomain();
            for (auto& in : m.interfaces) {
                uint64_t ia = findClassInDomain(d, in);
                if (ia) m.interfaceAtoms.push_back(ia);
            }
        }
        return m.interfaceAtoms;
    }
    const ClassAtomMeta* atomMeta(uint64_t clsAtom) const {
        if (tag_of(clsAtom) != 10) return nullptr;
        auto it = classAtomMeta.find(payload(clsAtom));
        return it == classAtomMeta.end() ? nullptr : &it->second;
    }
    ClassAtomMeta& atomMetaMut(uint64_t clsAtom) {
        static ClassAtomMeta dummy;
        if (tag_of(clsAtom) != 10) { dummy = ClassAtomMeta{}; return dummy; }
        return classAtomMeta[payload(clsAtom)];
    }
    int slotsBaseOfAtom(uint64_t clsAtom) {
        int base = 0;
        uint64_t cur = superAtomOf(clsAtom);
        for (int d = 0; d < 32 && cur; d++) {
            const ClassAtomMeta* m = atomMeta(cur);
            if (!m) break;
            for (auto& sv : m->slots) base = std::max(base, sv.second);
            base = std::max(base, m->maxSlot);
            cur = superAtomOf(cur);
        }
        return base;
    }
    // 建立/更新 class atom 元数据；super/接口在当前域（domainId）内解析成 class atom。
    void registerAtomMeta(uint64_t clsAtom, const std::string& nm, const std::string& sp,
                          const std::vector<std::string>& ifaces, int domainId) {
        if (tag_of(clsAtom) != 10) return;
        ClassAtomMeta& am = classAtomMeta[payload(clsAtom)];
        am.name = nm; am.superName = sp;
        am.domainId = domainId;
        am.superAtom = sp.empty() ? 0 : findClassInDomain(domainId, sp);
        am.interfaces = ifaces;
        am.interfaceAtoms.clear();
        for (auto& i : ifaces) {
            uint64_t ia = i.empty() ? 0 : findClassInDomain(domainId, i);
            if (ia) am.interfaceAtoms.push_back(ia);
        }
    }
    std::unordered_map<uint64_t, std::vector<SlotDefault>> classSlotDefaults;
    uint64_t thrownValue = 0;
    uint8_t hasThrown = 0; // also imported as one byte by optimized AOT code

    // 迭代器状态（for each）
    uint64_t iterObj = 0;
    std::vector<std::string> iterKeys;
    uint64_t iterIdx = 0;

    // AOT 模块（函数名 -> 地址）
    std::unordered_map<std::string, uint64_t> aotFuncs;
    std::unordered_map<uint64_t,MethodArity> arities;
    // 符号表（bvnrt_*）
    std::unordered_map<std::string, uint64_t> rtSymbols;
    // Host 注册的额外符号
    std::unordered_map<std::string, uint64_t> hostSymbols;
    std::vector<void*> allocations;
    std::vector<std::pair<uintptr_t,uintptr_t>> constantSections;
    bool isLiteral(const char* ptr) const {
        auto address=reinterpret_cast<uintptr_t>(ptr);
        for (auto [start,end]:constantSections)
            if (address>=start && address<end) return true;
        return false;
    }

    // ---- 基础 ----
    std::u16string_view stringUnits(uint64_t atom) {
        // Only materialize code units for strings that are actually indexed.
        const auto i=payload(atom);
        auto [it,fresh]=indexedStrings.try_emplace(i);
        if (fresh) it->second=utf16Units(strings[i]);
        return it->second;
    }
    uint64_t makeString(std::string_view s) {
        std::string normalized;
        if (s.size()>=6 && s.find(char(0xed))!=s.npos) {
            for (auto i=s.find(char(0xed));i<s.size()-5;i=s.find(char(0xed),i+1)) {
                if ((uint8_t(s[i+1])&0xf0)==0xa0 && uint8_t(s[i+3])==0xed &&
                    (uint8_t(s[i+4])&0xf0)==0xb0) {
                    normalized=stringBytes(utf16Units(s));
                    s=normalized;
                    break;
                }
            }
        }
        if (s.size()<=256) {
            auto it=shortStrings.find(s);
            if (it!=shortStrings.end()) return it->second;
        }
        strings.emplace_back(s);
        auto atom=pack(6, strings.size()-1);
        if (s.size()<=256) shortStrings.emplace(strings.back(),atom);
        return atom;
    }
    // A runtime key from the string pool already has a stable spelling.
    // The deque only grows at the end, so nested property access can safely
    // intern more strings. Never borrow the mutable scratch in strValue().
    template<class Accessor>
    auto withPropertyName(uint64_t key,Accessor access) {
        if (tag_of(key)==6 && payload(key)<strings.size())
            return access(strings[payload(key)]);
        return access(toStringSlow(key));
    }
    const std::string& strValue(uint64_t v) {
        if (tag_of(v) == 6) {
            size_t i = (size_t)payload(v);
            if (i < strings.size()) return strings[i];
        }
        static std::string tmp;
        tmp = toStringSlow(v);
        return tmp;
    }
    // Cache only the internal spelling of immutable key atoms. Reads,
    // writes, deletes and "in" always use the live property map.
    static constexpr std::string_view dictionaryPrefix="k:s:";
    static std::string dictionaryField(const std::string& name) {
        std::string field(dictionaryPrefix);
        field+=name;
        return field;
    }
    DictionaryName& dictionaryBinding(uint64_t key) {
        auto hash=(key>>4)^(key>>48)^key;
        auto& last=dictionaryNames[hash&(dictionaryNames.size()-1)];
        if (last.atom==key && !last.name.empty()) return last;
        last.location={};
        int t=tag_of(key);
        if (t>=7 && t<=10) {
            char buf[48];
            snprintf(buf,sizeof buf,"k:o:%d:%llu",t,(unsigned long long)payload(key));
            last.name=buf;
        } else {
            // The public spelling of any primitive aliases its String key.
            // This also keeps a user string distinct from an identity token.
            last.name=dictionaryField(strValue(key));
        }
        last.atom=key;
        return last;
    }
    const std::string& dictionaryName(uint64_t key) { return dictionaryBinding(key).name; }
    uint64_t readDictionary(uint64_t h,uint64_t key) {
        auto& entry=dictionaryBinding(key);
        auto p=objects[h].cached(entry.name,entry.location);
        return p ? *p : pack(5,0);
    }
    uint64_t iterationKey(std::string_view text,uint64_t original=0) {
        // AIR returns canonical nonnegative immediate indices as int. All
        // other primitive names, even negative integers, enumerate as String.
        size_t index;
        if (arrayIndex(text,index) && index<0x10000000u) return pack(1,index);
        return tag_of(original)==6?original:makeString(text);
    }
    uint64_t dictionaryIterationKey(uint64_t key,const std::string& encoded) {
        if (tag_of(key)>=7 && tag_of(key)<=10) return key;
        return iterationKey(std::string_view(encoded).substr(dictionaryPrefix.size()),key);
    }
    void setDictionary(uint64_t h,uint64_t key,uint64_t value) {
        const auto& name=dictionaryName(key);
        if (objects[h].set(name,value))
            dictionaryKeys[h].add(name,dictionaryIterationKey(key,name));
    }
    auto findField(uint64_t obj,const std::string& name) const {
        auto h=payload(obj);
        const auto& fields=objects[h];
        if (fields.empty()) return fields.end();
        if (tag_of(obj)==7 && objClass[h]=="Dictionary") return fields.find(dictionaryField(name));
        auto it=fields.find(name);
        // A public shadow of a private slot lives in the dynamic table.
        // A static private reference must keep using the original slot.
        return it!=fields.end() && privateShadow(h,name) ? fields.end() : it;
    }
    bool havePrivateShadows=false;
    bool privateShadow(uint64_t h,const std::string& name) const {
        if (!havePrivateShadows) return false;
        const auto& cache=binding[h];
        return cache.revision==traitRevision && cache.traits &&
               cache.traits->nonPublic.count(name) && scriptField(h,name);
    }
    void eraseDictionary(uint64_t h,const std::string& name) {
        objects[h].erase(name);
        auto it=dictionaryKeys.find(h);
        if (it==dictionaryKeys.end()) return;
        it->second.erase(name);
        if (it->second.slots.empty()) dictionaryKeys.erase(it);
    }
    static const std::string& indexName(unsigned index) {
        static const auto names=[] {
            std::array<std::string,256> out;
            for (size_t i=0;i<out.size();++i) out[i]=std::to_string(i);
            return out;
        }();
        return names[index];
    }
    uint64_t readIndex(uint64_t obj,unsigned index) {
        auto h=payload(obj);
        const auto& key=indexName(index);
        // An unbound plain Object may still inherit an accessor from its
        // domain's Object class. Keep custom receivers on the generic path.
        if (!debugEnabled && !objClassAtom[h] && objClass[h]=="Object" &&
            !native[h].fn && methods[h].empty() && !slotNames.count(h) &&
            !getterMap.count(h)) {
            auto traits=resolveTraits(h);
            if (!traits || (traits->getters.empty() && traits->slots.empty())) {
                auto& p=objects[h];
                auto it=p.find(key);
                // An own undefined hides the prototype. A missing index does
                // not. Small integer keys must follow the same chain as "1".
                if (it!=p.end()) return it->second;
                uint64_t inherited=0;
                return readPrototype(obj,key,inherited) ? inherited : pack(5,0);
            }
        }
        return getProperty(obj,key);
    }
    enum class ArrayFormat { Inspect, String, Locale };
    std::string joinArray(uint64_t index,const std::string& separator,ArrayFormat format=ArrayFormat::Inspect) {
        // The length is evaluated once. A nested conversion can run AS3,
        // mutate the array or refer back to this array.
        if (toStringDepth >= 128) {
            as3rt_raise_error("Error","Error #1023: Stack overflow at Array.join");
            return {};
        }
        ++toStringDepth;
        const auto& items=arrays[index];
        std::string result;
        for (size_t i=0, n=items.size(); i<n && !hasThrown; ++i) {
            if (i) result+=separator;
            auto item=indexedValue(index,i);
            if (tag_of(item)==4 || tag_of(item)==5) continue;
            if (format==ArrayFormat::Locale) {
                item=callMethod(item,"toLocaleString",0,nullptr);
                if (hasThrown) break;
            }
            result+=format==ArrayFormat::Inspect ? toStringSlow(item) : scriptString(item);
        }
        --toStringDepth;
        return result;
    }
    std::string toStringSlow(uint64_t v) {
        int t = tag_of(v);
        if (t==1 || t==2) {
            char digits[12];
            const auto n=uint32_t(payload(v));
            auto p=t==1 ? std::to_chars(digits,digits+sizeof digits,int32_t(n))
                        : std::to_chars(digits,digits+sizeof digits,n);
            return std::string(digits,p.ptr);
        }
        if (t == 6) {
            size_t i = (size_t)payload(v);
            return i < strings.size() ? strings[i] : std::string();
        }
        if (t == 3) return payload(v) ? "true" : "false";
        if (t == 4) return "null";
        if (t == 5) return "undefined";
        if (t == 8) return "function Function() {}";
        if (t==10) {
            if (auto* type=vectorType(v)) {
                constexpr std::string_view prefix="__AS3__.vec::";
                return "[class "+type->name.substr(prefix.size())+"]";
            }
            return "[class "+tailNameOf(objClass[payload(v)])+"]";
        }
        if (t == 9) return joinArray(payload(v),",");
        if (t == 7) {
            // 对象：若类定义了自定义 toString（XML/XMLList/Array 等），转换时调用它（防止递归）
            if (toStringDepth < 4) {
                std::string cls = objClass[payload(v)];
                auto clsAtom=objClassAtom[payload(v)];
                if (cls == "XML" || cls == "XMLList" || cls == "XMLText" || cls == "Namespace" || cls == "Array" ||
                    (cls.size() >= 5 && cls.compare(cls.size()-5,5,"Error")==0) ||
                    (clsAtom && (clsAtom==builtinDate || clsAtom==builtinRegExp))) {
                    toStringDepth++;
                    uint64_t r = callMethod(v, "toString", 0, nullptr);
                    toStringDepth--;
                    if (tag_of(r) == 6) { size_t i = (size_t)payload(r); return i < strings.size() ? strings[i] : std::string(); }
                }
            }
            return "[object " + objClass[payload(v)] + "]";
        }
        double d = asNumber(v);
        if (std::isnan(d)) return "NaN";
        if (std::isinf(d)) return d>0 ? "Infinity" : "-Infinity";
        if (!d) return "0";
        // Use fixed notation from 1e-6 (inclusive) to 1e21 (exclusive).
        // Keep unusual integer padding and denormal rounding off the
        // ordinary decimal path, including common numeric property keys.
        const auto abs=std::abs(d);
        if (abs>=0x1p53) return largeNumberText(d);
        const bool fixed=abs>=1e-6;
        if (!fixed && abs<std::numeric_limits<double>::min()) return subnormalText(d);
        char buf[64];
        auto p=std::to_chars(buf,buf+sizeof buf,d,
            fixed ? std::chars_format::fixed : std::chars_format::scientific);
        std::string result(buf,p.ptr);
        if (!fixed) {
            auto exp=result.find('e');
            if (exp!=result.npos && exp+3<result.size() && result[exp+2]=='0') result.erase(exp+2,1);
        }
        return result;
    }
    int toStringDepth = 0;
    // Resolve a conversion hook to an atom before entering AS3. The hook
    // may change an object's class bindings, grow its fields or throw.
    uint64_t conversionHook(uint64_t obj,const std::string& name) {
        auto h=payload(obj);
        uint64_t hook=0;
        if (tag_of(obj)==8) {
            if (!functionField(obj,name,hook)) return 0;
        } else if (tag_of(obj)==9) {
            const auto& fields=namedEntries(h);
            auto own=fields.find(name);
            if (own!=fields.end()) hook=own->second;
            else if (!readPrototype(obj,name,hook)) return 0;
        } else {
            const auto& local=methods[h];
            auto fn=local.find(name);
            auto target=fn!=local.end()?fn->second:classMethod(h,name);
            if (target) {
                const auto& plain=methods[payload(domains[0].classes.at("Object"))];
                auto base=plain.find(name);
                if (base==plain.end() || base->second!=target) return target;
            }
            auto own=findField(obj,name);
            if (own!=objects[h].end()) hook=own->second;
            else if (!readPrototype(obj,name,hook)) return 0;
        }
        if (tag_of(hook)==8 || tag_of(hook)==10) return hook;
        as3rt_raise_error("TypeError","Error #1006: "+name+" is not a function.");
        return 0;
    }
    // A conversion may re-enter the VM or replace the other method.
    // Resolve only the current hook. AIR tries the second one on null
    // or an object result but accepts undefined as a primitive.
    enum class Hint { Default, Numeric, String };
    uint64_t objectPrimitive(uint64_t v,Hint hint) {
        if (hasThrown) return pack(5,0);
        const bool array=tag_of(v)==9;
        if (!array && tag_of(v)!=7 && tag_of(v)!=8) return makeString(toStringSlow(v));
        bool textFirst=hint==Hint::String ||
            (tag_of(v)==7 && hint==Hint::Default && builtinDate && objClassAtom[payload(v)]==builtinDate);
        for (bool text:{textFirst,!textFirst}) {
            auto fn=conversionHook(v,text ? "toString" : "valueOf");
            if (hasThrown) return pack(5,0);
            if (!fn) {
                if (!text) continue; // Object.valueOf returns the receiver.
                auto result=array ? joinArray(payload(v),",",ArrayFormat::String) : toStringSlow(v);
                return hasThrown ? pack(5,0) : makeString(result);
            }
            auto result=callFunction(fn,v,0,nullptr);
            if (hasThrown) return pack(5,0);
            if (tag_of(result)<7 && tag_of(result)!=4) return result;
        }
        as3rt_raise_error("TypeError","Error #1050: Cannot convert object to primitive value.");
        return pack(5,0);
    }
    // Native inspection and diagnostics use asNumber/toStringSlow directly,
    // without executing user-defined conversion methods.
    uint64_t primitive(uint64_t v,Hint hint=Hint::Default) {
        return tag_of(v)<7 ? v : objectPrimitive(v,hint);
    }
    double scriptNumber(uint64_t v) { return asNumber(primitive(v,Hint::Numeric)); }
    int64_t scriptInt(uint64_t v) { return asInt(primitive(v,Hint::Numeric)); }
    std::string scriptString(uint64_t value) {
        value=primitive(value,Hint::String);
        return hasThrown ? std::string{} : toStringSlow(value);
    }
    uint64_t scriptStringAtom(uint64_t value) {
        value=primitive(value,Hint::String);
        if (hasThrown) return pack(5,0);
        return tag_of(value)==6 ? value : makeString(toStringSlow(value));
    }
#include "as3rt_number.inl"
    uint64_t numberToFixed(uint64_t atom, int digits) {
        if (digits<0 || digits>20) {
            as3rt_raise_error("RangeError","Error #1002: Number precision must be between 0 and 20");
            return pack(5,0);
        }
        const double value=asNumber(atom);
        if (!std::isfinite(value)) return makeString(toStringSlow(atom));
        // When the requested output ends before the first significant
        // fractional digit, Flash does not round a hidden digit into it.
        if (std::abs(value)<1 && (!digits || std::abs(value)<std::pow(10.,-digits))) {
            std::string result=value<0 ? "-0" : "0";
            if (digits) result+="."+std::string(digits,'0');
            return makeString(result);
        }
        char buf[336]; // sign, up to 309 integer digits, decimal point and 20 fractional digits
        auto end=std::to_chars(buf,buf+sizeof buf,value==0 ? 0.0 : value,
                               std::chars_format::fixed,digits).ptr;
        // AVM2 rounds exact ties away from zero. to_chars rounds to even.
        // Multiplying a binary fraction by 5^digits (always 1 mod 4)
        // preserves both exact half ties and the parity of their integer part.
        double whole;
        if (std::abs(value)<0x1p52 &&
            std::modf(std::ldexp(std::abs(value),digits),&whole)==0.5 &&
            (uint64_t(whole)&1)==0) {
            ++end[-1]; // The last digit is even, so no carry can occur.
        }
        return makeString(std::string(buf,end));
    }
    // AIR uses a fixed set of whitespace characters for Number(String),
    // distinct from both the Windows C locale and full Unicode whitespace.
    static size_t numberSpaces(std::string_view s,size_t i) {
        while (i<s.size()) {
            auto c=uint8_t(s[i]);
            if (c==' ' || (c>=9 && c<=13)) { ++i; continue; }
            // The non-ASCII members all use three UTF-8 bytes.
            if (i+2>=s.size() || (c!=0xe2 && c!=0xe3)) break;
            auto b=uint8_t(s[i+1]),d=uint8_t(s[i+2]);
            if ((b&0xc0)!=0x80 || (d&0xc0)!=0x80) break;
            auto u=((c&15)<<12) | ((b&63)<<6) | (d&63);
            if (!(u>=0x2000 && u<=0x200b) && u!=0x2028 && u!=0x2029 && u!=0x205f && u!=0x3000) break;
            i+=3;
        }
        return i;
    }
    static int integerDigit(unsigned char c) {
        if (c>='0' && c<='9') return c-'0';
        if (c>='a' && c<='z') return c-'a'+10;
        if (c>='A' && c<='Z') return c-'A'+10;
        return 36;
    }
    // AIR uses radix-sized digit groups for power-of-two integers outside
    // the exact binary64 range. Its guard and sticky bits do not always
    // match rounding an arbitrary-precision integer to the nearest double.
    static double largeRadixInteger(std::string_view text,size_t start,size_t end,int radix) {
        while (start<end && text[start]=='0') ++start;
        int width=1;
        while ((1<<width)<radix) ++width;
        const size_t digits=(std::numeric_limits<double>::digits+width-1)/width;
        const size_t split=std::min(start+digits,end);
        double high=0;
        for (size_t j=start;j<split;++j) high=high*radix+integerDigit(text[j]);
        if (split==end) {
            // With a 54-bit group the reader has already advanced past
            // one extra digit if a non-digit terminated the input.
            if ((radix==4 || radix==8) && end<text.size()) high*=radix;
            return high;
        }
        const int last=integerDigit(text[split-1]),next=integerDigit(text[split]);
        bool guard=false,sticky=false;
        size_t remaining=end-split;
        switch (radix) {
        case 2:  guard=next&1; sticky=last&1; break;
        case 4:
        case 8:  guard=next&1; sticky=next&2; break;
        case 16: guard=next&8; sticky=(next&3) || (last&1); break;
        case 32: guard=last&2; sticky=last&5; --remaining; break;
        }
        if (guard && (sticky || text.find_first_not_of('0',split+1)<end)) high+=1;
        return remaining>1024 ? INFINITY : std::ldexp(high,int(remaining)*width);
    }
    static double parseInteger(const std::string& s,int radix) {
        if (radix && (radix<2 || radix>36)) return NAN;
        auto i=numberSpaces(s,0);
        if (i==s.size()) return NAN;
        const bool negative=s[i]=='-';
        if (negative || s[i]=='+') ++i;
        if ((!radix || radix==16) && i+1<s.size() && s[i]=='0' && (s[i+1]=='x' || s[i+1]=='X')) {
            radix=16;
            i+=2;
        }
        if (!radix) radix=10;
        auto start=i;
        double result=0;
        for (;i<s.size();++i) {
            int digit=integerDigit(s[i]);
            if (digit>=radix) break;
            result=result*radix+digit;
        }
        if (i==start) return NAN;
        if ((radix & (radix-1))==0 && result>=9007199254740992.0)
            result=largeRadixInteger(s,start,i,radix);
        return negative ? -result : result;
    }
#include "as3rt_decimal.inl"
    static double parseNumber(const std::string& s,bool prefix=false) {
        const auto first=numberSpaces(s,0);
        const auto end=s.size();
        if (first==end) return prefix ? NAN : 0;
        auto i=first+(s[first]=='-' || s[first]=='+');
        if (i==end) return NAN;
        if (s[i]=='I') {
            if (s.compare(i,8,"Infinity")!=0) return NAN;
            i+=8;
            if (i!=end && numberSpaces(s,i)==i) return NAN;
            return s[first]=='-' ? -INFINITY : INFINITY;
        }
        if (s[i]=='0' && i+1<end && (s[i+1]=='x' || s[i+1]=='X')) {
            if (prefix) return s[first]=='-' ? -0.0 : 0.0;
            // Accept signed hex integers, but not C hex floats or exponents.
            i+=2;
            auto start=i;
            while (i<end && ((s[i]>='0' && s[i]<='9') ||
                   (s[i]>='a' && s[i]<='f') || (s[i]>='A' && s[i]<='F'))) ++i;
            if (i==start || numberSpaces(s,i)!=end) return NAN;
            return std::strtod(s.c_str()+first,nullptr);
        }
        if (s[i]!='.' && (s[i]<'0' || s[i]>'9')) return NAN;
        char* rest=nullptr;
        double number=std::strtod(s.c_str()+first,&rest);
        i=size_t(rest-s.c_str());
        if (i==first) return NAN;
        number=decimalValue(std::string_view(s).substr(first,i-first),number);
        if (prefix) {
            if (i+2==end && (s[i]=='e' || s[i]=='E') && s[i+1]=='-' &&
                s.find_first_of("eE",first)==i) return NAN;
            return number;
        }
        // The decimal reader accepts a trailing e or e+ and stops at a
        // NUL after the mantissa. A final negative exponent needs a digit.
        if (i<end && (s[i]=='e' || s[i]=='E')) {
            if (s.find_first_of("eE",first)!=i) return NAN;
            ++i;
            if (i<end && s[i]=='-') {
                if (++i==end) return NAN;
            } else if (i<end && s[i]=='+') ++i;
        }
        if (i<end && !s[i]) return number;
        return numberSpaces(s,i)==end ? number : NAN;
    }
    double asNumber(uint64_t v) {
        // Numeric atoms need no string conversion, Date lookup or array join.
        const auto tag=tag_of(v);
        if (tag==0) return to_double_bits(v);
        if (tag==1) return double(int32_t(uint32_t(payload(v))));
        if (tag==2) return double(uint32_t(payload(v)));
        return otherNumber(v,tag);
    }
    double otherNumber(uint64_t v,int tag) {
        switch (tag) {
            case 3: return payload(v) ? 1.0 : 0.0;
            case 4: return 0.0;
            case 5: return NAN;
            case 7: {
                if (builtinDate && objClassAtom[payload(v)]==builtinDate) {
                    auto time=getProperty(v,"time");
                    if (tag_of(time)<=2) return asNumber(time);
                }
                return NAN;
            }
            case 6: return parseNumber(strings[payload(v)]);
            case 9: return parseNumber(joinArray(payload(v),","));
            default: return NAN;
        }
    }
    int64_t asInt(uint64_t v) {
        int t = tag_of(v);
        if (t == 1) return (int32_t)(uint32_t)payload(v);
        if (t == 2) return (int64_t)(uint32_t)payload(v);
        if (t == 3) return payload(v) ? 1 : 0;
        double d = asNumber(v);
        if (!std::isfinite(d)) return 0;
        return int64_t(std::abs(d) < 4294967296.0 ? d : std::fmod(d, 4294967296.0));
    }
    int asBool(uint64_t v) {
        int t = tag_of(v);
        if (t == 3) return payload(v) ? 1 : 0;
        if (t == 4 || t == 5) return 0;
        if (t == 0) { double d = to_double_bits(v); return (!std::isnan(d) && d != 0.0) ? 1 : 0; }
        if (t == 1) return (int32_t)(uint32_t)payload(v) != 0 ? 1 : 0;
        if (t == 2) return payload(v) != 0 ? 1 : 0;
        if (t == 6) return strings[payload(v)].empty() ? 0 : 1;
        return 1;
    }
    uint64_t newObject(const std::string& cls) {
        objects.emplace_back();
        native.emplace_back();
        objClass.push_back(cls);
        objClassAtom.push_back(0);
        binding.emplace_back();
        slotArrays.emplace_back();
        methods.emplace_back();
        return pack(7, objects.size() - 1);
    }
    // A closure's activation holds typed variables shared by its children.
    // Slot numbers and defaults are immutable, values are fresh per call.
    // Resolve captured field types in their own ApplicationDomain.
    struct ActivationSite {
        const char* signature=nullptr;
        int domain=-1;
        const Traits* layout=nullptr;
    };
    std::array<ActivationSite,128> activationSites{};
    uint64_t typedActivation(const char* signature) {
        const int domain=curDomain();
        auto& cached=activationSites[siteHash(signature,domain)&(activationSites.size()-1)];
        if (cached.domain==domain && cached.signature==signature)
            return makeActivation(*cached.layout);
        return linkActivation(signature,domain,cached);
    }
    uint64_t linkActivation(const char* signature,int domain,ActivationSite& cached) {
        const auto key="!"+std::to_string(domain)+":"+signature;
        auto [entry,inserted]=activationLayouts.try_emplace(key);
        auto& layout=entry->second;
        if (inserted) {
            layout.revision=activationLayouts.size();
            const char* p=signature;
            const auto end=p+std::strlen(signature);
            auto read=[&](uint32_t& v) {
                auto r=std::from_chars(p,end,v);
                if (r.ec!=std::errc{} || r.ptr==end || *r.ptr!=':') return false;
                p=r.ptr+1;
                return true;
            };
            while (p<end) {
                uint32_t id,len,bytes;
                if (!read(id) || id<1 || id>65535 || !read(len) || !read(bytes) ||
                    len>size_t(end-p) || bytes>size_t(end-p)-len) {
                    activationLayouts.erase(entry);
                    as3rt_raise_error("VerifyError","Error #1107: Invalid activation layout.");
                    return pack(5,0);
                }
                layout.slots[std::string(p,len)]=int(id);
                p+=len;
                std::string type(p,bytes);
                p+=bytes;
                layout.maxSlot=std::max(layout.maxSlot,int(id));
                if (layout.initial.size()<=id) {
                    layout.initial.resize(id+1,pack(5,0));
                    layout.fieldTypes.resize(id+1);
                }
                if (type.empty() || type=="*") continue;
                activationTypes.push_back({SlotType::classify(type),domain,0,std::move(type)});
                layout.fieldTypes[id]=&activationTypes.back();
                layout.initial[id]=activationTypes.back().initial();
            }
        }
        if (isLiteral(signature)) cached={signature,domain,&layout};
        return makeActivation(layout);
    }
    uint64_t makeActivation(const Traits& layout) {
        auto obj=newObject("Activation");
        auto h=payload(obj);
        binding[h]={layout.revision,activationDomain,&layout};
        auto& slots=slotArrays.writable(h);
        slots.assign(layout.initial.begin(),layout.initial.end());
        return obj;
    }
    uint64_t newActivation(const char* signature) {
        auto [entry,inserted]=activationLayouts.try_emplace(signature);
        auto& layout=entry->second;
        if (inserted) {
            layout.revision=activationLayouts.size();
            const auto& text=entry->first;
            for (size_t start=0;start<text.size();) {
                auto sep=text.find(':',start);
                if (sep==std::string::npos) break;
                auto end=text.find('\n',sep);
                int slot=std::atoi(text.c_str()+start);
                if (slot<1 || slot>65535) break;
                layout.slots[text.substr(sep+1,end-(sep+1))]=slot;
                layout.maxSlot=std::max(layout.maxSlot,slot);
                if (end==std::string::npos) break;
                start=end+1;
            }
        }
        auto obj=newObject("Activation");
        auto h=payload(obj);
        binding[h]={layout.revision,activationDomain,&layout};
        auto& slots=slotArrays.writable(h);
        slots.resize(layout.maxSlot+1,pack(5,0));
        return obj;
    }
    uint64_t newArray(size_t n) {
        arrays.emplace_back(n,arrayHole());
        vectorData.emplace_back();
        return pack(9, arrays.size() - 1);
    }
    uint64_t constructArray(int argc,const uint64_t* argv) {
        // Only a single Number, int or uint denotes the length. A String
        // containing digits and a Boolean are ordinary array elements.
        if (argc==1 && tag_of(argv[0])<=2) {
            double n=asNumber(argv[0]);
            if (!(n>=0 && n<=4294967295. && n==std::floor(n))) {
                as3rt_raise_error("RangeError","Error #1005: Invalid array length");
                return pack(5,0);
            }
            // The host stores elements densely. Bound a single allocation
            // before converting an untrusted length to a native vector size.
            if (n<=256u*1024*1024/sizeof(uint64_t)) {
                try {
                    auto value=newArray(size_t(n));
                    if (n>0) setArrayWindow(payload(value),{});
                    return value;
                }
                catch (const std::bad_alloc&) {}
            }
            as3rt_raise_error("MemoryError","Array exceeds the native allocation limit");
            return pack(5,0);
        }
        auto result=newArray(0);
        if (argc>0) arrays[payload(result)].assign(argv,argv+argc);
        return result;
    }
    // 域管理
    int curDomain() { return domainStack.empty() ? 0 : domainStack.back(); }
    Domain& dom(int id) { return domains[(size_t)id]; }
    uint64_t getGlobal() { return globalForDomain(curDomain()); }
    uint64_t globalForDomain(int d) {
        if (domains.empty()) { domains.push_back(Domain()); domains[0].id = 0; }
        if (!domains[(size_t)d].globalAtom) {
            domains[(size_t)d].globalAtom = newObject("Global");
            auto& builtins=objects[payload(domains[(size_t)d].globalAtom)];
            builtins["undefined"]=pack(5,0);
            builtins["NaN"]=as3rt_double(std::numeric_limits<double>::quiet_NaN());
            builtins["Infinity"]=as3rt_double(std::numeric_limits<double>::infinity());
            if (d != 0 && domains[0].globalAtom) {
                // 共享包对象树引用（flash.* 指向同一套内建包/类对象）
                auto& dg = objects[payload(domains[(size_t)d].globalAtom)];
                auto& g0 = objects[payload(domains[0].globalAtom)];
                auto fi = g0.find("flash");
                if (fi != g0.end()) dg["flash"] = fi->second;
                // Bind only functions exported by the system. Looking at the
                // root object's current fields would import application code
                // or a shadow into otherwise independent Loader domains.
                for (const auto& [path,fn]:systemFunctions) {
                    auto split=path.rfind('.');
                    if (split!=std::string::npos) {
                        auto key=path;
                        key[split]=':';
                        dg[key]=fn;
                        domains[d].globals[key]=fn;
                    }
                    auto name=path.substr(split==std::string::npos ? 0 : split+1);
                    dg[name]=fn;
                    domains[d].globals[name]=fn;
                }
            }
        }
        return domains[(size_t)d].globalAtom;
    }
    // 确保独立域可访问 Flash 内建类（System domain 语义）：把 domain 0 的内建类复制进该域（不含用户模块类）
    void ensureBuiltins(int d) {
        if (d <= 0 || d >= (int)domains.size()) return;
        Domain& dd = domains[(size_t)d];
        if (dd.builtinsCopied) return;
        dd.builtinsCopied = true;
        static const char* builtins[] = {
            "Object","Class","Global","String","Number","int","uint","Boolean","Array","Function",
            "Error","TypeError","RangeError","ReferenceError","SyntaxError","URIError","EvalError",
            "DefinitionError","ArgumentError","VerifyError","SecurityError","IOError","EOFError","MemoryError","IllegalOperationError","InvalidSWFError","ScriptTimeoutError","StackOverflowError","Vector","RegExp","Date","Math","JSON","XML","XMLList",
            "Namespace","QName","Proxy","Endian","IDataInput","IDataOutput","IBitmapDrawable","Accessibility","AccessibilityProperties","AccessibilityImplementation","Dictionary","ObjectEncoding","SharedObject","ByteArray","BitmapData","Bitmap","DisplayObject",
            "DisplayObjectContainer","InteractiveObject","Sprite","MovieClip","Scene","FrameLabel","Shape","MorphShape","TextField","StaticText","SimpleButton","Stage",
            "Loader","LoaderInfo","LoaderContext","ApplicationDomain","SecurityDomain","EventDispatcher",
            "Event","IEventDispatcher","MouseEvent","KeyboardEvent","Timer","TimerEvent","Sound","SoundChannel","Graphics",
            "Capabilities","SoundTransform","SoundMixer","flash.media:Video",
            "Matrix","Matrix3D","Vector3D","Orientation3D","Transform","PerspectiveProjection",
            "Point","Rectangle","ColorTransform",
            "URLRequest","URLLoader","EmbeddedMovieClip","void"
        };
        if (domains[0].classes.empty()) return;
        for (const char* nm : builtins) {
            auto it = domains[0].classes.find(nm);
            if (it != domains[0].classes.end() && !dd.classes.count(nm)) dd.classes[nm] = it->second;
        }
    }
    // Cached aliases and misses depend on the complete parent chain, including ambiguity.
    void bindClass(int d, const std::string& key, uint64_t atom) {
        ++traitRevision;
        dom(d).classes[key] = atom;
        dom(d).initialized = true;
        // Loading an ABC registers many consecutive definitions. Invalidate
        // parent lookups and negative results in O(1) per registration.
        ++classRevision;
    }
    uint64_t findClassInDomain(int d, const std::string& key) {
        if (d < 0 || d >= (int)domains.size()) return 0;
        if (d > 0) ensureBuiltins(d);
        auto& domain=domains[d];
        auto& cache = domain.resolvedNames;
        if (domain.namesRevision!=classRevision) {
            cache.clear();
            domain.namesRevision=classRevision;
        }
        auto it = cache.find(key);
        if (it != cache.end()) return it->second;
        uint64_t result = resolveClassInDomain(d, key);
        if (cache.size() >= 4096) cache.clear();
        cache.emplace(key, result);
        return result;
    }
    uint64_t resolveClassInDomain(int d, const std::string& key) {
        const int origD = d;
        for (int guard = 0; guard < 32 && d >= 0 && d < (int)domains.size(); guard++) {
            auto it = domains[(size_t)d].classes.find(key);
            if (it != domains[(size_t)d].classes.end()) return it->second;
            d = domains[(size_t)d].parent;
        }
        // 带命名空间/包前缀的名字：
        auto dot = key.find_last_of(".:/");
        if (dot != std::string::npos) {
            std::string tail = key.substr(dot + 1);
            // 归一化（':' <-> '.'）后的完整名精确匹配优先，避免 kon_fla.MainTimeline 误命中 ichigo_fla:MainTimeline
            std::string normKey = key;
            for (auto& c : normKey) if (c == ':') c = '.';
            for (int guard = 0, dd = origD; guard < 32 && dd >= 0 && dd < (int)domains.size(); guard++) {
                for (auto& kv : domains[(size_t)dd].classes) {
                    std::string n = kv.first;
                    for (auto& c : n) if (c == ':') c = '.';
                    if (n == normKey) return kv.second;
                }
                dd = domains[(size_t)dd].parent;
            }
            // A parentless domain still shares the player's package classes.
            // Use the exact qualified name before attempting any short aliases.
            if (auto it=systemClasses.find(normKey);it!=systemClasses.end()) return it->second;
            for (int guard = 0, dd = origD; guard < 32 && dd >= 0 && dd < (int)domains.size(); guard++) {
                auto it = domains[(size_t)dd].classes.find(tail);
                if (it != domains[(size_t)dd].classes.end()) return it->second;
                // 尾名匹配（内建类/带包前缀注册）：仅在唯一时使用，避免多模块同名（MainTimeline）交叉误命中
                uint64_t hit = 0;
                for (const auto& kv : domains[(size_t)dd].classes) {
                    auto p = kv.first.find_last_of(".:/");
                    if (p == std::string::npos || kv.first.compare(p + 1, std::string::npos, tail) != 0 ||
                        kv.first.find(':') == std::string::npos) continue;
                    if (hit && hit != kv.second) { hit = 0; break; }
                    hit = kv.second;
                }
                if (hit) return hit;
                dd = domains[(size_t)dd].parent;
            }
        } else {
            // 裸名（无包前缀）：只在当前域链中做唯一尾名匹配（仅当域内所有带包类的尾名唯一时回退），
            // 同名多包共存时返回 0（歧义），避免任意命中串域。
            for (int guard = 0, dd = origD; guard < 32 && dd >= 0 && dd < (int)domains.size(); guard++) {
                // The current script owns its private class declarations.
                // Prefer those over unrelated, same-named sibling scripts.
                const auto& domain=domains[dd];
                if (activeAot && dd==origD) {
                    auto own=domain.scriptClasses.find(activeAot);
                    if (own!=domain.scriptClasses.end()) {
                        uint64_t local=0;
                        for (const auto& q:own->second) {
                            auto pos=q.find_last_of(".:/");
                            if (pos==std::string::npos || q.compare(pos+1,std::string::npos,key)) continue;
                            auto it=domain.classes.find(q);
                            if (it==domain.classes.end()) continue;
                            if (local && local!=it->second) return 0;
                            local=it->second;
                        }
                        if (local) return local;
                    }
                }
                // Two QName aliases of the same class are one definition.
                // Different class objects sharing a short name remain ambiguous.
                uint64_t hit = 0;
                for (const auto& kv : domains[(size_t)dd].classes) {
                    auto p = kv.first.find_last_of(".:/");
                    if (p == std::string::npos || kv.first.compare(p + 1, std::string::npos, key) != 0) continue;
                    if (hit && hit != kv.second) {
                        if (traceMisses && tag_of(hit)==10 && tag_of(kv.second)==10)
                            fprintf(stderr,"[ambiguous] name=%s domain=%d owners=%s,%s\n",key.c_str(),dd,
                                    objClass[payload(hit)].c_str(),objClass[payload(kv.second)].c_str());
                        return 0;
                    }
                    hit = kv.second;
                }
                if (hit) return hit;
                dd = domains[(size_t)dd].parent;
            }
        }
        return 0;
    }
    uint64_t findClass(const std::string& key) { return findClassInDomain(curDomain(), key); }
    uint64_t addHostFn(HostFn fn, const std::string& name = "", bool pureRead=false) {
        Func f; f.kind = 0; f.name=functionName(name); f.pureRead=pureRead;
        // Keep ordinary function pointers inline. Callable objects such as
        // Math.min retain their captured state in the type-erased wrapper.
        if (auto ptr=fn.target<NativePtr>()) f.direct=*ptr;
        else if (fn) f.host=std::make_unique<HostFn>(std::move(fn));
        funcs.push_back(std::move(f));
        return pack(8, funcs.size() - 1);
    }
    void signature(Func& f,bool closure=false) const {
        auto it=arities.find(f.aotAddr);
        if (it==arities.end()) return;
        f.argumentsMethod=it->second.needsArguments && !closure;
        f.argumentsClosure=it->second.needsArguments && closure;
        if (closure && it->second.looseClosure) return;
        if (!closure) f.read=it->second.read;
        f.minimumArgs=it->second.minimum;
        f.maximumArgs=it->second.maximum;
    }
    uint64_t addAotFn(uint64_t addr, const std::string& name = "") {
        Func f; f.kind = 1; f.aotAddr = addr; f.name=functionName(name);
        signature(f);
        funcs.push_back(std::move(f));
        return pack(8, funcs.size() - 1);
    }
    uint64_t boundClosure(uint64_t recv,uint64_t fnAtom) {
        Func f; f.kind=2; f.recv=recv; f.targetAtom=fnAtom; f.name=boundName;
        funcs.push_back(std::move(f));
        return pack(8,funcs.size()-1);
    }
    uint64_t bindMethod(uint64_t recv, uint64_t fnAtom) {
        const auto primitive=tag_of(recv)<=3 || tag_of(recv)==6;
        auto hash=payload(recv);
        if (primitive) hash^=(recv>>28)^(recv>>44);
        auto& last=recentBound[(hash*31+payload(fnAtom))&(recentBound.size()-1)];
        if (last.receiver==recv && last.target==fnAtom && last.closure) return last.closure;
        // Do not index the object cache by arbitrary doubles or strings.
        if (primitive) {
            last={recv,fnAtom,boundClosure(recv,fnAtom)};
            return last.closure;
        }
        auto& entry=boundCache[recv][fnAtom];
        if (!entry) entry=boundClosure(recv,fnAtom);
        last={recv,fnAtom,entry};
        return entry;
    }
    // Object.prototype.toLocaleString uses the default object label,
    // even when a dynamic property shadows toString. Number, Array and
    // Date have distinct implementations.
    uint64_t localeDefault(uint64_t obj) {
        switch (tag_of(obj)) {
        case 3: return makeString("[object Boolean]");
        case 6: return makeString("[object String]");
        case 7: return makeString("[object "+objClass[payload(obj)]+"]");
        default: return makeString(toStringSlow(obj));
        }
    }
    // Only fixed built-in method names reach this dispatcher. A null
    // native pointer designates the name-dispatched group, whose targets
    // have no receiver and are retained with the other native functions.
    uint64_t intrinsicMethod(const std::string& name) {
        auto& fn=nativeMethods[nullptr][name];
        if (!fn) fn=addHostFn([name](uint64_t self,int argc,uint64_t* argv) {
            if (name=="valueOf") return self;
            if (name=="toLocaleString" && tag_of(self)!=9) return g_rt->localeDefault(self);
            return g_rt->callMethod(self,name,argc,argv);
        },name);
        return fn;
    }
    static bool objectOperation(const std::string& name) {
        return name=="hasOwnProperty" || name=="propertyIsEnumerable" ||
               name=="setPropertyIsEnumerable" || name=="toString" ||
               name=="valueOf" || name=="toLocaleString";
    }
    static bool objectTrait(std::string_view name) {
        return name=="hasOwnProperty" || name=="propertyIsEnumerable";
    }
    static bool stringOperation(std::string_view name) {
        static constexpr std::string_view names[]={"lastIndexOf","indexOf","substr","substring",
            "slice","charAt","charCodeAt","toUpperCase","toLowerCase","concat","split","replace","trim"};
        return std::find(std::begin(names),std::end(names),name)!=std::end(names);
    }
    enum class PrimitiveMember { Missing, Length, Constructor, Shared, Method };
    static PrimitiveMember primitiveMember(int tag,const std::string& name) {
        if (name=="constructor") return PrimitiveMember::Constructor;
        if (tag==6 && name=="length") return PrimitiveMember::Length;
        if (name=="setPropertyIsEnumerable" || name=="toLocaleString") return PrimitiveMember::Shared;
        if (objectTrait(name) || name=="toString" || name=="valueOf" ||
            (tag==6 && stringOperation(name)) ||
            (tag<=2 && (name=="toFixed" || name=="toPrecision" || name=="toExponential")))
            return PrimitiveMember::Method;
        return PrimitiveMember::Missing;
    }
    uint64_t primitiveProperty(uint64_t obj,const std::string& name) {
        switch (primitiveMember(tag_of(obj),name)) {
            case PrimitiveMember::Length: return pack(1,uint32_t(stringUnits(obj).size()));
            case PrimitiveMember::Constructor:
                return domains[0].classes.at(tag_of(obj)==6?"String":tag_of(obj)==3?"Boolean":"Number");
            case PrimitiveMember::Method: return bindMethod(obj,intrinsicMethod(name));
            case PrimitiveMember::Shared: return intrinsicMethod(name);
            case PrimitiveMember::Missing: break;
        }
        as3rt_raise_error("ReferenceError","Error #1069: Property "+name+" not found on primitive.");
        return pack(5,0);
    }
    void rejectPrimitiveWrite(uint64_t obj,const std::string& name) {
        const auto kind=primitiveMember(tag_of(obj),name);
        if (kind==PrimitiveMember::Method) as3rt_raise_error("ReferenceError","Error #1037");
        else if (kind==PrimitiveMember::Length) as3rt_raise_error("ReferenceError","Error #1074: Read-only length.");
        else as3rt_raise_error("ReferenceError","Error #1056: Cannot create property "+name+" on primitive.");
    }
    bool rejectMethodWrite(uint64_t obj,const std::string& name) {
        if (!objectOperation(name)) return false;
        bool fixed=objectTrait(name);
        if (tag_of(obj)==7 && !fixed) {
            auto fn=classMethod(payload(obj),name);
            fixed=fn && fn!=objectDefault(name);
            if (!fixed && as3rt_is_sealed(obj)) {
                as3rt_raise_error("ReferenceError","Error #1056: Cannot create property "+name+" on sealed instance.");
                return true;
            }
        }
        if (fixed) as3rt_raise_error("ReferenceError","Error #1037");
        return fixed;
    }
    uint64_t objectDefault(const std::string& name) const {
        const auto& base=methods[payload(domains[0].classes.at("Object"))];
        auto it=base.find(name);
        return it==base.end()?0:it->second;
    }
    // Object.prototype members are shared functions. The two introspection
    // traits and primitive overrides, by contrast, bind the receiver.
    bool objectReference(uint64_t obj,const std::string& name,uint64_t& out) {
        if (!objectOperation(name)) return false;
        auto tag=tag_of(obj);
        auto h=payload(obj);
        auto base=objectDefault(name);
        if (tag==7 || tag==10) {
            auto inst=methods[h].find(name);
            auto target=inst!=methods[h].end()?inst->second:(tag==7?classMethod(h,name):0);
            if (target && target!=base) { out=bindMethod(obj,target);return true; }
            auto field=findField(obj,name);
            if (field!=objects[h].end()) { out=field->second;return true; }
        } else if (tag==9) {
            const auto& named=namedEntries(h);
            auto key=named.find(name);
            if (key!=named.end()) { out=key->second;return true; }
        }
        if (readPrototype(obj,name,out)) return true;
        bool primitive=tag<=3 || tag==6;
        bool fixed=objectTrait(name);
        bool override=(primitive && (name=="toString" || name=="valueOf" || name=="toLocaleString")) ||
                      ((tag==8 || tag==9) && name=="toString");
        auto target=override || !base ? intrinsicMethod(name) : base;
        out=override || fixed ? bindMethod(obj,target) : target;
        return true;
    }
    // Static getproperty of an inherited Object.prototype function and
    // obj[key] return the same unbound function. Overrides remain bound.
    uint64_t memberReference(uint64_t obj,const std::string& name,uint64_t fn) {
        if (tag_of(obj)==7 && objectOperation(name) && fn==objectDefault(name)) {
            uint64_t value=0;
            if (objectReference(obj,name,value)) return value;
        }
        return bindMethod(obj,fn);
    }
    uint64_t makeNativeMethod(uint64_t obj, const std::string& name, NativePtr fn, bool pureRead=false) {
        // Timeline placements share native implementations. Only a bound
        // method closure captures its receiver (see bindMethod).
        auto& fa = nativeMethods[fn][name];
        if (!fa) fa = addHostFn(fn, name, pureRead);
        if (tag_of(obj) == 7) methods[payload(obj)][name] = fa;
        return fa;
    }
    static std::string tailNameOf(const std::string& n) {
        auto p = n.find_last_of(".:/");
        return p == std::string::npos ? n : n.substr(p + 1);
    }
    // 按名字找 slot id（activation slotNames / 类静态槽 slotNames / classMeta 实例槽；支持 qname 尾名回退）
    template<typename T>
    static const T* lookupMember(const std::unordered_map<std::string,T>& table,const std::string& name) {
        if (table.empty()) return nullptr;
        auto i=table.find(name);
        if (i==table.end()) {
            auto dot=name.find_last_of(".:/");
            if (dot==std::string::npos) return nullptr;
            i=table.find(name.substr(dot+1));
        }
        return i==table.end()?nullptr:&i->second;
    }
    int slotIdFor(uint64_t h,const std::string& name) {
        auto it=slotNames.find(h);
        if (it!=slotNames.end())
            if (auto s=lookupMember(it->second,name)) return *s;
        // Static and instance slots with the same number have different owners.
        if (!objClassAtom[h] && classHandles.count(h)) return -1;
        auto traits=resolveTraits(h);
        if (traits) if (auto s=lookupMember(traits->slots,name)) return *s;
        return -1;
    }
    uint64_t getterFor(uint64_t obj,const std::string& name) {
        auto h=payload(obj);
        auto i=getterMap.find(h);
        if (i!=getterMap.end())
            if (auto fn=lookupMember(i->second,name)) return *fn;
        if (tag_of(obj)==7) {
            auto traits=resolveTraits(h);
            if (traits) if (auto fn=lookupMember(traits->getters,name)) return *fn;
        }
        return 0;
    }
    bool tryGetter(uint64_t obj,const std::string& name,uint64_t& out) {
        auto fn=getterFor(obj,name);
        if (!fn) return false;
        out=callFunction(fn,obj,0,nullptr);
        return true;
    }
    // Long qualified property names recur on every script dispatch. Reuse
    // bounded string capacity, never a resolved value or a caller's pointer.
    // A recursive getter or constructor retains its caller's original key.
    struct NameBuffers {
        std::array<std::string,16> slots;
        size_t used=0;
    } names;
    struct ScopedName {
        NameBuffers& pool;
        std::optional<std::string> local;
        std::string& value;
        std::string& acquire(std::string_view key) {
            if (key.size()>256 || pool.used==pool.slots.size())
                return local.emplace(key);
            auto& slot=pool.slots[pool.used];
            slot.assign(key);
            ++pool.used;
            return slot;
        }
        ScopedName(NameBuffers& p,std::string_view key):pool(p),value(acquire(key)) {}
        ~ScopedName() { if (!local) --pool.used; }
        ScopedName(const ScopedName&)=delete;
        ScopedName& operator=(const ScopedName&)=delete;
    };
    // AOT code passes constant-pool strings. Resolve one member per (class,
    // name) and revalidate name bytes, domain and trait revision on reuse.
    // Dynamic instance properties, host hooks and activation objects can
    // still shadow a lookup and are never cached as values.
    // A linked slot, getter or method needs only this metadata on a
    // literal hit. Keep the spelling out of the hot cache line. HandleTable
    // preserves addresses and allocates at most one name pair per site.
    struct MemberNames {
        std::string exact,tail;
        Members::Hint methods,fields;
        // Class-wide rules only. Per-object native fields, overrides and
        // dynamic keys still require the receiver at the point of the write.
        enum Write : unsigned char { Ordinary, Sealed, Method, Getter, Constant };
        Write write=Ordinary;
    };
    HandleTable<MemberNames> memberNames;
    struct alignas(64) Access {
        const char* site=nullptr;
        uint64_t cls=0,revision=0,getter=0,setter=0,method=0;
        int slot=-1;
        bool statics=false,literal=false,hasTail=false,publicRead=false;
        MemberNames* text=nullptr;
        const std::string& exact() const { return text->exact; }
        const std::string& tail() const { return text->tail; }
    };
    struct alignas(64) ClassName {
        const char* site=nullptr;
        uint64_t revision=0,atom=0;
        int domain=-1;
        bool literal=false;
        std::string name;
    };
    std::vector<Access> sites=std::vector<Access>(16384);
    std::vector<ClassName> classSites=std::vector<ClassName>(2048);
    static size_t siteHash(const char* name,uint64_t cls) {
        auto address=uintptr_t(name);
        return ((address^(address>>14))+cls*0x9e3779b9u);
    }
    uint64_t cachedClass(const char* name) {
        if (!name || !*name) return 0;
        int d=curDomain();
        auto& site=classSites[siteHash(name,d)&(classSites.size()-1)];
        if (site.domain==d && site.site==name && site.revision==traitRevision &&
            (site.literal || site.name==name))
            return site.atom;
        site.site=name;
        site.domain=d;
        site.name=name;
        site.literal=isLiteral(name);
        site.atom=findClassInDomain(d,site.name);
        site.revision=traitRevision;
        return site.atom;
    }
    Access* accessFor(uint64_t obj,const char* name) {
        if ((tag_of(obj)!=7 && tag_of(obj)!=10) || !name || *name=='@') return nullptr;
        auto h=payload(obj);
        const bool statics=tag_of(obj)==10;
        auto cls=statics?obj:objClassAtom[h];
        if (!cls && binding[h].domain==activationDomain)
            cls=pack(7,binding[h].revision);
        if (!cls) return nullptr;
        const auto hash=siteHash(name,payload(cls)*2+statics);
        auto& op=sites[hash&(sites.size()-1)];
        auto matches=[&](const Access& candidate) {
            return candidate.site==name && candidate.cls==cls && candidate.statics==statics &&
                   candidate.revision==traitRevision && (candidate.literal || candidate.exact()==name);
        };
        if (matches(op)) return &op;
        // Two hot AOT sites can otherwise evict each other on every actor.
        // Probe the existing table a second time only on a live conflict.
        // Never cache a getter result or carry a slot across a trait change.
        if (op.revision==traitRevision && op.site) {
            auto& other=sites[(hash^(hash>>14)^0x9e37u)&(sites.size()-1)];
            if (matches(other)) return &other;
            if (!other.site || other.revision!=traitRevision)
                return linkMember(other,h,cls,statics,name);
        }
        return linkMember(op,h,cls,statics,name);
    }
    Access* linkMember(Access& op,uint64_t h,uint64_t cls,bool statics,const char* name) {
        LookupProfile::mark(0,name);
        if (!op.text) {
            memberNames.emplace_back();
            op.text=&memberNames[memberNames.size()-1];
        }
        op.site=name; op.cls=cls; op.statics=statics; op.revision=traitRevision;
        auto& text=*op.text;
        text.methods={}; text.fields={}; text.write=MemberNames::Ordinary;
        text.exact=name;
        auto separator=text.exact.find_last_of(".:/");
        op.hasTail=separator!=std::string::npos;
        if (op.hasTail) text.tail.assign(text.exact,separator+1,std::string::npos);
        else text.tail.clear();
        op.literal=isLiteral(name);
        op.getter=op.setter=op.method=0;
        op.publicRead=false;
        op.slot=-1;
        if (statics) {
            auto gi=getterMap.find(h);
            if (gi!=getterMap.end()) if (auto fn=lookupMember(gi->second,text.exact)) op.getter=*fn;
            auto si=setterMap.find(h);
            if (si!=setterMap.end()) if (auto fn=lookupMember(si->second,text.exact)) op.setter=*fn;
            if (auto fn=lookupMember(methods[h].view(),text.exact)) op.method=*fn;
            // Some built-ins expose both a constructor property and an
            // instance method of the same name (XML.length vs xml.length()).
            if (op.method && objects[h].count(text.exact)) op.method=0;
            op.slot=slotIdFor(h,text.exact);
        } else if (auto t=resolveTraits(h)) {
            if (auto fn=lookupMember(t->getters,text.exact)) op.getter=*fn;
            if (auto fn=lookupMember(t->setters,text.exact)) op.setter=*fn;
            if (auto fn=lookupMember(t->methods,text.exact)) op.method=*fn;
            if (auto slot=lookupMember(t->slots,text.exact)) op.slot=*slot;
            if (t->instanceFlags>=0 && !op.setter) {
                if (op.slot>=0) {
                    if (t->constants.count(text.exact)) text.write=MemberNames::Constant;
                } else if (op.getter) {
                    text.write=MemberNames::Getter;
                } else if (op.method && op.method!=objectDefault(text.exact)) {
                    text.write=MemberNames::Method;
                } else if (t->instanceFlags&1) text.write=MemberNames::Sealed;
            }
            // An exact public trait can use the same binding for obj[key]
            // as for obj.key. Never turn a late string into a namespace
            // lookup or skip the visibility check for inherited shadows.
            op.publicRead=t->instanceFlags>=0 && !op.hasTail && !text.exact.empty() &&
                text.exact.front()!='\x1f' && !t->nonPublic.count(text.exact) &&
                (op.getter || (!op.setter && (op.slot>=0 || op.method))) &&
                !objectOperation(text.exact);
        }
        return &op;
    }
    // Only AOT property opcodes throw on a null receiver. Host-side
    // inspection of optional fields must remain non-throwing.
    // Diagnostics must not run AS3 accessors or convert arbitrary objects to
    // strings. Retain only the function handles of the active native calls.
    std::vector<uint64_t> diagnosticStack;
    std::unordered_set<std::string> receiverFailures;
    void traceReceiver(int tag, const char* field) {
        if (receiverFailures.size() >= 256) return;
        std::string line = tag == 4 ? "[receiver] null." : tag == 5 ? "[receiver] undefined." : "[definition] ";
        line += field ? std::string_view(field).substr(0,120) : "<dynamic>";
        line += " domain=" + std::to_string(curDomain());
        for (int i=callDepth-1;i>=0 && i>=callDepth-6;--i) {
            const auto& name=funcs[payload(diagnosticStack[i])].label();
            line += " <- " + name.substr(0,160);
        }
        for (char& ch : line) if (static_cast<unsigned char>(ch)<32) ch='?';
        if (receiverFailures.insert(line).second) fprintf(stderr,"%s\n",line.c_str());
    }
    bool invalidReceiver(uint64_t value, const char* field=nullptr) {
        if (hasThrown) return true;
        const int tag=tag_of(value);
        if (tag!=4 && tag!=5) return false;
        raiseReceiverError(tag,field);
        return true;
    }
    void raiseReceiverError(int tag,const char* field) {
        if (traceMisses) traceReceiver(tag,field);
        as3rt_raise_error("TypeError", tag==4
            ? "Error #1009: Cannot access a property or method of a null object reference."
            : "Error #1010: A term is undefined and has no properties.");
    }
    // Class prototypes belong to class atoms. A child ApplicationDomain may
    // define another class of the same name without sharing its properties.
    std::unordered_map<uint64_t,uint64_t> prototypes, prototypeOwners;
    std::unordered_set<std::string> prototypeFields;
    uint64_t objectPrototype=0, arrayPrototype=0;
    bool indexedPrototype=false;
    bool hasInheritedIndices() const {
        if (indexedPrototype) return true;
        if (prototypes.empty()) return false;
        auto p=prototypes.find(builtinArray);
        return p!=prototypes.end() && !arrays[payload(p->second)].empty();
    }
    uint64_t indexedValue(size_t index,size_t i) {
        const auto& items=arrays[index];
        if (i<items.size() && items[i]!=arrayHole()) return items[i];
        if (vectorData[index].type || !hasInheritedIndices()) return pack(5,0);
        uint64_t inherited=0;
        auto lookup=[&](const std::string& name) {
            return readPrototype(pack(9,index),name,inherited) ? inherited : pack(5,0);
        };
        return i<256 ? lookup(indexName(unsigned(i))) : lookup(std::to_string(i));
    }
#include "as3rt_function.inl"
#include "as3rt_delegates.inl"
    // The original AOT ABI saves only the iterator index in the AVM2
    // local. Its low 32 bits hold the 1-based index on the current object.
    // Use spare payload bits for prototype depth, never a mutable global
    // cursor. Nested loops and writes to the receiver remain independent.
    static unsigned iterationDepth(uint64_t token) {
        const auto depth=tag_of(token)==1 ? unsigned(payload(token)>>32) : 0u;
        return depth<=64 ? depth : 0;
    }
    int iterationIndex(uint64_t token) {
        return tag_of(token)==1 ? int32_t(uint32_t(payload(token))) : int(asNumber(token));
    }
    uint64_t iterationSuper(uint64_t cls) {
        const auto root=scalarClasses[0];
        if (!cls || cls==root) return 0;
        if (cls==builtinArray) return root;
        auto parent=prototypeSuper(cls);
        return parent ? parent : root;
    }
    uint64_t iterationClass(uint64_t obj) {
        auto owner=prototypeOwners.find(obj);
        if (owner!=prototypeOwners.end()) return iterationSuper(owner->second);
        const auto& classes=domains[0].classes;
        const auto h=payload(obj);
        switch(tag_of(obj)) {
        case 0: case 1: case 2: return scalarClasses[3];
        case 3: return scalarClasses[5];
        case 6: return scalarClasses[4];
        case 7: {
            auto cls=objClassAtom[h] ? objClassAtom[h] : findClass(objClass[h]);
            return cls ? cls : scalarClasses[0];
        }
        case 8: return functionClass(obj);
        case 9: return vectorData[h].type ? vectorData[h].type->cls : builtinArray;
        case 10: return classes.at("Class");
        default: return 0;
        }
    }
    uint64_t iterationOwner(uint64_t receiver,unsigned depth) {
        while (auto p=delegateOf(receiver)) {
            if (--depth==0) return p;
            receiver=p;
        }
        auto cls=iterationClass(receiver);
        for (unsigned i=1;i<depth && cls;++i) cls=iterationSuper(cls);
        auto p=prototypes.find(cls);
        return p==prototypes.end() ? 0 : p->second;
    }
    bool nextPrototype(uint64_t receiver,uint64_t token) {
        unsigned depth=1;
        while (auto p=delegateOf(receiver)) {
            if (depth>64) return false;
            if (depth>=iterationDepth(token) && nextOnDelegate(p,token,depth)) return true;
            receiver=p;
            ++depth;
        }
        if (prototypes.empty()) return false;
        if (tag_of(receiver)==9 && !vectorData[payload(receiver)].type) {
            // Creating a prototype in an unrelated class must not add
            // hierarchy walks to every ordinary Array.for-each loop.
            if ((!objectPrototype || objects[payload(objectPrototype)].empty()) &&
                (!arrayPrototype || (arrays[payload(arrayPrototype)].empty() &&
                                     namedEntries(payload(arrayPrototype)).empty()))) return false;
        } else if (prototypeFields.empty()) return false;
        auto current=iterationDepth(token);
        auto cls=iterationClass(receiver);
        for (;cls && depth<=64;++depth,cls=iterationSuper(cls)) {
            if (depth<current) continue;
            auto p=prototypes.find(cls);
            if (p==prototypes.end()) continue;
            auto h=payload(p->second);
            auto index=depth==current ? uint32_t(payload(token)) : 0u;
            size_t next=0;
            if (tag_of(p->second)==9) next=nextArrayIndex(h,index);
            else {
                const auto& fields=tag_of(p->second)==8 ? functionValues(p->second) : objects[h];
                size_t count=fields.hasHidden() ? iterKeysOf(p->second).size() : fields.size();
                if (index<count) next=size_t(index)+1;
            }
            if (next) {
                iterIdx=(uint64_t(depth)<<32) | next;
                return true;
            }
        }
        return false;
    }
    uint64_t prototypeSuper(uint64_t cls) {
        if (atomMeta(cls)) return superAtomOf(cls);
        // The built-in class table predates the ABC atom metadata.
        auto m=classMeta.find(objClass[payload(cls)]);
        return m!=classMeta.end() && !m->second.super.empty()
            ? findClassInDomain(0,m->second.super) : 0;
    }
    uint64_t classPrototype(uint64_t cls) {
        auto& obj=prototypes[cls];
        if (!obj) {
            if (cls==methodClosureClass || cls==domains[0].classes.at("Function"))
                obj=addHostFn([](uint64_t,int,uint64_t*){return pack(5,0);},"Function.prototype");
            else obj=cls==builtinArray ? newArray(0) : newObject("Object");
            prototypeOwners[obj]=cls;
            if (cls==scalarClasses[0]) objectPrototype=obj;
            if (cls==builtinArray) arrayPrototype=obj;
        }
        return obj;
    }
    bool readPrototype(uint64_t obj,const std::string& name,uint64_t& out,bool existence=false) {
        if (auto owner=delegateOf(obj)) return readDelegate(owner,name,out,existence);
        if (tag_of(obj)==10 && name=="prototype") {
            out=classPrototype(obj);
            return true;
        }
        if (tag_of(obj)!=7 && tag_of(obj)!=9) return false;
        // Array.prototype stores indexed entries in its dense array, not
        // the named-property table. Its holes continue to Object.prototype.
        if (tag_of(obj)==9 && !vectorData[payload(obj)].type && !prototypes.empty() &&
            !name.empty() && name[0]>='0' && name[0]<='9') {
            size_t i;
            auto p=prototypes.find(builtinArray);
            if (p!=prototypes.end() && p->second!=obj && arrayIndex(name,i)) {
                const auto& values=arrays[payload(p->second)];
                if (i<values.size() && values[i]!=arrayHole()) {
                    out=values[i];
                    return true;
                }
            }
        }
        if (name!="constructor" && (prototypeFields.empty() || !prototypeFields.count(name))) return false;
        auto h=payload(obj);
        auto owner=prototypeOwners.find(obj);
        auto cls=owner!=prototypeOwners.end() ? owner->second :
                 tag_of(obj)==9 ? builtinArray :
                 objClassAtom[h] ? objClassAtom[h] : findClass(objClass[h]);
        if (owner!=prototypeOwners.end()) {
            if (name=="constructor") { out=cls; return true; }
            cls=prototypeSuper(cls);
        }
        if (cls && name=="constructor") {
            out=cls;
            auto proto=prototypes.find(cls);
            if (proto!=prototypes.end()) {
                const auto p=payload(proto->second);
                if (tag_of(proto->second)==7 && objects[p].count(name)) out=objects[p][name];
                if (tag_of(proto->second)==9 && namedEntries(p).count(name)) out=namedEntries(p).at(name);
            }
            return true;
        }
        for (int i=0; cls && i<64; ++i,cls=prototypeSuper(cls)) {
            auto proto=prototypes.find(cls);
            if (proto==prototypes.end()) continue;
            if (tag_of(proto->second)==9) {
                const auto& fields=namedEntries(payload(proto->second));
                auto value=fields.find(name);
                if (value!=fields.end()) { out=value->second; return true; }
                continue;
            }
            const auto& fields=tag_of(proto->second)==8 ? functionValues(proto->second) : objects[payload(proto->second)];
            auto value=fields.find(name);
            if (value!=fields.end()) {
                out=value->second;
                return true;
            }
        }
        return false;
    }
    uint64_t deleteClassField(uint64_t obj,const std::string& name) {
        if (!scriptField(payload(obj),name)) return pack(3,!as3rt_has_own_prop(obj,name));
        eraseField(payload(obj),name);
        return pack(3,1);
    }
    std::unordered_map<uint64_t,std::unordered_set<std::string>> nativeReadOnly;
    bool rejectGlobalAssignment(uint64_t obj,const char* name) {
        if (tag_of(obj)!=7 || !name || domains.empty() || obj!=dom(curDomain()).globalAtom)
            return false;
        // findproperty returns the script global for class definitions.
        // setproperty cannot overwrite the binding, even with the same value.
        // Keep initproperty, ordinary lexical variables and object fields separate.
        if (tag_of(as3rt_public_definition(curDomain(),name))!=10 &&
            strcmp(name,"NaN") && strcmp(name,"Infinity") && strcmp(name,"undefined")) {
            // The lexical linker also places imported package classes under
            // a short key. Do not expose this key through getDefinition().
            const auto& fields=objects[payload(obj)];
            auto binding=fields.find(name);
            if (binding==fields.end() || !publicNames.count(binding->second) ||
                tag_of(binding->second)!=10) return false;
        }
        as3rt_raise_error("ReferenceError",std::string("Error #1074: Illegal write to read-only property ")+name+".");
        return true;
    }
    bool rejectClassWrite(uint64_t obj,const char* name) {
        if (tag_of(obj)!=10 || !name) return false;
        if (strcmp(name,"prototype")) {
            auto constants=nativeReadOnly.find(obj);
            if (constants==nativeReadOnly.end() || !constants->second.count(name)) return false;
        }
        auto& props=objects[payload(obj)];
        auto field=props.find(name);
        if (field!=props.end() && tag_of(field->second)==8 && funcs[payload(field->second)].exportedMethod)
            as3rt_raise_error("ReferenceError",std::string("Error #1037: Cannot assign to a method ")+name+".");
        else as3rt_raise_error("ReferenceError",std::string("Error #1074: Illegal write to read-only property ")+name+".");
        return true;
    }
    enum ReadResult { Found, Absent, Generic };
    // A Multiname with an explicit candidate also includes public names.
    // Resolve against this particular receiver. Never execute an accessor to
    // decide whether the trait exists or cache a value across reads.
    std::unordered_set<std::string> qualifiedNames;
    const char* selectMember(uint64_t obj,const char* name) {
        // Interface-qualified calls on an implementing receiver dispatch
        // to its public trait, including properties backed by the host.
        if (name && *name && tag_of(obj)==7 && *name!=31) {
            auto sep=strrchr(name,':');
            if (sep && sep>name && sep[1] && !objects[payload(obj)].count(name)) {
                auto type=findClass(std::string(name,sep));
                auto info=type ? atomMeta(type) : nullptr;
                if (info && (info->instanceFlags & 4)) {
                    auto cls=objClassAtom[payload(obj)];
                    for (int depth=0; cls && depth<32; ++depth,cls=superAtomOf(cls))
                        if (implementsInterface(cls,type)) return sep+1;
                }
            }
        }
        if (!name || name[0]!='\x1f' || name[1]!='M') return name;
        auto qualified=name+2;
        auto field=strrchr(qualified,'\x1f');
        if (!field) return name;
        auto declared=[&](const char* key) {
            auto op=accessFor(obj,key);
            return op && (op->method || op->getter || op->setter || op->slot>=0);
        };
        const char* match=nullptr;
        for (;;) {
            auto end=strchr(qualified,'\x1e');
            const char* key=end ? qualifiedNames.emplace(qualified,end).first->c_str() : qualified;
            if (declared(key)) {
                if (match) {
                    as3rt_raise_error("ReferenceError",std::string("Error #1008: Ambiguous reference to ")+(field+1)+".");
                    return name;
                }
                match=key;
            }
            if (!end) break;
            qualified=end+1;
        }
        return match ? match : field+1;
    }
    // The read cache stores a location, never an AS3 value. A new class,
    // new key, deleted property, native binding, or detached table takes
    // the ordinary lookup path. Slot arrays may move, so keep their index.
    struct ReadHint {
        const char* name=nullptr;
        uint64_t object=0,cls=0,revision=0,fields=0,methods=0;
        const uint64_t* cell=nullptr;
        int slot=-1;
        StableFieldRead miss=nullptr;
    };
    std::vector<ReadHint> lastReads=std::vector<ReadHint>(2048);
    void rememberRead(ReadHint* hint,uint64_t obj,const Access& op,const uint64_t* cell) {
        if (!hint || !op.literal || op.statics || op.hasTail || tag_of(op.cls)!=10) return;
        auto h=payload(obj);
        const auto& fields=native[h];
        if (fields.fn && (!fields.stable || !fields.stableMiss || !fields.stableMiss(op.exact()))) return;
        // A public script shadow and a private trait can share a spelling.
        // Do not bypass shadow resolution when that key is already present.
        if (cell && (binding[h].revision!=traitRevision || !binding[h].traits ||
                     binding[h].traits->nonPublic.count(op.exact()))) return;
        if (!cell && objects[h].count(op.exact())) return;
        *hint={op.site,obj,op.cls,traitRevision,objects[h].shape(),methods[h].shape(),
               cell,op.slot,fields.stableMiss};
    }
    uint64_t readLiteral(uint64_t obj,const char* name) {
        if (tag_of(obj)!=7 || !name || *name=='\x1f') return readChain(obj,name);
        auto h=payload(obj);
        // A crowd executes the same literal on many distinct instances.
        // Reuse the class binding before probing a per-object location.
        // A getter is always invoked; any instance override, native resolver,
        // stale class or changed domain falls through to normal resolution.
        const auto cls=objClassAtom[h];
        if (cls && *name && !LookupProfile::enabled) {
            const auto& hot=sites[siteHash(name,payload(cls)*2)&(sites.size()-1)];
            if (hot.site==name && hot.cls==cls && !hot.statics && hot.literal &&
                hot.revision==traitRevision) {
                if (hot.getter) return exposeClass(invokeMember(hot.getter,obj,0,nullptr));
                if (hot.slot>=0 && !hot.method && !native[h].fn && methods[h].empty() &&
                    objects[h].empty()) {
                    const auto& slots=slotArrays[h];
                    if (size_t(hot.slot)<slots.size()) return exposeClass(slots[hot.slot]);
                }
            }
        }
        auto& hint=lastReads[siteHash(name,h)&(lastReads.size()-1)];
        if (hint.name==name && hint.object==obj && hint.revision==traitRevision &&
            hint.cls==objClassAtom[h] && hint.fields==objects[h].shape() &&
            hint.methods==methods[h].shape() && hint.miss==native[h].stableMiss &&
            (!native[h].fn || (native[h].stable && hint.miss))) {
            LookupProfile::mark(6,name);
            if (hint.cell) return exposeClass(*hint.cell);
            const auto& slots=slotArrays[h];
            if (size_t(hint.slot)<slots.size()) return exposeClass(slots[hint.slot]);
        }
        LookupProfile::mark(7,name);
        return readChain(obj,name,&hint);
    }
    ReadResult readSite(uint64_t obj,const char* name,uint64_t& out,bool holder=false,bool lexical=false,
                        ReadHint* hint=nullptr,Access* linked=nullptr) {
        if (tag_of(obj)==9 && name && !strcmp(name,"length")) {
            if (!holder) out=pack(1,uint32_t(arrays[payload(obj)].size()));
            return Found;
        }
        auto op=linked?linked:accessFor(obj,name);
        if (!op) {
            if (tag_of(obj)==7 && name && native[payload(obj)].read(name,out)) return Found;
            LookupProfile::mark(1,name);
            return Generic;
        }
        auto h=payload(obj);
        if (op->getter || (holder && op->setter)) {
            LookupProfile::mark(11,name);
            if (!holder) out=invokeMember(op->getter,obj,0,nullptr);
            return Found;
        }
        if (const auto& fields=native[h]; fields.fn && fields.read(op->exact(),out)) {
            LookupProfile::mark(13,name);
            return Found;
        }
        // The dynamic maps contain only per-instance values or overrides.
        auto& custom=methods[h];
        auto& props=objects[h];
        if (!op->statics && !custom.empty()) {
            if (auto fn=custom.cached(op->exact(),op->text->methods)) {
                if (!holder) out=bindMethod(obj,*fn);
                return Found;
            }
        }
        if (op->method) {
            if (!holder) out=memberReference(obj,op->exact(),op->method);
            return Found;
        }
        // An ordinary pushscope exposes declared traits. Dynamic fields
        // are available through this[key] but do not bind free names.
        const bool traitsOnly=lexical && !op->statics && op->slot<0;
        if (!props.empty()) {
            if (tag_of(obj)==7 && objClass[h]=="Dictionary") {
                auto p=findField(obj,op->exact());
                if (p!=props.end()) {
                    if (traitsOnly && scriptField(h,p->first)) return Absent;
                    out=p->second; return Found;
                }
            } else if (auto p=props.cached(op->exact(),op->text->fields); p && !privateShadow(h,op->exact())) {
                if (traitsOnly && scriptField(h,op->exact())) return Absent;
                rememberRead(hint,obj,*op,p);
                out=*p; return Found;
            }
        }
        if (op->hasTail) {
            if (!op->statics && !custom.empty()) {
                auto fn=custom.find(op->tail());
                if (fn!=custom.end()) {
                    if (!holder) out=bindMethod(obj,fn->second);
                    return Found;
                }
            }
            if (!props.empty()) {
                auto p=findField(obj,op->tail());
                if (p!=props.end()) {
                    if (traitsOnly && scriptField(h,p->first)) return Absent;
                    out=p->second; return Found;
                }
            }
        }
        if (op->slot>=0) {
            if (!holder) {
                const auto& slots=slotArrays[h];
                if (slots.empty()) return Generic;
                rememberRead(hint,obj,*op,nullptr);
                out=size_t(op->slot)<slots.size()?slots[op->slot]:pack(5,0);
            }
            return Found;
        }
        // Native setters are declared traits even before the first write.
        // Otherwise findproperty can silently assign the global object.
        if (holder) {
            auto hooks=propHooks.find(h);
            if (hooks!=propHooks.end() && hooks->second.count(op->exact())) return Found;
        }
        if (!op->statics && !op->setter) {
            if (auto fn=importedMethod(h,op->exact())) {
                if (!holder) out=memberReference(obj,op->exact(),fn);
                return Found;
            }
        }
        if (!traitsOnly && readPrototype(obj,op->exact(),out)) return Found;
        if (objClass[h]=="XML" || objClass[h]=="XMLList") return Generic;
        return Absent;
    }
    uint64_t readChain(uint64_t obj,const char* name,ReadHint* hint=nullptr) {
        name=selectMember(obj,name);
        if (tag_of(obj)==8) return functionRead(obj,name?name:"",true);
        // A static multiname with name-index zero represents E4X's '*'.
        if (name && !*name && tag_of(obj)==7 &&
            (objClass[payload(obj)]=="XML" || objClass[payload(obj)]=="XMLList"))
            return callMethod(obj,"children",0,nullptr);
        uint64_t value=pack(5,0);
        auto status=readSite(obj,name,value,false,false,hint);
        if (status==Generic) {
            value=lookupPropChain(obj,name?name:"");
            // E4X child projection is an empty list if a tag is absent.
            // Keep host queries, attributes and numeric indexing separate.
            if (tag_of(value)==5 && !hasThrown && tag_of(obj)==7 && name && *name &&
                *name!='@' && (*name<'0' || *name>'9') &&
                (objClass[payload(obj)]=="XML" || objClass[payload(obj)]=="XMLList")) {
                auto list=newObject("XMLList");
                objects[payload(list)]["length"]=pack(1,0);
                return list;
            }
        }
        // These shared Object.prototype functions are synthesized by the
        // runtime. A literal getproperty and a runtime key must agree.
        if (status!=Found && tag_of(value)==5 && !hasThrown && tag_of(obj)==7 && name &&
            (!strcmp(name,"valueOf") || !strcmp(name,"toLocaleString")))
            objectReference(obj,name,value);
        // A statically named AS3 read has the same sealed-object rule as
        // obj[key]. Neither a declared undefined value nor a host inspection
        // (getProperty) is a missing trait. Scope resolution also uses
        // readSite and must be free to continue to outer lexical scopes.
        if (status==Absent && tag_of(value)==5 && !hasThrown && name && as3rt_is_sealed(obj)) {
            if (traceMisses) traceReceiver(0,name);
            as3rt_raise_error("ReferenceError",std::string("Error #1069: Property ")+name+
                              " not found on "+std::string(objClass[payload(obj)])+".");
        }
        return exposeClass(value);
    }
    static int numericCast(const char* name) {
        if (!name) return 0;
        switch (*name) {
        case 'i': return !strcmp(name,"int") ? 1 : 0;
        case 'u': return !strcmp(name,"uint") ? 2 : 0;
        case 'N': return !strcmp(name,"Number") ? 3 : 0;
        default: return 0;
        }
    }
    static const std::string& numericName(int kind) {
        static const std::string labels[]={"","int","uint","Number"};
        return labels[kind];
    }
    uint64_t readScope(const uint64_t* scope,int count,const char* name,bool holder,
                       int strict=0,const char* fallback=nullptr) {
        LookupProfile::mark(3,name);
        for (int i=count-1;i>=0;--i) {
            // The display parent is not an enclosing scope. Unqualified
            // reads and writes must resolve at the same lexical level.
            const bool dynamic=isWithScope(scope[i]);
            uint64_t obj=scopeValue(scope[i]),value=pack(5,0);
            auto selected=selectMember(obj,name);
            auto status=readSite(obj,selected,value,holder,!dynamic && (strict || holder));
            // The closures may have distinct local activations. A successful
            // lookup (including undefined), or a dynamic fallback, needs the
            // exact activation and cannot share the previous observation.
            if (ListenerProbe::active && status!=Absent && tag_of(obj)==7 &&
                binding[payload(obj)].domain==activationDomain)
                ListenerProbe::reject("captured variable");
            if (hasThrown) return pack(5,0);
            // A declared slot whose value is undefined still shadows outer
            // lexicals. Looking it up again loads an unrelated global.
            if (status==Found) return holder?obj:value;
            if (status==Generic) {
                if (holder) ListenerProbe::reject("dynamic holder");
                // Generic host/activation objects also stop at the object.
                // Do not run a getter to select the destination of a write.
                if (!holder) value=lookupPropChain(obj,selected?selected:"");
                if (hasThrown) return pack(5,0);
                if (tag_of(value)!=5 || propExists(obj,selected?selected:""))
                    return holder ? obj : value;
                if (hasThrown) return pack(5,0);
            }
            // Lexically inherited class methods are looked up after
            // the current class, before moving to the outer global.
            if (!dynamic && tag_of(obj)==10 && selected) {
                auto base=superAtomOf(obj);
                for (int depth=0; tag_of(base)==10 && depth<32; ++depth,base=superAtomOf(base)) {
                    const auto names=staticBindings.find(payload(base));
                    if (names!=staticBindings.end() && names->second.count(selected) &&
                        methods[payload(base)].count(selected))
                        return holder ? base : readChain(base,selected);
                }
            }
        }
        LookupProfile::mark(4,name);
        if (holder) {
            ListenerProbe::reject("global holder");
            // This is after the full lexical search (including with).
            // Never cache a binding across a script write or a domain change.
            if (int kind=numericCast(name))
                return findPropHolder(scope,0,numericName(kind),strict,count);
            ScopedName key(names,name?name:"");
            return findPropHolder(scope,0,key.value,strict,count);
        }
        if (auto cls=cachedClass(name)) return cls;
        return scopeLookup(scope,0,name?name:"",strict!=0,fallback);
    }
    // Monomorphic method calls need only the binding, not a method
    // closure. An instance with its own methods still needs normal lookup,
    // including any public override of a qualified trait.
    uint64_t invokeLiteral(uint64_t obj,const char* name,int argc,uint64_t* argv) {
        const auto tag=tag_of(obj);
        if ((tag==7 || tag==10) && name && *name && *name!='\x1f' && !LookupProfile::enabled) {
            const bool statics=tag==10;
            const auto h=payload(obj);
            auto cls=statics?obj:objClassAtom[h];
            if (cls) {
                const auto& hot=sites[siteHash(name,payload(cls)*2+statics)&(sites.size()-1)];
                if (hot.site==name && hot.cls==cls && hot.revision==traitRevision &&
                    hot.literal && hot.statics==statics && hot.method &&
                    (statics || methods[h].empty()))
                    return invokeMember(hot.method,obj,argc,argv);
            }
        }
        return invokeSite(obj,name,argc,argv);
    }
    uint64_t arraySearch(size_t ai, bool reverse, int argc, uint64_t* argv) {
        const auto* type=vectorData[ai].type;
        const auto needle = argc ? argv[0] : pack(5, 0);
        // Coercion may invoke user code through an Array or Date.
        // Take the search range after any receiver mutation.
        const int32_t start=argc>1 ? int32_t(asInt(argv[1])) : 0;
        const auto& items = arrays[ai];
        int64_t length=int64_t(items.size());
        int64_t from=argc>1 ? start : (reverse ? length-1 : 0);
        if (from<0) from+=length;
        if (reverse) from=std::min(from,length-1);
        else from=std::max<int64_t>(0,from);
        if (tag_of(needle)>=7 && from>=0 && from<length && (type || !hasInheritedIndices())) {
            // Object, function, array and class atoms compare solely
            // by identity. Vector coercion and fromIndex normalization
            // already ran. No indexed prototype can fill a hole.
            if (!reverse) {
                auto pos=std::find(items.begin()+from,items.end(),needle);
                if (pos!=items.end()) return pack(1,uint32_t(pos-items.begin()));
            } else {
                auto pos=std::find(items.rbegin()+(length-1-from),items.rend(),needle);
                if (pos!=items.rend()) return pack(1,uint32_t(items.rend()-pos-1));
            }
            return pack(1,uint32_t(-1));
        }
        for (auto i=from;i>=0 && i<length;i+=reverse ? -1 : 1) {
            auto value=items[size_t(i)];
            if (value==arrayHole()) value=indexedValue(ai,size_t(i));
            if (strictEquals(value,needle)) return pack(1,uint32_t(i));
        }
        return pack(1, (uint32_t)-1);
    }
    uint64_t applyFunction(uint64_t obj,int argc,uint64_t* argv) {
        if (argc>2) {
            as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch on Function.apply().");
            return pack(5,0);
        }
        const auto receiver=argc ? argv[0] : pack(5,0);
        const auto args=argc>1 ? argv[1] : pack(5,0);
        if (tag_of(args)==4 || tag_of(args)==5) return callFunction(obj,receiver,0,nullptr);
        if (tag_of(args)!=9 || vectorData[payload(args)].type) {
            as3rt_raise_error("TypeError","Error #1116: Second argument to Function.apply must be an Array.");
            return pack(5,0);
        }
        const size_t index=payload(args);
        const auto& source=arrays[index];
        const size_t n=source.size();
        if (!n) return callFunction(obj,receiver,0,nullptr);
        // Callbacks can resize or overwrite their input array. Snapshot before
        // entering script, including on the no-allocation path for short lists.
        std::array<uint64_t,8> local;
        std::vector<uint64_t> extra;
        uint64_t* copy=local.data();
        if (n<=local.size()) std::copy_n(source.data(),n,copy);
        else {
            extra.assign(source.begin(),source.end());
            copy=extra.data();
        }
        // Only holes inherit prototype values. An explicit undefined masks them.
        for (size_t i=0;i<n;++i)
            if (copy[i]==arrayHole()) copy[i]=indexedValue(index,i);
        return callFunction(obj,receiver,int(n),copy);
    }
    uint64_t invokeSite(uint64_t obj,const char* name,int argc,uint64_t* argv) {
        LookupProfile::mark(12,name);
        name=selectMember(obj,name);
        // A named array member can override indexOf. Never bypass such
        // overrides or the Vector element conversion and arity checks.
        if (tag_of(obj)==9 && name && !debugEnabled && argc==1 &&
            (!strcmp(name,"http://adobe.com/AS3/2006/builtin:indexOf") || !strcmp(name,"indexOf"))) {
            const auto id=payload(obj);
            if (!vectorData[id].type && (arrayFields.empty() || namedEntries(id).empty())) {
                ListenerProbe::reject(name);
                return arraySearch(id,false,argc,argv);
            }
        }
        if (tag_of(obj)==8 && name && (!strcmp(name,"apply") ||
              !strcmp(name,"http://adobe.com/AS3/2006/builtin:apply"))) {
            // A non-empty array is mutable by a later listener. Keep the
            // same invalidation barrier as dynamic method dispatch.
            if (ListenerProbe::active && argc>=2 && (argc>2 || tag_of(argv[1])!=9 ||
                    vectorData[payload(argv[1])].type || !arrays[payload(argv[1])].empty()))
                ListenerProbe::reject(name);
            return applyFunction(obj,argc,argv);
        }
        auto op=accessFor(obj,name);
        if (op) {
            auto h=payload(obj);
            if (!op->statics && !methods[h].empty()) {
                auto fn=op->hasTail ? lookupMember(methods[h].view(),op->exact()) :
                                     methods[h].cached(op->exact(),op->text->methods);
                if (fn) return callFunction(*fn,obj,argc,argv);
            }
            if (op->method) return invokeMember(op->method,obj,argc,argv);
            if (op->slot>=0 && objects[h].empty()) {
                const auto& slots=slotArrays[h];
                if (size_t(op->slot)<slots.size()) {
                    auto fn=slots[op->slot];
                    if (tag_of(fn)==8 || tag_of(fn)==10) return callFunction(fn,obj,argc,argv);
                }
            }
        }
        return invokeDynamic(obj,name,argc,argv);
    }
    uint64_t invokeDynamic(uint64_t obj,const char* name,int argc,uint64_t* argv) {
        LookupProfile::mark(5,name);
        ScopedName key(names,name?name:"");
        return callMethod(obj,key.value,argc,argv,CallOrigin::Literal);
    }
    // Native classes can declare fields via as3rt_set_prop, e.g. Event.type
    // and Bitmap.bitmapData. Track only new dynamic keys created by script
    // on a class instance, preserving those pre-existing native bindings.
    std::unordered_map<uint64_t,std::unordered_set<std::string>> scriptFields;
    bool scriptField(uint64_t h,const std::string& name) const {
        auto it=scriptFields.find(h);
        return it!=scriptFields.end() && it->second.count(name);
    }
    void writeField(uint64_t obj,const std::string& name,uint64_t value,bool script) {
        if (!prototypeOwners.empty() && prototypeOwners.count(obj)) {
            prototypeFields.insert(name);
            size_t index;
            if (arrayIndex(name,index)) indexedPrototype=true;
        }
        auto h=payload(obj);
        if (tag_of(obj)==7 && objClass[h]=="Dictionary") {
            setDictionary(h,makeString(name),value);
            return;
        }
        if (objects[h].set(name,value) && script &&
            (tag_of(obj)==10 || (tag_of(obj)==7 && objClassAtom[h])))
            scriptFields[h].insert(name);
    }
    // Dynamic keys use public traits plus the calling MultinameL's
    // namespaces. Reflection always uses just the public view. A private
    // declaration must not hide a public base member of the same name.
    struct PublicMember {
        int slot=-1;
        bool constant=false;
        uint64_t getter=0,setter=0,method=0;
        bool present() const { return slot>=0 || method || getter || setter; }
    };
    const char* lateNames=nullptr;
    uint64_t lateCaller=0;
    bool lexicalAccess(const std::string& ns,int domain) {
        if (!activeAot || ns.empty() || (ns[0]==5 && domain!=curDomain())) return false;
        if (lateNames && activeAot==lateCaller) {
            for (const char* p=lateNames; *p; ) {
                const char* end=strchr(p,'\x1e');
                size_t n=end?size_t(end-p):strlen(p);
                if (ns.size()==n && !memcmp(ns.data(),p,n)) return true;
                if (!end) break;
                p=end+1;
            }
            return false;
        }
        auto scope=methodScopes.find(activeAot);
        if (scope==methodScopes.end()) return false;
        const auto& allowed=*scope->second;
        return std::find(allowed.begin(),allowed.end(),ns)!=allowed.end();
    }
    // Late this[key] uses its ABC namespace set. A private declaration
    // renamed to avoid a shadow still has its original public spelling here.
    std::unordered_map<uint64_t,std::unordered_map<std::string,std::string>> privateKeys;
    void registerPrivateKey(uint64_t cls,const std::string& key) {
        if (key.size()<4 || key[0]!='\x1f' || key[1]!='P') return;
        auto split=key.rfind('\x1f');
        if (split>1) privateKeys[cls][key.substr(split+1)]=key;
    }
    const std::string& privateKey(uint64_t cls,const std::string& name) const {
        auto owner=privateKeys.find(cls);
        if (owner==privateKeys.end()) return name;
        auto entry=owner->second.find(name);
        return entry==owner->second.end() ? name : entry->second;
    }
    PublicMember visibleMember(uint64_t h,const std::string& name,bool lexical) {
        PublicMember member;
        auto cls=objClassAtom[h];
        for (int depth=0;cls && depth<32;++depth,cls=superAtomOf(cls)) {
            auto* meta=atomMeta(cls);
            if (!meta) break;
            const auto& fields=meta->nonPublic;
            const auto hidden=std::find_if(fields.begin(),fields.end(),
                [&](const auto& field){ return field.first==name; });
            if (hidden!=fields.end() && !(lexical && lexicalAccess(hidden->second,meta->domainId))) continue;
            const auto& physical=hidden!=fields.end() ? privateKey(cls,name) : name;
            for (const auto& [key,slot]:meta->slots) if (key==physical) {
                member.slot=slot;
                const auto& constants=meta->constants;
                member.constant=std::find(constants.begin(),constants.end(),name)!=constants.end();
                return member;
            }
            const auto fn=instanceFunctions(payload(cls),physical);
            if (fn.method && fn.method!=objectDefault(name)) {
                member.method=fn.method;
                return member;
            }
            if (!member.getter) member.getter=fn.getter;
            if (!member.setter) member.setter=fn.setter;
            if (member.getter && member.setter) break;
        }
        return member;
    }
    void storeSlot(uint64_t h,int slot,uint64_t value,bool script) {
        // User conversions can throw or re-enter the VM. Reacquire the
        // slot storage only after a successful conversion.
        value=coerceSlot(h,slot,value,script);
        if (script && hasThrown) return;
        auto& slots=slotArrays.writable(h);
        if (size_t(slot)>=slots.size()) slots.resize(size_t(slot)+1,pack(5,0));
        slots[slot]=value;
    }
    // The caller has resolved an exact instance trait. An instance hook,
    // dynamic override, native receiver or setter must still see the write.
    // Do not use this path for per-object slot mappings or XML attributes.
    bool writeInstanceSlot(uint64_t h,const Traits& traits,const std::string& name,
                           int slot,uint64_t value,bool script=false) {
        if (slot<0 || debugEnabled || native[h].fn || !objects[h].empty() ||
            (!name.empty() && name.front()=='@') || propHooks.count(h) ||
            slotNames.count(h) || setterMap.count(h) || lookupMember(traits.setters,name))
            return false;
        storeSlot(h,slot,value,script);
        return true;
    }
    // Literal QNames, initializers and raw host reads retain their separate
    // access path. Return true when the read or write is fully handled.
    bool publicProperty(uint64_t obj,const std::string& name,uint64_t& value,bool writing) {
        auto h=payload(obj);
        if (!objClassAtom[h]) return false;
        auto t=resolveTraits(h);
        if (!t || t->instanceFlags<0) return false;
        auto fail=[&](const char* message) {
            if (traceMisses) fprintf(stderr,"[member] owner=%s field=%s kind=%s scope=%s\n",
                        objClass[h].c_str(),name.c_str(),writing?"write":"read",lateNames?lateNames:"-");
            as3rt_raise_error("ReferenceError",std::string(message)+name+".");
            return true;
        };
        const bool hidden=t->nonPublic.count(name)!=0;
        PublicMember m;
        if (hidden) {
            m=visibleMember(h,name,true);
        } else {
            auto slot=t->slots.find(name);
            if (slot!=t->slots.end()) {
                if (writing && t->constants.count(name))
                    return fail("Error #1074: Illegal write to read-only property ");
                return writing && writeInstanceSlot(h,*t,name,slot->second,value,true);
            }
            auto getter=t->getters.find(name);
            if (getter!=t->getters.end()) m.getter=getter->second;
            auto setter=t->setters.find(name);
            if (setter!=t->setters.end()) m.setter=setter->second;
            auto fn=t->methods.find(name);
            if (fn!=t->methods.end() && fn->second!=objectDefault(name)) m.method=fn->second;
        }
        if (m.present()) {
            if (writing && m.method) return fail("Error #1037: Cannot assign to a method ");
            if (writing && (m.constant || (m.getter && !m.setter)))
                return fail("Error #1074: Illegal write to read-only property ");
            if (!writing && m.setter && !m.getter)
                return fail("Error #1077: Illegal read of write-only property ");
            if (!hidden) return false;
            if (m.slot>=0) {
                if (writing) storeSlot(h,m.slot,value,true);
                else {
                    auto& slots=slotArrays[h];
                    value=size_t(m.slot)<slots.size()?slots[m.slot]:pack(5,0);
                }
            } else if (m.method) value=bindMethod(obj,m.method);
            else if (writing) callFunction(m.setter,obj,1,&value);
            else value=callFunction(m.getter,obj,0,nullptr);
            return true;
        }
        const bool sealed=(t->instanceFlags&1)!=0;
        // A runtime key is a literal spelling. Do not feed "one:field"
        // through the static QName tail fallback used by legacy code.
        const bool exact=name.find_first_of(".:/")!=std::string::npos ||
                         (!name.empty() && name[0]=='@');
        if (!hidden && ((!sealed && !exact) || hasBinding(h,name,true))) return false;
        auto field=objects[h].find(name);
        if (field!=objects[h].end()) {
            if (!hidden && !exact) return false;
            if (writing) writeField(obj,name,value,true);
            else value=field->second;
            return true;
        }
        uint64_t inherited=0;
        if (native[h].read(name,inherited)) {
            if (!writing) value=inherited;
            return !writing;
        }
        if (!writing && readPrototype(obj,name,inherited)) {
            value=inherited;
            return true;
        }
        if (sealed) return fail(writing ? "Error #1056: Cannot create property " :
                                           "Error #1069: Property not found ");
        if (writing) {
            if (hidden) havePrivateShadows=true;
            writeField(obj,name,value,true);
        } else value=pack(5,0);
        return true;
    }
    // An AVM2 trait remains bound even when its slot contains undefined.
    // Neither enumeration nor deletion may call a getter to test existence.
    bool hasBinding(uint64_t h,const std::string& name,bool instance) {
        auto bound=[&](const auto& table) {
            auto it=table.find(h);
            return it!=table.end() && it->second.count(name);
        };
        if (methods[h].count(name) || bound(slotNames) || bound(getterMap) ||
            bound(setterMap) || bound(propHooks)) return true;
        if (!instance) return false;
        const auto* t=resolveTraits(h);
        if (!t) return false;
        if (t->nonPublic.count(name)) return visibleMember(h,name,false).present();
        if (t->slots.count(name) || t->getters.count(name) || t->setters.count(name)) return true;
        auto fn=t->methods.find(name);
        // Inherited Object members participate in "in" but are not own
        // properties. An actual override remains a class binding.
        return fn!=t->methods.end() && fn->second!=objectDefault(name);
    }
    uint64_t deleteInstanceField(uint64_t obj,const std::string& name,bool lexical=false) {
        auto h=payload(obj);
        if (lexical && objClassAtom[h]) {
            auto t=resolveTraits(h);
            if (t && t->nonPublic.count(name) && visibleMember(h,name,true).present()) return pack(3,0);
        }
        if (hasBinding(h,name,true)) return pack(3,0);
        if (!objects[h].count(name)) return pack(3,!as3rt_is_sealed(obj));
        eraseField(h,name);
        return pack(3,1);
    }
    void eraseField(uint64_t h,const std::string& name) {
        objects[h].erase(name);
        auto it=scriptFields.find(h);
        if (it!=scriptFields.end() && it->second.erase(name) && it->second.empty())
            scriptFields.erase(it);
    }
    // initproperty may initialize a const only in its declaring initializer.
    // A late-bound name and a literal name must use the same slot and coercion.
    bool initializeConstant(uint64_t obj,const std::string& name,uint64_t value) {
        if (!activeAot || tag_of(obj)!=7) return false;
        auto h=payload(obj);
        auto cls=objClassAtom[h];
        auto traits=cls ? resolveTraits(h) : nullptr;
        if (!traits || !traits->constants.count(name)) return false;
        auto slot=traits->slots.find(name);
        if (slot==traits->slots.end() || slot->second<0) return false;
        for (int depth=0;cls && depth<64;++depth,cls=superAtomOf(cls)) {
            auto meta=atomMeta(cls);
            if (!meta || std::find(meta->constants.begin(),meta->constants.end(),name)==meta->constants.end()) continue;
            auto ctor=objects[payload(cls)].find("ctor");
            if (ctor==objects[payload(cls)].end() || tag_of(ctor->second)!=8 ||
                funcs[payload(ctor->second)].aotAddr!=activeAot) return false;
            storeSlot(h,slot->second,value,true);
            return true;
        }
        return false;
    }
    void writeSite(uint64_t obj,const char* name,uint64_t value,bool assignment=false) {
        name=selectMember(obj,name);
        if (hasThrown || (assignment && rejectGlobalAssignment(obj,name)) || rejectClassWrite(obj,name)) return;
        if (!assignment && name && initializeConstant(obj,name,value)) return;
        auto op=accessFor(obj,name);
        if (op) {
            auto h=payload(obj);
            switch (op->text->write) {
            case MemberNames::Method:
                as3rt_raise_error("ReferenceError","Error #1037: Cannot assign to a method "+op->exact()+".");
                return;
            case MemberNames::Getter:
            case MemberNames::Constant:
                if (assignment || op->text->write==MemberNames::Getter) {
                    as3rt_raise_error("ReferenceError","Error #1074: Illegal write to read-only property "+op->exact()+".");
                    return;
                }
                break;
            case MemberNames::Sealed:
                // Hooked properties and native backing fields are checked in
                // setProperty, after any setter has been given the write.
                if (!native[h].fn && !propHooks.count(h) && !slotNames.count(h) &&
                    !objects[h].count(op->exact()) && !methods[h].count(op->exact())) {
                    as3rt_raise_error("ReferenceError","Error #1056: Cannot create property "+op->exact()+
                                      " on "+objClass[h]+".");
                    return;
                }
                break;
            default: break;
            }
            if (!native[h].fn && !propHooks.count(h)) {
                if (op->setter) {
                    invokeMember(op->setter,obj,1,&value);
                    return;
                }
                if (op->slot>=0 && (!objects[h].count(op->exact()) || privateShadow(h,op->exact()))) {
                    if (size_t(op->slot)<slotArrays[h].size()) {
                        storeSlot(h,op->slot,value,true);
                        return;
                    }
                }
                // Dynamic fields such as mutable geometry coordinates have
                // already passed the native, hook and setter checks above.
                // Respect any explicit per-object slot name installed by ABC.
                if (op->slot<0 && !slotNames.count(h)) {
                    writeField(obj,op->exact(),value,true);
                    return;
                }
            }
        }
        setProperty(obj,name?name:"",value,true);
    }
    uint64_t getProperty(uint64_t objIn, std::string_view nameIn) {
        uint64_t obj=objIn;
        ScopedName key(names,nameIn);
        auto& name=key.value;
        if (tag_of(obj)==8) return functionRead(obj,name,false);
        if (name=="0" && tag_of(obj)==7 && objClass[payload(obj)]=="XML") return obj;
        // 属性命名空间访问（E4X @attr）：仅对 XML/XMLList 保留 "@" 前缀；其它对象回退为普通属性名
        if (!name.empty() && name[0] == '@') {
            bool isXml = (tag_of(obj) == 7 && (objClass[payload(obj)] == "XML" || objClass[payload(obj)] == "XMLList"));
            if (!isXml) name = name.substr(1);
        }
        if (debugEnabled && tag_of(obj) == 7 && objClass[payload(obj)] == "XMLVariable")
            fprintf(stderr, "[rt] getProperty XMLVariable name=[%s]%c", name.c_str(), 10);
        if (debugEnabled && name == "picUrl" && tag_of(obj) == 7 && objClass[payload(obj)].find("MapVO") != std::string::npos) {
            uint64_t pv = (objects[payload(obj)].count("picUrl")) ? objects[payload(obj)]["picUrl"] : pack(5, 0);
            fprintf(stderr, "[rt] MapVO.picUrl tag=%d keys:", tag_of(pv));
            for (auto& k : objects[payload(obj)]) fprintf(stderr, " %s", k.first.c_str());
            fprintf(stderr, "%c", 10);
        }
        if (tag_of(obj) == 7 || tag_of(obj) == 10) {
            auto h = payload(obj);
            { uint64_t gv = 0; if (tryGetter(obj, name, gv)) { if (debugEnabled && (name == "bytes" || name == "movieClipData")) fprintf(stderr, "[rt] getProperty %s via getter cls=%s\n", name.c_str(), objClass[h].c_str()); return gv; } }
            { uint64_t value=0; if (native[h].read(name,value)) return value; }
            auto& m = methods[h];
            auto mi = m.find(name);
            // 方法绑定优先（AS3 取方法引用时绑定 receiver）
            if (mi != m.end() && objClass[h] != "Host" &&
                (tag_of(obj)!=10 || !objects[h].count(name))) return bindMethod(obj, mi->second);
            if (auto fn=classMethod(h,name)) return memberReference(obj,name,fn);
            auto& p = objects[h];
            auto it = findField(obj,name);
            if (it != p.end()) return it->second;
            if (debugEnabled && name == "id" && objClass[h].find("FighterVO") != std::string::npos) {
                const auto& slots = slotArrays[h];
                fprintf(stderr, "[rt] getProperty FighterVO.id h=%llu sid=%d arrsz=%zu vtag=%d%c", (unsigned long long)h, slotIdFor(h, "id"), slots.size(), (slots.size() > 1) ? tag_of(slots[1]) : -1, 10);
            }
            if (debugEnabled && name.find("_mainMc") != std::string::npos) {
                int sid = slotIdFor(h, name);
                int vtag = -1;
                const auto& slots = slotArrays[h];
                if (sid >= 0 && (size_t)sid < slots.size()) vtag = tag_of(slots[(size_t)sid]);
                fprintf(stderr, "[rt] getProperty _mainMc cls=%s h=%llu sid=%d arrsz=%zu vtag=%d%c", objClass[h].c_str(), (unsigned long long)h, sid, slots.size(), vtag, 10);
            }
            if (debugEnabled && name.find("setAssistCtrler") != std::string::npos)
                fprintf(stderr, "[rt] getProperty setAssistCtrler on objtag=%d cls=%s hasMethod=%d%c", tag_of(obj), objClass[h].c_str(), (int)methods[h].count("setAssistCtrler"), 10);
            if (debugEnabled && name == "stageCtrler")
                fprintf(stderr, "[rt] getProperty stageCtrler on objtag=%d cls=%s sid=%d foundSlot=%d%c", tag_of(obj), objClass[h].c_str(), slotIdFor(h, name), !slotArrays[h].empty(), 10);
            // E4X：XML/XMLList 属性简写回退到 @attr（xml.map.@id 亦经由 @-前缀键；xml.map.id 走此回退）
            if (objClass[h] == "XML" || objClass[h] == "XMLList") {
                auto ai = p.find("@" + name);
                if (ai != p.end()) return ai->second;
            }
            {
                std::string tail = tailName(name);
                if (tail != name) {
                    auto mi2 = m.find(tail);
                    if (mi2 != m.end() && objClass[h] != "Host") return bindMethod(obj, mi2->second);
                    auto it2 = findField(obj,tail);
                    if (it2 != p.end()) return it2->second;
                }
            }
            if (name.rfind("__slot", 0) == 0) {
                const auto& slots = slotArrays[h];
                if (!slots.empty()) {
                    int idx = std::atoi(name.c_str() + 6) - 1;
                    if (idx >= 0 && idx < (int)slots.size()) return slots[idx];
                }
            }
            // activation slotNames / class trait 槽名 -> slot 数组（支持 qname 尾名回退）
            int sid = slotIdFor(h, name);
            if (debugEnabled && (name == "bytes" || name == "movieClipData"))
                fprintf(stderr, "[rt] getProperty %s direct cls=%s h=%llu sid=%d ameta=%d\n", name.c_str(), objClass[h].c_str(), (unsigned long long)h, sid, (int)classAtomMeta.count(payload(obj)));
            if (sid >= 0) {
                const auto& slots = slotArrays[h];
                if ((size_t)sid < slots.size()) return slots[(size_t)sid];
                return pack(5, 0);
            }
            uint64_t value=0;
            if (readPrototype(obj,name,value) || objectReference(obj,name,value)) return value;
            return pack(5, 0);
        }
        if (tag_of(obj) == 9) {
            // Array property: "length" 等；方法引用返回绑定 host 函数（供 arr.concat(...) 等非 callprop 路径）
            if (name == "length") return pack(1, arrays[payload(obj)].size() & 0xFFFFFFFF);
            const auto& info=vectorData[payload(obj)];
            if (info.type && name=="fixed") return pack(3,info.fixed);
            if (info.type && name=="constructor") return info.type->cls;
            size_t i;
            if (arrayIndex(name,i)) {
                const auto& items=arrays[payload(obj)];
                if (info.type && i>=items.size()) return vectorError(1125);
                return indexedValue(payload(obj),i);
            }
            const auto& fields=namedEntries(payload(obj));
            auto field=fields.find(name);
            if (field!=fields.end()) return field->second;
            std::string nm = tailName(name);
            static const char* arrMethods[] = {"hasOwnProperty","propertyIsEnumerable","setPropertyIsEnumerable","push","pop","shift","unshift","concat","join","toString","slice","splice","reverse",
                "indexOf","lastIndexOf","forEach","map","filter","every","some","sort","sortOn","insertAt","removeAt","resize"};
            bool isM = false;
            for (const char* s : arrMethods) if (nm == s) { isM = true; break; }
            if (isM) return bindMethod(obj,intrinsicMethod(nm));
            if (info.type) return vectorError(vectorIndexName(name) ? 1125 : 1069);
            uint64_t inherited=0;
            if (readPrototype(obj,name,inherited)) return inherited;
            return pack(5,0);
        }
        if (tag_of(obj) == 6) {
            std::string nm = tailName(name);
            if (nm == "length") return pack(1, uint32_t(stringUnits(obj).size()));
            if (!name.empty() && name[0]>='0' && name[0]<='9' && (name[0]!='0' || name.size()==1)) {
                size_t i=0;
                auto end=name.data()+name.size();
                auto r=std::from_chars(name.data(),end,i);
                if (r.ec==std::errc{} && r.ptr==end) {
                    auto units=stringUnits(obj);
                    if (i<units.size()) return makeString(stringBytes(units.substr(i,1)));
                }
            }
            uint64_t method=0;
            if (objectReference(obj,nm,method)) return method;
            if (stringOperation(nm)) return bindMethod(obj,intrinsicMethod(nm));
        }
        if (tag_of(obj)<=3) {
            auto name=tailNameOf(key.value);
            if (name=="toString" || name=="valueOf" || name=="toLocaleString" ||
                (tag_of(obj)!=3 && (name=="toFixed" || name=="toExponential" || name=="toPrecision"))) {
                auto fn=intrinsicMethod(name);
                // Reading an unboxed Number slot can create a fresh double
                // box each time. Immediate integers retain their identity.
                const auto n=asNumber(obj);
                bool immediate=n>=-268435456. && n<=268435455. && n==std::trunc(n) &&
                               !(n==0 && std::signbit(n));
                return immediate ? bindMethod(obj,fn) : boundClosure(obj,fn);
            }
        }
        return pack(5, 0);
    }
    static std::string tailName(const std::string& n) {
        auto p = n.find_last_of(".:/");
        return p == std::string::npos ? n : n.substr(p + 1);
    }
    // 属性是否存在（即使值为 undefined，例如未赋值的 slot）
    // AS3 property resolution follows class traits and prototypes. A
    // display parent is reachable only through an explicit parent access.
    bool propExists(uint64_t obj, const std::string& name) {
        if (tag_of(obj)!=7 && tag_of(obj)!=10) return false;
        uint64_t h = payload(obj);
        std::string tail = tailNameOf(name);
        auto& m = methods[h];
        if (m.count(name) || (tail != name && m.count(tail))) return true;
        auto& p = objects[h];
        if (p.count(name) || (tail != name && p.count(tail))) return true;
        uint64_t value=0;
        if (native[h].read(name,value)) return true;
        auto hooks=propHooks.find(h);
        if (hooks!=propHooks.end() && hooks->second.count(name)) return true;
        if (slotIdFor(h, name) >= 0) return true;
        // 类链方法/槽
        if (tag_of(obj) == 7) {
            auto* traits=resolveTraits(h);
            if (traits && (lookupMember(traits->methods,name) || lookupMember(traits->getters,name)
                        || lookupMember(traits->setters,name))) return true;
        }
        return false;
    }
    uint64_t lookupPropChain(uint64_t objIn, std::string_view nameIn) {
        uint64_t obj=objIn;
        ScopedName key(names,nameIn);
        auto& name=key.value;
        if (!name.empty() && name[0] == '@') {
            bool isXml = (tag_of(obj) == 7 && (objClass[payload(obj)] == "XML" || objClass[payload(obj)] == "XMLList"));
            if (!isXml) name = name.substr(1);
        }
        if (tag_of(obj) == 9) {
            // Array：getName/方法引用走 getProperty（含绑定 Array 方法 host）
            return getProperty(obj, name);
        }
        if (tag_of(obj)<=3 || tag_of(obj)==6 || tag_of(obj)==8) {
            // Primitive properties and method closures.
            return getProperty(obj, name);
        }
        if (tag_of(obj)!=7 && tag_of(obj)!=10) return pack(5,0);
        auto h = payload(obj);
        { uint64_t gv = 0; if (tryGetter(obj, name, gv)) return gv; }
        { uint64_t value=0; if (native[h].read(name,value)) return value; }
        auto& m = methods[h];
        auto mi = m.find(name);
        if (mi != m.end()) return bindMethod(obj, mi->second);
        if (auto fn=classMethod(h,name)) return memberReference(obj,name,fn);
        auto& p = objects[h];
        auto it = findField(obj,name);
        if (it != p.end()) {
            if (tag_of(it->second) == 8 && m.count(name)) return bindMethod(obj, it->second);
            return it->second;
        }
        if (debugEnabled && name == "id" && objClass[h].find("FighterVO") != std::string::npos) {
            const auto& slots = slotArrays[h];
            fprintf(stderr, "[rt] getProperty FighterVO.id h=%llu sid=%d arrsz=%zu vtag=%d%c", (unsigned long long)h, slotIdFor(h, "id"), slots.size(), (slots.size() > 1) ? tag_of(slots[1]) : -1, 10);
        }
        if (debugEnabled && name.find("_mainMc") != std::string::npos) {
            int sid = slotIdFor(h, name);
            int vtag = -1;
            const auto& slots = slotArrays[h];
            if (sid >= 0 && (size_t)sid < slots.size()) vtag = tag_of(slots[(size_t)sid]);
            fprintf(stderr, "[rt] getProperty _mainMc cls=%s h=%llu sid=%d arrsz=%zu vtag=%d%c", objClass[h].c_str(), (unsigned long long)h, sid, slots.size(), vtag, 10);
        }
        if (debugEnabled && name.find("setAssistCtrler") != std::string::npos)
            fprintf(stderr, "[rt] getProperty setAssistCtrler on objtag=%d cls=%s hasMethod=%d%c", tag_of(obj), objClass[h].c_str(), (int)methods[h].count("setAssistCtrler"), 10);
        if (debugEnabled && name == "stageCtrler")
            fprintf(stderr, "[rt] lookupPropChain stageCtrler objtag=%d cls=%s sid=%d hasArr=%d%c", tag_of(obj), objClass[h].c_str(), slotIdFor(h, name), !slotArrays[h].empty(), 10);
        // E4X：XML/XMLList 属性简写 —— 无同名子元素时回退到 @attr（如 xml.pages.page.file）
        if (objClass[h] == "XML" || objClass[h] == "XMLList") {
            auto ai = p.find("@" + name);
            if (ai != p.end()) return ai->second;
        }
        // 带命名空间/包前缀的名字（如 "FighterTester:initialize"）→ 退化到尾名匹配
        std::string tail = tailName(name);
        if (tail != name) {
            auto mi2 = m.find(tail);
            if (mi2 != m.end()) return bindMethod(obj, mi2->second);
            auto it2 = findField(obj,tail);
            if (it2 != p.end()) {
                if (tag_of(it2->second) == 8 && m.count(tail)) return bindMethod(obj, it2->second);
                return it2->second;
            }
        }
        // activation slotNames / class trait 槽名（支持 qname 尾名回退）
        int sid = slotIdFor(h, name);
        if (debugEnabled && name.find("_funcs") != std::string::npos)
            fprintf(stderr, "[rt] lookup _funcs tag=%d h=%llu cls=%s sid=%d hasArr=%d sz=%zu%c", tag_of(obj), (unsigned long long)h, objClass[h].c_str(), sid, !slotArrays[h].empty(), slotArrays[h].size(), 10);
        if (sid >= 0) {
            const auto& slots = slotArrays[h];
            if (debugEnabled && name == "picUrl")
                fprintf(stderr, "[rt] lookup picUrl cls=%s sid=%d found=%d sz=%zu%c", objClass[h].c_str(), sid, !slots.empty(), slots.size(), 10);
            if ((size_t)sid < slots.size()) {
                if (debugEnabled && name == "picUrl") fprintf(stderr, "[rt] lookup picUrl valtag=%d%c", tag_of(slots[(size_t)sid]), 10);
                return slots[(size_t)sid];
            }
            return pack(5, 0);
        }
        // 类链方法（实例对象未复制方法时的兜底）
        if (tag_of(obj) == 7) {
            if (auto traits=resolveTraits(h))
                if (auto fn=lookupMember(traits->methods,name)) return memberReference(obj,name,*fn);
        }
        uint64_t inherited=0;
        if (readPrototype(obj,name,inherited)) return inherited;
        return pack(5, 0);
    }
    // findpropstrict/findproperty：返回属性持有对象（沿作用域链）
    uint64_t findPropHolder(const uint64_t* scope, int count, const std::string& name, int isStrict, int scopeCount = -1) {
        for (int i = count - 1; i >= 0; i--) {
            uint64_t obj = scopeValue(scope[i]);
            if (tag_of(obj) == 7 && objClass[payload(obj)] == "ClassRegistry") {
                if (objects[payload(obj)].count(name)) return obj;
            }
            if (propExists(obj, name)) return obj;
            if (hasThrown) return pack(5,0);
        }
        uint64_t g = getGlobal();
        // A scope search returns the holder, not the property value. Loading
        // the value would bind a method or execute a getter a second time at
        // the subsequent getproperty/constructprop. Own undefined also binds.
        if (objects[payload(g)].count(name) || getterFor(g,name)) return g;
        if (tag_of(lookupPropChain(g, name)) != 5) return g;
        if (propExists(g, name)) return g;
        auto gi = globalProps.find(name);
        if (gi != globalProps.end()) return g;
        uint64_t catom = findClass(name);
        if (catom) {
            objects[payload(g)][name] = catom;
            return g;
        }
        { std::string tail = tailNameOf(name); if (tail != name) { uint64_t c2 = findClass(tail); if (c2) { return g; } } }
        if (isStrict && !hasThrown && curDomain() > 0) {
            // The fast scope walk can already have examined the entire
            // scope array. Give the host the original caller, not just
            // the unresolved tail that fell back to this slow path.
            const auto& providers = domains[curDomain()].missingClasses;
            auto it = providers.find(name);
            if (it != providers.end()) {
                auto cls = it->second(curDomain(), scope, scopeCount < 0 ? count : scopeCount);
                if (hasThrown) return pack(5, 0);
                if (tag_of(cls) == 10) {
                    objects[payload(g)][name] = cls;
                    return g;
                }
            }
        }
        if (isStrict) {
            if (debugEnabled) fprintf(stderr, "[rt] findpropstrict missing: %s (domain %d)\n", name.c_str(), curDomain());
            as3rt_raise_error("ReferenceError","Error #1065: Variable "+name+" is not defined.");
        }
        return g;
    }
    uint64_t scopeLookup(const uint64_t* scope,int count,const std::string& name,
                         bool strict,const char* fallback) {
        if (debugEnabled && (name == "net.play5d.game.obvn.ctrler:loads" || name == "net.play5d.game.obvn.ctrler:loadarray")) {
            fprintf(stderr, "[rt] scopeLookup %s cnt=%d classes:", name.c_str(), count);
            for (int i = 0; i < count; i++) { if (tag_of(scope[i]) == 7) fprintf(stderr, " [%d]%s", i, objClass[payload(scope[i])].c_str()); else fprintf(stderr, " [%d]%llx", i, (unsigned long long)scope[i]); }
            fprintf(stderr, "%c", 10);
        }
        for (int i = count - 1; i >= 0; i--) {
            uint64_t obj = scopeValue(scope[i]);
            if (tag_of(obj) == 7 && objClass[payload(obj)] == "ClassRegistry") {
                auto it = objects[payload(obj)].find(name);
                if (it != objects[payload(obj)].end()) return it->second;
            }
            uint64_t v = lookupPropChain(obj, name);
            if (debugEnabled && name.find("utils:url") != std::string::npos)
                fprintf(stderr, "[rt]   scope[%d] cls=%s tag=%d sid=%d%c", i, tag_of(obj) == 7 ? objClass[payload(obj)].c_str() : "?", tag_of(v), tag_of(obj) == 7 ? slotIdFor(payload(obj), name) : -9, 10);
            if (tag_of(v) != 5) return v;
        }
        uint64_t catom = findClass(name);
        if (catom) return catom;
        uint64_t v = lookupPropChain(getGlobal(), name);
        if (tag_of(v) != 5) return v;
        auto it = globalProps.find(name);
        if (debugEnabled && name == "net.play5d.game.obvn:stage") {
            fprintf(stderr, "[rt] scopeLookup FAILED for [%s] cnt=%d", name.c_str(), count);
            for (int i = 0; i < count; i++) fprintf(stderr, " [%d]tag=%d cls=%s", i, tag_of(scope[i]), (tag_of(scope[i])==7||tag_of(scope[i])==10) ? objClass[payload(scope[i])].c_str() : "?");
            fprintf(stderr, "%c", 10);
        }
        if (it!=globalProps.end()) return it->second;
        if (strict && !hasThrown && !propExists(getGlobal(),name)) {
            if (fallback && propExists(getGlobal(),fallback))
                return lookupPropChain(getGlobal(),fallback);
            as3rt_raise_error("ReferenceError","Error #1065: Variable "+name+" is not defined.");
        }
        return pack(5,0);
    }
    // Resolve the target in the declaring class's domain. A write from a
    // child SWF with its own definition of the same name is not a cast to it.
    uint64_t coerceSlot(uint64_t h, int slot, uint64_t value,bool script) {
        if (slot<0) return value;
        const SlotType* field=nullptr;
        if (objClassAtom[h] || binding[h].domain==activationDomain) {
            const auto* traits=resolveTraits(h);
            if (traits && size_t(slot)<traits->fieldTypes.size()) field=traits->fieldTypes[slot];
        } else if (script && classHandles.count(h)) {
            auto cls=classAtomMeta.find(h);
            if (cls==classAtomMeta.end()) return value;
            const auto& statics=cls->second.staticTypes;
            auto found=statics.find(slot);
            if (found!=statics.end()) field=&found->second;
        }
        if (!field) return value;
        if (script && field->domain!=curDomain() && curDomain()>0) {
            // The bytecode of an imported API may have declared a public
            // instance field as '*'. Respect that declaration only for the
            // exact slot and class atom bound in this importing domain.
            for (const auto& imported:domains[curDomain()].wildcardFields)
                if (imported.first==field->owner && imported.second==slot && objClassAtom[h])
                    return value;
        }
        const auto type=field->kind;
        const int tag=tag_of(value);
        if (traceMisses && !slotTrace.empty() && field->name.find(slotTrace)!=std::string::npos)
            traceReceiver(0,(objClass[h]+"["+std::to_string(slot)+"] <- "+as3rt_object_class_name(value)+
                "@"+std::to_string(payload(value))).c_str());
        if (type>SlotType::Uint) {
            // Untyped host initialization installs raw defaults and bridges.
            if (!script) return value;
            if (type==SlotType::Boolean) return pack(3,asBool(value));
            if (tag==4 || tag==5) return pack(4,0);
            if (type==SlotType::Object) return value;
            if (type==SlotType::String) return tag==6 ? value : scriptStringAtom(value);
            uint64_t target=field->cachedRevision==traitRevision && field->domain>=0
                ? field->cachedType : 0;
            if (!target) {
                target=referenceType(field->name.c_str(),field->domain);
                if (tag_of(target)==10 && field->domain>=0) {
                    field->cachedType=target;
                    field->cachedRevision=traitRevision;
                }
            }
            if (tag_of(target)!=10)
                as3rt_raise_error("VerifyError","Error #1014: Class could not be found: "+field->name);
            else if (isType(value,target)) return value;
            else as3rt_raise_error("TypeError","Error #1034: Cannot convert value to "+field->name);
            return pack(5,0);
        }
        if (tag==type) return value;
        if (unsigned(tag-1)<2 && unsigned(type-1)<2)
            return pack(type,uint32_t(payload(value)));
        double number=script ? scriptNumber(value) : asNumber(value);
        if (type==0) return from_double(number);
        if (!std::isfinite(number)) number=0;
        if (std::abs(number)>=4294967296.0) number=std::fmod(number,4294967296.0);
        return pack(type,uint32_t(int64_t(number)));
    }
    void setProperty(uint64_t obj, std::string_view nameIn, uint64_t val,bool script=false) {
        ScopedName key(names,nameIn);
        auto& name=key.value;
        if (script && rejectClassWrite(obj,name.c_str())) return;
        if (tag_of(obj)==8) { functionWrite(obj,name,val); return; }
        if (tag_of(obj)==9) { writeArrayField(payload(obj),name,val); return; }
        if (tag_of(obj) != 7 && tag_of(obj) != 10) return;
        if (!name.empty() && name[0] == '@') {
            bool isXml = (tag_of(obj) == 7 && (objClass[payload(obj)] == "XML" || objClass[payload(obj)] == "XMLList"));
            if (!isXml) name = name.substr(1);
        }
        uint64_t h = payload(obj);
        auto hi = propHooks.find(h);
        if (hi != propHooks.end()) {
            auto fi = hi->second.find(name);
            if (fi != hi->second.end()) val=fi->second(val);
        }
        auto& host=native[h];
        if (host.fn && host.fn(host.context,name,val,true)) return;
        {
            if (objClassAtom[h]) {
                if (auto traits=resolveTraits(h)) {
                    if (auto fn=lookupMember(traits->setters,name);fn && *fn) {
                        callFunction(*fn,obj,1,&val);
                        return;
                    }
                }
            }
            auto si = setterMap.find(h);
            if (si != setterMap.end()) {
                auto ss = si->second.find(name);
                if (ss == si->second.end()) { std::string tl = tailNameOf(name); ss = si->second.find(tl); }
                if (ss != si->second.end() && ss->second) { callFunction(ss->second, obj, 1, &val); return; }
            }
            int sid = slotIdFor(h, name);
            if (debugEnabled && (name == "bytes" || name == "movieClipData"))
                fprintf(stderr, "[rt] setProperty %s cls=%s h=%llu sid=%d valtag=%d\n", name.c_str(), objClass[h].c_str(), (unsigned long long)h, sid, tag_of(val));
            if (debugEnabled && name == "id" && objClass[h].find("FighterVO") != std::string::npos)
                fprintf(stderr, "[rt] setProperty FighterVO.id cls=%s h=%llu sid=%d valtag=%d%c", objClass[h].c_str(), (unsigned long long)h, sid, tag_of(val), 10);
            if (debugEnabled && (name.find("utils:url") != std::string::npos || name == "picUrl" || name.find("_mainMc") != std::string::npos))
                fprintf(stderr, "[rt] setProperty %s on cls=%s h=%llu sid=%d valtag=%d hasObjKey=%zu%c", name.c_str(), objClass[h].c_str(), (unsigned long long)h, sid, tag_of(val), objects[h].count(name), 10);
            if (sid >= 0 && (!objects[h].count(name) || privateShadow(h,name))) {
                storeSlot(h,sid,val,script);
                return;
            }
        }
        // E4X emits result[index++] = node for each matching item. XMLLists
        // are dense, so an out-of-range write appends a single item.
        size_t index=0;
        if (script && objClass[h]=="XMLList" && arrayIndex(name,index)) {
            auto& props=objects[h];
            auto length=props.find("length");
            size_t count=length!=props.end() && tag_of(length->second)==1
                ? size_t(payload(length->second)) : 0;
            if (index>=count) {
                name=std::to_string(count);
                props.set("length",pack(1,uint32_t(count+1)));
            }
        }
        // Native display fields and trait setters consumed valid writes
        // above. A literal write to a sealed Flash object follows the same
        // rule as a computed key. Host setup is independent of AS3 writes.
        if (script && tag_of(obj)==7 && as3rt_is_sealed(obj) &&
            !objects[h].count(name) &&
            publicProperty(obj,name,val,true)) return;
        writeField(obj,name,val,script);
    }
    struct TypeResult { uint64_t cls=0,type=0,revision=0; bool result=false; };
    std::vector<TypeResult> typeCache=std::vector<TypeResult>(2048);
    uint64_t referenceType(const char* name,int domain=-1) {
        // TypeName can nest. Preserve element identity across domains.
        if (name[0]=='_' || name[0]=='V') {
            std::string_view text(name);
            for (const char* prefix:{"__AS3__.vec:Vector.<","Vector.<"}) {
                const auto n=std::char_traits<char>::length(prefix);
                if (text.size()<=n+1 || text.back()!='>' || text.substr(0,n)!=prefix) continue;
                auto part=text.substr(n,text.size()-n-1);
                if (part=="*") return vectorClass(0);
                auto elem=referenceType(std::string(part).c_str(),domain);
                return tag_of(elem)==10 ? vectorClass(elem) : 0;
            }
        }
        return domain<0 ? cachedClass(name) : findClassInDomain(domain,name);
    }
    // A compiled type operand is constant, including the whole nested
    // Vector.<T> name. Resolve it once per domain and revision. A temporary
    // string may reuse an address and must never enter this pointer cache.
    struct TypeSite {
        const char* address=nullptr;
        uint64_t revision=0,atom=0;
        int domain=-1;
    };
    std::vector<TypeSite> typeSites=std::vector<TypeSite>(1024);
    uint64_t operandType(const char* name) {
        LookupProfile::mark(8,name);
        const auto d=curDomain();
        auto& site=typeSites[siteHash(name,d)&(typeSites.size()-1)];
        if (site.address==name && site.domain==d && site.revision==traitRevision) return site.atom;
        auto atom=referenceType(name,d);
        if (atom && isLiteral(name)) site={name,traitRevision,atom,d};
        return atom;
    }
    // Interface inheritance is a graph. A small worklist handles diamonds
    // and does not depend on any particular order of definitions in a DoABC.
    bool implementsInterface(uint64_t cls,uint64_t target) {
        const auto& direct=interfaceAtomsOf(cls);
        if (direct.empty()) return false;
        if (std::find(direct.begin(),direct.end(),target)!=direct.end()) return true;
        std::vector<uint64_t> todo(direct.begin(),direct.end());
        for (size_t i=0;i<todo.size();++i) {
            for (auto p:interfaceAtomsOf(todo[i])) {
                if (p==target) return true;
                if (std::find(todo.begin(),todo.end(),p)==todo.end()) todo.push_back(p);
            }
        }
        return false;
    }
    bool isType(uint64_t val, uint64_t typev) {
        if (tag_of(typev)!=10) return checkType(val,typev);
        const auto tag=tag_of(val);
        if (typev==scalarClasses[0]) return tag!=4 && tag!=5;
        if (typev==builtinFunction) return tag==8;
        if (typev==builtinClass) return tag==10;
        if (typev==builtinArray) return tag==9 && !vectorData[payload(val)].type;
        if (tag==9) {
            auto* actual=vectorData[payload(val)].type;
            if (actual && actual->cls==typev) return true;
        }
        if (tag==7) {
            auto cls=objClassAtom[payload(val)];
            if (cls) {
                if (cls==typev) return true;
                auto& item=typeCache[(payload(cls)*131+payload(typev))&(typeCache.size()-1)];
                if (item.cls==cls && item.type==typev && item.revision==traitRevision) return item.result;
                bool result=checkType(val,typev);
                item={cls,typev,traitRevision,result};
                return result;
            }
        }
        return checkType(val,typev);
    }
    bool checkType(uint64_t val, uint64_t typev) {
        // AVM2 Toplevel::toClassITraits：右操作数不是类对象 → TypeError
        const auto targetTag=tag_of(typev);
        if (targetTag!=10 && !(targetTag==7 && classHandles.count(payload(typev)))) {
            if (targetTag==5)
                as3rt_raise_error("TypeError","Error #1010: Cannot convert undefined to object.");
            else if (targetTag==7 || targetTag==8 || targetTag==9)
                as3rt_raise_error("TypeError","Error #1041: The right-hand side of is/as must be a class.");
            else
                as3rt_raise_error("TypeError","Error #1009: Cannot convert null to object.");
            return false;
        }
        const auto& tname = objClass[payload(typev)];
        auto tail = [](const std::string& s) { auto p = s.find_last_of(".:/"); return p == std::string::npos ? s : s.substr(p + 1); };
        std::string tt = tail(tname);
        if (tt == "void" || tt == "*") return true;
        const int vt = tag_of(val);
        // null / undefined：不是任何对象或原始类型的实例
        if (vt == 4 || vt == 5) return false;
        if (tname=="Object") return true;
        // 原始类型（AVM2 k_atomDoesNotNeedCoerce_Masks）
        if (vt == 6) return tt == "String";
        if (vt == 3) return tt == "Boolean";
        if (vt == 0) { // double
            double d = to_double_bits(val);
            if (tt == "Number") return true;
            if (tt == "int") return d>=-2147483648.0 && d<=2147483647.0 && d==std::trunc(d);
            if (tt == "uint") return d>=0.0 && d<=4294967295.0 && d==std::trunc(d);
            return false;
        }
        if (vt == 1) { // int32
            int32_t iv = (int32_t)(uint32_t)payload(val);
            if (tt == "Number" || tt == "int") return true;
            if (tt == "uint") return iv >= 0;
            return false;
        }
        if (vt == 2) { // uint32
            uint32_t uv = (uint32_t)payload(val);
            if (tt == "Number" || tt == "uint") return true;
            if (tt == "int") return uv <= 0x7FFFFFFF;
            return false;
        }
        if (tt == "Object") {
            // 对象/数组/函数/类对象都是 Object 子类
            return vt == 7 || vt == 9 || vt == 8 || vt == 10;
        }
        if (tt == "Array") return vt==9 && !vectorData[payload(val)].type;
        if (vt==9) {
            auto* actual=vectorData[payload(val)].type;
            if (auto* wanted=vectorType(typev))
                return actual && (wanted==actual || (!wanted->element && !actual->numeric));
        }
        if (tt == "Function") return vt == 8;
        if (tt == "Class") return vt == 10;
        if (vt != 7 && vt != 10) return false;
        // §八 #3/#4：以 class atom 身份判定 is/as（同名类不同继承链/接口各自独立）。
        // 类对象（tag 10）是 Class/自定义元类的实例，而不是其继承链上父类的实例（与 AVM2 一致）。
        if (vt == 10) return false;
        if (tag_of(typev)==10 && objClassAtom[payload(val)]) {
            auto cls=objClassAtom[payload(val)];
            bool conflict=false;
            for (int d=0;cls && d<32;++d) {
                if (cls==typev) return true;
                if (implementsInterface(cls,typev)) return true;
                if (auto meta=atomMeta(cls); meta && meta->controllerContract==typev) return true;
                if (tail(objClass[payload(cls)])==tt) conflict=true;
                cls=superAtomOf(cls);
            }
            // A different class with the same short name cannot satisfy a
            // cast by falling back to the host's unqualified class names.
            if (conflict) return false;
        }
        std::string vc = objClass[payload(val)];
        if (vc == tname || tail(vc) == tt) return true;
        {
            uint64_t a=objClassAtom[payload(val)];
            for (int d = 0; d < 32 && a; d++) {
                const ClassAtomMeta* cm = atomMeta(a);
                if (!cm) break;
                if (cm->name == tname || tail(cm->name) == tt) return true;
                for (uint64_t ia : interfaceAtomsOf(a)) {
                    const ClassAtomMeta* im = atomMeta(ia);
                    if (im && (im->name == tname || tail(im->name) == tt)) return true;
                }
                if (tail(cm->superName) == tt) return true;
                a = cm->superAtom;
            }
        }
        std::string cur = vc;
        auto findMeta = [&](const std::string& nm) -> const ClassMeta* {
            auto it = findClassMeta(nm);
            if (it != classMeta.end()) return &it->second;
            std::string tl = tail(nm);
            for (auto& kv : classMeta) {
                if (tail(kv.first) == tl) return &kv.second;
            }
            return nullptr;
        };
        for (int depth = 0; depth < 32 && !cur.empty(); depth++) {
            if (cur == tname || tail(cur) == tt) return true;
            const ClassMeta* cmp = findMeta(cur);
            if (!cmp) break;
            const ClassMeta& cm = *cmp;
            for (const auto& iface : cm.interfaces) {
                if (iface == tname || tail(iface) == tt) return true;
                std::string ic = iface;
                for (int d2 = 0; d2 < 16 && !ic.empty(); d2++) {
                    if (ic == tname) return true;
                    auto ii = findClassMeta(ic);
                    if (ii == classMeta.end()) break;
                    for (auto& i2 : ii->second.interfaces) if (i2 == tname) return true;
                    if (ii->second.super.empty()) break;
                    ic = ii->second.super;
                }
            }
            if (cm.super.empty()) break;
            cur = cm.super;
        }
        return false;
    }

    #include "as3rt_class_init.inl"

    struct DomainGuard {
        Runtime* rt;
        explicit DomainGuard(Runtime* r, int d) : rt(r) { rt->domainStack.push_back(d); }
        ~DomainGuard() { rt->domainStack.pop_back(); }
    };
    // Decode constants once at linkage. These values are immutable. Every
    // constructed instance receives a separate vector of writable slots.
    uint64_t slotConstant(int kind,const std::string& text,double number) {
        switch (kind) {
        case 0x01: return makeString(text);
        case 0x03: return pack(1,uint32_t(int64_t(number)));
        case 0x04: return pack(2,uint32_t(number));
        case 0x06: return from_double(number);
        case 0x0A: case 0x0B: return pack(3,kind==0x0B);
        case 0x0C: return pack(4,0);
        default: return pack(5,0);
        }
    }
    int callDepth = 0;
    bool callTrace = false;
    bool traceMisses = false;
    std::string slotTrace;
    std::unordered_set<std::string> reportedMisses;
    void traceCall(const Func& f, uint64_t self, int argc, const char* kind) {
        if (!callTrace) return;
        fprintf(stderr, "%*s[call] %s %s self=%llx argc=%d\n", callDepth * 2, "", kind, f.label().c_str(), (unsigned long long)self, argc);
    }
    // Construction and class calls share the scalar conversion path.
    // Compare the actual class, not an ABC shadow with the same name.
    bool scalarConstructor(uint64_t cls) const {
        return cls && std::find(scalarClasses.begin(),scalarClasses.end(),cls)!=scalarClasses.end();
    }
    uint64_t constructClosure(uint64_t atom,int argc,uint64_t* argv) {
        const auto& f=funcs[payload(atom)];
        // newfunction closures are ordinary constructors. Extracting a
        // method creates a non-constructible method closure. The shared
        // Object.prototype functions are unbound even when native.
        bool unbound=f.kind==1;
        if (f.kind==0 && prototypeOwners.count(atom)) unbound=true;
        if (f.kind==0 && (f.label()=="Function.toString" || (objectOperation(f.label()) && !objectTrait(f.label())))) {
            unbound=atom==objectDefault(f.label());
            auto methods=nativeMethods.find(nullptr);
            if (!unbound && methods!=nativeMethods.end()) {
                auto intrinsic=methods->second.find(f.label());
                unbound=intrinsic!=methods->second.end() && intrinsic->second==atom;
            }
        }
        if (!unbound) {
            as3rt_raise_error("TypeError","Error #1064: Cannot call method as constructor.");
            return pack(5,0);
        }
        const auto receiver=newObject("Object");
        installDelegate(receiver,atom);
        const auto result=callFunction(atom,receiver,argc,argv);
        if (hasThrown) return pack(5,0);
        // AIR preserves explicit object and null return values. A scalar
        // or undefined leaves the newly initialized receiver in place.
        return tag_of(result)==4 || tag_of(result)>=7 ? result : receiver;
    }
    uint64_t callClass(uint64_t cls,int argc,uint64_t* argv) {
        if (cls==builtinArray) return constructArray(argc,argv);
        if (auto* type=vectorType(cls)) return convertVector(*type,argc,argv);
        if (cls==builtinDate) return makeString(toStringSlow(as3rt_instance_new(cls,{})));
        if (cls==builtinRegExp) {
            if (argc>0 && tag_of(argv[0])==7 && objClassAtom[payload(argv[0])]==cls &&
                (argc<2 || tag_of(argv[1])==5)) return argv[0];
            return as3rt_instance_new(cls,argc>0?std::vector<uint64_t>(argv,argv+argc):std::vector<uint64_t>{});
        }
        // ABC "call" on an ordinary ClassClosure is an explicit coercion,
        // not a constructor call. Compare class atoms to preserve domains.
        const auto& name=objClass[payload(cls)];
        const auto value=argc>0 ? argv[0] : pack(5,0);
        if (!atomMeta(cls)) {
            if (name=="int" || name=="uint") return pack(name=="int" ? 1 : 2,uint32_t(scriptInt(value)));
            if (name=="Number") return from_double(argc ? scriptNumber(value) : 0);
            if (name=="Boolean") return pack(3,asBool(value));
            if (name=="String") return argc ? scriptStringAtom(value) : makeString("");
            if (name=="Object") return tag_of(value)==4 || tag_of(value)==5 ? newObject("Object") : value;
            // The remaining native ClassClosures coerce existing values just
            // like ABC classes. Do not invoke their instance constructors.
        }
        if (argc!=1) {
            as3rt_raise_error("ArgumentError","Error #1112: Class coercion requires one argument");
            return pack(5,0);
        }
        if (tag_of(value)==4 || tag_of(value)==5) return pack(4,0);
        if (isType(value,cls)) return value;
        as3rt_raise_error("TypeError","Error #1034: Cannot convert value to "+name);
        return pack(5,0);
    }
    static constexpr int callLimit=6000;
    static constexpr int traceDepth=callLimit-20;
    // Record addresses only. Formatting names on each method dispatch
    // would make the cost proportional to the length of AS3 identifiers.
    std::array<uint64_t,callLimit> stackAddresses{};
    using AotFn = uint64_t (*)(uint64_t, uint64_t, int32_t, uint64_t*);
    struct AotFrame {
        Runtime& rt;
        uint64_t caller;
        AotFrame(Runtime& runtime,uint64_t address) : rt(runtime),caller(rt.activeAot) {
            rt.stackAddresses[rt.callDepth++]=address;
            if (address) rt.activeAot=address;
        }
        ~AotFrame() { rt.activeAot=caller; --rt.callDepth; }
    };
    // Only after virtual dispatch has resolved an actual member. Most
    // calls from compiled code stay in the current domain, have an explicit
    // receiver and don't capture an environment. Keep these out of the
    // general path that constructs bound closures and diagnostic strings.
    uint64_t invokeMember(uint64_t fnAtom,uint64_t receiver,int argc,uint64_t* argv) {
        if (tag_of(fnAtom)==8 && callDepth<traceDepth && !traceMisses &&
            !callTrace && !CallProfile::enabled && !debugEnabled) {
            const auto& f=funcs[payload(fnAtom)];
            if (f.kind==0 && f.direct) {
                // A native member preserves the current lexical AOT caller.
                if (ListenerProbe::active && !f.pureRead) ListenerProbe::reject(f.label().c_str());
                AotFrame frame(*this,0);
                return f.direct(receiver,argc,argv);
            }
            if (f.kind==1 && f.domain==curDomain() && f.scopeEnv.empty() &&
                !f.argumentsMethod && !f.argumentsClosure && argc>=f.minimumArgs &&
                (f.maximumArgs<0 || argc<=f.maximumArgs)) {
                if (f.read.index && argc==0 && tag_of(receiver)==7 && !hasThrown && !ListenerProbe::active) {
                    const auto& slots=slotArrays[payload(receiver)];
                    if (f.read.index<slots.size()) {
                        const auto v=slots[f.read.index];
                        // A native write or an untyped slot may need a real
                        // conversion, including a user-defined valueOf.
                        switch (f.read.kind) {
                            case SlotRead::Any: return v;
                            case SlotRead::Number: if (!tag_of(v)) return v; break;
                            case SlotRead::Signed: if (tag_of(v)==1 && payload(v)<=UINT32_MAX) return v; break;
                            case SlotRead::Unsigned: if (tag_of(v)==2 && payload(v)<=UINT32_MAX) return v; break;
                            case SlotRead::Boolean: if (v==pack(3,0) || v==pack(3,1)) return v; break;
                            case SlotRead::String: if (tag_of(v)==6 || v==pack(4,0)) return v; break;
                            case SlotRead::Object: if (tag_of(v)!=5) return v; break;
                            default: break;
                        }
                    }
                }
                const auto address=f.aotAddr;
                AotFrame frame(*this,address);
                return reinterpret_cast<AotFn>(address)(receiver,0,argc,argv);
            }
        }
        return callFunction(fnAtom,receiver,argc,argv);
    }
    uint64_t callFunction(uint64_t fnAtom, uint64_t self, int argc, uint64_t* argv) {
        if (tag_of(fnAtom)==10) {
            ListenerProbe::reject("class conversion");
            return callClass(fnAtom,argc,argv);
        }
        if (tag_of(fnAtom) != 8) return pack(5, 0);
        const Func& f = funcs[payload(fnAtom)];
        // Ordinary calls need no profiling frame or diagnostic strings.
        if (callDepth<traceDepth && !callTrace && !CallProfile::enabled)
            return dispatch(fnAtom,f,self,argc,argv);
        return checkedDispatch(fnAtom,f,self,argc,argv);
    }
    uint64_t checkedDispatch(uint64_t fnAtom,const Func& f,uint64_t self,int argc,uint64_t* argv) {
        if (traceMisses && callDepth >= traceDepth && callDepth < callLimit)
            fprintf(stderr, "[rt] deep call %d %s\n", callDepth, f.label().c_str());
        if (callDepth >= callLimit) {
            as3rt_raise_error("Error", "Error #1023: Stack overflow at " + f.label());
            return pack(5, 0);
        }
        traceCall(f, self, argc, "fn");
        if (CallProfile::enabled) {
            CallProfile profile(f.kind==2 ? funcs[payload(f.targetAtom)].label() : f.label());
            return dispatch(fnAtom,f,self,argc,argv);
        }
        return dispatch(fnAtom,f,self,argc,argv);
    }
    uint64_t dispatch(uint64_t fnAtom,const Func& f,uint64_t self,int argc,uint64_t* argv) {
        struct DepthInc { int& d; explicit DepthInc(int& x) : d(x) { d++; } ~DepthInc() { d--; } } di(callDepth);
        const Func* target=&f;
        if (f.kind==2) {
            self=f.recv;
            fnAtom=f.targetAtom;
            target=&funcs[payload(fnAtom)];
            if (debugEnabled) fprintf(stderr, "[rt] callFunction bound recv=%llx targetKind=%d addr=%llx argc=%d\n", (unsigned long long)self, target->kind, (unsigned long long)target->aotAddr, argc);
        }
        stackAddresses[callDepth-1]=target->kind==1 ? target->aotAddr : 0;
        if (traceMisses) {
            if ((int)diagnosticStack.size() < callDepth) diagnosticStack.resize(callDepth);
            diagnosticStack[callDepth-1]=fnAtom;
        }
        if (target->kind == 1) {
            if (argc<target->minimumArgs || (target->maximumArgs>=0 && argc>target->maximumArgs)) {
                ListenerProbe::reject("argument count");
                as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch on "+target->label()+
                    ". Expected "+std::to_string(target->minimumArgs)+", received "+std::to_string(argc)+".");
                return pack(5,0);
            }
            AotFn a = (AotFn)target->aotAddr;
            // Preserve the lexical caller across nested getters/key conversion.
            // No lookup is needed until a non-public runtime name is encountered.
            struct Restore {
                uint64_t& address;
                uint64_t previous;
                ~Restore() { address=previous; }
            } restore{activeAot,activeAot};
            activeAot=target->aotAddr;
            // NEED_ARGUMENTS uses the existing environment argument for
            // callee. A method binds its receiver. A newfunction must retain
            // its exact identity, including when it captured no scope.
            uint64_t envObj=target->scopeEnv.empty() && !target->argumentsClosure ? 0 : fnAtom;
            if (target->argumentsMethod) envObj=bindMethod(self,fnAtom);
            // Function.call/apply and callproplex default to the callee's
            // global object. A bound method already supplied its receiver.
            const bool useGlobal=tag_of(self)==4 || tag_of(self)==5;
            if (curDomain()==target->domain)
                return a(useGlobal ? getGlobal() : self,envObj,argc,argv);
            DomainGuard dg(this,target->domain);
            return a(useGlobal ? getGlobal() : self,envObj,argc,argv);
        }
        if (target->kind == 0) {
            if (ListenerProbe::active && !target->pureRead) ListenerProbe::reject(target->label().c_str());
            if (target->direct) return target->direct(self,argc,argv);
            return target->host ? (*target->host)(self,argc,argv) : 0;
        }
        return pack(5, 0);
    }
    uint64_t sortArray(uint64_t obj, uint64_t fn) {
        // An AS3 comparator can be stateful, even random. It cannot satisfy
        // std::sort's strict weak ordering contract in general. Use the AVM2
        // comparison order for small arrays and bound both partition scans.
        auto& target=arrays[payload(obj)];
        const bool sparseInput=vectorData[payload(obj)].hasWindow;
        auto items=target;
        size_t count=items.size();
        for (size_t i=count; i>0; --i)
            if (tag_of(items[i-1])==5) std::swap(items[i-1],items[--count]);
        auto compare=[&](size_t i,size_t j) {
            if (hasThrown) return 0;
            if (!fn) {
                auto a=toStringSlow(items[i]);
                return hasThrown ? 0 : a.compare(toStringSlow(items[j]));
            }
            uint64_t args[]={items[i],items[j]};
            double n=asNumber(callFunction(fn,obj,2,args));
            return (n>0)-(n<0);
        };
        auto sort=[&](auto&& recurse,size_t lo,size_t end)->void {
            while (end-lo>3 && !hasThrown) {
                std::swap(items[lo],items[lo+(end-lo)/2]);
                size_t left=lo, right=end;
                for (;;) {
                    while (++left<end && compare(left,lo)<=0) {}
                    while (--right>lo && compare(right,lo)>=0) {}
                    if (left>right) break;
                    std::swap(items[left],items[right]);
                }
                std::swap(items[lo],items[right]);
                // Recurse only into the smaller partition to bound stack use.
                if (right-lo<end-left) {
                    recurse(recurse,lo,right);
                    lo=left;
                } else {
                    recurse(recurse,left,end);
                    end=right;
                }
            }
            if (end-lo>=2 && compare(lo,lo+1)>0) std::swap(items[lo],items[lo+1]);
            if (end-lo==3 && compare(lo+1,lo+2)>0) {
                std::swap(items[lo+1],items[lo+2]);
                if (compare(lo,lo+1)>0) std::swap(items[lo],items[lo+1]);
            }
        };
        sort(sort,0,count);
        if (hasThrown) return pack(5,0);
        // The callback can append to the source. Write back only the indices
        // present in the snapshot, preserving newly appended values.
        if (target.size()<=items.size()) target=std::move(items);
        else std::copy(items.begin(),items.end(),target.begin());
        // The callback may have cleared or resized the receiver. Recompute
        // both live bounds and the number of present elements after writeback.
        if (sparseInput || vectorData[payload(obj)].hasWindow)
            setArrayWindow(payload(obj),{0,target.size(),present(target,0,target.size())});
        return obj;
    }
    enum class CallOrigin { Host, Literal, Computed, ArrayIntrinsic };
    uint64_t invokeMemberValue(uint64_t fn,uint64_t receiver,const std::string& name,int argc,uint64_t* argv) {
        if (hasThrown) return pack(5,0);
        if (tag_of(fn)==8 || tag_of(fn)==10) return callFunction(fn,receiver,argc,argv);
        as3rt_raise_error("TypeError","Error #1006: "+name+" is not a function.");
        return pack(5,0);
    }
    uint64_t callMethod(uint64_t obj, const std::string& name, int argc, uint64_t* argv,
                        CallOrigin origin=CallOrigin::Host) {
        // Slow dispatch includes mutating Array methods and host extensions.
        ListenerProbe::reject(name.c_str());
        if (tag_of(obj) == 7 || tag_of(obj) == 10) {
            auto h = payload(obj);
            if (origin!=CallOrigin::Host) {
                uint64_t value;
                if (tryGetter(obj,name,value))
                    return invokeMemberValue(value,obj,name,argc,argv);
            }
            auto& m = methods[h];
            auto mi = m.find(name);
            if (mi != m.end()) return callFunction(mi->second, obj, argc, argv);
            if (auto fn=classMethod(h,name)) return callFunction(fn,obj,argc,argv);
            auto& p = objects[h];
            auto pi = findField(obj,name);
            if (pi!=p.end() && (tag_of(pi->second)==8 || tag_of(pi->second)==10))
                return callFunction(pi->second,obj,argc,argv);
            if (auto parent=delegateOf(obj)) {
                // A constructor's dynamic prototype can override inherited
                // Object methods, including toString. Keep the new receiver.
                if (pi!=p.end()) return invokeMemberValue(pi->second,obj,name,argc,argv);
                uint64_t fn=0;
                if (readDelegate(parent,name,fn,false))
                    return invokeMemberValue(fn,obj,name,argc,argv);
            }
            // AS3 槽位里存放的函数引用（如时间轴把 defineAction 等 trait slot 指向绑定方法）：
            // callproperty 对槽位函数同样要按闭包调用 this=obj（否则帧脚本里 this.defineAction(...) 静默丢失）。
            {
                int slot = slotIdFor(h, name);
                if (slot >= 0) {
                    const auto& slots = slotArrays[h];
                    if (size_t(slot)<slots.size()) {
                        auto fn=slots[size_t(slot)];
                        if (tag_of(fn)==8 || tag_of(fn)==10) return callFunction(fn,obj,argc,argv);
                    }
                }
            }
            std::string tail = tailNameOf(name);
            if (tail != name) {
                auto mi3 = m.find(tail);
                if (mi3 != m.end()) return callFunction(mi3->second, obj, argc, argv);
                auto pi3 = findField(obj,tail);
                if (pi3!=p.end() && (tag_of(pi3->second)==8 || tag_of(pi3->second)==10))
                    return callFunction(pi3->second,obj,argc,argv);
                // 类对象上的 getter/setter 作方法调用（例如静态 getter I 被当作方法调用）
                auto gi = getterMap.find(h);
                if (gi != getterMap.end()) {
                    auto g = gi->second.find(tail);
                    if (g != gi->second.end() && g->second) return callFunction(g->second, obj, argc, argv);
                }
            }
            if (tag_of(obj) == 7) {
                if (objClassAtom[h]) {
                    for (uint64_t ca=objClassAtom[h];ca;) {
                        if (auto fn=instanceMethod(ca,name,tail)) return callFunction(fn,obj,argc,argv);
                        auto pit = objects[payload(ca)].find(name);
                        if (pit != objects[payload(ca)].end() && tag_of(pit->second) == 8)
                            return callFunction(pit->second, obj, argc, argv);
                        ca = superAtomOf(ca);
                    }
                }
                std::string cur = objClass[h];
                for (int d = 0; d < 16; d++) {
                    // 先查类自身的方法表，再沿父类链（修复宿主内建类实例方法找不到的问题）
                    uint64_t catom = findClass(cur);
                    if (catom) {
                        if (auto fn=instanceMethod(catom,name,tail)) return callFunction(fn,obj,argc,argv);
                        // 类原型上的属性函数（addClassMethod 同时写了 class obj 属性）
                        auto pit = objects[payload(catom)].find(name);
                        if (pit != objects[payload(catom)].end() && tag_of(pit->second) == 8)
                            return callFunction(pit->second, obj, argc, argv);
                    }
                    auto mi2 = findClassMeta(cur);
                    if (mi2 == classMeta.end() || mi2->second.super.empty()) break;
                    cur = mi2->second.super;
                }
            }
            if (tag_of(obj)==10 && tail=="hasOwnProperty")
                return as3rt_call_has_own(obj,argc,argv);
            // An AS3 constructor is a Class closure. It has a default string
            // representation even when there is no static toString trait.
            // A concrete member (including a non-callable value) wins.
            if (tag_of(obj)==10 && name=="toString" && pi==p.end() && slotIdFor(h,name)<0)
                return makeString(toStringSlow(obj));
            uint64_t inherited=0;
            if (pi==p.end() && readPrototype(obj,name,inherited) && tag_of(inherited)==8)
                return callFunction(inherited,obj,argc,argv);
            if (tail=="valueOf" || tail=="toLocaleString") {
                if (pi!=p.end()) {
                    as3rt_raise_error("TypeError","Error #1006: "+tail+" is not a function.");
                    return pack(5,0);
                }
                return tail=="valueOf" ? obj : localeDefault(obj);
            }
        } else if (tag_of(obj) == 8) {
            // Function.prototype.apply / call（AS3 常用：func.apply(null, params) / func.call(thisObj, ...)）
            std::string nm = tailName(name);
            if (nm == "apply") return applyFunction(obj,argc,argv);
            if (nm == "call") {
                uint64_t thisArg = argc > 0 ? argv[0] : pack(5, 0);
                return callFunction(obj, thisArg, std::max(0, argc - 1), argc > 1 ? argv + 1 : nullptr);
            }
            uint64_t field=0;
            if (functionField(obj,name,field)) return invokeMemberValue(field,obj,name,argc,argv);
            if (nm=="valueOf") return obj;
            if (nm=="toLocaleString") return localeDefault(obj);
            if (nm == "toString") return makeString(toStringSlow(obj));
            if (origin!=CallOrigin::Host && isBound(obj) && !functionHas(obj,nm)) {
                as3rt_raise_error("ReferenceError","Error #1069: Property "+name+" not found on MethodClosure.");
                return pack(5,0);
            }
        } else if (tag_of(obj) == 9) {
            // 注意：arrays 在调用闭包/新建对象时可能重新分配，全程用索引访问；闭包回调前复制快照
            size_t ai = (size_t)payload(obj);
            std::string nm = tailName(name);
            if (debugEnabled) fprintf(stderr, "[rt] array method [%s] size=%zu%c", nm.c_str(), arrays[ai].size(), 10);
            size_t index;
            if (origin!=CallOrigin::Host && arrayIndex(name,index) && index<arrays[ai].size())
                return invokeMemberValue(indexedValue(ai,index),obj,name,argc,argv);
            if (!arrayFields.empty() && origin!=CallOrigin::ArrayIntrinsic) {
                const auto& entries=namedEntries(ai);
                auto prop=entries.find(name);
                if (prop!=entries.end()) {
                    if (tag_of(prop->second)==8 || tag_of(prop->second)==10)
                        return callFunction(prop->second,obj,argc,argv);
                    as3rt_raise_error("TypeError","Error #1006: "+nm+" is not a function.");
                    return pack(5,0);
                }
            }
            if (nm=="hasOwnProperty") return as3rt_call_has_own(obj,argc,argv);
            if (nm=="propertyIsEnumerable") return as3rt_call_is_enumerable(obj,argc,argv);
            if (nm=="setPropertyIsEnumerable") return as3rt_call_set_enumerable(obj,argc,argv);
            const auto* type=vectorData[ai].type;
            std::vector<uint64_t> converted;
            if (type && !vectorArgs(ai,nm,argc,argv,converted)) return pack(5,0);
            if (nm == "push") {
                for (int i = 0; i < argc; i++) arrays[ai].push_back(argv[i]);
                if (vectorData[ai].hasWindow) arrayAdded(ai,size_t(argc),false);
                if (debugEnabled && argc==1 && tag_of(argv[0])==5)
                    fprintf(stderr,"[rt] push undefined!%c",10);
                return pack(1, arrays[ai].size() & 0xFFFFFFFF);
            }
            if (nm == "pop") {
                if (arrays[ai].empty()) return type?type->initial:pack(5,0);
                if (vectorData[ai].hasWindow) return arrayTake(ai,false);
                retainArrayCells(ai);
                uint64_t v = arrays[ai].back(); arrays[ai].pop_back(); return arrayValue(v);
            }
            if (nm == "shift") {
                if (arrays[ai].empty()) return type?type->initial:pack(5,0);
                if (vectorData[ai].hasWindow) return arrayTake(ai,true);
                retainArrayCells(ai);
                uint64_t v = arrays[ai].front(); arrays[ai].erase(arrays[ai].begin()); return arrayValue(v);
            }
            if (nm == "unshift") {
                if (argc && vectorData[ai].hasWindow) prepareUnshift(ai,size_t(argc));
                for (int i = argc - 1; i >= 0; i--) arrays[ai].insert(arrays[ai].begin(), argv[i]);
                if (vectorData[ai].hasWindow) arrayAdded(ai,size_t(argc),true);
                return pack(1, arrays[ai].size() & 0xFFFFFFFF);
            }
            if (nm == "concat") {
                if (debugEnabled) { fprintf(stderr, "[rt] concat this sz=%zu elems:", arrays[ai].size()); for (auto& e : arrays[ai]) fprintf(stderr, " t%d", tag_of(e)); fprintf(stderr, "%c", 10); }
                uint64_t out = likeArray(ai);
                arrays[payload(out)] = arrays[ai];
                for (int i = 0; i < argc; i++) {
                    if (type && (tag_of(argv[i])!=9 || vectorData[payload(argv[i])].type!=type)) return vectorError(1034);
                    if (tag_of(argv[i]) == 9) { auto src = arrays[payload(argv[i])]; arrays[payload(out)].insert(arrays[payload(out)].end(), src.begin(), src.end()); }
                    else arrays[payload(out)].push_back(argv[i]);
                }
                if (!type) concatWindow(ai,payload(out),argc,argv);
                return out;
            }
            if (nm=="valueOf") return obj;
            if (nm == "join" || nm == "toString" || nm == "toLocaleString") {
                const std::string sep = nm=="join" && argc>0 && tag_of(argv[0])!=5
                    ? scriptString(argv[0]) : ",";
                auto out = joinArray(ai,sep,nm=="toLocaleString" ? ArrayFormat::Locale : ArrayFormat::String);
                return hasThrown ? pack(5,0) : makeString(out);
            }
            if (nm == "slice") {
                // Both conversions can run script. AIR observes the new
                // length for slice, and adds the length before truncation.
                const double start=argc>0 ? scriptNumber(argv[0]) : 0;
                if (hasThrown) return pack(5,0);
                const double stop=argc>1 ? scriptNumber(argv[1]) : INFINITY;
                if (hasThrown) return pack(5,0);
                const int len=int(arrays[ai].size());
                auto bound=[len](double x) {
                    if (x<0) x+=len;
                    return !(x>0) ? 0 : x>=len ? len : int(x);
                };
                const int s0=bound(start), e0=bound(stop);
                uint64_t out = likeArray(ai);
                if (s0<e0) {
                    auto& copy=arrays[payload(out)];
                    copy.assign(arrays[ai].begin()+s0,arrays[ai].begin()+e0);
                    for (size_t i=0;i<copy.size();++i)
                        if (copy[i]==arrayHole()) copy[i]=indexedValue(ai,size_t(s0)+i);
                }
                return out;
            }
            if (nm == "splice") {
                // AIR distinguishes an omitted start from an explicit
                // undefined. Vector.splice requires both start and count.
                if (!type && !argc) return pack(5,0);
                if (type && argc<2) {
                    as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch on Vector.splice().");
                    return pack(5,0);
                }
                // splice captures the length before converting its arguments.
                // Never form native iterators into an array shrunk by valueOf.
                const int len=int(arrays[ai].size());
                double at=std::trunc(scriptNumber(argv[0]));
                if (hasThrown) return pack(5,0);
                if (at<0) at+=len;
                const int st=!(at>0) ? 0 : at>=len ? len : int(at);
                int del=len-st;
                if (argc>1) {
                    const double raw=scriptNumber(argv[1]);
                    if (hasThrown) return pack(5,0);
                    const auto count=raw>0 && std::isfinite(raw) ?
                        uint32_t(raw<4294967296. ? raw : std::fmod(raw,4294967296.)) : 0u;
                    del=int(std::min(count,uint32_t(len-st)));
                }
                if (size_t(st+del)>arrays[ai].size()) {
                    const auto before=arrayWindow(ai,arrays[ai].size());
                    if (!resizeArray(ai,st+del)) return pack(5,0);
                    if (!type) setArrayWindow(ai,before);
                }
                if (vectorData[ai].fixed && del!=std::max(argc-2,0)) return vectorError(1126);
                uint64_t removed = likeArray(ai);
                if (vectorData[ai].hasWindow) {
                    spliceWindow(ai,size_t(st),size_t(del),argc>2 ? argv+2 : nullptr,size_t(std::max(argc-2,0)),payload(removed));
                    return removed;
                }
                retainArrayCells(ai);
                arrays[payload(removed)].assign(arrays[ai].begin()+st,arrays[ai].begin()+st+del);
                arrays[ai].erase(arrays[ai].begin() + st, arrays[ai].begin() + st + del);
                if (argc > 2) arrays[ai].insert(arrays[ai].begin() + st, argv + 2, argv + argc);
                return removed;
            }
            if (nm == "reverse") { reverseElements(ai); return obj; }
            if (nm == "indexOf" || nm == "lastIndexOf")
                return arraySearch(ai,nm=="lastIndexOf",argc,argv);
            if (nm == "forEach" || nm == "map" || nm == "filter" || nm == "every" || nm == "some") {
                return iterateArray<false>(obj,nm,argc,argv,arrays[ai].size());
            }
            if (nm == "sort" || nm == "sortOn")
                return sortArray(obj,argc>0 && tag_of(argv[0])==8 ? argv[0] : 0);
            if (nm == "insertAt") {
                int idx = argc > 0 ? (int)asNumber(argv[0]) : 0;
                if (idx < 0) idx = 0; if (idx > (int)arrays[ai].size()) idx = (int)arrays[ai].size();
                arrays[ai].insert(arrays[ai].begin() + idx, argc > 1 ? argv[1] : pack(5, 0));
                recheckWindow(ai);
                return pack(1, arrays[ai].size() & 0xFFFFFFFF);
            }
            if (nm == "removeAt") {
                int idx = argc > 0 ? (int)asNumber(argv[0]) : -1;
                if (idx<0 && type) idx+=int(arrays[ai].size());
                if (idx < 0 || idx >= (int)arrays[ai].size()) return type?vectorError(1125):pack(5,0);
                uint64_t v = arrays[ai][(size_t)idx]; arrays[ai].erase(arrays[ai].begin() + idx);
                recheckWindow(ai);
                return arrayValue(v);
            }
            uint64_t inherited=0;
            if (!namedEntries(ai).count(name) && readPrototype(obj,name,inherited) && tag_of(inherited)==8)
                return callFunction(inherited,obj,argc,argv);
        } else if (tag_of(obj) == 6) {
            const auto& sv = strValue(obj);
            std::string nm = tailName(name);
            if (nm=="length") return pack(1,uint32_t(stringUnits(obj).size()));
            auto argument=[&](int i,double fallback,double ifNaN=0.0){
                if (i>=argc) return fallback;
                const double d=asNumber(argv[i]);
                return std::isnan(d) ? ifNaN : std::trunc(d);
            };
            if (nm=="charAt" || nm=="charCodeAt") {
                auto units=stringUnits(obj);
                const double index=argument(0,0);
                if (index<0 || index>=double(units.size()))
                    return nm=="charCodeAt" ? from_double(NAN) : makeString("");
                if (nm=="charCodeAt") return pack(1,units[size_t(index)]);
                return makeString(stringBytes(units.substr(size_t(index),1)));
            }
            if (nm=="indexOf" || nm=="lastIndexOf") {
                const auto needle=utf16Units(argc>0 ? toStringSlow(argv[0]) : "undefined");
                auto units=stringUnits(obj);
                const bool reverse=nm=="lastIndexOf";
                const double length=double(units.size()), fallback=reverse ? length : 0;
                const size_t start=size_t(std::clamp(argument(1,fallback,fallback),0.0,length));
                size_t found=reverse ? units.rfind(needle,start) : units.find(needle,start);
                return pack(1,uint32_t(found));
            }
            if (nm=="slice" || nm=="substr" || nm=="substring") {
                auto units=stringUnits(obj);
                const auto length=double(units.size());
                auto position=[&](double value) {
                    if (value<0 && nm!="substring") value+=length;
                    return size_t(std::clamp(value,0.0,length));
                };
                auto start=position(argument(0,0));
                double end=argument(1,length);
                if (nm=="substr") end+=double(start);
                auto stop=position(end);
                if (start>stop && nm=="substring") std::swap(start,stop);
                return makeString(stringBytes(units.substr(start,stop>start ? stop-start : 0)));
            }
            if (nm == "toUpperCase") { std::string r = sv; for (auto& c : r) if (c >= 'a' && c <= 'z') c -= 32; return makeString(r); }
            if (nm == "toLowerCase") { std::string r = sv; for (auto& c : r) if (c >= 'A' && c <= 'Z') c += 32; return makeString(r); }
            if (nm == "concat") { std::string r = sv; for (int i2 = 0; i2 < argc; i2++) r += toStringSlow(argv[i2]); return makeString(r); }
            if (nm == "split") {
                const auto sep=utf16Units(argc>0 ? toStringSlow(argv[0]) : "undefined");
                const auto limit=argc>1 && tag_of(argv[1])!=5 ? uint32_t(asInt(argv[1])) : 0xffffffffu;
                auto units=stringUnits(obj);
                uint64_t out = newArray(0);
                auto& parts=arrays[payload(out)];
                if (!limit) return out;
                if (units.empty()) { parts.push_back(obj); return out; }
                if (sep.empty()) {
                    for (size_t i=0; i<units.size() && i<limit; ++i)
                        parts.push_back(makeString(stringBytes(units.substr(i,1))));
                    return out;
                }
                size_t pos = 0;
                while (parts.size()<limit) {
                    size_t f = units.find(sep, pos);
                    parts.push_back(makeString(stringBytes(units.substr(pos, f-pos))));
                    if (f==units.npos) break;
                    pos = f + sep.size();
                }
                return out;
            }
            if (nm == "replace") {
                if (argc < 2) return obj;
                std::string find = toStringSlow(argv[0]), rep = toStringSlow(argv[1]);
                size_t p0 = sv.find(find);
                if (p0 == std::string::npos) return obj;
                return makeString(sv.substr(0, p0) + rep + sv.substr(p0 + find.size()));
            }
            if (nm == "trim") {
                size_t a0 = 0, b0 = sv.size();
                while (a0 < b0 && (unsigned char)sv[a0] <= 32) a0++;
                while (b0 > a0 && (unsigned char)sv[b0-1] <= 32) b0--;
                return makeString(sv.substr(a0, b0 - a0));
            }
            if (nm=="toLocaleString") return localeDefault(obj);
            if (nm == "toString" || nm == "valueOf") return obj;
        }
        if (tag_of(obj) <= 3) {
            auto nm = tailNameOf(name);
            if (tag_of(obj)!=3) {
                if (nm=="toString") return numberRadix(obj,argc ? int32_t(asInt(argv[0])) : 10);
                if (nm=="toFixed") return numberToFixed(obj,argc ? int32_t(asInt(argv[0])) : 0);
                if (nm=="toExponential" || nm=="toPrecision") {
                    if (nm=="toPrecision" && argc && (tag_of(argv[0])==4 || tag_of(argv[0])==5))
                        return makeString(toStringSlow(obj));
                    return numberFormat(obj,argc ? int32_t(asInt(argv[0])) : 0,nm=="toExponential");
                }
            }
            if (nm=="toLocaleString") return localeDefault(obj);
            if (nm=="toString") return makeString(toStringSlow(obj));
            if (nm == "valueOf") return obj;
        }
        // ABC can encode a conversion as callproperty on the current global
        // (including imported fighter classes), instead of convert_i/convert_u.
        // User-defined functions already took precedence above.
        if (tag_of(obj) == 7 && objClass[payload(obj)] == "Global") {
            auto value = argc ? argv[0] : pack(5, 0);
            if (name == "int" || name == "uint")
                return pack(name == "int" ? 1 : 2, uint32_t(scriptInt(value)));
            if (name == "Number") return from_double(argc ? scriptNumber(value) : 0.0);
            if (name == "Boolean") return pack(3, asBool(value));
            if (name == "String") return argc ? scriptStringAtom(value) : makeString("");
        }
        // Plain ABC objects, class atoms and primitives can reach this
        // path before the host installs Object.prototype methods.
        if (name=="hasOwnProperty" || name=="http://adobe.com/AS3/2006/builtin:hasOwnProperty")
            return as3rt_call_has_own(obj,argc,argv);
        if (name=="propertyIsEnumerable" || name=="http://adobe.com/AS3/2006/builtin:propertyIsEnumerable")
            return as3rt_call_is_enumerable(obj,argc,argv);
        if (name=="setPropertyIsEnumerable" || name=="http://adobe.com/AS3/2006/builtin:setPropertyIsEnumerable")
            return as3rt_call_set_enumerable(obj,argc,argv);
        if (traceMisses) {
            std::string receiver = (tag_of(obj) == 7 || tag_of(obj) == 10)
                ? objClass[payload(obj)] : "tag" + std::to_string(tag_of(obj));
            auto key = receiver + "." + name;
            if (reportedMisses.insert(key).second)
                fprintf(stderr, "[unresolved] %s argc=%d\n", key.c_str(), argc);
        }
        // CallsProbe: a missing sealed trait fails during the lookup. A
        // dynamic miss and an existing non-callable value both fail at call
        // time. C++ callers also use callMethod for optional host hooks.
        if (origin!=CallOrigin::Host && !hasThrown) {
            const auto type=tag_of(obj);
            const bool primitive=type<=3 || type==6;
            if ((primitive && origin==CallOrigin::Computed) ||
                (type==7 && as3rt_is_sealed(obj) && !as3rt_has_own_prop(obj,name)))
                as3rt_raise_error("ReferenceError","Error #1069: Property "+name+" not found on "+
                                  (primitive ? std::string("primitive") : std::string(objClass[payload(obj)]))+".");
            else as3rt_raise_error("TypeError","Error #1006: "+name+" is not a function.");
        }
        return pack(5, 0);
    }
    // 运算
    // Do not rely on the C++ expression evaluation order for AS3 hooks.
    bool convertOperands(uint64_t& a,uint64_t& b,Hint hint=Hint::Numeric) {
        if (tag_of(a)<7 && tag_of(b)<7) return true;
        a=primitive(a,hint);
        if (hasThrown) return false;
        b=primitive(b,hint);
        return !hasThrown;
    }
    // Legacy AOT sends int atoms to the same symbol for *_i and generic
    // operations. Preserve its 32-bit wraparound without signed overflow.
    // New AOT widens one operand for generic arithmetic and lowers *_i to i32.
    static bool integerPair(uint64_t a,uint64_t b) {
        return unsigned(tag_of(a)-1)<2 && unsigned(tag_of(b)-1)<2;
    }
    uint64_t opAdd(uint64_t a, uint64_t b) {
        if (integerPair(a,b)) return pack(1,uint32_t(payload(a))+uint32_t(payload(b)));
        if (tag_of(a)==6 && tag_of(b)>=7) {
            b=objectPrimitive(b,Hint::String);
            if (hasThrown) return pack(5,0);
        } else if (!convertOperands(a,b,Hint::Default)) return pack(5,0);
        if (tag_of(a)==6 || tag_of(b)==6) return makeString(strValue(a)+strValue(b));
        return from_double(asNumber(a)+asNumber(b));
    }
    uint64_t opSub(uint64_t a, uint64_t b) {
        if (integerPair(a,b)) return pack(1,uint32_t(payload(a))-uint32_t(payload(b)));
        if (!convertOperands(a,b)) return pack(5,0);
        return from_double(asNumber(a)-asNumber(b));
    }
    uint64_t opMul(uint64_t a, uint64_t b) {
        if (integerPair(a,b)) return pack(1,uint32_t(payload(a))*uint32_t(payload(b)));
        if (!convertOperands(a,b)) return pack(5,0);
        return from_double(asNumber(a)*asNumber(b));
    }
    template<class Pred> uint64_t compare(uint64_t a,uint64_t b,Pred pred) {
        if (!convertOperands(a,b)) return pack(5,0);
        if (tag_of(a)==6 && tag_of(b)==6) return pack(3,pred(stringUnits(a),stringUnits(b)));
        return pack(3,pred(asNumber(a),asNumber(b)));
    }
    uint64_t opDiv(uint64_t a, uint64_t b) {
        if (!convertOperands(a,b)) return pack(5,0);
        return from_double(asNumber(a) / asNumber(b));
    }
    uint64_t opMod(uint64_t a, uint64_t b) {
        if (!convertOperands(a,b)) return pack(5,0);
        return from_double(std::fmod(asNumber(a), asNumber(b)));
    }
    bool strictEquals(uint64_t a,uint64_t b) {
        const int ta=tag_of(a),tb=tag_of(b);
        if (ta<=2 && tb<=2) return asNumber(a)==asNumber(b);
        return a==b || (ta==6 && tb==6 && strValue(a)==strValue(b));
    }
#include "as3rt_xml_values.inl"
    uint64_t opEquals(uint64_t a, uint64_t b) {
        int ta = tag_of(a), tb = tag_of(b);
        if (ta==7 || tb==7) {
            if (a==b) return pack(3,1);
            auto x=xmlKind(a),y=xmlKind(b);
            if (x==XmlKind::List) return xmlListEquals(a,b);
            if (y==XmlKind::List) return xmlListEquals(b,a);
            if (x==XmlKind::Node && y==XmlKind::Node) return pack(3,xmlNodesEqual(a,b));
        }
        // AS3: null == undefined 为 true（抽象相等）
        if ((ta == 4 || ta == 5) && (tb == 4 || tb == 5)) return pack(3, 1);
        if (ta>=7 && (tb<=3 || tb==6)) {
            a=primitive(a,Hint::Numeric);
            return hasThrown ? pack(5,0) : opEquals(a,b);
        }
        if (tb>=7 && (ta<=3 || ta==6)) {
            b=primitive(b,Hint::Numeric);
            return hasThrown ? pack(5,0) : opEquals(a,b);
        }
        auto num = [](int t) { return t == 1 || t == 2 || t == 0 || t == 3; };
        if (num(ta) && num(tb)) return pack(3, asNumber(a) == asNumber(b) ? 1 : 0);
        if (ta == 6 && tb == 6) return pack(3, strValue(a) == strValue(b) ? 1 : 0);
        // 字符串与数字比较：数值化
        if ((ta == 6 && num(tb)) || (tb == 6 && num(ta))) return pack(3, asNumber(a) == asNumber(b) ? 1 : 0);
        return pack(3, a == b ? 1 : 0);
    }
    // 迭代器
    std::vector<std::string> iterKeysOf(uint64_t obj,bool includeHidden=false) {
        std::vector<std::string> keys;
        if (tag_of(obj) == 7) {
            // XML/XMLList：按 E4X 语义迭代元素 0..length-1（跳过 length/@item/@attr 等内部键）
            const std::string& cls = objClass[payload(obj)];
            // A single XML node iterates once, even if it has many children.
            if (cls == "XML") return {"0"};
            if (cls == "XMLList") {
                auto& p = objects[payload(obj)];
                auto li = p.find("length");
                if (li != p.end()) {
                    int n = (int)asNumber(li->second);
                    for (int i = 0; i < n; i++) keys.push_back(std::to_string(i));
                }
                return keys;
            }
            const auto& fields=objects[payload(obj)];
            for (const auto& kv:fields)
                if (includeHidden || !fields.hidden(kv.first)) keys.push_back(kv.first);
        } else if (tag_of(obj)==8) {
            const auto& fields=functionValues(obj);
            for (const auto& kv:fields)
                if (includeHidden || !fields.hidden(kv.first)) keys.push_back(kv.first);
        } else if (tag_of(obj)==10) {
            auto h=payload(obj);
            const auto& fields=objects[h];
            for (const auto& kv:fields)
                if (scriptField(h,kv.first) && !fields.hidden(kv.first)) keys.push_back(kv.first);
        } else if (tag_of(obj) == 9) {
            const auto& items=arrays[payload(obj)];
            for (size_t i=0;i<items.size();++i) if (items[i]!=arrayHole()) keys.push_back(std::to_string(i));
            if (auto fields=arrayFields.find(payload(obj));fields!=arrayFields.end())
                for (const auto& entry:fields->second)
                    if (includeHidden || !fields->second.hidden(entry.first)) keys.push_back(entry.first);
        }
        return keys;
    }

    static uint64_t mathArgumentError() {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
        return pack(5,0);
    }
    void initMath(uint64_t cls) {
        auto& props = objects[payload(cls)];
        props["PI"] = from_double(std::acos(-1.0));
        props["E"] = from_double(std::exp(1.0));
        props["LN2"] = from_double(std::log(2.0));
        props["LN10"] = from_double(std::log(10.0));
        props["LOG2E"] = from_double(std::log2(std::exp(1.0)));
        props["LOG10E"] = from_double(std::log10(std::exp(1.0)));
        props["SQRT1_2"] = from_double(std::sqrt(0.5));
        props["SQRT2"] = from_double(std::sqrt(2.0));
        auto unary = [&](const char* name, double (*fn)(double)) {
            props[name] = addHostFn([this, fn](uint64_t, int argc, uint64_t* argv) {
                if (argc!=1) return mathArgumentError();
                return from_double(fn(scriptNumber(argv[0])));
            }, name);
        };
        unary("abs", std::fabs); unary("ceil", std::ceil); unary("floor", std::floor);
        unary("sqrt", std::sqrt); unary("exp", std::exp); unary("log", std::log);
        unary("sin", std::sin); unary("cos", std::cos); unary("tan", std::tan);
        unary("asin", as3math::asin); unary("acos", as3math::acos); unary("atan", std::atan);
        unary("round",as3math::round);
        for (bool minimum : {true, false}) {
            const char* name = minimum ? "min" : "max";
            props[name] = addHostFn([this, minimum](uint64_t, int argc, uint64_t* argv) {
                double result = minimum ? INFINITY : -INFINITY;
                for (int i = 0; i < argc; ++i) {
                    // AIR converts the two leading typed parameters before
                    // scanning the variadic values, stopping on NaN.
                    double v = scriptNumber(argv[i]);
                    if (hasThrown) return pack(5,0);
                    if (std::isnan(v)) {
                        if (i==0 && argc>1) scriptNumber(argv[1]);
                        return from_double(v);
                    }
                    if ((minimum ? v < result : v > result) ||
                        (v == 0 && result == 0 && std::signbit(v) == minimum)) result = v;
                }
                return from_double(result);
            }, name);
        }
        for (bool power : {true, false}) {
            const char* name = power ? "pow" : "atan2";
            props[name] = addHostFn([this, power](uint64_t, int argc, uint64_t* argv) {
                if (argc!=2) return mathArgumentError();
                double a = scriptNumber(argv[0]);
                if (hasThrown) return pack(5,0);
                double b = scriptNumber(argv[1]);
                if (hasThrown) return pack(5,0);
                return from_double(power ? as3math::pow(a,b) : std::atan2(a,b));
            }, name);
        }
        props["random"] = addHostFn([](uint64_t, int argc, uint64_t*) {
            if (argc) return mathArgumentError();
            static thread_local std::mt19937 generator(std::random_device{}());
            return from_double(std::generate_canonical<double, 53>(generator));
        }, "random");
        for (auto field:{"E","LN10","LN2","LOG10E","LOG2E","PI","SQRT1_2","SQRT2"})
            nativeReadOnly[cls].insert(field);
        for (auto method:{"abs","acos","asin","atan","atan2","ceil","cos","exp","floor","log",
                          "max","min","pow","random","round","sin","sqrt","tan"}) {
            nativeReadOnly[cls].insert(method);
            funcs[payload(props[method])].exportedMethod=true;
        }
    }

    // 注册内建类对象（Object/String/Number/int/uint/Boolean/Array/Function/Error/... 及 Flash 类型）
    void initBuiltinClasses() {
        static const char* names[] = {
            "Object", "Class", "Global", "String", "Number", "int", "uint", "Boolean",
            "Array", "Function", "Error", "TypeError", "RangeError", "ReferenceError",
            "SyntaxError", "URIError", "EvalError", "DefinitionError", "ArgumentError", "VerifyError",
            "SecurityError", "IOError", "EOFError", "MemoryError", "IllegalOperationError", "InvalidSWFError", "ScriptTimeoutError", "StackOverflowError", "IEventDispatcher",
            "Vector", "RegExp", "Date", "Math", "JSON", "XML", "XMLList", "Namespace",
            "QName", "Proxy", "Endian", "IDataInput", "IDataOutput", "IBitmapDrawable", "Accessibility", "AccessibilityProperties", "AccessibilityImplementation", "Dictionary", "ObjectEncoding", "SharedObject", "ByteArray", "BitmapData", "Bitmap", "DisplayObject",
            "DisplayObjectContainer", "InteractiveObject", "Sprite", "MovieClip", "Scene", "FrameLabel", "Shape", "MorphShape", "TextField", "StaticText",
            "SimpleButton", "Stage", "Loader", "LoaderInfo", "LoaderContext",
            "ApplicationDomain", "SecurityDomain", "EventDispatcher", "Event",
            "MouseEvent", "KeyboardEvent", "Timer", "TimerEvent", "Sound",
            "SoundChannel", "SoundTransform", "Graphics", "Matrix", "Matrix3D", "Vector3D", "Orientation3D",
            "Transform", "PerspectiveProjection",
            "Point", "Rectangle", "ColorTransform",
            "URLRequest", "URLLoader", "EmbeddedMovieClip", "void"
        };
        for (const char* nm : names) {
            if (domains[0].classes.count(nm)) continue;
            uint64_t obj = newObject(nm);
            classHandles.insert(payload(obj));
            uint64_t atom = pack(10, payload(obj));
            bindClass(0, nm, atom);
            classMeta[nm].name = nm;
            if (std::string(nm) != "Object" && std::string(nm) != "Class") classMeta[nm].super = "Object";
        }
        const auto& builtins=domains[0].classes;
        scalarClasses={builtins.at("Object"),builtins.at("int"),builtins.at("uint"),
                       builtins.at("Number"),builtins.at("String"),builtins.at("Boolean")};
        builtinArray=domains[0].classes.at("Array");
        builtinFunction=builtins.at("Function");
        builtinClass=builtins.at("Class");
        builtinDate=domains[0].classes.at("Date");
        builtinRegExp=domains[0].classes.at("RegExp");
        // Extracted methods expose the private MethodClosure class, which
        // must not become a global definition or shadow a user's namesake.
        methodClosureClass=pack(10,payload(newObject("MethodClosure")));
        classHandles.insert(payload(methodClosureClass));
        registerAtomMeta(methodClosureClass,"MethodClosure","Function",{},0);
        // 内建类继承链（Flash 显示对象）
        auto setSuper = [&](const char* child, const char* sup) {
            auto it=classMeta.find(child);
            if (it==classMeta.end()) return;
            it->second.super=sup;
            // Preserve the native parent by class identity. Adding sealed
            // traits later must not create an empty atom record or inherit
            // a namesake loaded by another ApplicationDomain.
            registerAtomMeta(builtins.at(child),child,sup,it->second.interfaces,0);
        };
        setSuper("DisplayObject", "EventDispatcher");
        setSuper("InteractiveObject", "DisplayObject");
        setSuper("DisplayObjectContainer", "InteractiveObject");
        setSuper("Sprite", "DisplayObjectContainer");
        setSuper("EmbeddedMovieClip", "MovieClip");
        setSuper("MovieClip", "Sprite");
        setSuper("Shape", "DisplayObject");
        setSuper("MorphShape", "DisplayObject");
        setSuper("StaticText", "DisplayObject");
        setSuper("TextField", "InteractiveObject");
        setSuper("SimpleButton", "InteractiveObject");
        setSuper("Bitmap", "DisplayObject");
        setSuper("Loader", "DisplayObjectContainer");
        setSuper("Stage", "DisplayObjectContainer");
        setSuper("EventDispatcher", "Object");
        setSuper("FrameLabel","EventDispatcher");
        setSuper("Event", "Object");
        setSuper("MouseEvent", "Event");
        setSuper("KeyboardEvent", "Event");
        setSuper("TimerEvent", "Event");
        setSuper("Error", "Object");
        setSuper("TypeError", "Error");
        setSuper("VerifyError", "Error");
        setSuper("ArgumentError", "Error");
        setSuper("SyntaxError", "Error");
        setSuper("URIError", "Error");
        setSuper("EvalError", "Error");
        setSuper("DefinitionError", "Error");
        setSuper("SecurityError", "Error");
        setSuper("SharedObject", "EventDispatcher");
        setSuper("IllegalOperationError", "Error");
        setSuper("InvalidSWFError", "Error");
        setSuper("ScriptTimeoutError", "Error");
        setSuper("StackOverflowError", "Error");
        setSuper("IOError", "Error");
        setSuper("EOFError", "IOError");
        setSuper("MemoryError", "Error");
        setSuper("RangeError", "Error");
        setSuper("ReferenceError", "Error");
        // Install Error.toString on Error itself. Object.toString would
        // otherwise mask the fallback when the host installs its methods.
        methods[payload(domains[0].classes.at("Error"))]["toString"]=addHostFn(
            [](uint64_t obj,int,uint64_t*) {
                auto errorName=g_rt->getProperty(obj,"name");
                auto message=g_rt->getProperty(obj,"message");
                auto text=tag_of(errorName)==5 ? std::string("Error") : g_rt->strValue(errorName);
                if (tag_of(message)!=5) {
                    auto detail=g_rt->strValue(message);
                    if (!detail.empty()) text+=": "+detail;
                }
                return g_rt->makeString(text);
            },"Error.toString");
        setSuper("URLLoader", "EventDispatcher");
        setSuper("LoaderInfo", "EventDispatcher");
        setSuper("Loader", "DisplayObjectContainer");
        setSuper("Timer", "EventDispatcher");
        setSuper("Sound", "EventDispatcher");
        setSuper("SoundChannel", "EventDispatcher");
        setSuper("Sprite", "DisplayObjectContainer");
        classMeta.at("EventDispatcher").interfaces={"IEventDispatcher"};
        registerAtomMeta(builtins.at("EventDispatcher"),"EventDispatcher","Object",{"IEventDispatcher"},0);
        registerAtomMeta(domains[0].classes.at("ByteArray"),"ByteArray","Object",{"IDataInput","IDataOutput"},0);
        for (auto name : {"BitmapData","DisplayObject"}) {
            auto& meta=classMeta.at(name);
            meta.interfaces={"IBitmapDrawable"};
            registerAtomMeta(builtins.at(name),name,meta.super,meta.interfaces,0);
        }
        // Native numeric fields are non-enumerable Number traits.
        // Bind them once to the system class atoms, before any subclasses
        // compute their slot offsets. Preserve the Object prototype chain.
        auto numberFields=[&](const char* name,std::initializer_list<const char*> fields,
                              bool accessors=false) {
            auto cls=domains[0].classes.at(name);
            if (atomMeta(cls)) return;
            registerAtomMeta(cls,name,"Object",{},0);
            int slot=0;
            for (auto field:fields) {
                as3rt_class_add_slot(cls,field,++slot);
                as3rt_set_numeric_slot(cls,field,"Number");
            }
            // AIR describes SoundTransform fields as read/write accessors,
            // so do not list their internal storage as public variables.
            if (accessors) as3rt_set_public_vars(cls,{});
        };
        builtinPoint=builtins.at("Point");
        builtinRect=builtins.at("Rectangle");
        numberFields("Point",{"x","y"});
        numberFields("Rectangle",{"x","y","width","height"});
        numberFields("Matrix",{"a","b","c","d","tx","ty"});
        numberFields("SoundTransform",{"volume","leftToLeft","rightToLeft",
                                       "leftToRight","rightToRight"},true);
        auto limits=[&](const char* type,uint64_t low,uint64_t high) {
            auto& fields=objects[payload(domains[0].classes.at(type))];
            fields["MIN_VALUE"]=low;
            fields["MAX_VALUE"]=high;
        };
        limits("int",pack(1,0x80000000u),pack(1,0x7fffffffu));
        limits("uint",pack(2,0),pack(2,0xffffffffu));
        limits("Number",from_double(std::numeric_limits<double>::denorm_min()),from_double(std::numeric_limits<double>::max()));
        auto& num=objects[payload(domains[0].classes.at("Number"))];
        num["NaN"]=from_double(NAN);
        num["POSITIVE_INFINITY"]=from_double(std::numeric_limits<double>::infinity());
        num["NEGATIVE_INFINITY"]=from_double(-std::numeric_limits<double>::infinity());
        // Math and Number share implementations, but expose distinct
        // MethodClosure objects. A class's length belongs to its constructor.
        for (const char* type:{"Math","Number"}) initMath(domains[0].classes.at(type));
        for (const char* name:{"Object","Class","Function","String","Number","Boolean","int","uint",
                              "Array","Date","RegExp","Error","XML","XMLList"}) {
            auto cls=domains[0].classes.at(name);
            objects[payload(cls)].set("length",pack(1,!strcmp(name,"Date") ? 7 : 1));
            nativeReadOnly[cls].insert("length");
        }
        for (const char* name:{"int","uint","Number"}) {
            auto cls=domains[0].classes.at(name);
            nativeReadOnly[cls].insert({"MAX_VALUE","MIN_VALUE"});
        }
        nativeReadOnly[domains[0].classes.at("Number")].insert({"NaN","POSITIVE_INFINITY","NEGATIVE_INFINITY"});
        int bit=1;
        for (auto key:{"CASEINSENSITIVE","DESCENDING","UNIQUESORT","RETURNINDEXEDARRAY","NUMERIC"}) {
            objects[payload(builtinArray)].set(key,pack(1,bit));
            nativeReadOnly[builtinArray].insert(key);
            bit<<=1;
        }
        auto& stringProps=objects[payload(domains[0].classes.at("String"))];
        stringProps["fromCharCode"]=addHostFn([this](uint64_t,int count,uint64_t* values){
            std::u16string units;
            for (int i=0;i<count;++i) {
                double n=asNumber(values[i]);
                units.push_back(std::isfinite(n) ? char16_t(int32_t(std::fmod(n,65536.0))) : 0);
            }
            return makeString(stringBytes(units));
        },"String.fromCharCode");
        buildBuiltinPackages();
        // 同时在全局对象上以裸名绑定内建类（脚本 init 的 findpropstrict 按 name 查找弹幕/父类链）
        uint64_t g = getGlobal();
        for (auto& kv : domains[0].classes) {
            std::string nm = kv.first;
            if (nm.find(':') != std::string::npos || nm.find('[') != std::string::npos) continue;
            auto ci = findClassMeta(nm);
            if (ci == classMeta.end()) continue;
            // 只绑定作为类对象的项（classMeta.name == nm）
            if (ci->second.name != nm) continue;
            objects[payload(g)][nm] = kv.second;
        }
    }

    // 包对象树：global.flash.display.MovieClip 等（脚本 init 通过 findpropstrict/getproperty 逐级解析）
    void buildBuiltinPackages() {
        uint64_t g = getGlobal();
        auto pkg = [&](const std::string& path) -> uint64_t {
            uint64_t cur = g;
            size_t pos = 0;
            while (pos < path.size()) {
                size_t dot = path.find('.', pos);
                std::string part = path.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos);
                auto it = objects[payload(cur)].find(part);
                if (it == objects[payload(cur)].end()) {
                    uint64_t np = newObject("Package");
                    objects[payload(cur)][part] = np;
                    cur = np;
                } else cur = it->second;
                if (dot == std::string::npos) break;
                pos = dot + 1;
            }
            return cur;
        };
        struct PC { const char* path; const char* cls; };
        static const PC map[] = {
            {"flash.display.DisplayObject", "DisplayObject"},
            {"flash.display.IBitmapDrawable", "IBitmapDrawable"},
            {"flash.display.InteractiveObject", "InteractiveObject"},
            {"flash.display.DisplayObjectContainer", "DisplayObjectContainer"},
            {"flash.display.Sprite", "Sprite"},
            {"flash.display.MovieClip", "MovieClip"},
            {"flash.display.Scene", "Scene"},
            {"flash.display.FrameLabel", "FrameLabel"},
            {"flash.display.Shape", "Shape"},
            {"flash.display.Bitmap", "Bitmap"},
            {"flash.display.BitmapData", "BitmapData"},
            {"flash.display.Stage", "Stage"},
            {"flash.display.Loader", "Loader"},
            {"flash.display.LoaderInfo", "LoaderInfo"},
            {"flash.compiler.embed.EmbeddedMovieClip", "EmbeddedMovieClip"},
            {"flash.events.Event", "Event"},
            {"__AS3__.vec.Vector", "Vector"},
            {"flash.display.Graphics", "Graphics"},
            {"flash.events.IEventDispatcher", "IEventDispatcher"},
            {"flash.events.EventDispatcher", "EventDispatcher"},
            {"flash.events.MouseEvent", "MouseEvent"},
            {"flash.events.KeyboardEvent", "KeyboardEvent"},
            {"flash.events.TimerEvent", "TimerEvent"},
            {"flash.geom.Matrix", "Matrix"},
            {"flash.geom.Matrix3D", "Matrix3D"},
            {"flash.geom.Vector3D", "Vector3D"},
            {"flash.geom.Orientation3D", "Orientation3D"},
            {"flash.geom.Transform", "Transform"},
            {"flash.geom.PerspectiveProjection", "PerspectiveProjection"},
            {"flash.geom.Point", "Point"},
            {"flash.geom.Rectangle", "Rectangle"},
            {"flash.geom.ColorTransform", "ColorTransform"},
            {"flash.display.MorphShape", "MorphShape"},
            {"flash.text.StaticText", "StaticText"},
            {"flash.text.TextField", "TextField"},
            {"flash.text.TextFormat", "TextFormat"},
            {"flash.display.SimpleButton", "SimpleButton"},
            {"flash.utils.Endian", "Endian"},
            {"flash.utils.IDataInput", "IDataInput"},
            {"flash.utils.IDataOutput", "IDataOutput"},
            {"flash.utils.Proxy", "Proxy"},
            {"flash.accessibility.Accessibility", "Accessibility"},
            {"flash.accessibility.AccessibilityProperties", "AccessibilityProperties"},
            {"flash.accessibility.AccessibilityImplementation", "AccessibilityImplementation"},
            {"flash.net.ObjectEncoding", "ObjectEncoding"},
            {"flash.net.SharedObject", "SharedObject"},
            {"flash.utils.ByteArray", "ByteArray"},
            {"flash.utils.Dictionary", "Dictionary"},
            {"flash.utils.Timer", "Timer"},
            {"flash.system.ApplicationDomain", "ApplicationDomain"},
            {"flash.system.SecurityDomain", "SecurityDomain"},
            {"flash.system.LoaderContext", "LoaderContext"},
            {"flash.media.Sound", "Sound"},
            {"flash.media.SoundChannel", "SoundChannel"},
            {"flash.media.SoundTransform", "SoundTransform"},
            {"flash.filters.BitmapFilter", "BitmapFilter"},
            {"flash.net.URLRequest", "URLRequest"},
            {"flash.net.URLLoader", "URLLoader"},
            {"flash.errors.IllegalOperationError", "IllegalOperationError"},
            {"flash.errors.InvalidSWFError", "InvalidSWFError"},
            {"flash.errors.ScriptTimeoutError", "ScriptTimeoutError"},
            {"flash.errors.StackOverflowError", "StackOverflowError"},
            {"flash.errors.IOError", "IOError"},
            {"flash.errors.EOFError", "EOFError"},
            {"flash.errors.MemoryError", "MemoryError"},
            {"flash.ui.Keyboard", "Keyboard"},
        };
        for (auto& pc : map) {
            auto it = domains[0].classes.find(pc.cls);
            if (it == domains[0].classes.end()) continue;
            std::string path = pc.path;
            size_t dot = path.find_last_of('.');
            std::string pkgPath = path.substr(0, dot);
            std::string leaf = path.substr(dot + 1);
            uint64_t p = pkg(pkgPath);
            objects[payload(p)][leaf] = it->second;
            std::string colon = pkgPath + ":" + leaf;
            objects[payload(g)][colon] = it->second;
            objects[payload(g)][path] = it->second;
            registerPackageName(path,it->second);
        }
    }

    // 包对象树（首次创建，供域内脚本 init 解析 flash.* 路径）
    void ensurePackages(int d) {
        if (d <= 0 || d >= (int)domains.size()) return;
        if (!domains[0].classes.count("flash")) return;
    }

    // 把类注册到指定包路径（如 flash.events.Event）并加入当前域类表
    void setPackageClass(const std::string& qname, uint64_t clsAtom) {
        registerPackageName(qname,clsAtom);
        std::string path = qname;
        size_t dot = path.find_last_of('.');
        std::string pkgPath = dot == std::string::npos ? "" : path.substr(0, dot);
        std::string leaf = dot == std::string::npos ? path : path.substr(dot + 1);
        uint64_t cur = getGlobal();
        if (!pkgPath.empty()) {
            size_t pos = 0;
            while (pos < pkgPath.size()) {
                size_t dd = pkgPath.find('.', pos);
                std::string part = pkgPath.substr(pos, dd == std::string::npos ? std::string::npos : dd - pos);
                auto it = objects[payload(cur)].find(part);
                if (it == objects[payload(cur)].end()) {
                    uint64_t np = newObject("Package");
                    objects[payload(cur)][part] = np;
                    cur = np;
                } else cur = it->second;
                if (dd == std::string::npos) break;
                pos = dd + 1;
            }
        }
        objects[payload(cur)][leaf] = clsAtom;
    }

    // ---- AOT 对象加载 ----
    bool loadAotObject(const std::string& path, std::string* err);
    bool linkAotImage(const std::vector<uint8_t>& obj,std::string* err);
    uint64_t aotFunc(const std::string& name) {
        auto it=aotFuncs.find(name);
        return it==aotFuncs.end()?0:it->second;
    }

    // ---- bvnrt_* 导出表 ----
    void initExports();
    uint64_t lookupSymbol(const std::string& name) {
        auto it = rtSymbols.find(name);
        if (it != rtSymbols.end()) return it->second;
        auto hit = hostSymbols.find(name);
        if (hit != hostSymbols.end()) return hit->second;
        if (name == "__chkstk") {
            HMODULE k = GetModuleHandleW(L"kernel32.dll");
            return (uint64_t)(uintptr_t)GetProcAddress(k, "__chkstk");
        }
        return 0;
    }
};

Runtime* g_rt = nullptr;

inline Runtime& RT() { return *g_rt; }
As3ConstructHook g_constructHook = nullptr;

// ---- bvnrt_* C 导出 -------------------------------------------------------

uint64_t rtClassByName(const std::string& nm) {
    uint64_t c = RT().findClass(nm);
    if (c) return c;
    auto dot = nm.find_last_of(".:/");
    if (dot != std::string::npos) {
        std::string tail = nm.substr(dot + 1);
        for (int d = 0; d < 32; d++) {}
        for (auto& kv : RT().dom(RT().curDomain()).classes) {
            if (kv.first == tail) return kv.second;
            if (kv.first.size() > tail.size() && kv.first.compare(kv.first.size() - tail.size(), tail.size(), tail) == 0 &&
                (kv.first[kv.first.size() - tail.size() - 1] == ':' || kv.first[kv.first.size() - tail.size() - 1] == '.' || kv.first[kv.first.size() - tail.size() - 1] == '/'))
                return kv.second;
        }
        // parent domains
        int pd = RT().dom(RT().curDomain()).parent;
        while (pd >= 0) {
            for (auto& kv : RT().dom(pd).classes) {
                if (kv.first == tail) return kv.second;
            }
            pd = RT().dom(pd).parent;
        }
    }
    return 0;
}

static std::string rtClassMetaKey(const std::string& cls) {
    if (cls.empty()) return "";
    if (RT().classMeta.count(cls)) return cls;
    auto dot = cls.find_last_of(".:/");
    std::string tail = dot == std::string::npos ? cls : cls.substr(dot + 1);
    for (auto& kv : RT().classMeta) {
        auto d2 = kv.first.find_last_of(".:/");
        std::string kt = d2 == std::string::npos ? kv.first : kv.first.substr(d2 + 1);
        if (kt == tail) return kv.first;
    }
    return "";
}
static std::string runtimeTailName(const std::string& n) {
    auto p = n.find_last_of(".:/");
    return p == std::string::npos ? n : n.substr(p + 1);
}

extern "C" {
bool rtIsDictionary(uint64_t obj);


uint64_t bvnrt_push_int(int32_t v) { return pack(1, (uint32_t)v); }
uint64_t bvnrt_push_uint(uint64_t v) { return pack(2, (uint32_t)v); }
uint64_t bvnrt_push_double(double d) { return from_double(d); }
uint64_t bvnrt_push_string(const char* s) { return RT().makeString(s ? s : ""); }
uint64_t bvnrt_push_string_bytes(const char* s,uint32_t bytes) {
    return RT().makeString(s ? std::string_view(s,bytes) : std::string_view{});
}
uint64_t bvnrt_push_true() { return pack(3, 1); }
uint64_t bvnrt_push_false() { return pack(3, 0); }
uint64_t bvnrt_push_null() { return pack(4, 0); }
uint64_t bvnrt_push_undefined() { return pack(5, 0); }
uint64_t bvnrt_push_nan() { return from_double(NAN); }
int32_t bvnrt_to_bool(uint64_t v) { return RT().asBool(v); }
int32_t bvnrt_to_int(uint64_t v) { return (int32_t)RT().scriptInt(v); }
int32_t bvnrt_to_i32(uint64_t v) { return (int32_t)((uint32_t)RT().scriptInt(v)); }
double bvnrt_to_number(uint64_t v) { return RT().scriptNumber(v); }
uint64_t bvnrt_convert_bool(uint64_t v) { return pack(3, RT().asBool(v)); }
uint64_t bvnrt_convert_int(uint64_t v) { return pack(1, (uint32_t)RT().scriptInt(v)); }
uint64_t bvnrt_convert_double(uint64_t v) { return from_double(RT().scriptNumber(v)); }
uint64_t bvnrt_convert_string(uint64_t v) { return RT().scriptStringAtom(v); }
uint64_t bvnrt_new_object(const char* cls) { return RT().newObject(cls ? cls : "Object"); }
uint64_t bvnrt_new_typed_activation(const char* signature) { return RT().typedActivation(signature); }
uint64_t bvnrt_new_activation(const char* signature) { return RT().newActivation(signature); }
uint64_t bvnrt_query_frame_label(int32_t argc,uint64_t* argv) {
    auto& rt=RT();
    if (argc<2 || !rt.queryLabel || tag_of(argv[0])!=7 || tag_of(argv[1])!=6 ||
        rt.getterFor(argv[0],"currentLabels")!=rt.labelsGetter) return pack(5,0);
    return rt.queryLabel(argv[0],rt.strValue(argv[1]));
}
uint64_t bvnrt_new_array(int32_t n) { return RT().newArray(n > 0 ? (size_t)n : 0); }
void bvnrt_array_set(uint64_t a, int32_t i, uint64_t v) {
    if (tag_of(a)==9 && i>=0) RT().writeArrayIndex(payload(a),size_t(i),v);
}
uint64_t bvnrt_array_get(uint64_t a, int32_t i) {
    if (tag_of(a)==9 && i>=0) return RT().indexedValue(payload(a),size_t(i));
    return pack(5, 0);
}
// A callproperty named int, uint or Number can resolve to a user function.
// Inspect the already resolved holder without reading a getter or invoking
// script a second time. 1..3 follow scalarClasses, not the atom tags.
int32_t bvnrt_numeric_builtin(uint64_t holder,int32_t kind) {
    auto& rt=RT();
    if (kind<1 || kind>3 || tag_of(holder)!=7 || holder!=rt.getGlobal()) return 0;
    const auto& name=Runtime::numericName(kind);
    auto h=payload(holder);
    if (rt.methods[h].count(name) || rt.getterFor(holder,name) || rt.classMethod(h,name)) return 0;
    auto& fields=rt.objects[h];
    auto it=fields.find(name);
    return it!=fields.end() && it->second==rt.scalarClasses[kind];
}
uint64_t bvnrt_get_global() { return RT().getGlobal(); }
uint64_t bvnrt_get_global_property(const char* name) {
    auto& dg = RT().dom(RT().curDomain()).globals;
    auto it = dg.find(name ? name : "");
    if (it != dg.end()) return it->second;
    auto it2 = RT().globalProps.find(name ? name : "");
    return it2 == RT().globalProps.end() ? pack(5, 0) : it2->second;
}
void bvnrt_register_class(const char* name, uint64_t v) { RT().bindClass(RT().curDomain(), name ? name : "", v); }
void bvnrt_register_class_indexed(int32_t a, int32_t c, uint64_t v) {
    as3rt_domain_bind_class_index(RT().curDomain(),a,c,v);
}
uint64_t bvnrt_get_class(int32_t a, int32_t c) {
    // ABC indices are not QNames. Keeping them in the lexical class map
    // let a real name such as "20:0" resolve to an unrelated class #0.
    const uint64_t key=(uint64_t(uint32_t(a))<<32)|uint32_t(c);
    auto& rt=RT();
    for (int d=rt.curDomain(),depth=0; depth<32 && d>=0 && d<int(rt.domains.size()); ++depth) {
        const auto& domain=rt.dom(d);
        auto it=domain.indexedClasses.find(key);
        if (it!=domain.indexedClasses.end()) return rt.initializeClass(it->second);
        d=domain.parent;
    }
    if (debugEnabled) fprintf(stderr, "[rt] newclass not found: %d:%d (domain %d)\n", a,c,rt.curDomain());
    return 0;
}
void bvnrt_set_property(uint64_t obj,const char* name,uint64_t v) {
    if (!RT().invalidReceiver(obj,name)) RT().writeSite(obj,name,v);
}
// Older modules share the initproperty entry with literal assignments.
// Newly compiled setproperty sites additionally enforce constant traits.
void bvnrt_assign_property(uint64_t obj,const char* name,uint64_t v) {
    if (!RT().invalidReceiver(obj,name)) RT().writeSite(obj,name,v,true);
}
static void rtWriteDynamic(uint64_t obj,uint64_t key,uint64_t v,bool assignment) {
    if (RT().invalidReceiver(obj)) return;
    if (tag_of(key)==7 && !rtIsDictionary(obj)) {
        key=RT().scriptStringAtom(key);
        if (RT().hasThrown) return;
    }
    if (tag_of(obj)<=3 || tag_of(obj)==6) {
        RT().rejectPrimitiveWrite(obj,RT().strValue(key));
        return;
    }
    if (tag_of(key)==6 && RT().rejectMethodWrite(obj,RT().strValue(key))) return;
    if (tag_of(obj) == 9) {
        if (unsigned(tag_of(key)-1)<2 && uint32_t(payload(key))<0x80000000u) {
            RT().writeArrayIndex(payload(obj),uint32_t(payload(key)),v);
            return;
        }
        if (tag_of(key)<=2) {
            double n=RT().asNumber(key);
            if (n>=0 && n<4294967295.0 && double(size_t(n))==n) {
                RT().writeArrayIndex(payload(obj),size_t(n),v);
                return;
            }
        }
        RT().writeArrayField(payload(obj),RT().toStringSlow(key),v);
        return;
    }
    if (tag_of(obj)==10 || tag_of(obj)==8) {
        RT().setProperty(obj,RT().toStringSlow(key),v,true);
        return;
    }
    if (tag_of(obj) != 7) return;
    if (rtIsDictionary(obj)) { RT().setDictionary(payload(obj),key,v); return; }
    // 非字符串 key（数字/布尔等）：转成属性名（_downKeys[e.keyCode] = 1 这类键码表依赖此语义）
    auto& rt=RT();
    rt.withPropertyName(key,[&](const std::string& name) {
        if (rt.rejectGlobalAssignment(obj,name.c_str())) return;
        if (!assignment && rt.initializeConstant(obj,name,v)) return;
        if (!rt.publicProperty(obj,name,v,true)) rt.setProperty(obj,name,v,true);
    });
}
void bvnrt_set_property_dyn(uint64_t obj,uint64_t key,uint64_t value) {
    rtWriteDynamic(obj,key,value,false);
}
void bvnrt_assign_property_dyn(uint64_t obj,uint64_t key,uint64_t value) {
    rtWriteDynamic(obj,key,value,true);
}
uint64_t bvnrt_get_descendants(uint64_t,uint64_t,uint64_t,int32_t);
uint64_t bvnrt_get_property(uint64_t obj, const char* name) {
    if (name && name[0]=='@') {
        const bool any=!name[1] || !strcmp(name+1,"*");
        return bvnrt_get_descendants(obj,RT().makeString(any?"*":name+1),pack(5,0),any?11:9);
    }
    return RT().invalidReceiver(obj,name) ? pack(5,0) : RT().exposeClass(RT().getProperty(obj,name?name:""));
}
uint64_t bvnrt_get_property_chain(uint64_t obj, const char* name) {
    return RT().invalidReceiver(obj,name) ? pack(5,0) : RT().readLiteral(obj,name);
}
bool rtIsDictionary(uint64_t obj) {
    return tag_of(obj)==7 && RT().objClass.isDictionary(payload(obj));
}
uint64_t bvnrt_get_property_dyn(uint64_t obj, uint64_t key) {
    if (RT().invalidReceiver(obj)) return pack(5,0);
    if (LookupProfile::enabled) {
        const auto tag=tag_of(obj);
        LookupProfile::mark(9,tag==7 ? RT().objClass[payload(obj)].c_str() : tag==9 ? "Array" : "other");
        LookupProfile::mark(10,tag_of(key)==6?RT().strValue(key).c_str():"<other>");
    }
    // Avoid an integer -> double -> size_t round trip for dense reads.
    // Negative int keys, holes (including prototype hits), and sparse
    // indices still go through the normal Array / Vector logic below.
    if (tag_of(obj)==9 && unsigned(tag_of(key)-1)<2) {
        const auto& items=RT().arrays[payload(obj)];
        auto i=uint32_t(payload(key));
        if (i<0x80000000u && i<items.size() && items[i]!=Runtime::arrayHole()) return items[i];
    }
    if (tag_of(key)==7 && !rtIsDictionary(obj)) {
        key=RT().scriptStringAtom(key);
        if (RT().hasThrown) return pack(5,0);
    }
    if (tag_of(obj)==8) return RT().functionRead(obj,RT().toStringSlow(key),true);
    if (tag_of(key)==6) {
        const auto& name=RT().strValue(key);
        uint64_t value=0;
        if (RT().objectReference(obj,name,value)) return value;
    }
    if (tag_of(obj)<=3 || tag_of(obj)==6) return RT().primitiveProperty(obj,RT().strValue(key));
    if (tag_of(obj)==10) return RT().getProperty(obj,RT().toStringSlow(key));
    if (tag_of(obj) != 7 && tag_of(obj) != 9) return pack(5, 0);
    if (tag_of(obj)==9) {
        if (tag_of(key)<=2) {
            const auto& items=RT().arrays[payload(obj)];
            double i=RT().asNumber(key);
            if (i>=0 && i<items.size() && double(size_t(i))==i && items[size_t(i)]!=Runtime::arrayHole())
                return items[size_t(i)];
            if (RT().vectorData[payload(obj)].type) return RT().vectorError(1125);
            if (i>=0 && i<4294967295.0 && double(size_t(i))==i) return RT().indexedValue(payload(obj),size_t(i));
        }
        return RT().getProperty(obj,RT().toStringSlow(key));
    }
    if (rtIsDictionary(obj)) return RT().readDictionary(payload(obj),key);
    if (RT().objClassAtom[payload(obj)]) {
        auto& rt=RT();
        return rt.withPropertyName(key,[&](const std::string& name) {
            uint64_t value=pack(5,0);
            if (rt.hasThrown) return value;
            if (!debugEnabled && tag_of(key)==6 && name.size()==std::strlen(name.c_str())) {
                auto op=rt.accessFor(obj,name.c_str());
                if (op && op->publicRead &&
                    rt.readSite(obj,name.c_str(),value,false,false,nullptr,op)==Runtime::Found)
                    return rt.exposeClass(value);
            }
            if (!rt.publicProperty(obj,name,value,false) &&
                (debugEnabled || rt.readSite(obj,name.c_str(),value)!=Runtime::Found))
                value=rt.getProperty(obj,name);
            return rt.exposeClass(value);
        });
    }
    if ((tag_of(key)==1 || tag_of(key)==2) && payload(key)<256)
        return RT().readIndex(obj,unsigned(payload(key)));
    if (tag_of(key) == 6) {
        const auto& name=RT().strValue(key);
        uint64_t res = RT().getProperty(obj, name);
        if (debugEnabled && RT().strValue(key) == "common_ui")
            fprintf(stderr, "[rt] dyn common_ui objcls=%s res tag=%d sid=%d%c", RT().objClass[payload(obj)].c_str(), tag_of(res), RT().slotIdFor(payload(obj), "common_ui"), 10);
        if (debugEnabled && RT().strValue(key) == "name")
            fprintf(stderr, "[rt] dyn name objcls=%s res tag=%d%c", RT().objClass[payload(obj)].c_str(), tag_of(res), 10);
        if (tag_of(res) == 5 && debugEnabled)
            fprintf(stderr, "[rt] get_property_dyn undefined: objCls=%s key=[%s]%c", RT().objClass[payload(obj)].c_str(), RT().strValue(key).c_str(), 10);
        if (debugEnabled && RT().strValue(key) == "name")
            fprintf(stderr, "[rt] get_property_dyn name on cls=%s -> tag=%d val=[%s]%c", RT().objClass[payload(obj)].c_str(), tag_of(res), RT().toStringSlow(res).c_str(), 10);
        return RT().exposeClass(res);
    }
    // 数字键：数组/对象按 toString 进行属性访问（arr[i] / obj[0]）
    std::string k2 = RT().toStringSlow(key);
    return RT().getProperty(obj, k2);
}
uint64_t bvnrt_find_prop_holder(int32_t cnt, const char* name, uint64_t* scope, int32_t isStrict) {
    return RT().readScope(scope,cnt,name,true,isStrict);
}
// AVM2 方法作用域链包含声明类的类对象（静态 slot 通过 findproperty 名称查找）：由方法序言压入 scope[0]
uint64_t bvnrt_class_scope(const char* qname) {
    if (!qname || !*qname) return pack(5, 0);
    uint64_t c = RT().exposeClass(RT().cachedClass(qname));
    return c ? c : pack(5, 0);
}
void bvnrt_bind_slot_name(uint64_t obj, const char* name, int32_t slotId) {
    if (tag_of(obj) == 7 || tag_of(obj) == 10) RT().slotNames[payload(obj)][name ? name : ""] = slotId;
}
uint64_t bvnrt_make_function(const char* name, void* fn, int64_t ident) {
    (void)ident;
    Runtime::Func f; f.kind = 1; f.aotAddr = (uint64_t)(uintptr_t)fn; f.name=RT().functionName(name ? name : "");
    RT().signature(f);
    RT().funcs.push_back(std::move(f));
    return pack(8, RT().funcs.size() - 1);
}
uint64_t bvnrt_make_method(uint64_t obj, const char* name, void* fn, int64_t ident) {
    uint64_t fa = bvnrt_make_function(name, fn, ident);
    if (tag_of(obj) == 7) RT().methods[payload(obj)][name ? name : ""] = fa;
    return fa;
}
uint64_t bvnrt_bind_method(uint64_t obj, const char* name) {
    return RT().getProperty(obj, name ? name : "");
}
void bvnrt_debug_set_method(uint64_t obj, const char* name, uint64_t fa) {
    if (tag_of(obj) == 7) RT().methods[payload(obj)][name ? name : ""] = fa;
}
uint64_t bvnrt_call_function(uint64_t fn, uint64_t self, int32_t argc, uint64_t* argv) {
    if (RT().hasThrown) return pack(5,0);
    if (tag_of(fn)!=8 && tag_of(fn)!=10) {
        if (!RT().hasThrown) as3rt_raise_error("TypeError","Error #1006: Value is not a function.");
        return pack(5,0);
    }
    return RT().callFunction(fn, self, argc, argv);
}
static uint64_t traceMethod(uint64_t obj,const char* name,int32_t argc,uint64_t* argv) {
    if (name && std::string_view(name) == "goStage")
        fprintf(stderr, "[rt] call_method goStage self=%llx tag=%d cls=%s argc=%d%c", (unsigned long long)obj, tag_of(obj), tag_of(obj) == 7 || tag_of(obj) == 10 ? RT().objClass[payload(obj)].c_str() : "?", argc, 10);
    if (name && std::string_view(name) == "getFighter")
        fprintf(stderr, "[rt] call_method getFighter self cls=%s argc=%d arg0=[%s]%c", tag_of(obj) == 7 || tag_of(obj) == 10 ? RT().objClass[payload(obj)].c_str() : "?", argc, argc ? RT().toStringSlow(argv[0]).c_str() : "", 10);
    uint64_t r = RT().invokeSite(obj,name,argc,argv);
    if (name && std::string_view(name) == "getFighter")
        fprintf(stderr, "[rt] call_method getFighter -> tag=%d cls=%s%c", tag_of(r), tag_of(r) == 7 ? RT().objClass[payload(r)].c_str() : "?", 10);
    return r;
}
uint64_t bvnrt_call_method(uint64_t obj, const char* name, int32_t argc, uint64_t* argv) {
    if (RT().invalidReceiver(obj,name)) return pack(5,0);
    if (debugEnabled) return traceMethod(obj,name,argc,argv);
    if (argc==1 && tag_of(argv[0])<=3 && tag_of(obj)==7) {
        // Arguments may have changed the binding since findpropstrict.
        // Confirm the actual global ClassClosure before skipping dispatch.
        int kind=Runtime::numericCast(name);
        if (kind && bvnrt_numeric_builtin(obj,kind)) {
            ListenerProbe::reject("numeric cast");
            LookupProfile::mark(5,name);
            if (kind==3) return from_double(RT().asNumber(argv[0]));
            return pack(kind,uint32_t(RT().asInt(argv[0])));
        }
    }
    return RT().invokeLiteral(obj,name,argc,argv);
}
// §八 #3/#4：按 class atom 继承链初始化实例（方法/访问器/槽布局/默认值），同名类互不串扰。
static uint64_t rtInitInstanceFromClassAtom(uint64_t clsAtom, const std::string& nameForObj) {
    uint64_t h = payload(clsAtom);
    // ClassNames stores stable interned strings. New instances can reuse
    // them directly even when the object handle pages grow.
    const auto& cname=RT().objClass[h];
    uint64_t obj=cname.empty() ? RT().newObject(nameForObj.empty() ? "Object" : nameForObj)
                               : RT().newObject(cname);
    RT().initInstance(obj,clsAtom);
    return obj;
}
uint64_t bvnrt_construct(uint64_t base, const char* cls, int32_t argc, uint64_t* argv) {
    if (RT().invalidReceiver(base,cls)) return pack(5,0);
    cls=RT().selectMember(base,cls);
    Runtime::ScopedName key(RT().names,cls?cls:"Object");
    const auto& nm=key.value;
    // constructprop also handles new this._mc() where _mc is a Class-valued
    // slot. Preserve the actual class atom and its ApplicationDomain.
    uint64_t clsAtom = 0;
    if (tag_of(base)==8 || tag_of(base)==9) {
        auto value=RT().getProperty(base,nm);
        if (RT().hasThrown) return pack(5,0);
        if (tag_of(value)==8) return RT().constructClosure(value,argc,argv);
        if (tag_of(value)==10) clsAtom=value;
    } else if (tag_of(base) == 7 || tag_of(base) == 10) {
        auto& rt=RT();
        auto h=payload(base);
        // The global holder is usually a plain table of exported classes.
        // Check the current field on every construction: argument evaluation
        // can change it after findpropstrict. All nontrivial holders still
        // go through normal getter, namespace and slot resolution.
        uint64_t value=0;
        if (!rt.domains.empty() && rt.dom(rt.curDomain()).globalAtom==base &&
            !nm.empty() && nm[0]!='@' && !rt.objClassAtom[h] && !rt.native[h].fn &&
            rt.methods[h].empty() && !rt.getterFor(base,nm)) {
            auto field=rt.findField(base,nm);
            if (field!=rt.objects[h].end()) value=field->second;
        }
        if (!value) value=rt.getProperty(base,nm);
        if (RT().hasThrown) return pack(5, 0);
        if (tag_of(value)==8) return RT().constructClosure(value,argc,argv);
        if (tag_of(value) == 10) clsAtom = value;
    }
    if (!clsAtom) clsAtom = rtClassByName(nm);
    if (RT().exposeClass(clsAtom)!=clsAtom) return pack(5,0);
    if (clsAtom==RT().methodClosureClass) return pack(4,0);
    if (clsAtom==RT().builtinArray) return RT().constructArray(argc,argv);
    if (RT().scalarConstructor(clsAtom)) return RT().callClass(clsAtom,argc,argv);
    if (!clsAtom && tag_of(base) == 7) {
        auto& m = RT().methods[payload(base)];
        auto it = m.find(nm);
        if (it == m.end()) {
            auto dot = nm.find_last_of(".:/");
            if (dot != std::string::npos) it = m.find(nm.substr(dot + 1));
        }
        if (it != m.end()) clsAtom = it->second;
    }
    if (clsAtom && (tag_of(clsAtom) == 10 || (tag_of(clsAtom) == 7 && RT().objects[payload(clsAtom)].count("ctor")))) {
        uint64_t h = payload(clsAtom);
        const auto& cname=RT().objClass[h];
        uint64_t obj = 0;
        if (g_constructHook) {
            uint64_t hooked = g_constructHook(clsAtom, argc, argv);
            if (tag_of(hooked) == 7) obj = hooked;
        }
        if (!obj) obj = (tag_of(clsAtom) == 10) ? rtInitInstanceFromClassAtom(clsAtom, nm) : RT().newObject(cname.empty()?nm:cname);
        else if (tag_of(clsAtom)==10 && RT().objClassAtom[payload(obj)]!=clsAtom) RT().initInstance(obj,clsAtom);
        auto ci2 = RT().objects[h].find("ctor");
        if (ci2 != RT().objects[h].end() && tag_of(ci2->second) == 8)
            RT().callFunction(ci2->second, obj, argc, argv);
        else {
            auto mi2 = RT().methods[h].find("ctor");
            if (mi2 != RT().methods[h].end()) RT().callFunction(mi2->second, obj, argc, argv);
        }
        return obj;
    }
    if (tag_of(clsAtom) == 8) {
        uint64_t obj = RT().newObject(nm);
        RT().callFunction(clsAtom, obj, argc, argv);
        return obj;
    }
    return RT().newObject(nm);
}
// MultinameL keys are atoms, unlike the stable C strings in an AOT data
// section. Never cache a pointer to a temporary converted string as a site.
// RTQName(L) uses URI identity. Namespace prefixes are spelling only.
// Keep this encoding in sync with compiler/avm2/member_names.py::uri_key.
uint64_t bvnrt_qualified_key(uint64_t ns,uint64_t key) {
    auto& rt=RT();
    if (tag_of(ns)==7) ns=as3rt_get_own_prop(ns,"uri");
    if (tag_of(ns)!=6) {
        as3rt_raise_error("TypeError","Error #1004: Namespace required.");
        return pack(5,0);
    }
    const auto uri=rt.strValue(ns);
    if (uri.empty() || uri=="http://adobe.com/AS3/2006/builtin") return key;
    const auto name=rt.scriptString(key);
    if (rt.hasThrown) return pack(5,0);
    static constexpr char digits[]="0123456789abcdef";
    std::string encoded="\x1fN";
    encoded.reserve(3+2*uri.size()+name.size());
    for (auto c:uri) {
        auto b=static_cast<unsigned char>(c);
        encoded+=digits[b>>4];
        encoded+=digits[b&15];
    }
    encoded+='\x1f';
    return rt.makeString(encoded+name);
}
uint64_t bvnrt_find_prop_holder_dyn(int32_t count,uint64_t key,uint64_t* scope,int32_t strict) {
    const auto name=RT().scriptString(key);
    if (RT().hasThrown) return pack(5,0);
    return RT().findPropHolder(scope,count,name,strict);
}
uint64_t bvnrt_call_method_dyn(uint64_t obj,uint64_t key,int32_t argc,uint64_t* argv) {
    if (RT().invalidReceiver(obj)) return pack(5,0);
    const auto name=RT().scriptString(key);
    if (RT().hasThrown) return pack(5,0);
    return RT().callMethod(obj,name,argc,argv,Runtime::CallOrigin::Computed);
}
uint64_t bvnrt_construct_dyn(uint64_t base,uint64_t key,int32_t argc,uint64_t* argv) {
    if (RT().invalidReceiver(base)) return pack(5,0);
    const auto name=RT().scriptString(key);
    if (RT().hasThrown) return pack(5,0);
    return bvnrt_construct(base,name.c_str(),argc,argv);
}
uint64_t bvnrt_construct_super(uint64_t self, const char* declCls, int32_t argc, uint64_t* argv) {
    if (tag_of(self) != 7 && tag_of(self) != 10) return pack(5, 0);
    // AVM2 constructsuper：总是调用“声明类”（declCls，当前执行域内解析）的超类构造器，
    // 而不是对象最派生类的超类（否则 derived ctor 的 super 调用会递归自身）。
    uint64_t curAtom = 0;
    std::string decl = declCls ? declCls : "";
    if (!decl.empty()) curAtom = RT().findClassInDomain(RT().curDomain(), decl);
    if (!curAtom) {
        curAtom=RT().objClassAtom[payload(self)];
    }
    if (!curAtom) {
        std::string cls = decl.empty() ? RT().objClass[payload(self)] : decl;
        curAtom = rtClassByName(cls);
    }
    if (!curAtom) return pack(5, 0);
    uint64_t ciAtom = RT().superAtomOf(curAtom);
    if (!ciAtom && !decl.empty()) {
        std::string key = rtClassMetaKey(decl);
        auto mi = RT().findClassMeta(key);
        if (mi != RT().classMeta.end()) {
            std::string sup = mi->second.super;
            if (!sup.empty() && sup != "Object") ciAtom = rtClassByName(sup);
        }
    }
    if (!ciAtom || ciAtom == curAtom) return pack(5, 0);
    // Methods and accessors follow the instance class, including overrides.
    auto callCtorOnChain = [&](uint64_t ca) -> uint64_t {
        auto ctorIt = RT().objects[payload(ca)].find("ctor");
        if (ctorIt != RT().objects[payload(ca)].end() && tag_of(ctorIt->second) == 8)
            return RT().callFunction(ctorIt->second, self, argc, argv);
        return pack(5, 0);
    };
    {
        uint64_t r = callCtorOnChain(ciAtom);
        auto ctorIt = RT().objects[payload(ciAtom)].find("ctor");
        if (ctorIt != RT().objects[payload(ciAtom)].end() && tag_of(ctorIt->second) == 8) return r;
    }
    uint64_t up = ciAtom;
    for (int d = 0; d < 16; d++) {
        uint64_t nxt = RT().superAtomOf(up);
        if (!nxt) break;
        up = nxt;
        auto ct = RT().objects[payload(up)].find("ctor");
        if (ct != RT().objects[payload(up)].end() && tag_of(ct->second) == 8)
            return RT().callFunction(ct->second, self, argc, argv);
    }
    return pack(5, 0);
}
// Pre-existing objects had no exception boundary after getlex. Preserve
// their ABI and only enable strict lookup where the compiler emits one.
uint64_t bvnrt_getlex(int32_t count,const char* name,uint64_t* scope,const char* fallback) {
    return RT().exposeClass(RT().readScope(scope,count,name,false,1,fallback));
}
uint64_t bvnrt_scope_lookup_or_global(int32_t cnt, const char* name, uint64_t* scope) {
    uint64_t r = RT().exposeClass(RT().readScope(scope,cnt,name,false));
    if (tag_of(r) == 5 && debugEnabled) fprintf(stderr, "[rt] getlex unresolved: %s\n", name ? name : "");
    return r;
}
uint64_t bvnrt_op_add(uint64_t a, uint64_t b) { return RT().opAdd(a, b); }
uint64_t bvnrt_op_sub(uint64_t a, uint64_t b) { return RT().opSub(a, b); }
uint64_t bvnrt_op_mul(uint64_t a, uint64_t b) { return RT().opMul(a, b); }
uint64_t bvnrt_op_div(uint64_t a, uint64_t b) { return RT().opDiv(a, b); }
uint64_t bvnrt_op_mod(uint64_t a, uint64_t b) { return RT().opMod(a, b); }
uint64_t bvnrt_op_band(uint64_t a, uint64_t b) {
    if (!RT().convertOperands(a,b)) return pack(5,0);
    return pack(1, (uint32_t)(RT().asInt(a) & RT().asInt(b)));
}
uint64_t bvnrt_op_bor(uint64_t a, uint64_t b) {
    if (!RT().convertOperands(a,b)) return pack(5,0);
    return pack(1, (uint32_t)(RT().asInt(a) | RT().asInt(b)));
}
uint64_t bvnrt_op_bxor(uint64_t a, uint64_t b) {
    if (!RT().convertOperands(a,b)) return pack(5,0);
    return pack(1, (uint32_t)(RT().asInt(a) ^ RT().asInt(b)));
}
uint64_t bvnrt_op_shl(uint64_t a, uint64_t b) {
    if (!RT().convertOperands(a,b)) return pack(5,0);
    return pack(1, uint32_t(RT().asInt(a)) << (RT().asInt(b) & 31));
}
uint64_t bvnrt_op_shr(uint64_t a, uint64_t b) {
    if (!RT().convertOperands(a,b)) return pack(5,0);
    return pack(1, uint32_t(int32_t(RT().asInt(a)) >> (RT().asInt(b) & 31)));
}
uint64_t bvnrt_op_ushr(uint64_t a, uint64_t b) {
    if (!RT().convertOperands(a,b)) return pack(5,0);
    return pack(2, (uint32_t)((uint32_t)RT().asInt(a) >> (RT().asInt(b) & 31)));
}
uint64_t bvnrt_op_not(uint64_t a) { return pack(3, RT().asBool(a) ? 0 : 1); }
uint64_t bvnrt_op_bnot(uint64_t a) { return pack(1, (uint32_t)(~RT().scriptInt(a))); }
uint64_t bvnrt_op_neg(uint64_t a) { return from_double(-RT().scriptNumber(a)); }
uint64_t bvnrt_op_equals(uint64_t a, uint64_t b) { return RT().opEquals(a, b); }
uint64_t bvnrt_op_ne(uint64_t a, uint64_t b) { return pack(3, RT().asBool(RT().opEquals(a, b)) ? 0 : 1); }
static bool rtStrictEq(uint64_t a, uint64_t b) {
    return RT().strictEquals(a,b);
}
uint64_t bvnrt_op_stricteq(uint64_t a, uint64_t b) { return pack(3, rtStrictEq(a, b) ? 1 : 0); }
uint64_t bvnrt_op_strictne(uint64_t a, uint64_t b) { return pack(3, rtStrictEq(a, b) ? 0 : 1); }
uint64_t bvnrt_op_lt(uint64_t a, uint64_t b) { return RT().compare(a,b,std::less<>{}); }
// AIR evaluates the relational conversion for > and <= right operand first.
uint64_t bvnrt_op_gt(uint64_t a, uint64_t b) { return RT().compare(b,a,std::less<>{}); }
uint64_t bvnrt_op_le(uint64_t a, uint64_t b) { return RT().compare(b,a,std::greater_equal<>{}); }
uint64_t bvnrt_op_ge(uint64_t a, uint64_t b) { return RT().compare(a,b,std::greater_equal<>{}); }

uint64_t bvnrt_hasnext2(uint64_t obj, uint64_t idxAtom) {
    if (Runtime::iterationDepth(idxAtom)) {
        RT().iterIdx=0;
        return pack(3,RT().nextPrototype(obj,idxAtom));
    }
    // Vector/Array "for each" is a hot path for collision and rendering.
    // The index is held in an AVM2 local and is independent of nested loops.
    if (tag_of(obj)==9) {
        size_t i=size_t(std::max(0,RT().iterationIndex(idxAtom)));
        RT().iterIdx=RT().nextArrayIndex(payload(obj),i);
        return pack(3,RT().iterIdx!=0 || RT().nextPrototype(obj,idxAtom));
    }
    if (rtIsDictionary(obj)) {
        auto it=RT().dictionaryKeys.find(payload(obj));
        if (it!=RT().dictionaryKeys.end()) {
            RT().iterIdx=it->second.next(size_t(RT().asInt(idxAtom)));
            return pack(3,RT().iterIdx!=0 || RT().nextPrototype(obj,idxAtom));
        }
    }
    RT().iterObj = obj;
    RT().iterKeys = RT().iterKeysOf(obj);
    if (debugEnabled) fprintf(stderr, "[rt] hasnext2 objtag=%d nkeys=%zu idx=%d%c", tag_of(obj), RT().iterKeys.size(), RT().iterationIndex(idxAtom), 10);
    int i = RT().iterationIndex(idxAtom);
    if (i < 0) i = 0;
    if ((size_t)i < RT().iterKeys.size()) {
        RT().iterIdx = (size_t)i + 1;
        return pack(3, 1);
    }
    RT().iterIdx = (size_t)i;
    return pack(3, RT().nextPrototype(obj,idxAtom));
}
uint64_t bvnrt_hasnext2_index() { return pack(1, RT().iterIdx); }
uint64_t bvnrt_nextvalue(uint64_t obj, uint64_t idxAtom) {
    if (auto depth=Runtime::iterationDepth(idxAtom)) {
        obj=RT().iterationOwner(obj,depth);
        if (!obj) return pack(5,0);
    }
    // avmplus MethodEnv::nextvalue：index 为 hasnext2 产出的 1-based 索引（index<=0 → undefined）
    int i = RT().iterationIndex(idxAtom);
    if (debugEnabled) fprintf(stderr, "[rt] nextvalue objtag=%d i=%d%c", tag_of(obj), i, 10);
    if (i <= 0) return pack(5, 0);
    if (tag_of(obj)==9) {
        auto& arr=RT().arrays[payload(obj)];
        if (size_t(i)<=arr.size()) return Runtime::arrayValue(arr[size_t(i)-1]);
        auto field=RT().namedEntryAt(payload(obj),size_t(i)-1-arr.size());
        return field?field->second:pack(5,0);
    }
    if (rtIsDictionary(obj)) {
        auto it=RT().dictionaryKeys.find(payload(obj));
        if (it!=RT().dictionaryKeys.end()) {
            auto& keys=it->second.keys;
            if (size_t(i)>keys.size() || tag_of(keys[i-1])==15) return pack(5,0);
            return as3rt_dict_get(obj,keys[i-1]);
        }
    }
    auto keys = RT().iterKeysOf(obj);
    if ((size_t)(i - 1) >= keys.size()) return pack(5, 0);
    uint64_t res = RT().getProperty(obj, keys[(size_t)(i - 1)]);
    if (debugEnabled) fprintf(stderr, "[rt] nextvalue -> key=[%s] restag=%d cls=%s%c", keys[(size_t)(i - 1)].c_str(), tag_of(res), tag_of(res) == 7 ? RT().objClass[payload(res)].c_str() : "?", 10);
    return res;
}
uint64_t bvnrt_nextname(uint64_t obj, uint64_t idxAtom) {
    if (auto depth=Runtime::iterationDepth(idxAtom)) {
        obj=RT().iterationOwner(obj,depth);
        if (!obj) return pack(5,0);
    }
    int i = RT().iterationIndex(idxAtom);
    if (i <= 0) return pack(5, 0);
    if (tag_of(obj)==9) {
        auto count=RT().arrays[payload(obj)].size();
        if (size_t(i)<=count) return pack(1,uint32_t(i-1));
        auto field=RT().namedEntryAt(payload(obj),size_t(i)-1-count);
        return field?RT().makeString(field->first):pack(5,0);
    }
    if (rtIsDictionary(obj)) {
        auto it=RT().dictionaryKeys.find(payload(obj));
        if (it!=RT().dictionaryKeys.end()) return it->second.at(size_t(i));
    }
    auto keys = RT().iterKeysOf(obj);
    if ((size_t)(i - 1) >= keys.size()) return pack(5, 0);
    const auto& name=keys[size_t(i-1)];
    if (tag_of(obj)==7) {
        const auto& cls=RT().objClass[payload(obj)];
        // E4X child indices remain strings even when they look numeric.
        if (cls=="XML" || cls=="XMLList") return RT().makeString(name);
    }
    return RT().iterationKey(name);
}
uint64_t bvnrt_set_slot(uint64_t obj, int32_t idx, uint64_t val) {
    if (RT().invalidReceiver(obj)) return pack(5,0);
    if (debugEnabled) fprintf(stderr, "[rt] set_slot objtag=%d h=%llu idx=%d valtag=%d%c", tag_of(obj), (unsigned long long)payload(obj), idx, tag_of(val), 10);
    if (tag_of(obj)==7 || tag_of(obj)==10) {
        if (idx < 0) idx = 0;
        val = RT().coerceSlot(payload(obj), idx, val,true);
        if (RT().hasThrown) return pack(5,0);
        auto& slots=RT().slotArrays.writable(payload(obj));
        if ((size_t)idx >= slots.size()) slots.resize((size_t)idx + 1, pack(5, 0));
        slots[(size_t)idx] = val;
    }
    return val;
}
uint64_t bvnrt_get_slot(uint64_t obj, int32_t idx) {
    auto& rt=RT();
    const int tag=tag_of(obj);
    if (tag!=7 && tag!=10) {
        rt.invalidReceiver(obj); // Keep #1009 / #1010 on null and undefined.
        return pack(5,0);
    }
    const auto h=payload(obj);
    const auto& table=rt.slotArrays;
    if (h>=table.size()) return pack(5,0);
    if (ListenerProbe::active && tag==7 && rt.binding[h].domain==Runtime::activationDomain)
        ListenerProbe::reject("activation slot");
    if (rt.hasThrown || idx<0) return pack(5,0);
    const auto* slots=table.find(h);
    return slots && size_t(idx)<slots->size() ? (*slots)[size_t(idx)] : pack(5,0);
}
uint64_t bvnrt_define_class(const char* qname, const char* superName, int32_t nIfaces, const char** ifaces) {
    std::string nm = qname ? qname : "";
    std::string sp = superName ? superName : "";
    std::vector<std::string> ifs;
    for (int i = 0; i < nIfaces; i++) ifs.push_back(ifaces[i] ? ifaces[i] : "");
    Runtime::ClassMeta& cm = RT().classMeta[nm];
    cm.name = nm; cm.super = sp; cm.interfaces = ifs;
    uint64_t cls = RT().newObject(nm);
    RT().classHandles.insert(payload(cls));
    uint64_t atom = pack(10, payload(cls));
    RT().registerAtomMeta(atom, nm, sp, ifs, RT().curDomain());
    RT().bindClass(RT().curDomain(), nm, atom);
    return atom;
}
void bvnrt_class_add_getter(const char* clsName, const char* name, uint64_t fnAtom) {
    uint64_t c = rtClassByName(clsName ? clsName : "");
    if (!c) return;
    ++RT().traitRevision;
    RT().getterMap[payload(c)][name ? name : ""] = fnAtom;
}
void bvnrt_class_add_setter(const char* clsName, const char* name, uint64_t fnAtom) {
    uint64_t c = rtClassByName(clsName ? clsName : "");
    if (!c) return;
    ++RT().traitRevision;
    RT().setterMap[payload(c)][name ? name : ""] = fnAtom;
}
void bvnrt_class_add_method(const char* clsName, const char* name, uint64_t fnAtom) {
    uint64_t c = rtClassByName(clsName ? clsName : "");
    if (!c) return;
    ++RT().traitRevision;
    RT().methods[payload(c)][name ? name : ""] = fnAtom;
}
void bvnrt_class_set_ctor(const char* clsName, uint64_t ctorFnAtom) {
    uint64_t c = rtClassByName(clsName ? clsName : "");
    if (!c) return;
    RT().objects[payload(c)]["ctor"] = ctorFnAtom;
}
void bvnrt_class_add_slot(const char* clsName, const char* name, int32_t slotId) {
    std::string qn = clsName ? clsName : "";
    uint64_t atom = rtClassByName(qn);
    int base = atom ? RT().slotsBaseOfAtom(atom) : RT().superSlotBase(qn);
    int absSlot = slotId + base;
    ++RT().traitRevision;
    RT().classMeta[qn].slots.emplace_back(name ? name : "", absSlot);
    if (atom) {
        Runtime::ClassAtomMeta& am = RT().atomMetaMut(pack(10, payload(atom)));
        am.slots.emplace_back(name ? name : "", absSlot);
        am.maxSlot = std::max(am.maxSlot, absSlot);
    }
}
uint64_t bvnrt_class_get(const char* qname) {
    if (const char* s = qname) {
        uint64_t c = rtClassByName(s);
        if (c) return c;
    }
    return pack(5, 0);
}
uint64_t bvnrt_new_closure(const char* fnName, int32_t scopeCount, uint64_t* scope) {
    Runtime::Func f; f.kind = 1;
    const std::string_view name=fnName ? fnName : "";
    auto& rt=RT();
    if (auto it=rt.closureSymbols.find(name);it!=rt.closureSymbols.end()) {
        f.name=it->second.name;
        f.aotAddr=it->second.addr;
    } else {
        f.name=rt.functionName(name);
        f.aotAddr=rt.aotFunc(f.label());
        if (f.aotAddr && f.name)
            rt.closureSymbols.emplace(*f.name,Runtime::ClosureSymbol{f.name,f.aotAddr});
    }
    f.domain = RT().curDomain();
    if (!f.aotAddr) {
        auto it = RT().globalProps.find("__closure_maker");
        if (it == RT().globalProps.end() || tag_of(it->second) != 8) {
            fprintf(stderr, "[as3rt] unresolved closure function: %s\n", f.label().c_str());
            return pack(5, 0);
        }
        uint64_t nameAtom = RT().makeString(fnName ? fnName : "");
        uint64_t argv[1] = {nameAtom};
        return RT().callFunction(it->second, 0, 1, argv);
    }
    RT().signature(f,true);
    if (scope && scopeCount>0) f.scopeEnv.assign(scope,scope+scopeCount);
    RT().funcs.push_back(std::move(f));
    return pack(8, RT().funcs.size() - 1);
}
uint64_t bvnrt_closure_parent_scope(uint64_t envObj, int32_t i) {
    if (tag_of(envObj)==8) {
        auto& env=RT().funcs[payload(envObj)].scopeEnv;
        return i>=0 && size_t(i)<env.size() ? env[size_t(i)] : pack(5,0);
    }
    if (tag_of(envObj) != 7) return pack(5, 0);
    auto& p = RT().objects[payload(envObj)];
    auto it = p.find(std::to_string(i));
    return it == p.end() ? pack(5, 0) : it->second;
}
int32_t bvnrt_is_not_undefined(uint64_t v) { return tag_of(v) != 5 ? 1 : 0; }
// AVM2 NEED_REST 方法（method flags 0x04）：调用时在 local[param_count+1] 放入
// argv[param_count..argc-1] 组成的真实 Array（avmplus MethodEnv::createRest）。
uint64_t bvnrt_rest_array(int32_t argc, uint64_t* argv, int32_t paramCount) {
    uint64_t arr = RT().newArray(0);
    if (argv && argc > paramCount) {
        auto& a = RT().arrays[payload(arr)];
        for (int i = paramCount; i < argc; i++) a.push_back(argv[i]);
    }
    return arr;
}
uint64_t bvnrt_apply_rest(uint64_t fn,uint64_t self,int32_t argc,uint64_t* argv,
                          int32_t params,uint64_t* rest) {
    if (tag_of(fn)==8 && tag_of(*rest)!=9) {
        if (argc<=params) return RT().callFunction(fn,self,0,nullptr);
        return RT().callFunction(fn,self,argc-params,argv+params);
    }
    // A dynamic apply implementation may save or mutate the array. Create
    // one per invocation, then preserve its identity across all later calls.
    if (tag_of(*rest)!=9) *rest=bvnrt_rest_array(argc,argv,params);
    uint64_t args[]={self,*rest};
    return RT().invokeSite(fn,"http://adobe.com/AS3/2006/builtin:apply",2,args);
}
// Class membership (is/as) and prototype membership (instanceof) differ for
// interfaces, numeric atoms and instances made with a Function constructor.
uint64_t bvnrt_instanceof(uint64_t val,uint64_t ctor) {
    auto& rt=RT();
    const auto ct=tag_of(ctor);
    if (ct!=10 && ct!=8) {
        as3rt_raise_error("TypeError","Error #1040: The right-hand side of instanceof must be a class or function.");
        return pack(5,0);
    }
    if (tag_of(val)==4) return pack(3,0);
    if (rt.invalidReceiver(val)) return pack(5,0);
    auto proto=ct==8 ? rt.functionPrototype(ctor) : rt.classPrototype(ctor);
    if (tag_of(proto)==4 || tag_of(proto)==5) return pack(3,0);
    // A function's instances keep the prototype they captured at creation.
    // The function itself may now have a different prototype.
    while (auto parent=rt.delegateOf(val)) {
        if (parent==proto) return pack(3,1);
        val=parent;
    }
    auto cls=rt.iterationClass(val);
    for (unsigned i=0;cls && i<64;++i,cls=rt.iterationSuper(cls)) {
        auto it=rt.prototypes.find(cls);
        if (it!=rt.prototypes.end() && it->second==proto) return pack(3,1);
    }
    return pack(3,0);
}

uint64_t bvnrt_convert_object(uint64_t val) {
    return RT().invalidReceiver(val) ? pack(5,0) : val;
}

// A static type instruction resolves its operand in the method's domain,
// independently of local scope values or an object's dynamic properties.
uint64_t bvnrt_type_operation(uint64_t val,const char* name,int32_t mode) {
    auto& rt=RT();
    if (rt.hasThrown) return pack(5,0);
    const auto tag=tag_of(val);
    if (tag==4 || tag==5) return mode==1 ? pack(3,0) : pack(4,0);
    auto cls=rt.operandType(name);
    if (tag_of(cls)!=10) {
        as3rt_raise_error("VerifyError",std::string("Error #1014: Class could not be found: ")+name);
        return pack(5,0);
    }
    // Most verified geometry and input objects already carry the exact
    // requested class. Compare handles to respect application domains.
    const bool matches=(tag==7 && rt.objClassAtom[payload(val)]==cls) || rt.isType(val,cls);
    if (mode==1) return pack(3,matches);
    if (matches) return val;
    if (mode==2) return pack(4,0);
    if (rt.callTrace) fprintf(stderr,"[coerce] tag=%d class=%s target=%s\n",int(tag),
        (tag==7 || tag==10) ? rt.objClass[payload(val)].c_str() : "-",name);
    as3rt_raise_error("TypeError",std::string("Error #1034: Cannot convert value to ")+name);
    return pack(5,0);
}

uint64_t bvnrt_op_astype(uint64_t val, uint64_t typev) {
    return RT().isType(val, typev) ? val : pack(4, 0);
}
uint64_t bvnrt_get_property_dxns(uint64_t obj,const char* name,uint64_t key,uint64_t ns) {
    if (RT().invalidReceiver(obj)) return pack(5,0);
    if (tag_of(obj)==7 && tag_of(ns)==6 && !RT().strValue(ns).empty() &&
        (name || tag_of(key)==6) && (RT().objClass[payload(obj)]=="XML" || RT().objClass[payload(obj)]=="XMLList")) {
        const std::string field=name ? name : RT().strValue(key);
        size_t index=0;
        if (!field.empty() && field.front()!='@' && !Runtime::arrayIndex(field,index)) {
            // For an unqualified multiname AIR searches both the public
            // namespace and the current default, preserving document order.
            const auto uri=RT().strValue(ns);
            const auto children=RT().callMethod(obj,"children",0,nullptr);
            if (RT().hasThrown) return pack(5,0);
            const auto length=as3rt_get_own_prop(children,"length");
            const size_t count=tag_of(length)==1 && tag_of(children)==7
                ? std::min<size_t>(payload(length),RT().objects[payload(children)].size()) : 0;
            uint64_t list=0;
            size_t added=0;
            for (size_t i=0; i<count; ++i) {
                auto child=as3rt_get_own_prop(children,std::to_string(i));
                auto tag=as3rt_get_own_prop(child,"tag");
                if (tag_of(tag)!=6) continue;
                const auto& qname=RT().strValue(tag);
                if (qname.substr(qname.rfind(':')+1)!=field) continue;
                auto childUri=as3rt_get_own_prop(child,"__uri");
                if (tag_of(childUri)==6 && RT().strValue(childUri)!=uri) continue;
                if (!list) list=RT().newObject("XMLList");
                RT().objects[payload(list)].set(std::to_string(added++),child);
            }
            if (list) {
                RT().objects[payload(list)].set("length",pack(1,uint32_t(added)));
                return list;
            }
        }
    }
    return name ? RT().readChain(obj,name) : bvnrt_get_property_dyn(obj,key);
}
#include "as3rt_xml.inl"
#include "as3rt_memory.inl"

uint64_t bvnrt_check_filter(uint64_t value) {
    if (RT().invalidReceiver(value)) return pack(5,0); // #1009 / #1010
    if (tag_of(value)==7) {
        const auto& cls=RT().objClass[payload(value)];
        if (cls=="XML" || cls=="XMLList") return value;
    }
    as3rt_raise_error("TypeError","Error #1123: Filter operator not supported on this type.");
    return pack(5,0);
}
uint64_t bvnrt_op_istype(uint64_t val, uint64_t typev) {
    return pack(3, RT().isType(val, typev) ? 1 : 0);
}
uint64_t bvnrt_construct_call(uint64_t fnv, int32_t argc, uint64_t* argv) {
    if (RT().hasThrown) return pack(5,0);
    if (RT().exposeClass(fnv)!=fnv) return pack(5,0);
    if (fnv==RT().methodClosureClass) return pack(4,0);
    if (fnv==RT().builtinArray) return RT().constructArray(argc,argv);
    if (RT().scalarConstructor(fnv)) return RT().callClass(fnv,argc,argv);
    if (debugEnabled) fprintf(stderr, "[rt] construct_call fnv tag=%d cls=%s argc=%d%c", tag_of(fnv), tag_of(fnv) == 10 || tag_of(fnv) == 7 ? RT().objClass[payload(fnv)].c_str() : "?", argc, 10);
    if (auto* type=RT().vectorType(fnv)) return RT().constructVector(*type,argc,argv);
    if (tag_of(fnv)==10 || (tag_of(fnv)==7 && RT().classHandles.count(payload(fnv)))) {
        uint64_t h = payload(fnv);
        std::string cname = RT().objClass[h];
        uint64_t obj = 0;
        if (g_constructHook) {
            uint64_t hooked = g_constructHook(fnv, argc, argv);
            if (tag_of(hooked) == 7) obj = hooked;
        }
        if (!obj) obj = (tag_of(fnv) == 10) ? rtInitInstanceFromClassAtom(fnv, cname) : RT().newObject(cname);
        else if (tag_of(fnv)==10 && RT().objClassAtom[payload(obj)]!=fnv) RT().initInstance(obj,fnv);
        auto ci = RT().objects[h].find("ctor");
        if (debugEnabled)
            fprintf(stderr, "[rt] construct_call class=%s h=%llu hasCtor=%d clsAtomTag=%d\n", cname.c_str(), (unsigned long long)h,
                    ci != RT().objects[h].end() && tag_of(ci->second) == 8, tag_of(fnv));
        if (ci != RT().objects[h].end() && tag_of(ci->second) == 8) {
            RT().callFunction(ci->second, obj, argc, argv);
            if (debugEnabled && cname.find("swf$") != std::string::npos)
                fprintf(stderr, "[rt] after swf ctor cls=%s exc=%d\n", cname.c_str(), (int)RT().hasThrown);
        }
        return obj;
    }
    if (tag_of(fnv)==8) return RT().constructClosure(fnv,argc,argv);
    as3rt_raise_error("TypeError","Error #1007: Instantiation attempted on a non-constructor.");
    return pack(5,0);
}
// 找声明类的 class atom（优先对象自身 class atom；若与 declCls 不符则按 declCls 在对象所属域解析）
static uint64_t rtDeclaringAtomOf(uint64_t obj, const char* declCls) {
    std::string want = declCls ? declCls : "";
    uint64_t oa=payload(obj)<RT().objClassAtom.size()?RT().objClassAtom[payload(obj)]:0;
    if (want.empty()) return oa;
    // 先在当前执行域解析声明类（同名类跨域独立；父类方法 callsuper 时不得误用派生类）
    {
        uint64_t here = RT().findClassInDomain(RT().curDomain(), want);
        if (here) return here;
    }
    auto sameName = [&](uint64_t a) {
        const Runtime::ClassAtomMeta* m = RT().atomMeta(a);
        if (m && (m->name == want || runtimeTailName(m->name) == runtimeTailName(want))) return true;
        return RT().objClass[payload(a)] == want || runtimeTailName(RT().objClass[payload(a)]) == runtimeTailName(want);
    };
    if (oa && sameName(oa)) return oa;
    // 从对象 class atom 向上找同名声明类（declCls 为父类方法声明的场景）
    for (uint64_t a = oa; a; ) {
        if (sameName(a)) return a;
        a = RT().superAtomOf(a);
    }
    // 对象无 atom 元数据：按名字（当前域）解析
    uint64_t fallback = rtClassByName(want);
    return fallback ? fallback : oa;
}
// Resolve in the hierarchy of the declaring class. Re-entering the
// receiver's virtual dispatch here would call the most-derived override.
static Runtime::PublicMember rtSuperMember(uint64_t obj,const char* declCls,const std::string& name) {
    auto& rt=RT();
    Runtime::PublicMember result;
    const auto decl=rtDeclaringAtomOf(obj,declCls);
    const auto tail=runtimeTailName(name);
    auto cls=rt.superAtomOf(decl);
    for (int depth=0;cls && depth<64;++depth,cls=rt.superAtomOf(cls)) {
        auto id=payload(cls);
        auto own=rt.instanceFunctions(id,name);
        if (!own.method && !own.getter && !own.setter && tail!=name)
            own=rt.instanceFunctions(id,tail);
        if (own.method && !result.present()) {
            result.method=own.method;
            return result;
        }
        if (!result.getter) result.getter=own.getter;
        if (!result.setter) result.setter=own.setter;
        if (result.getter && result.setter) break;
        if (result.present()) continue;
        if (auto meta=rt.atomMeta(cls)) {
            for (const auto& [key,slot]:meta->slots) if (key==name || key==tail) {
                result.slot=slot;
                result.constant=std::find(meta->constants.begin(),meta->constants.end(),key)!=meta->constants.end();
                return result;
            }
        }
        auto property=rt.objects[id].find(name);
        if (property!=rt.objects[id].end() && tag_of(property->second)==8) {
            result.method=property->second;
            return result;
        }
    }
    return result;
}
static uint64_t rtReadSuper(uint64_t obj,const std::string& key,const Runtime::PublicMember& member) {
    if (member.method) return RT().bindMethod(obj,member.method);
    if (member.getter) return RT().callFunction(member.getter,obj,0,nullptr);
    if (member.slot>=0) return bvnrt_get_slot(obj,member.slot);
    if (member.setter) {
        as3rt_raise_error("ReferenceError","Error #1077: Illegal read of write-only property "+key+".");
        return pack(5,0);
    }
    // Native display fields live on each receiver. A virtual property
    // lookup here would call the overriding getter again (super.stage).
    if (tag_of(obj)==7) {
        auto binding=RT().native[payload(obj)];
        uint64_t value=as3rt_undefined();
        if (binding.read(key,value)) return value;
    }
    return RT().getProperty(obj,key);
}
uint64_t bvnrt_call_super(uint64_t obj, const char* declCls, const char* name, int32_t argc, uint64_t* argv) {
    name=RT().selectMember(obj,name);
    std::string key=name?name:"";
    auto member=rtSuperMember(obj,declCls,key);
    if (member.method) return RT().callFunction(member.method,obj,argc,argv);
    if (!member.present()) return RT().callMethod(obj,key,argc,argv);
    auto fn=rtReadSuper(obj,key,member);
    return RT().invokeMemberValue(fn,obj,key,argc,argv);
}
uint64_t bvnrt_get_super(uint64_t obj, const char* declCls, const char* name) {
    name=RT().selectMember(obj,name);
    std::string key=name?name:"";
    return rtReadSuper(obj,key,rtSuperMember(obj,declCls,key));
}
void bvnrt_set_super(uint64_t obj, const char* declCls, const char* name, uint64_t val) {
    name=RT().selectMember(obj,name);
    std::string key=name?name:"";
    auto member=rtSuperMember(obj,declCls,key);
    if (member.setter) RT().callFunction(member.setter,obj,1,&val);
    else if (member.constant || member.getter)
        as3rt_raise_error("ReferenceError","Error #1074: Illegal write to read-only property "+key+".");
    else if (member.method)
        as3rt_raise_error("ReferenceError","Error #1037: Cannot assign to a method "+key+".");
    else if (member.slot>=0) bvnrt_set_slot(obj,member.slot,val);
    else {
        if (tag_of(obj)==7) {
            auto binding=RT().native[payload(obj)];
            if (binding.fn && binding.fn(binding.context,key,val,true)) return;
        }
        RT().setProperty(obj,key,val);
    }
}
uint64_t bvnrt_get_super_dyn(uint64_t obj,const char* cls,uint64_t key) {
    const auto name=RT().scriptString(key);
    return RT().hasThrown ? pack(5,0) : bvnrt_get_super(obj,cls,name.c_str());
}
void bvnrt_set_super_dyn(uint64_t obj,const char* cls,uint64_t key,uint64_t val) {
    const auto name=RT().scriptString(key);
    if (!RT().hasThrown) bvnrt_set_super(obj,cls,name.c_str(),val);
}
uint64_t bvnrt_call_super_dyn(uint64_t obj,const char* cls,uint64_t key,int32_t argc,uint64_t* argv) {
    const auto name=RT().scriptString(key);
    return RT().hasThrown ? pack(5,0) : bvnrt_call_super(obj,cls,name.c_str(),argc,argv);
}
uint64_t bvnrt_applytype(uint64_t f, int32_t argc, uint64_t* argv) {
    if (f==RT().domains[0].classes.at("Vector") && argc==1)
        return RT().vectorClass(argv[0]);
    return f;
}
uint64_t bvnrt_exception_take() { uint64_t v = RT().thrownValue; RT().thrownValue = 0; RT().hasThrown = false; return v; }
int32_t bvnrt_exception_pending() { return RT().hasThrown ? 1 : 0; }
uint64_t bvnrt_del_property(uint64_t obj, const char* name) {
    name=RT().selectMember(obj,name);
    if (RT().invalidReceiver(obj)) return pack(5,0);
    if (name && Runtime::objectTrait(name)) return pack(3,0);
    if (tag_of(obj)==8) return RT().deleteFunctionField(obj,name?name:"");
    if (tag_of(obj)==10) return RT().deleteClassField(obj,name?name:"");
    if (tag_of(obj)==9) return RT().deleteArrayField(payload(obj),name?name:"");
    if (rtIsDictionary(obj)) RT().eraseDictionary(payload(obj),Runtime::dictionaryField(name?name:""));
    else if (tag_of(obj)==7) return RT().deleteInstanceField(obj,name?name:"");
    return pack(3, 1);
}
struct LateScopeGuard {
    const char* previous=RT().lateNames;
    uint64_t caller=RT().lateCaller;
    explicit LateScopeGuard(const char* names) { RT().lateNames=names; RT().lateCaller=RT().activeAot; }
    ~LateScopeGuard() { RT().lateNames=previous; RT().lateCaller=caller; }
};
uint64_t bvnrt_get_scoped(uint64_t obj,uint64_t key,const char* names) {
    LateScopeGuard guard(names);
    return bvnrt_get_property_dyn(obj,key);
}
void bvnrt_set_scoped(uint64_t obj,uint64_t key,uint64_t value,const char* names,int32_t init) {
    LateScopeGuard guard(names);
    if (init) bvnrt_set_property_dyn(obj,key,value);
    else bvnrt_assign_property_dyn(obj,key,value);
}
uint64_t bvnrt_del_property_dyn(uint64_t obj, uint64_t key) {
    if (RT().invalidReceiver(obj)) return pack(5,0);
    if (tag_of(key)==7 && !rtIsDictionary(obj)) {
        key=RT().scriptStringAtom(key);
        if (RT().hasThrown) return pack(5,0);
    }
    if (tag_of(obj)<=3 || tag_of(obj)==6) {
        as3rt_raise_error("ReferenceError","Error #1120: Cannot delete a property from a primitive.");
        return pack(5,0);
    }
    if (tag_of(key)==6 && Runtime::objectTrait(RT().strValue(key))) return pack(3,0);
    if (tag_of(obj)==8) return RT().deleteFunctionField(obj,RT().toStringSlow(key));
    if (tag_of(obj)==10) return RT().deleteClassField(obj,RT().toStringSlow(key));
    if (tag_of(obj)==9) return RT().deleteArrayField(payload(obj),RT().toStringSlow(key));
    if (rtIsDictionary(obj)) RT().eraseDictionary(payload(obj),RT().dictionaryName(key));
    else if (tag_of(obj)==7) return RT().deleteInstanceField(obj,RT().toStringSlow(key),true);
    return pack(3, 1);
}
uint64_t bvnrt_typeof(uint64_t v) {
    if (RT().xmlKind(v)!=Runtime::XmlKind::Other) return RT().makeString("xml");
    const char* t = "object";
    switch (tag_of(v)) {
        case 0: case 1: case 2: t = "number"; break;
        case 3: t = "boolean"; break;
        case 6: t = "string"; break;
        case 8: t = "function"; break;
        case 5: t = "undefined"; break;
        default: t = "object"; break;
    }
    return RT().makeString(t);
}
uint64_t bvnrt_op_in(uint64_t key, uint64_t obj) {
    if (rtIsDictionary(obj)) {
        if (RT().objects[payload(obj)].count(RT().dictionaryName(key))) return pack(3,1);
        // After an identity miss AIR checks inherited names. An own string
        // with the same spelling remains independent of this object key.
        if (tag_of(key)>=6) {
            const auto name=RT().scriptString(key);
            if (RT().hasThrown) return pack(5,0);
            uint64_t inherited=0;
            return pack(3,Runtime::objectOperation(name) || RT().readPrototype(obj,name,inherited));
        }
        return pack(3,0);
    }
    if (tag_of(obj)>=7 && tag_of(obj)<=10) {
        const auto name=RT().scriptString(key);
        if (RT().hasThrown) return pack(5,0);
        if (tag_of(key)<=2) {
            double n=RT().asNumber(key);
            if (!std::signbit(n) && n<268435456. && n==std::trunc(n))
                return pack(3,as3rt_has_own_prop(obj,name));
        }
        if (tag_of(obj)==8) return pack(3,RT().functionHas(obj,name));
        uint64_t inherited=0;
        return pack(3,as3rt_has_own_prop(obj,name) || Runtime::objectOperation(name) ||
                      RT().readPrototype(obj,name,inherited,true));
    }
    if (tag_of(obj)<=3 || tag_of(obj)==6) {
        const auto name=RT().scriptString(key);
        if (RT().hasThrown) return pack(5,0);
        return pack(3,Runtime::primitiveMember(tag_of(obj),name)!=Runtime::PrimitiveMember::Missing);
    }
    return pack(3,tag_of(key)==6 && Runtime::objectOperation(RT().strValue(key)));
}
uint64_t bvnrt_op_in_integer(uint64_t key,uint64_t obj) {
    // Unlike a Number or a boxed value the specialized int/uint path tests
    // own indices even when the integer cannot fit into an immediate Atom.
    if (tag_of(key)<=2 && tag_of(obj)>=7 && tag_of(obj)<=10 && !rtIsDictionary(obj))
        return pack(3,as3rt_has_own_prop(obj,RT().scriptString(key)));
    return bvnrt_op_in(key,obj);
}
uint64_t bvnrt_throw(uint64_t v) { RT().thrownValue = v; RT().hasThrown = true; return v; }

uint64_t bvnrt_hasnext(uint64_t obj, uint64_t idxAtom) {
    // hasnext returns the next enumeration index. Only hasnext2 is Boolean.
    auto& rt=RT();
    int i=int32_t(rt.scriptInt(idxAtom));
    if (rt.hasThrown || i<0) return bvnrt_push_int(0);
    if (tag_of(obj)==9) return bvnrt_push_int(int32_t(rt.nextArrayIndex(payload(obj),size_t(i))));
    if (rtIsDictionary(obj)) {
        auto it=rt.dictionaryKeys.find(payload(obj));
        if (it!=rt.dictionaryKeys.end()) return bvnrt_push_int(int32_t(it->second.next(size_t(i))));
    }
    return bvnrt_push_int(size_t(i)<rt.iterKeysOf(obj).size() ? int32_t(uint32_t(i)+1) : 0);
}

} // extern "C"


// ---- 导出表 ---------------------------------------------------------------
// When profiling the VM, instrument the import table as it is linked. Normal
// execution still calls each function directly, with no extra timing branch.
template<auto fn> struct ProfiledImport;
template<typename R,typename... A,R(*fn)(A...)>
struct ProfiledImport<fn> {
    inline static std::string name;
    static R invoke(A... a) {
        CallProfile sample(name);
        return fn(a...);
    }
    static R barrier(A... a) {
        ListenerProbe::reject(name.c_str());
        return fn(a...);
    }
};
void Runtime::initExports() {
    bool profile=std::getenv("BVN_VM_PROFILE")!=nullptr;
    ListenerProbe::enabled=!profile && !debugEnabled && !std::getenv("BVN_NO_OBSERVER_REUSE");
    ListenerProbe::trace=std::getenv("BVN_OBSERVER_TRACE")!=nullptr;
    ListenerProbe::active=false;
    ListenerProbe::diagnostics=0;
    // Imports are barriers by default. Only non-mutating operations and
    // operations whose dynamic targets are checked can appear as READ.
#define REGISTER_IMPORT(fn, address) do { ProfiledImport<&fn>::name=#fn; \
    rtSymbols[#fn]=(uint64_t)(uintptr_t)(profile?&ProfiledImport<&fn>::invoke:(address)); } while (false)
#define REG(fn) REGISTER_IMPORT(fn,&ProfiledImport<&fn>::barrier)
#define READ(fn) REGISTER_IMPORT(fn,&fn)
    REG(bvnrt_memory_op); REG(bvnrt_extended_conversion); REG(bvnrt_float4);
    REG(bvnrt_call_static); READ(bvnrt_outer_scope);
    READ(bvnrt_push_int); READ(bvnrt_push_uint); READ(bvnrt_push_double); READ(bvnrt_push_string); READ(bvnrt_push_string_bytes);
    READ(bvnrt_push_true); READ(bvnrt_push_false); READ(bvnrt_push_null); READ(bvnrt_push_undefined); READ(bvnrt_push_nan);
    READ(bvnrt_to_bool); READ(bvnrt_to_int); READ(bvnrt_to_i32); READ(bvnrt_to_number);
    READ(bvnrt_convert_bool); READ(bvnrt_convert_int); READ(bvnrt_convert_double); READ(bvnrt_convert_string);
    REG(bvnrt_new_object); REG(bvnrt_new_array); REG(bvnrt_array_set); READ(bvnrt_array_get);
    REG(bvnrt_new_typed_activation); REG(bvnrt_new_activation); REG(bvnrt_apply_rest); REG(bvnrt_query_frame_label);
    READ(bvnrt_get_global); READ(bvnrt_get_global_property); READ(bvnrt_numeric_builtin);
    REG(bvnrt_register_class); REG(bvnrt_register_class_indexed); READ(bvnrt_get_class);
    REG(bvnrt_set_property); REG(bvnrt_assign_property); REG(bvnrt_set_property_dyn); REG(bvnrt_assign_property_dyn); READ(bvnrt_get_scoped); REG(bvnrt_set_scoped); READ(bvnrt_get_property); READ(bvnrt_get_property_dyn);
    REG(bvnrt_get_property_dxns);
    REG(bvnrt_get_descendants);
    READ(bvnrt_get_property_chain); READ(bvnrt_find_prop_holder); READ(bvnrt_class_scope); REG(bvnrt_bind_slot_name);
    REG(bvnrt_make_function); REG(bvnrt_make_method); REG(bvnrt_bind_method); REG(bvnrt_debug_set_method);
    READ(bvnrt_call_function); READ(bvnrt_call_method); REG(bvnrt_construct); REG(bvnrt_construct_super);
    REG(bvnrt_find_prop_holder_dyn); REG(bvnrt_call_method_dyn); REG(bvnrt_construct_dyn);
    REG(bvnrt_qualified_key);
    REG(bvnrt_get_super_dyn); REG(bvnrt_set_super_dyn); REG(bvnrt_call_super_dyn);
    READ(bvnrt_scope_lookup_or_global); READ(bvnrt_getlex);
    READ(bvnrt_op_add); READ(bvnrt_op_sub); READ(bvnrt_op_mul); READ(bvnrt_op_div); READ(bvnrt_op_mod);
    READ(bvnrt_op_band); READ(bvnrt_op_bor); READ(bvnrt_op_bxor); READ(bvnrt_op_shl); READ(bvnrt_op_shr); READ(bvnrt_op_ushr);
    READ(bvnrt_op_not); READ(bvnrt_op_bnot); READ(bvnrt_op_neg);
    READ(bvnrt_op_equals); READ(bvnrt_op_ne); READ(bvnrt_op_stricteq); READ(bvnrt_op_strictne);
    READ(bvnrt_op_lt); READ(bvnrt_op_gt); READ(bvnrt_op_le); READ(bvnrt_op_ge);
    READ(bvnrt_hasnext2); READ(bvnrt_hasnext2_index); READ(bvnrt_nextvalue); READ(bvnrt_nextname); READ(bvnrt_hasnext);
    REG(bvnrt_set_slot); READ(bvnrt_get_slot); REG(bvnrt_new_closure); READ(bvnrt_op_astype); READ(bvnrt_op_istype);
    REG(bvnrt_construct_call); REG(bvnrt_applytype); REG(bvnrt_del_property); REG(bvnrt_del_property_dyn);
    REG(bvnrt_instanceof); READ(bvnrt_convert_object); READ(bvnrt_type_operation);
    READ(bvnrt_typeof); READ(bvnrt_op_in); READ(bvnrt_op_in_integer); REG(bvnrt_throw); REG(bvnrt_check_filter);
    REG(bvnrt_define_class); REG(bvnrt_class_add_method); REG(bvnrt_class_set_ctor); REG(bvnrt_class_add_slot);
    REG(bvnrt_class_add_getter); REG(bvnrt_class_add_setter);
    READ(bvnrt_class_get); REG(bvnrt_call_super); REG(bvnrt_get_super); REG(bvnrt_set_super);
    REG(bvnrt_exception_take); READ(bvnrt_exception_pending);
    rtSymbols["bvnrt_exception_flag"]=reinterpret_cast<uintptr_t>(&hasThrown);
    rtSymbols["bvnrt_to_bool_general"]=rtSymbols.at("bvnrt_to_bool");
    READ(bvnrt_closure_parent_scope); READ(bvnrt_is_not_undefined); REG(bvnrt_rest_array);
#undef READ
#undef REGISTER_IMPORT
#undef REG
}

// ---- ELF64 对象加载与重定位 -------------------------------------------------
bool Runtime::loadAotObject(const std::string& path, std::string* err) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) { if (err) *err = "cannot open " + path; return false; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    if (n<0) { fclose(f); if (err) *err="cannot determine AOT file size"; return false; }
    fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> obj((size_t)n);
    if (fread(obj.data(), 1, (size_t)n, f) != (size_t)n) { fclose(f); if (err) *err = "read failed"; return false; }
    fclose(f);
    return linkAotImage(obj,err);
}
#include "as3_aot_image.inl"

} // namespace

void as3rt_set_construct_hook(As3ConstructHook hook) { g_constructHook = hook; }

// Dictionary（对象身份键）公共 API
uint64_t as3rt_dict_get(uint64_t obj, uint64_t key) {
    if (!rtIsDictionary(obj)) return pack(5, 0);
    auto& p = RT().objects[payload(obj)];
    auto it = p.find(RT().dictionaryName(key));
    return it == p.end() ? pack(5, 0) : it->second;
}
void as3rt_dict_set(uint64_t obj, uint64_t key, uint64_t val) {
    if (!rtIsDictionary(obj)) return;
    RT().setDictionary(payload(obj),key,val);
}

// ---- 对外 API（供 Host 直接链接调用） --------------------------------------
void as3rt_startup() {
    static Runtime g;
    g_rt = &g;
    debugEnabled = getenv("BVN_RT_DBG") != nullptr;
    g.initExports();
    LookupProfile::enabled=getenv("BVN_VM_HITS")!=nullptr;
    CallProfile::enabled = getenv("BVN_AS3_PROFILE") != nullptr || getenv("BVN_VM_PROFILE") != nullptr;
    g.traceMisses = getenv("BVN_RT_MISSES") != nullptr;
    if (auto field=getenv("BVN_RT_SLOT_TRACE")) g.slotTrace=field;
    g.callTrace = getenv("BVN_CALL_TRACE") != nullptr;
    { Domain d0; d0.id = 0; d0.parent = -1; g.domains.push_back(d0); }
    g.domainStack.push_back(0);
    g.initBuiltinClasses();
}
void as3rt_finish_profile(int tick) {
    LookupProfile::finish(tick);
    if (!CallProfile::enabled) return;
    auto& m=CallProfile::calls;
    double sum=0;
    for (auto& kv:m) sum+=kv.second.ms;
    if (sum>=9 || tick%120==0) {
        std::vector<std::pair<std::string,CallProfile::Counts>> sorted(m.begin(),m.end());
        std::sort(sorted.begin(),sorted.end(),[](auto& a,auto& b){return a.second.ms>b.second.ms;});
        printf("[methods] tick=%d ms=%.2f objects=%zu arrays=%zu strings=%zu funcs=%zu",tick,sum,
               RT().objects.size(),RT().arrays.size(),RT().strings.size(),RT().funcs.size());
        for (size_t i=0;i<std::min<size_t>(20,sorted.size());++i)
            printf(" %s=%.2f/%u",sorted[i].first.c_str(),sorted[i].second.ms,sorted[i].second.calls);
        printf("\n");
    }
    m.clear();
}
bool as3rt_load_aot(const std::string& path, std::string* err) {
    return RT().loadAotObject(path, err);
}
bool as3rt_link_aot_image(const std::vector<uint8_t>& image,std::string* err) {
    return RT().linkAotImage(image,err);
}
uint64_t as3rt_aot_func(const std::string& name) { return RT().aotFunc(name); }
void as3rt_set_air_runtime(std::string_view version) {
    // Only versioned desktop applications opt in. Preserve the existing
    // unversioned test host's behavior and its native data formats.
    auto& rt=RT();
    int major=0,minor=0;
    const auto end=version.data()+version.size();
    const auto part=std::from_chars(version.data(),end,major);
    if (part.ptr!=end && *part.ptr=='.') std::from_chars(part.ptr+1,end,minor);
    rt.airMajor=major;
    rt.legacyAir=major<3 || (major==3 && minor<=4);
}
int as3rt_air_major() { return g_rt ? RT().airMajor : 0; }
bool as3rt_legacy_air() { return !g_rt || RT().legacyAir; }
void as3rt_trace_method(uint64_t address,const std::string& owner,const std::string& member,
                        bool isStatic,int kind) {
    auto& rt=RT();
    if (rt.legacyAir || !address) return;
    auto& label=rt.frameInfo[address].name;
    if (!label.empty()) return;
    label=owner;
    if (auto at=label.find(':');at!=label.npos) label.insert(at,1,':');
    if (isStatic) label+='$';
    if (!member.empty()) {
        label+='/';
        if (kind==2) label+="get ";
        if (kind==3) label+="set ";
        label+=member;
    }
    label+="()";
}
void as3rt_capture_error_frames(uint64_t error) {
    auto& rt=RT();
    if (rt.legacyAir) return;
    // The constructor fixes the AS3 stack. Name and message remain mutable
    // and are rendered at getStackTrace() time. Never expose a host address.
    std::string trace;
    for (int i=rt.callDepth-1;i>=0;--i) {
        const auto address=rt.stackAddresses[i];
        if (!address) continue;
        auto it=rt.frameInfo.find(address);
        if (it==rt.frameInfo.end()) continue;
        trace+="\n\tat ";
        trace+=it->second.name.empty() ? "Function/<anonymous>()" : it->second.name;
    }
    as3rt_set_host_data(error,"error.frames",rt.makeString(trace));
}
uint64_t as3rt_error_frames(uint64_t error) {
    auto& rt=RT();
    if (rt.legacyAir) return as3rt_null();
    // The same Error crossing a Loader boundary gives different answers
    // to SWF 17 and 18 callers, even on the same AIR 19 runtime.
    auto caller=rt.frameInfo.find(rt.activeAot);
    if (caller!=rt.frameInfo.end() && caller->second.swfVersion<18) return as3rt_null();
    auto trace=as3rt_host_data(error,"error.frames");
    return tag_of(trace)==6 ? trace : as3rt_null();
}
void as3rt_register_arities(const std::string& prefix,const std::vector<MethodArity>& methods,int swfVersion) {
    if (prefix.empty()) return;
    auto& rt=RT();
    for (size_t i=0;i<methods.size();++i) {
        auto addr=rt.aotFunc(prefix+"m"+std::to_string(i));
        if (addr) {
            rt.arities.try_emplace(addr,methods[i]);
            if (!rt.legacyAir) rt.frameInfo[addr].swfVersion=swfVersion;
        }
    }
}
uint64_t as3rt_aot_call(uint64_t fnAtom, uint64_t self, int argc, uint64_t* argv) {
    return RT().callFunction(fnAtom, self, argc, argv);
}
bool as3rt_observe_listener(uint64_t fnAtom,uint64_t self,uint64_t event) {
    auto& rt=RT();
    // A nested dispatch is itself observable in the enclosing callback.
    ListenerProbe::reject("nested dispatch");
    if (!ListenerProbe::enabled || tag_of(fnAtom)!=8 || rt.hasThrown ||
        rt.funcs[payload(fnAtom)].scopeEnv.empty()) {
        rt.callFunction(fnAtom,self,1,&event);
        return false;
    }
    struct Reset { ~Reset() { ListenerProbe::active=false; } } reset;
    ListenerProbe::active=true;
    rt.callFunction(fnAtom,self,1,&event);
    return ListenerProbe::active && !rt.hasThrown;
}
bool as3rt_same_observation(uint64_t observed,uint64_t candidate) {
    if (tag_of(observed)!=8 || tag_of(candidate)!=8) return false;
    auto& rt=RT();
    const auto& a=rt.funcs[payload(observed)];
    const auto& b=rt.funcs[payload(candidate)];
    if (a.kind!=1 || b.kind!=1 || !a.aotAddr || a.aotAddr!=b.aotAddr || a.domain!=b.domain ||
        a.scopeEnv.empty() || a.scopeEnv.size()!=b.scopeEnv.size()) return false;
    // Captured objects are compared by identity. The sole exception is an
    // activation that did not resolve any name in the observed path. Local
    // scopes use getscopeobject relative to the method's own scope base.
    auto layout=[&](uint64_t value)->const Runtime::Traits* {
        if (tag_of(value)!=7) return nullptr;
        auto h=payload(value);
        auto& binding=rt.binding[h];
        if (binding.domain!=Runtime::activationDomain || rt.objClassAtom[h] ||
            !rt.objects[h].empty() || !rt.methods[h].empty() || rt.native[h].fn ||
            rt.propHooks.count(h) || rt.slotNames.count(h)) return nullptr;
        return binding.traits;
    };
    for (size_t i=0;i<a.scopeEnv.size();++i) {
        if (a.scopeEnv[i]==b.scopeEnv[i]) continue;
        auto first=layout(a.scopeEnv[i]);
        if (!first || first!=layout(b.scopeEnv[i])) return false;
    }
    return true;
}
uint64_t as3rt_call_method(uint64_t obj, const std::string& name, const std::vector<uint64_t>& args) {
    if (RT().exposeClass(obj)!=obj) return pack(5,0);
    std::vector<uint64_t> a = args;
    return RT().callMethod(obj, name, (int)a.size(), a.empty() ? nullptr : a.data());
}
bool as3rt_class_has_trait(uint64_t cls, const std::string& name) {
    auto& rt=RT();
    for (int depth=0; depth<32 && tag_of(cls)==10; ++depth) {
        auto h=payload(cls);
        if (rt.methods[h].count(name)) return true;
        auto get=rt.getterMap.find(h),set=rt.setterMap.find(h);
        if ((get!=rt.getterMap.end() && get->second.count(name)) ||
            (set!=rt.setterMap.end() && set->second.count(name))) return true;
        if (auto meta=rt.atomMeta(cls))
            for (const auto& slot:meta->slots) if (slot.first==name) return true;
        cls=rt.superAtomOf(cls);
    }
    return false;
}
bool as3rt_has_method(uint64_t obj, const std::string& name) {
    if (tag_of(obj) != 7) return false;
    return RT().methods[payload(obj)].count(name)>0 || RT().classMethod(payload(obj),name)!=0;
}
uint64_t as3rt_aot_method_atom(uint64_t aotFnAddr, const std::string& name) {
    return RT().addAotFn(aotFnAddr, name);
}
std::string as3rt_describe_error(uint64_t v) {
    if (tag_of(v) == 7) {
        std::string cls = RT().objClass[payload(v)];
        auto it = RT().objects[payload(v)].find("message");
        std::string msg = (it != RT().objects[payload(v)].end() && tag_of(it->second) == 6) ? RT().strValue(it->second) : RT().toStringSlow(v);
        if (cls.empty() || cls == "Object") return msg;
        return cls + ": " + msg;
    }
    return RT().toStringSlow(v);
}
int as3rt_live_object_count() { return (int)RT().objects.size(); }
int as3rt_live_string_count() { return (int)RT().strings.size(); }
int as3rt_live_function_count() { return (int)RT().funcs.size(); }
int as3rt_live_array_count() { return (int)RT().arrays.size(); }
int as3rt_live_domain_count() { return (int)RT().domains.size(); }
uint64_t as3rt_new_object(const std::string& cls) { return RT().newObject(cls); }
uint64_t as3rt_new_array() { return RT().newArray(0); }
void as3rt_set_label_query(uint64_t getter,uint64_t (*fn)(uint64_t,const std::string&)) {
    RT().labelsGetter=getter;
    RT().queryLabel=fn;
}
uint64_t as3rt_copy_frame_labels(const std::vector<uint64_t>& prototypes) {
    auto& rt=RT();
    auto arr=rt.newArray(prototypes.size());
    auto& values=rt.arrays[payload(arr)];
    // AIR returns a distinct Array and distinct FrameLabels on every call.
    // Their property maps remain immutable until a local write.
    static const std::string frameLabel="FrameLabel";
    size_t i=0;
    for (auto origin:prototypes) {
        auto atom=rt.newObject(frameLabel);
        rt.objects[payload(atom)]=rt.objects[payload(origin)];
        values[i++]=atom;
    }
    return arr;
}
void as3rt_share_host_methods(uint64_t obj,uint64_t source) {
    if (tag_of(obj)!=7 || tag_of(source)!=7 || obj==source) return;
    auto& to=RT().methods[payload(obj)];
    const auto& from=RT().methods[payload(source)];
    if (to.empty()) to=from;
    else if (&to.view()!=&from.view())
        for (auto& entry:from) to[entry.first]=entry.second;
}
void as3rt_array_push(uint64_t arr, uint64_t v) {
    if (tag_of(arr)!=9) return;
    auto h=payload(arr);
    RT().arrays[h].push_back(v);
    if (RT().vectorData[h].hasWindow) RT().arrayAdded(h,1,false);
}
void as3rt_set_prop(uint64_t obj, const std::string& name, uint64_t val) {
    auto& rt=RT();
    // Host constructors initialize many Number fields. Resolve a plain,
    // bound instance once, without retaining the caller's string pointer.
    if (tag_of(obj)==7 && tag_of(val)==0) {
        auto h=payload(obj);
        if (rt.objClassAtom[h] && !rt.native[h].fn && rt.objects[h].empty()) {
            if (auto t=rt.resolveTraits(h)) {
                auto slot=t->slots.find(name);
                if (slot!=t->slots.end() && rt.writeInstanceSlot(h,*t,name,slot->second,val)) return;
            }
        }
    }
    rt.setProperty(obj,name,val);
}
uint64_t as3rt_get_prop(uint64_t obj, const std::string& name) {
    if (RT().exposeClass(obj)!=obj) return pack(5,0);
    return RT().getProperty(obj,name);
}
namespace {
template<int N,bool Write>
inline bool geometrySlots(Runtime& rt,uint64_t obj) {
    if (tag_of(obj)!=7 || debugEnabled) return false;
    const auto h=payload(obj);
    auto cls=rt.objClassAtom[h];
    if (!cls || cls!=(N==2?rt.builtinPoint:rt.builtinRect)) return false;
    const auto& b=rt.binding[h];
    auto* t=b.revision==rt.traitRevision && b.domain==-1 ? b.traits : rt.resolveTraits(h);
    if (!t || t->xyFields!=N || rt.slotArrays[h].size()<=N || rt.native[h].fn ||
        !rt.objects[h].empty() || !rt.methods[h].empty() || rt.slotNames.count(h)) return false;
    if constexpr (Write) return !rt.propHooks.count(h) && !rt.setterMap.count(h);
    return !rt.getterMap.count(h);
}
}
bool as3rt_read_rectangle(uint64_t obj,double& x,double& y,double& w,double& height) {
    auto& rt=RT();
    if (!geometrySlots<4,false>(rt,obj)) return false;
    const auto& v=rt.slotArrays[payload(obj)];
    if (tag_of(v[1]) || tag_of(v[2]) || tag_of(v[3]) || tag_of(v[4])) return false;
    x=to_double_bits(v[1]); y=to_double_bits(v[2]);
    w=to_double_bits(v[3]); height=to_double_bits(v[4]);
    return true;
}
bool as3rt_write_rectangle(uint64_t obj,double x,double y,double w,double height) {
    auto& rt=RT();
    if (!geometrySlots<4,true>(rt,obj)) return false;
    auto& v=rt.slotArrays.writable(payload(obj));
    v[1]=from_double(x); v[2]=from_double(y);
    v[3]=from_double(w); v[4]=from_double(height);
    return true;
}
bool as3rt_read_point(uint64_t obj,double& x,double& y) {
    auto& rt=RT();
    if (!geometrySlots<2,false>(rt,obj)) return false;
    const auto& v=rt.slotArrays[payload(obj)];
    if (tag_of(v[1]) || tag_of(v[2])) return false;
    x=to_double_bits(v[1]); y=to_double_bits(v[2]);
    return true;
}
bool as3rt_write_point(uint64_t obj,double x,double y) {
    auto& rt=RT();
    if (!geometrySlots<2,true>(rt,obj)) return false;
    auto& v=rt.slotArrays.writable(payload(obj));
    v[1]=from_double(x); v[2]=from_double(y);
    return true;
}
double as3rt_get_number_prop(uint64_t obj, const char* name) {
    auto& rt=RT();
    if (tag_of(obj)==7 && !debugEnabled) {
        auto h=payload(obj);
        // Reuse the same class, name and trait revision checks as AOT sites.
        // Instance properties and native hooks can shadow declared slots.
        if (rt.objClassAtom[h] && !rt.native[h].fn && rt.objects[h].empty() &&
            rt.methods[h].empty() && !rt.slotNames.count(h)) {
            auto* field=rt.accessFor(obj,name);
            if (field && field->slot>=0 && !field->getter && !field->method) {
                const auto& slots=rt.slotArrays[h];
                if (size_t(field->slot)<slots.size() && tag_of(slots[field->slot])==0)
                    return to_double_bits(slots[field->slot]);
            }
        }
    }
    return rt.asNumber(rt.getProperty(obj,name));
}
void as3rt_set_method(uint64_t obj, const std::string& name, uint64_t fnAtom) {
    if (tag_of(obj) == 7) RT().methods[payload(obj)][name] = fnAtom;
}
uint64_t as3rt_make_host_method(uint64_t obj, const std::string& name, uint64_t (*fn)(uint64_t, int, uint64_t*), bool pureRead) {
    return RT().makeNativeMethod(obj, name, fn, pureRead);
}
uint64_t as3rt_make_host_function(const std::string& name, uint64_t (*fn)(uint64_t, int, uint64_t*), bool pureRead) {
    return RT().addHostFn(fn, name, pureRead);
}
uint64_t as3rt_forward_method(const std::string& name,uint64_t original,HostForwarder handler) {
    if (tag_of(original)!=8 || !handler) return pack(5,0);
    auto& rt=RT();
    auto wrapper=rt.addHostFn([handler,original](uint64_t self,int count,uint64_t* args) {
        // Let the usual AVM2 arity check raise #1063 before a native
        // adapter alters arguments or touches the display list.
        const auto& target=RT().funcs[payload(original)];
        if (target.kind==1 && (count<target.minimumArgs ||
            (target.maximumArgs>=0 && count>target.maximumArgs)))
            return RT().callFunction(original,self,count,args);
        return handler(original,self,count,args);
    },name);
    // The same tracing edge that keeps a bound method alive also protects
    // the wrapped function, including any captured lexical environment.
    rt.funcs[payload(wrapper)].targetAtom=original;
    return wrapper;
}
uint64_t as3rt_host_data(uint64_t obj,const std::string& key) {
    if (tag_of(obj)!=7) return pack(5,0);
    const auto& data=RT().hostData;
    auto owner=data.find(payload(obj));
    if (owner==data.end()) return pack(5,0);
    auto entry=owner->second.find(key);
    return entry==owner->second.end() ? pack(5,0) : entry->second;
}
void as3rt_set_host_data(uint64_t obj,const std::string& key,uint64_t value) {
    auto& rt=RT();
    const auto h=payload(obj);
    if (tag_of(obj)!=7 || h>=rt.objects.size()) return;
    if (rt.objects.trial) rt.objects.trial->touched(7,h);
    if (ListenerProbe::active) ListenerProbe::reject("native attachment");
    if (tag_of(value)!=5) rt.hostData[h][key]=value;
    else if (rt.hostData.count(h)) {
        auto& data=rt.hostData[h];
        data.erase(key);
        if (data.empty()) rt.hostData.erase(h);
    }
}
void as3rt_native_fields(uint64_t obj,void* context,NativeFields fn,StableFieldRead stable,StableFieldRead stableMiss) {
    if (tag_of(obj)!=7) return;
    auto& rt=RT();
    auto h=payload(obj);
    if (fn && !rt.native[h].fn) {
        if (h>=rt.nativeListed.size()) rt.nativeListed.resize(h+1);
        if (!rt.nativeListed[h]) {
            rt.nativeListed[h]=true;
            rt.nativeCandidates.push_back(uint32_t(h));
        }
    }
    rt.native[h]={context,fn,stable,stableMiss};
}
void as3rt_set_prop_hook(uint64_t obj, const std::string& name, void (*hook)(void*, uint64_t), void* user) {
    if (tag_of(obj) != 7) return;
    uint64_t h = payload(obj);
    RT().propHooks[h][name] = [hook, user](uint64_t v) { hook(user, v); return v; };
}
void as3rt_set_prop_coercion(uint64_t obj, const std::string& name, uint64_t (*hook)(void*, uint64_t), void* user) {
    if (tag_of(obj)!=7) return;
    RT().propHooks[payload(obj)][name]=[hook,user](uint64_t v){return hook(user,v);};
}
void as3rt_clear_prop_hooks(uint64_t obj) {
    if (g_rt && tag_of(obj)==7 && payload(obj)<g_rt->objects.size()) {
        auto h=payload(obj);
        g_rt->propHooks.erase(h);
        g_rt->native[h]={};
    }
}
uint64_t as3rt_make_string(const std::string& s) { return RT().makeString(s); }
uint64_t as3rt_make_string_utf16(std::u16string_view units) { return RT().makeString(stringBytes(units)); }
std::string as3rt_to_string(uint64_t v) { return RT().toStringSlow(v); }
double as3rt_to_number(uint64_t v) { return RT().asNumber(v); }
double as3rt_parse_int(uint64_t value,uint64_t radix) {
    // AIR coerces the typed radix parameter before stringifying the
    // untyped input, even for an ultimately invalid base.
    auto& rt=RT();
    int base=int32_t(rt.scriptInt(radix));
    if (rt.hasThrown) return NAN;
    // The input parameter is a nullable String. An undefined argument
    // becomes null, which is observable in higher radices.
    return Runtime::parseInteger(tag_of(value)==5 ? "null" : rt.scriptString(value),base);
}
double as3rt_parse_float(uint64_t value) {
    return Runtime::parseNumber(RT().scriptString(value),true);
}
int as3rt_to_bool(uint64_t v) { return RT().asBool(v); }
int as3rt_tag(uint64_t v) { return tag_of(v); }
uint64_t as3rt_object_payload(uint64_t v) { return payload(v); }
std::vector<std::string> as3rt_object_keys(uint64_t v) {
    if (tag_of(v)==9) return RT().iterKeysOf(v,true);
    std::vector<std::string> out;
    if (tag_of(v) == 7) for (auto& kv : RT().objects[payload(v)]) out.push_back(kv.first);
    return out;
}
void as3rt_set_numeric_slot(uint64_t clsAtom, const std::string& name, const std::string& type) {
    as3rt_set_slot_type(clsAtom,name,type,false,false);
}
void as3rt_set_slot_type(uint64_t clsAtom,const std::string& name,const std::string& type,
                         bool isStatic,bool publicVar) {
    if (tag_of(clsAtom)!=10) return;
    auto& rt=RT();
    auto& meta=rt.atomMetaMut(clsAtom);
    if (isStatic && publicVar) meta.staticVars.push_back(name);
    if (type.empty() || type=="*") return;
    using T=Runtime::SlotType;
    T info{T::classify(type),meta.domainId,clsAtom,type};
    if (isStatic) {
        const auto& names=rt.slotNames[payload(clsAtom)];
        auto id=names.find(name);
        if (id!=names.end()) meta.staticTypes[id->second]=std::move(info);
    } else {
        for (const auto& slot:meta.slots)
            if (slot.first==name) meta.fieldTypes[slot.second]=info;
    }
    ++rt.traitRevision;
}
static int instanceFlagsOf(uint64_t obj) {
    if (tag_of(obj)!=7) return -1;
    auto cls=RT().objClassAtom[payload(obj)];
    const auto* meta=tag_of(cls)==10 ? RT().atomMeta(cls) : nullptr;
    return meta ? meta->instanceFlags : -1;
}
bool as3rt_is_sealed(uint64_t obj) {
    const int flags=instanceFlagsOf(obj);
    return flags>=0 && (flags&1)!=0;
}
bool as3rt_has_dynamic_traits(uint64_t obj) {
    const int flags=instanceFlagsOf(obj);
    return flags>=0 && (flags&1)==0;
}
void as3rt_set_class_attributes(uint64_t cls,int flags,int namespaceKind) {
    if (tag_of(cls)!=10) return;
    auto& meta=RT().atomMetaMut(cls);
    meta.instanceFlags=flags;
    meta.namespaceKind=namespaceKind;
    ++RT().traitRevision;
}
void as3rt_register_scope(const std::string& prefix,const std::vector<size_t>& methods,
                          const std::vector<std::string>& namespaces) {
    if (prefix.empty() || namespaces.empty()) return;
    auto& rt=RT();
    std::shared_ptr<const std::vector<std::string>> scope;
    for (auto i:methods) {
        auto addr=rt.aotFunc(prefix+"m"+std::to_string(i));
        if (!addr || rt.methodScopes.count(addr)) continue;
        if (!scope) scope=std::make_shared<const std::vector<std::string>>(namespaces);
        rt.methodScopes.emplace(addr,scope);
    }
}
void as3rt_set_member_access(uint64_t cls,const std::vector<std::pair<std::string,std::string>>& nonPublic,
                             const std::vector<std::string>& constants) {
    if (tag_of(cls)!=10) return;
    auto& meta=RT().atomMetaMut(cls);
    meta.nonPublic=nonPublic;
    meta.constants=constants;
    ++RT().traitRevision;
}
void as3rt_set_public_vars(uint64_t clsAtom, std::vector<std::string> names) {
    auto& meta = RT().atomMetaMut(clsAtom);
    meta.publicVars = std::move(names);
    meta.hasPublicVars = true;
}
std::vector<std::string> as3rt_class_instance_var_names(uint64_t obj) {
    std::vector<std::string> out;
    if (tag_of(obj) == 7 || tag_of(obj) == 10) {
        // describeType 反射：优先按 class atom 链读取实例槽（含 AOT 类）
        uint64_t a=RT().objClassAtom[payload(obj)];
        if (!a) a=RT().findClass(RT().objClass[payload(obj)]);
        if (a) {
            for (int d = 0; d < 32 && a; d++) {
                const Runtime::ClassAtomMeta* am = RT().atomMeta(a);
                if (!am) break;
                if (am->hasPublicVars) {
                    out.insert(out.end(), am->publicVars.begin(), am->publicVars.end());
                } else {
                    // Older manifests contain slot names without namespace information.
                    for (auto& sv : am->slots) out.push_back(sv.first);
                }
                a = RT().superAtomOf(a);
            }
            return out;
        }
        std::string cur = RT().objClass[payload(obj)];
        for (int d = 0; d < 16 && !cur.empty(); d++) {
            auto mi = RT().findClassMeta(cur);
            if (mi == RT().classMeta.end()) break;
            for (auto& sv : mi->second.slots) out.push_back(sv.first);
            if (mi->second.super.empty()) break;
            cur = mi->second.super;
        }
    }
    return out;
}
#include "as3rt_reflection.inl"
std::vector<std::pair<std::string,std::string>> as3rt_describe_variables(uint64_t obj,bool statics) {
    std::vector<std::pair<std::string,std::string>> rows;
    auto& rt=RT();
    auto cls=as3rt_class_atom_value(obj);
    if (tag_of(cls)!=10) return rows;
    auto* meta=rt.atomMeta(cls);
    if (statics && !meta) return rows;
    auto names=statics ? meta->staticVars : as3rt_class_instance_var_names(obj);
    for (const auto& name:names) {
        std::string type="*";
        auto a=cls;
        for (int depth=0; a && depth<64; ++depth) {
            auto* owner=rt.atomMeta(a);
            if (!owner) break;
            int slot=-1;
            if (statics) {
                auto& ids=rt.slotNames[payload(a)];
                if (auto it=ids.find(name);it!=ids.end()) slot=it->second;
            } else {
                for (auto& kv:owner->slots) if (kv.first==name) { slot=kv.second; break; }
            }
            if (slot>=0) {
                const auto& types=statics ? owner->staticTypes : owner->fieldTypes;
                if (auto it=types.find(slot);it!=types.end()) {
                    type=it->second.name;
                    if (it->second.kind==Runtime::SlotType::Reference) {
                        auto target=rt.referenceType(type.c_str(),it->second.domain);
                        if (tag_of(target)==10) type=as3rt_qualified_name(target);
                    }
                }
                break;
            }
            if (statics) break;
            a=rt.superAtomOf(a);
            if (a==cls) break;
        }
        rows.emplace_back(name,std::move(type));
    }
    return rows;
}
void as3rt_raise_error(const std::string& qname, const std::string& msg) {
    uint64_t err = RT().newObject(qname);
    int32_t id=0;
    constexpr std::string_view prefix="Error #";
    if (msg.compare(0,prefix.size(),prefix)==0) {
        const auto end=msg.data()+msg.size();
        auto parsed=std::from_chars(msg.data()+prefix.size(),end,id);
        if (parsed.ec!=std::errc{} || (parsed.ptr!=end && *parsed.ptr!=':') || id<0) id=0;
    }
    if (RT().traceMisses && (id==1006 || id==1056 || id==1069 || id==1065 || id==1034 || id==1014 || id==1074)) RT().traceReceiver(0,msg.c_str());
    auto& props=RT().objects[payload(err)];
    auto message=RT().makeString(msg);
    // AIR exposes EOFError as an EOFError instance with inherited Error.name.
    auto name=RT().makeString(qname=="EOFError" ? "Error" : qname);
    auto& last=RT().lastError;
    if (last.message==message && last.name==name) {
        props=last.fields;
    } else {
        props["message"]=message;
        props["errorID"]=as3rt_int(id);
        props["name"]=name;
        last={message,name,props};
    }
    as3rt_capture_error_frames(err);
    RT().thrownValue = err;
    RT().hasThrown = true;
}
std::vector<std::string> as3rt_global_keys() {
    std::vector<std::string> k;
    for (auto& kv : RT().objects[payload(RT().getGlobal())]) k.push_back(kv.first);
    return k;
}
// 用指定函数原子创建类（含方法表/构造器/槽位）；用于动态 SWF 载入时注册 AOT 类
uint64_t as3rt_define_aot_class(int domainId, const std::string& qname, const std::string& superName,
                                const std::vector<std::string>& interfaces,
                                const std::vector<std::tuple<std::string,int,uint64_t>>& traits,
                                const std::vector<std::tuple<std::string,int,uint64_t>>& staticTraits,
                                const std::vector<std::tuple<std::string,int,int,std::string,double>>& slots,
                                const std::vector<std::tuple<std::string,int,int,std::string,double>>& staticSlots,
                                int abcIndex, int classIndex) {
    uint64_t cls = as3rt_domain_define_class(domainId, qname, superName, interfaces);
    as3rt_domain_bind_class_index(domainId, abcIndex, classIndex, cls);
    // Instance overrides are independent of static declarations, including
    // static slots and inherited instance methods with the same local name.
    Runtime::SharedNames* split=nullptr;
    if (!staticTraits.empty() || (!staticSlots.empty() && !traits.empty())) {
        split=&RT().staticBindings[payload(cls)];
        for (auto& t:staticTraits) split->try_emplace(std::get<0>(t));
        for (auto& s:staticSlots) {
            auto& name=std::get<0>(s);
            if (std::any_of(traits.begin(),traits.end(),[&](auto& t) { return std::get<0>(t)==name; }))
                split->try_emplace(name);
        }
    }
    for (auto& t : traits) {
        int kind = std::get<1>(t); uint64_t addr = std::get<2>(t);
        if (!addr) continue;
        std::string nm = std::get<0>(t);
        RT().registerPrivateKey(cls,nm);
        if (split) {
            auto it=split->find(nm);
            if (it!=split->end()) {
                if (kind==1) it->second.method=addr;
                else if (kind==2) it->second.getter=addr;
                else if (kind==3) it->second.setter=addr;
                RT().splitFunctions.push_back(addr);
                continue;
            }
        }
        if (kind == 1) as3rt_domain_add_class_method(domainId, qname, nm, addr);
        else if (kind == 2) as3rt_class_add_getter(cls, nm, addr);
        else if (kind == 3) as3rt_class_add_setter(cls, nm, addr);
    }
    for (auto& t : staticTraits) {
        int kind = std::get<1>(t); uint64_t addr = std::get<2>(t);
        if (!addr) continue;
        std::string nm = std::get<0>(t);
        if (kind == 1) as3rt_domain_add_class_method(domainId, qname, nm, addr);
        else if (kind == 2) as3rt_class_add_getter(cls, nm, addr);
        else if (kind == 3) as3rt_class_add_setter(cls, nm, addr);
    }
    for (auto& sl : slots) {
        int slotId = std::get<1>(sl);
        RT().registerPrivateKey(cls,std::get<0>(sl));
        as3rt_domain_add_class_slot(domainId, qname, std::get<0>(sl), slotId);
        int vk = std::get<2>(sl);
        if (vk) as3rt_domain_add_class_slot_default(domainId, qname, slotId, vk, std::get<3>(sl), std::get<4>(sl));
    }
    for (auto& sl : staticSlots) {
        as3rt_class_add_static_slot(cls, std::get<0>(sl), std::get<1>(sl), std::get<2>(sl), std::get<3>(sl), std::get<4>(sl));
    }
    return cls;
}
void as3rt_set_package_class(const std::string& qname, uint64_t clsAtom) {
    RT().setPackageClass(qname, clsAtom);
}
std::string as3rt_object_class_name(uint64_t v) {
    if (tag_of(v) == 7 && payload(v) < RT().objClass.size()) return RT().objClass[payload(v)];
    if (tag_of(v) == 10) return "Class";
    if (tag_of(v) == 9) return "Array";
    if (tag_of(v) == 8) return "Function";
    if (tag_of(v) == 6) return "String";
    if (tag_of(v) == 3) return "Boolean";
    if (tag_of(v) == 1 || tag_of(v) == 2 || tag_of(v) == 0) return "Number";
    return "Object";
}
std::string as3rt_class_qname(uint64_t clsAtom) {
    if (tag_of(clsAtom) == 10 && payload(clsAtom) < RT().objClass.size()) return RT().objClass[payload(clsAtom)];
    return "";
}
void as3rt_set_object_class(uint64_t obj, const std::string& cls) {
    if (tag_of(obj)==7 && payload(obj)<RT().objClass.size()) {
        RT().objClass.set(payload(obj),cls);
        RT().binding[payload(obj)]={};
    }
}
void as3rt_copy_class_methods(uint64_t obj, uint64_t clsAtom) {
    if (tag_of(obj) != 7 || tag_of(clsAtom) != 10) return;
    RT().initInstance(obj,clsAtom);
}
uint64_t as3rt_call_ctor(uint64_t obj, uint64_t clsAtom, int argc, uint64_t* argv) {
    if (tag_of(clsAtom) != 10) return pack(5, 0);
    // Timeline placement may have installed named children between
    // allocation and the constructor. Never reset those fields here.
    if (tag_of(obj)==7 && RT().objClassAtom[payload(obj)]!=clsAtom)
        RT().initInstance(obj,clsAtom);
    auto ci = RT().objects[payload(clsAtom)].find("ctor");
    if (ci != RT().objects[payload(clsAtom)].end() && tag_of(ci->second) == 8)
        return RT().callFunction(ci->second, obj, argc, argv);
    return pack(5, 0);
}
uint64_t as3rt_get_slot_prop(uint64_t obj, const std::string& name) {
    uint64_t v = RT().getProperty(obj, name);
    return v;
}
// Object's introspection methods coerce a nullable String parameter. Missing
// and undefined select "null", unlike ordinary indexed access with undefined.
// An identity key never runs user code during Dictionary lookup or deletion.
static std::string propertyArgument(int argc,uint64_t* argv) {
    return !argc || tag_of(argv[0])==5 ? "null" : RT().scriptString(argv[0]);
}
static uint64_t inspectProperty(uint64_t obj,int argc,uint64_t* argv,bool enumerable) {
    if (argc>1) {
        as3rt_raise_error("ArgumentError",enumerable ?
            "Error #1063: Argument count mismatch on Object.propertyIsEnumerable()." :
            "Error #1063: Argument count mismatch on Object.hasOwnProperty().");
        return pack(5,0);
    }
    auto name=propertyArgument(argc,argv);
    if (RT().hasThrown) return pack(5,0);
    return pack(3,enumerable ? as3rt_property_is_enumerable(obj,name) : as3rt_has_own_prop(obj,name));
}
uint64_t as3rt_call_has_own(uint64_t obj,int argc,uint64_t* argv) {
    return inspectProperty(obj,argc,argv,false);
}
uint64_t as3rt_call_is_enumerable(uint64_t obj,int argc,uint64_t* argv) {
    return inspectProperty(obj,argc,argv,true);
}
uint64_t as3rt_call_set_enumerable(uint64_t obj,int argc,uint64_t* argv) {
    if (argc!=2) {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch on Object.setPropertyIsEnumerable().");
        return pack(5,0);
    }
    auto& rt=RT();
    auto name=propertyArgument(argc,argv);
    if (rt.hasThrown) return pack(5,0);
    auto h=payload(obj);
    auto visible=rt.asBool(argv[1]);
    // Only an existing dynamic property can carry a visibility flag.
    // Indexed arrays, typed vectors and Dictionaries ignore this request.
    if (tag_of(obj)==9) {
        auto fields=rt.arrayFields.find(h);
        if (fields!=rt.arrayFields.end() && !rt.vectorData[h].type)
            fields->second.setEnumerable(name,visible);
    } else if (tag_of(obj)==7) {
        if (!rtIsDictionary(obj) && !rt.hasBinding(h,name,true))
            rt.objects[h].setEnumerable(name,visible);
    } else if (tag_of(obj)==10) {
        if (rt.scriptField(h,name)) rt.objects[h].setEnumerable(name,visible);
    } else if (tag_of(obj)==8) {
        if (rt.isBound(obj)) as3rt_raise_error("ReferenceError","Error #1056: Cannot create property "+name+" on MethodClosure.");
        else if (rt.functionValues(obj).count(name)) rt.writableFunction(obj).values.setEnumerable(name,visible);
    } else {
        as3rt_raise_error("ReferenceError","Error #1056: Cannot create property "+name+" on a primitive value.");
    }
    return pack(5,0);
}
bool as3rt_property_is_enumerable(uint64_t obj,const std::string& name) {
    auto& rt=RT();
    const auto h=payload(obj);
    switch (tag_of(obj)) {
        case 8: {
            const auto& fields=rt.functionValues(obj);
            return fields.count(name) && !fields.hidden(name);
        }
        case 9: {
            // Indexed Vector elements participate in for..in but AIR's
            // Object.propertyIsEnumerable only sees dynamic Array fields.
            if (h>=rt.arrays.size() || rt.vectorData[h].type || name=="length") return false;
            size_t i;
            if (Runtime::arrayIndex(name,i))
                return i<rt.arrays[h].size() && rt.arrays[h][i]!=Runtime::arrayHole();
            auto it=rt.arrayFields.find(h);
            return it!=rt.arrayFields.end() && it->second.count(name) && !it->second.hidden(name);
        }
        case 10:
            return h<rt.objects.size() && rt.scriptField(h,name) && rt.objects[h].count(name) &&
                   !rt.objects[h].hidden(name);
        case 7:
            if (rtIsDictionary(obj)) return rt.objects[h].count(Runtime::dictionaryField(name))!=0;
            return h<rt.objects.size() && rt.objects[h].count(name) && !rt.objects[h].hidden(name) &&
                   !rt.hasBinding(h,name,true);
        default:
            return false;
    }
}
bool as3rt_has_own_prop(uint64_t obj, const std::string& name) {
    auto& rt=RT();
    auto h=payload(obj);
    int tag=tag_of(obj);
    if (tag==8) return rt.functionOwn(obj,name);
    if (tag==9 && h<rt.arrays.size()) {
        if (name=="constructor" && rt.prototypeOwners.count(obj)) return true;
        if (name=="length" || (name=="fixed" && rt.vectorData[h].type)) return true;
        size_t index;
        if (Runtime::arrayIndex(name,index))
            return index<rt.arrays[h].size() && rt.arrays[h][index]!=Runtime::arrayHole();
        return rt.namedEntries(h).count(name)!=0;
    }
    if (tag==6) return name=="length";
    if ((tag!=7 && tag!=10) || h>=rt.objects.size()) return false;
    if (tag==10 && name=="prototype") return true;
    if (tag==7 && name=="constructor" && rt.prototypeOwners.count(obj)) return true;
    // AVM2 Object._hasOwnProperty tests trait bindings and dynamic keys.
    // A declared property remains present when its current value is undefined.
    // Do not follow the display parent or invoke an AS3 getter here.
    if (rtIsDictionary(obj)) return rt.objects[h].count(Runtime::dictionaryField(name))!=0;
    if (rt.objects[h].count(name) || rt.hasBinding(h,name,tag==7)) return true;
    if (tag==7) {
        uint64_t unused=0;
        return rt.native[h].read(name,unused);
    }
    return false;
}
uint64_t as3rt_get_own_prop(uint64_t obj, const std::string& name) {
    if (tag_of(obj)==10 && name=="prototype") return RT().classPrototype(obj);
    if (tag_of(obj)==7 && name=="constructor" && RT().prototypeOwners.count(obj) &&
        !RT().objects[payload(obj)].count(name)) return RT().prototypeOwners.at(obj);
    if ((tag_of(obj)==8 || tag_of(obj)==9) && as3rt_has_own_prop(obj,name)) return RT().getProperty(obj,name);
    const int tag=tag_of(obj);
    if (tag!=7 && tag!=10) return pack(5,0);
    auto& rt=RT();
    const auto h=payload(obj);
    if (h>=rt.objects.size()) return pack(5,0);
    uint64_t v=0;
    if (tag==7 && rt.native[h].read(name,v)) return v;
    auto& properties=rt.objects[h];
    if (auto it=properties.find(name);it!=properties.end()) return it->second;
    // A declared field lives in the instance's slot array. In particular,
    // timeline removal checks this exact value after dispatching REMOVED.
    // Do not call a getter, bind a method or follow the prototype chain.
    int sid=-1;
    if (auto byName=rt.slotNames.find(h);byName!=rt.slotNames.end()) {
        if (auto p=byName->second.find(name);p!=byName->second.end()) sid=p->second;
    }
    if (sid<0 && tag==7) {
        if (auto traits=rt.resolveTraits(h)) {
            if (auto p=traits->slots.find(name);p!=traits->slots.end()) sid=p->second;
        }
    }
    const auto& slots=rt.slotArrays[h];
    return sid>=0 && size_t(sid)<slots.size() ? slots[sid] : pack(5,0);
}
void as3rt_bind_aot_methods(uint64_t obj, const std::string& cls, const std::string& prefix,
                            const std::vector<std::pair<std::string, int>>& traits) {
    // prefix 例如 "ich_"；方法名 = prefix + "m" + methodIndex
    for (auto& kv : traits) {
        std::string fname = prefix + "m" + std::to_string(kv.second);
        uint64_t addr = RT().aotFunc(fname);
        if (!addr) continue;
        uint64_t atom = RT().addAotFn(addr, kv.first);
        if (tag_of(obj) == 7) RT().methods[payload(obj)][kv.first] = atom;
    }
    if (tag_of(obj) == 7) RT().objClass.set(payload(obj),cls);
}
uint64_t as3rt_get_bound_method(uint64_t obj, const std::string& name) { return RT().getProperty(obj, name); }
uint64_t as3rt_define_class(const std::string& qname, const std::string& superName,
                            const std::vector<std::string>& interfaces) {
    std::vector<const char*> ifp;
    for (auto& i : interfaces) ifp.push_back(i.c_str());
    return bvnrt_define_class(qname.c_str(), superName.c_str(), (int)ifp.size(), ifp.empty() ? nullptr : ifp.data());
}
// Native fields use the same accessors for literal and computed AVM2 keys.
// The player supplies their private storage, with no setter call during dispatch.
void as3rt_init_field(uint64_t self,const std::string& name,uint64_t value) {
    if (tag_of(self)==7) RT().objects[payload(self)].set(name,value);
}
void as3rt_class_field(uint64_t cls,const std::string& name,As3Field kind) {
    if (tag_of(cls)!=10) return;
    auto& rt=RT();
    as3rt_class_add_getter(cls,name,rt.addHostFn([name](uint64_t self,int,uint64_t*) {
        if (tag_of(self)!=7) return as3rt_undefined();
        const auto& fields=RT().objects[payload(self)];
        auto it=fields.find(name);
        return it!=fields.end() ? it->second : as3rt_undefined();
    },"get "+name,true));
    as3rt_class_add_setter(cls,name,rt.addHostFn([name,kind](uint64_t self,int n,uint64_t* args) {
        uint64_t value=n ? args[0] : as3rt_undefined();
        switch (kind) {
        case As3Field::ReadOnly:
            as3rt_raise_error("ReferenceError","Error #1074: Illegal write to read-only property "+name+".");
            return as3rt_undefined();
        case As3Field::Boolean: value=as3rt_boolv(as3rt_to_bool(value)); break;
        case As3Field::Number: value=as3rt_double(RT().scriptNumber(value)); break;
        case As3Field::Int:
        case As3Field::UInt: {
            auto number=RT().scriptNumber(value);
            auto bits=std::isfinite(number) ? uint32_t(int64_t(std::fmod(number,4294967296.))) : 0u;
            value=pack(kind==As3Field::Int ? 1 : 2,bits);
            break;
        }
        }
        if (!RT().hasThrown) as3rt_init_field(self,name,value);
        return as3rt_undefined();
    },"set "+name));
}
void as3rt_class_read_only(uint64_t cls,const std::string& name) {
    if (tag_of(cls)==10) RT().nativeReadOnly[cls].insert(name);
}
void as3rt_class_set_ctor(uint64_t clsAtom, uint64_t ctorFnAtom) {
    if (tag_of(clsAtom) != 10) return;
    RT().objects[payload(clsAtom)]["ctor"] = ctorFnAtom;
}
void as3rt_class_add_getter(uint64_t clsAtom, const std::string& name, uint64_t fnAtom) {
    if (as3rt_tag_of(clsAtom) != 10) return;
    ++RT().traitRevision;
    RT().getterMap[as3rt_payload(clsAtom)][name] = fnAtom;
}
void as3rt_class_add_setter(uint64_t clsAtom, const std::string& name, uint64_t fnAtom) {
    if (as3rt_tag_of(clsAtom) != 10) return;
    ++RT().traitRevision;
    RT().setterMap[as3rt_payload(clsAtom)][name] = fnAtom;
}
void as3rt_class_add_method(uint64_t clsAtom, const std::string& name, uint64_t fnAtom) {
    if (tag_of(clsAtom) != 10) return;
    ++RT().traitRevision;
    auto& rt=RT();
    auto& slot=rt.methods[payload(clsAtom)][name];
    // A native forwarding hook may accept any argument count. The ABI
    // exported by the class is still the wrapped ABC method's signature.
    if (tag_of(slot)==8 && tag_of(fnAtom)==8 && rt.atomMeta(clsAtom)) {
        const auto& from=rt.funcs[payload(slot)];
        if (from.kind==1 && rt.funcs[payload(fnAtom)].kind==0)
            rt.atomMetaMut(clsAtom).wrappedSignatures[name]={from.minimumArgs,from.maximumArgs};
    }
    slot=fnAtom;
}
void as3rt_class_add_slot(uint64_t clsAtom, const std::string& name, int slotId) {
    if (tag_of(clsAtom) != 10) return;
    ++RT().traitRevision;
    std::string qn = RT().objClass[payload(clsAtom)];
    int base = RT().slotsBaseOfAtom(clsAtom);
    if (RT().classAtomMeta.count(payload(clsAtom))) {
        int absSlot = slotId + base;
        Runtime::ClassAtomMeta& am = RT().atomMetaMut(clsAtom);
        am.slots.emplace_back(name, absSlot);
        am.maxSlot = std::max(am.maxSlot, absSlot);
    } else {
        RT().classMeta[qn].slots.emplace_back(name, slotId + RT().superSlotBase(qn));
    }
}
// 静态槽（class trait kind 0/6）：绑定到类对象（类 atom 的 payload 即类对象 handle）的 slotNames/slotArrays
void as3rt_class_add_static_slot(uint64_t clsAtom, const std::string& name, int slotId, int vkind,
                                 const std::string& strVal, double numVal) {
    if (tag_of(clsAtom) != 10) return;
    uint64_t h = payload(clsAtom);
    ++RT().traitRevision;
    RT().slotNames[h][name] = slotId;
    auto& arr = RT().slotArrays.writable(h);
    if (slotId >= 0 && (size_t)slotId >= arr.size()) arr.resize((size_t)slotId + 1, pack(5, 0));
    if (slotId>=0 && vkind) arr[size_t(slotId)]=RT().slotConstant(vkind,strVal,numVal);
}
void as3rt_defer_script(uint64_t init,uint64_t global,
                        const std::vector<std::pair<uint64_t,uint64_t>>& classes) {
    auto& rt=RT();
    if (!classes.empty() && tag_of(init)==8 && rt.funcs[payload(init)].aotAddr) {
        auto& names=rt.dom(rt.curDomain()).scriptClasses[rt.funcs[payload(init)].aotAddr];
        names.clear();
        for (const auto& def:classes)
            if (tag_of(def.first)==10) names.push_back(rt.objClass[payload(def.first)]);
    }
    rt.deferScript(init,global,classes);
}
uint64_t as3rt_materialize_definition(uint64_t atom) { return RT().exposeClass(atom); }
uint64_t as3rt_class_get(const std::string& qname) { return bvnrt_class_get(qname.c_str()); }
void as3rt_bind_class_index(int abcIndex, int classIndex, uint64_t clsAtom) {
    as3rt_domain_bind_class_index(RT().curDomain(),abcIndex,classIndex,clsAtom);
}
uint64_t as3rt_aot_fn_atom(uint64_t addr, const std::string& name) {
    uint64_t atom = RT().addAotFn(addr, name);
    if (tag_of(atom) == 8) RT().funcs[payload(atom)].domain = RT().curDomain();
    return atom;
}
uint64_t as3rt_instance_new(uint64_t clsAtom, const std::vector<uint64_t>& args) {
    if (RT().exposeClass(clsAtom)!=clsAtom) return pack(5,0);
    if (clsAtom==RT().builtinArray) return RT().constructArray(int(args.size()),args.data());
    if (auto* type=RT().vectorType(clsAtom)) return RT().constructVector(*type,int(args.size()),args.data());
    std::vector<uint64_t> a = args;
    if (tag_of(clsAtom) == 10) {
        // 类对象：按 class atom 继承链建对象（同名类互不串扰），再调 ctor
        uint64_t h = payload(clsAtom);
        uint64_t obj = rtInitInstanceFromClassAtom(clsAtom, RT().objClass[h]);
        auto ci = RT().objects[h].find("ctor");
        if (ci != RT().objects[h].end() && tag_of(ci->second) == 8)
            RT().callFunction(ci->second, obj, (int)a.size(), a.empty() ? nullptr : a.data());
        return obj;
    }
    return RT().newObject("Object");
}
uint64_t as3rt_class_atom_value(uint64_t v) {
    if (tag_of(v) == 10) return v;
    if (tag_of(v)==9) {
        auto* type=RT().vectorData[payload(v)].type;
        return type ? type->cls : RT().builtinArray;
    }
    if (tag_of(v) == 7) {
        if (auto cls=RT().objClassAtom[payload(v)]) return cls;
    }
    return pack(5, 0);
}
uint64_t as3rt_get_global_object() { return RT().getGlobal(); }
void as3rt_set_global(const std::string& name, uint64_t val) { RT().dom(RT().curDomain()).globals[name] = val; }
void as3rt_export_function(const std::string& package,const std::string& name,uint64_t function) {
    auto& rt=RT();
    if (tag_of(function)!=8 || rt.curDomain()!=0) return;
    // Package functions have MethodClosure semantics without allocating
    // another wrapper or adding a dispatch through a bound receiver.
    rt.funcs[payload(function)].exportedMethod=true;
    rt.systemFunctions[package.empty() ? name : package+"."+name]=function;
    auto& defs=rt.dom(0).globals;
    defs[name]=function; // bytecode linker shorthand, not a default-package export
    if (!package.empty()) {
        defs[package+":"+name]=function;
        rt.publicNames[function]=package+"::"+name;
        rt.setPackageClass(package+"."+name,function);
    }
}
int as3rt_exception_pending() { return RT().hasThrown ? 1 : 0; }
uint64_t as3rt_exception_take() { uint64_t v = RT().thrownValue; RT().thrownValue = 0; RT().hasThrown = false; return v; }
bool as3rt_class_has_definition(const std::string& qname) { return RT().findClass(qname) != 0; }
uint64_t as3rt_null() { return pack(4, 0); }
uint64_t as3rt_undefined() { return pack(5, 0); }
// ---- ApplicationDomain 公共 API ----
// 创建新域并设为当前域（parent >= 0 时委托父域查找）；返回域 id。
void bindDomainBytes(DomainBytes fn) { domainBytes=fn; }
uint64_t domainBuffer(int id) {
    auto& rt=RT();
    if (id<0 || size_t(id)>=rt.domains.size()) return as3rt_null();
    auto value=rt.dom(id).memory;
    return value ? value : as3rt_null();
}
void setDomainBuffer(int id,uint64_t value) {
    if (id>=0 && size_t(id)<RT().domains.size()) RT().dom(id).memory=value;
}
int as3rt_domain_new(int parent) {
    if (RT().domains.empty()) {
        Domain d; d.id = 0; d.parent = -1;
        RT().domains.push_back(d);
    }
    Domain d;
    d.id = (int)RT().domains.size();
    d.parent = parent;
    RT().domains.push_back(d);
    return d.id;
}
int as3rt_system_domain() {
    auto& rt=RT();
    if (rt.systemDomain<0) {
        rt.systemDomain=as3rt_domain_new(-1);
        rt.ensureBuiltins(rt.systemDomain);
        rt.dom(rt.systemDomain).initialized=true;
    }
    return rt.systemDomain;
}
void as3rt_domain_enter(int domainId) {
    if (domainId >= 0 && domainId < (int)RT().domains.size()) RT().domainStack.push_back(domainId);
}
void as3rt_domain_leave() { if (!RT().domainStack.empty()) RT().domainStack.pop_back(); }
int as3rt_domain_current() { return RT().curDomain(); }
int as3rt_domain_parent(int id) {
    return id>=0 && id<int(RT().domains.size()) ? RT().dom(id).parent : -1;
}
bool as3rt_domain_initialized(int id) {
    return id>=0 && id<int(RT().domains.size()) && RT().dom(id).initialized;
}
uint64_t as3rt_public_definition(int domainId,const std::string& input) {
    auto& rt=RT();
    if (domainId<0 || domainId>=int(rt.domains.size()) || input.empty()) return 0;
    auto dot=input;
    if (auto p=dot.rfind("::");p!=std::string::npos) dot.replace(p,2,".");
    else if (auto p=dot.rfind(':');p!=std::string::npos) dot[p]='.';
    auto key=dot;
    if (auto p=key.rfind('.');p!=std::string::npos) key[p]=':';
    for (int d=domainId,n=0;d>=0 && d<int(rt.domains.size()) && n<32;++n,d=rt.dom(d).parent) {
        const auto& classes=rt.dom(d).classes;
        auto it=classes.find(key);
        if (it==classes.end() && key!=dot) it=classes.find(dot);
        if (it!=classes.end()) {
            // A VM short name used to link ABC is not an export of the
            // default package. Bare user exports remain valid.
            if (key!=dot || !rt.publicNames.count(it->second)) return it->second;
        }
        const auto& globals=rt.dom(d).globals;
        if (auto fn=globals.find(key);fn!=globals.end() && tag_of(fn->second)==8 &&
            (key!=dot || !rt.publicNames.count(fn->second))) return fn->second;
    }
    if (auto it=rt.systemClasses.find(dot);it!=rt.systemClasses.end()) return it->second;
    if (auto it=rt.systemFunctions.find(dot);it!=rt.systemFunctions.end()) return it->second;
    if (input=="NaN") return from_double(std::numeric_limits<double>::quiet_NaN());
    if (input=="Infinity") return from_double(std::numeric_limits<double>::infinity());
    if (input=="undefined") return pack(5,0);
    // Resolve the element in the caller's domain. A constructed Vector is
    // identified by its element class atom, not the spelling of its QName.
    if (input.back()=='>' && input.size()<=4096) {
        std::string_view text(input);
        for (std::string_view prefix:{"Vector.<","__AS3__.vec.Vector.<","__AS3__.vec::Vector.<",
                                      "__AS3__.vec:Vector.<"}) {
            if (text.size()<=prefix.size()+1 || text.substr(0,prefix.size())!=prefix) continue;
            auto part=text.substr(prefix.size(),text.size()-prefix.size()-1);
            if (part=="*") return rt.vectorClass(0);
            auto element=as3rt_public_definition(domainId,std::string(part));
            return tag_of(element)==10 ? rt.vectorClass(element) : 0;
        }
    }
    return 0;
}
uint64_t as3rt_domain_exported_class(int domainId,const std::string& qname) {
    auto cls=as3rt_public_definition(domainId,qname);
    if (tag_of(cls)!=10) return 0;
    auto meta=RT().atomMeta(cls);
    // Neither a VM short alias nor an internal/private class with the
    // same text is a definition in this public package namespace.
    return meta && meta->namespaceKind==0x16 && meta->name==qname ? cls : 0;
}
bool as3rt_sprite_without_playhead(uint64_t instance) {
    auto& rt=RT();
    auto cls=as3rt_class_atom_value(instance);
    const auto sprite=rt.findClass("Sprite"), movie=rt.findClass("MovieClip");
    for (int depth=0; tag_of(cls)==10 && depth<64; ++depth,cls=rt.superAtomOf(cls)) {
        if (cls==movie) return false;
        if (cls==sprite) return true;
    }
    return false;
}
std::string as3rt_qualified_name(uint64_t value,bool superClass) {
    auto& rt=RT();
    auto t=tag_of(value);
    if (t==4 || t==5) return superClass ? "" : t==4 ? "null" : "void";
    if ((t==8 && rt.isBound(value)) || value==rt.methodClosureClass)
        return superClass ? "Function" : "builtin.as$0::MethodClosure";
    auto cls=as3rt_class_atom_value(value);
    auto* type=t==9?rt.vectorData[payload(value)].type:rt.vectorType(value);
    if (type) {
        if (!superClass) return type->name;
        return type->numeric || !type->element ? "Object" : "__AS3__.vec::Vector.<*>";
    }
    if (tag_of(cls)!=10) {
        std::string nm=as3rt_object_class_name(value);
        if (t<=2) {
            auto n=rt.asNumber(value);
            // The AIR player boxes signed 29-bit integers directly. Reflection
            // reports boxed doubles (even int.MAX_VALUE and negative zero)
            // as Number. Numeric "is int" still tests the full int32 range.
            nm=n>=-268435456. && n<=268435455. && n==std::trunc(n) &&
                !(n==0 && std::signbit(n)) ? "int" : "Number";
        }
        cls=rt.findClassInDomain(t==7 ? rt.curDomain() : 0,nm);
        if (tag_of(cls)!=10) return superClass ? (nm=="Object" ? "" : "Object") : nm;
    }
    if (superClass) {
        if (rt.objClass[payload(cls)]=="Object") return "";
        if (auto* meta=rt.atomMeta(cls);meta && meta->instanceFlags>=0 &&
            (meta->instanceFlags&4)) return "";
        auto parent=rt.prototypeSuper(cls);
        if (tag_of(parent)!=10) return "Object";
        cls=parent;
    }
    if (auto i=rt.publicNames.find(cls);i!=rt.publicNames.end()) return i->second;
    auto name=rt.objClass[payload(cls)];
    auto pos=name.rfind(':');
    if (pos==std::string::npos) {
        if (auto meta=rt.atomMeta(cls);meta && meta->namespaceKind==5) name.insert(0,"::");
    } else if (pos && name[pos-1]!=':') name.insert(pos,":");
    return name;
}
// A plug-in can ship an implementation of an earlier controller API.
// Link the particular class atoms, never their short names. Keep the plug-in
// constructor and overrides, and expose only explicitly added host methods.
bool as3rt_link_controller_type(uint64_t local,uint64_t host,
                                 const std::vector<std::string>& required,
                                 const std::vector<std::string>& additions) {
    auto& rt=RT();
    if (tag_of(local)!=10 || tag_of(host)!=10 || local==host || required.empty()) return false;
    auto* impl=rt.atomMeta(local);
    auto* target=rt.atomMeta(host);
    if (!impl || !target || impl->domainId<=0 || impl->domainId!=rt.curDomain() ||
        target->domainId!=0 || impl->superName!="Object" || target->superName!="Object" ||
        impl->slots.empty() || impl->slots!=target->slots) return false;
    for (const auto& [name,id]:target->slots) {
        auto a=impl->fieldTypes.find(id),b=target->fieldTypes.find(id);
        if (a==impl->fieldTypes.end() || b==target->fieldTypes.end() ||
            a->second.kind!=b->second.kind) return false;
        if (a->second.kind==Runtime::SlotType::Reference) {
            auto left=rt.referenceType(a->second.name.c_str(),impl->domainId);
            auto right=rt.referenceType(b->second.name.c_str(),target->domainId);
            if (tag_of(left)!=10 || left!=right) {
                if (rt.traceMisses) rt.traceReceiver(0,("controller slot "+name+" "+a->second.name).c_str());
                return false;
            }
        }
    }
    for (const auto& name:required) {
        auto a=rt.instanceFunctions(payload(local),name).method;
        auto b=rt.instanceFunctions(payload(host),name).method;
        if (tag_of(a)!=8 || tag_of(b)!=8) {
            if (rt.traceMisses) rt.traceReceiver(0,("controller missing "+name).c_str());
            return false;
        }
        const auto& method=rt.funcs[payload(a)];
        const auto& base=rt.funcs[payload(b)];
        auto wrapped=target->wrappedSignatures.find(name);
        auto [lo,hi]=wrapped==target->wrappedSignatures.end() ?
            std::make_pair(base.minimumArgs,base.maximumArgs) : wrapped->second;
        if (method.minimumArgs>lo || (method.maximumArgs>=0 && (hi<0 || method.maximumArgs<hi))) {
            if (rt.traceMisses) rt.traceReceiver(0,("controller signature "+name).c_str());
            return false;
        }
    }
    for (const auto& name:additions)
        if (tag_of(rt.instanceFunctions(payload(host),name).method)!=8) return false;
    for (const auto& name:additions)
        if (!rt.instanceFunctions(payload(local),name).method)
            as3rt_class_add_method(local,name,rt.instanceFunctions(payload(host),name).method);
    rt.atomMetaMut(local).controllerContract=host;
    ++rt.traitRevision;
    return true;
}
void as3rt_domain_import_wildcard(int domainId,uint64_t host,const std::string& field) {
    auto& rt=RT();
    if (domainId<=0 || domainId>=int(rt.domains.size()) || tag_of(host)!=10) return;
    const auto* meta=rt.atomMeta(host);
    if (!meta || meta->domainId==domainId || field.empty()) return;
    if (!meta->hasPublicVars ||
        std::find(meta->publicVars.begin(),meta->publicVars.end(),field)==meta->publicVars.end()) return;
    auto& fields=rt.domains[domainId].wildcardFields;
    for (const auto& [name,id]:meta->slots) {
        if (name!=field || !meta->fieldTypes.count(id)) continue;
        const auto slot=std::make_pair(host,id);
        if (std::find(fields.begin(),fields.end(),slot)==fields.end()) fields.push_back(slot);
    }
}
void as3rt_domain_alias_method(int domainId,uint64_t host,const std::string& from,const std::string& to) {
    if (domainId<=0 || domainId>=int(RT().domains.size()) || tag_of(host)!=10 ||
        from.empty() || to.empty() || from==to) return;
    auto& aliases=RT().domains[domainId].methodAliases;
    for (const auto& item:aliases) if (item.host==host && item.from==from) return;
    aliases.push_back({host,from,to});
}
void as3rt_domain_set_resolver(int domainId, const std::string& name, MissingClassResolver resolver) {
    if (domainId <= 0 || domainId >= int(RT().domains.size()) || name.empty()) return;
    auto& entries = RT().domains[domainId].missingClasses;
    if (resolver) entries.emplace(name, resolver);
    else entries.erase(name);
}
uint64_t as3rt_domain_get_definition(int domainId, const std::string& qname) {
    return RT().findClassInDomain(domainId, qname);
}
bool as3rt_domain_has_definition(int domainId, const std::string& qname) {
    return RT().findClassInDomain(domainId, qname) != 0;
}
// 在指定域中定义类（供 Host/Module Manager 建模块）
uint64_t as3rt_domain_define_class(int domainId, const std::string& qname, const std::string& superName,
                                   const std::vector<std::string>& interfaces) {
    if (domainId < 0 || domainId >= (int)RT().domains.size()) return pack(5, 0);
    std::string nm = qname, sp = superName;
    Runtime::ClassMeta& cm = RT().classMeta[nm];
    cm.name = nm; cm.super = sp;
    cm.interfaces = interfaces;
    uint64_t cls = RT().newObject(nm);
    RT().classHandles.insert(payload(cls));
    uint64_t atom = pack(10, payload(cls));
    // §八 #3：按 class atom 记录元数据，super/接口在目标域内解析为 class atom
    RT().registerAtomMeta(atom, nm, sp, interfaces, domainId);
    RT().bindClass(domainId, nm, atom);
    return atom;
}
void as3rt_domain_add_class_method(int domainId, const std::string& qname, const std::string& name, uint64_t fnAtom) {
    uint64_t c = as3rt_domain_get_definition(domainId, qname);
    if (c) { ++RT().traitRevision; RT().methods[payload(c)][name]=fnAtom; }
}
void as3rt_domain_set_class_ctor(int domainId, const std::string& qname, uint64_t ctorFnAtom) {
    uint64_t c = as3rt_domain_get_definition(domainId, qname);
    if (c) RT().objects[payload(c)]["ctor"] = ctorFnAtom;
}
void as3rt_domain_add_class_slot(int domainId, const std::string& qname, const std::string& name, int slotId) {
    uint64_t atom = as3rt_domain_get_definition(domainId, qname);
    ++RT().traitRevision;
    if (atom && RT().classAtomMeta.count(payload(atom))) {
        int absSlot = slotId + RT().slotsBaseOfAtom(atom);
        Runtime::ClassAtomMeta& am = RT().atomMetaMut(atom);
        am.slots.emplace_back(name, absSlot);
        am.maxSlot = std::max(am.maxSlot, absSlot);
    } else {
        RT().classMeta[qname].slots.emplace_back(name, slotId + RT().superSlotBase(qname));
    }
}
void as3rt_domain_add_class_slot_default(int domainId, const std::string& qname, int slotId, int vkind,
                                         const std::string& strVal, double numVal) {
    uint64_t cls = as3rt_domain_get_definition(domainId, qname);
    if (!cls) return;
    int base = RT().classAtomMeta.count(payload(cls)) ? RT().slotsBaseOfAtom(cls) : RT().superSlotBase(qname);
    ++RT().traitRevision;
    RT().classSlotDefaults[payload(cls)].push_back({slotId+base,RT().slotConstant(vkind,strVal,numVal)});
}
void as3rt_domain_bind_class_index(int domainId, int abcIndex, int classIndex, uint64_t clsAtom) {
    if (domainId < 0 || domainId >= (int)RT().domains.size()) return;
    const uint64_t key=(uint64_t(uint32_t(abcIndex))<<32)|uint32_t(classIndex);
    RT().dom(domainId).indexedClasses[key]=clsAtom;
    RT().dom(domainId).initialized=true;
}
uint64_t as3rt_domain_get_global(int domainId) {
    if (domainId < 0 || domainId >= (int)RT().domains.size()) return RT().getGlobal();
    return RT().globalForDomain(domainId);
}
void as3rt_domain_set_global(int domainId, const std::string& name, uint64_t val) {
    if (domainId < 0 || domainId >= (int)RT().domains.size()) return;
    RT().domains[(size_t)domainId].globals[name] = val;
}
uint64_t as3rt_domain_get_global_prop(int domainId, const std::string& name) {
    if (domainId < 0 || domainId >= (int)RT().domains.size()) return pack(5, 0);
    auto& g = RT().domains[(size_t)domainId].globals;
    auto it = g.find(name);
    return it == g.end() ? pack(5, 0) : it->second;
}
// 卸载/清空域内的类与脚本全局绑定（域内已创建的对象/函数地址仍保留在对象表中，但不再被新查找命中）
void as3rt_domain_clear(int domainId) {
    if (domainId < 0 || domainId >= (int)RT().domains.size()) return;
    Domain& d = RT().domains[(size_t)domainId];
    d.classes.clear();
    d.indexedClasses.clear();
    ++RT().traitRevision;
    ++RT().classRevision;
    d.resolvedNames.clear();
    d.methodAliases.clear();
    d.wildcardFields.clear();
    d.missingClasses.clear();
    d.globals.clear();
    d.memory = 0;
    d.scratch.clear();
    d.globalAtom = 0;
}
// 列出域内全部类名（调试/审计）
std::vector<std::string> as3rt_domain_class_names(int domainId) {
    std::vector<std::string> out;
    if (domainId < 0 || domainId >= (int)RT().domains.size()) return out;
    for (auto& kv : RT().domains[(size_t)domainId].classes) out.push_back(kv.first);
    return out;
}

void as3rt_release() {
    if (g_rt) {
        for (void* p : g_rt->allocations) VirtualFree(p, 0, MEM_RELEASE);
        g_rt->allocations.clear();
        g_rt->closureSymbols.clear();
        g_rt->aotFuncs.clear();
        g_rt->arities.clear();
        g_rt->constantSections.clear();
        ++g_rt->traitRevision;
    }
}

// Enumerate strong VM links between frames. Read backing storage directly
// so the walk cannot execute a getter or create a new bound method.
static void scriptRoots(Runtime& rt,std::vector<uint64_t>& out) {
    out.push_back(rt.globalAtom);
    rt.appendInitializerRoots(out);
    for (const auto& item : rt.globalProps) out.push_back(item.second);
    for (const auto& domain : rt.domains) {
        if (domain.memory) out.push_back(domain.memory);
        out.push_back(domain.globalAtom);
        for (const auto& item : domain.indexedClasses) out.push_back(item.second);
        for (const auto& item : domain.globals) out.push_back(item.second);
        for (const auto& item : domain.classes) out.push_back(item.second);
    }
    for (auto h : rt.classHandles) out.push_back(pack(10, h));
    out.insert(out.end(),rt.splitFunctions.begin(),rt.splitFunctions.end());
    for (const auto& group:rt.classSlotDefaults)
        for (const auto& slot:group.second) out.push_back(slot.value);
    for (const auto& item : rt.classes) out.push_back(item.second);
    // These canonical objects may be held only by the VM between frames.
    for (const auto& item : rt.prototypes) out.push_back(item.second);
    for (const auto& group : rt.nativeMethods) for (const auto& item : group.second) out.push_back(item.second);
    for (const auto& group : rt.getterMap) for (const auto& item : group.second) out.push_back(item.second);
    for (const auto& group : rt.setterMap) for (const auto& item : group.second) out.push_back(item.second);
}

void as3rt_append_roots(std::vector<uint64_t>& out,
                        const std::function<bool(uint64_t, void*, const char*)>& owned) {
    auto& rt=RT();
    scriptRoots(rt,out);
    // Only the embedding host knows which native bindings it can release.
    // Keep unrecognized registrations and their entire outgoing graph.
    size_t used=0;
    for (auto h:rt.nativeCandidates) {
        const auto& binding=static_cast<const Runtime&>(rt).native[h];
        if (!binding.fn) { rt.nativeListed[h]=false; continue; }
        rt.nativeCandidates[used++]=h;
        if (!owned(h,binding.context,nullptr)) out.push_back(pack(7,h));
    }
    rt.nativeCandidates.resize(used);
    for (const auto& group : rt.propHooks)
        for (const auto& hook : group.second)
            if (!owned(group.first, nullptr, hook.first.c_str())) {
                out.push_back(pack(7, group.first));
                break;
            }
}

template<class Emit>
static inline void visitStoredReferences(const Runtime& rt,uint64_t atom,Emit emit,
                                         StorageTrace* trace,bool includeWeakKeys) {
    auto h=payload(atom);
    auto tag=tag_of(atom);
    if (tag==10) {
        if (auto i=rt.prototypes.find(atom);i!=rt.prototypes.end()) emit(i->second);
    } else if (tag>=7 && tag<=9 && !rt.prototypeOwners.empty()) {
        if (auto i=rt.prototypeOwners.find(atom);i!=rt.prototypeOwners.end()) emit(i->second);
    }
    switch (tag) {
    case 7: case 10: {
        if (h>=rt.objects.size()) break;
        if (auto owner=rt.delegateOf(atom)) emit(owner);
        for (const auto& p:rt.objects[h]) emit(p.second);
        if (auto extra=rt.hostData.find(h);extra!=rt.hostData.end())
            for (const auto& p:extra->second) emit(p.second);
        // Only walk each copy-on-write host method table once. No changes
        // to table identity or contents are possible within the scan.
        const auto& methods=rt.methods[h].view();
        if (!methods.empty() && (!trace || trace->visitMethods(&methods)))
            for (const auto& p:methods) emit(p.second);
        for (auto v:rt.slotArrays[h]) emit(v);
        if (!rt.dictionaryKeys.empty())
            if (auto i=rt.dictionaryKeys.find(h);i!=rt.dictionaryKeys.end() &&
                (includeWeakKeys || !rt.weakDictionaries.count(h)))
                for (auto k:i->second.keys) emit(k);
        break;
    }
    case 8: {
        if (h>=rt.funcs.size()) break;
        const auto& f=rt.funcs[h];
        emit(f.recv);
        emit(f.targetAtom);
        for (auto v:f.scopeEnv) emit(scopeValue(v));
        if (!rt.functionFields.empty())
            if (auto i=rt.functionFields.find(h);i!=rt.functionFields.end()) {
                emit(i->second.prototype);
                for (const auto& p:i->second.values) emit(p.second);
            }
        break;
    }
    case 9:
        if (h>=rt.arrays.size()) break;
        for (auto v:rt.arrays[h]) emit(v);
        for (const auto& p:rt.namedEntries(h)) emit(p.second);
        break;
    }
}

void as3rt_append_references(uint64_t atom,std::vector<uint64_t>& out) {
    visitStoredReferences(RT(),atom,[&](uint64_t v){out.push_back(v);},nullptr,false);
}

StorageTrace::StorageTrace():objects(RT().objects.size()),arrays(RT().arrays.size()),
                             functions(RT().funcs.size()) {
    queue.reserve(32768);
}

void StorageTrace::follow(bool includeWeakKeys,size_t end) {
    const auto& rt=RT();
    while (scanned<queue.size() && scanned<end) {
        auto atom=queue[scanned++];
        visitStoredReferences(rt,atom,[this](uint64_t v){push(v);},this,includeWeakKeys);
    }
}


StorageTrace::~StorageTrace() { detach(); }

bool StorageTrace::start() {
    auto& rt=RT();
    if (rt.objects.trial || runtime || !as3rt_can_collect()) return false;
    std::vector<uint64_t> roots;
    scriptRoots(rt,roots);
    for (auto atom:roots) push(atom);
    runtime=&rt;
    rt.objects.trial=rt.methods.trial=rt.slotArrays.trial=this;
    rt.arrays.trial=rt.funcs.trial=this;
    return true;
}

void StorageTrace::grow() {
    const auto& rt=RT();
    objects.resize(rt.objects.size());
    arrays.resize(rt.arrays.size());
    functions.resize(rt.funcs.size());
    // Shared method table addresses are meaningful only inside one pass.
    seenMethods.fill(nullptr);
}

bool StorageTrace::step(size_t budget) {
    grow();
    follow(true,scanned+budget);
    return scanned==queue.size();
}

void StorageTrace::detach() {
    if (runtime && runtime==g_rt && g_rt->objects.trial==this) {
        g_rt->objects.trial=g_rt->methods.trial=g_rt->slotArrays.trial=nullptr;
        g_rt->arrays.trial=g_rt->funcs.trial=nullptr;
    }
    runtime=nullptr;
}

void StorageTrace::finish() {
    detach();
    grow();
    const auto& rt=RT();
    for (auto atom:dirty)
        visitStoredReferences(rt,atom,[this](auto v){push(v);},this,true);
}


bool as3rt_vector_element(uint64_t array,uint64_t& element) {
    if (tag_of(array)!=9) return false;
    auto* type=RT().vectorData[payload(array)].type;
    if (!type) return false;
    element=type->element;
    return true;
}
uint64_t as3rt_vector_class(uint64_t element) { return RT().vectorClass(element); }
bool as3rt_with_uint_vector(uint64_t vector,size_t count,const std::function<void(uint64_t*)>& visit) {
    auto& rt=RT();
    auto index=payload(vector);
    if (tag_of(vector)!=9 || index>=rt.arrays.size()) return false;
    const auto* type=rt.vectorData[index].type;
    if (!type || tag_of(type->initial)!=2 || count>rt.arrays[index].size()) return false;
    visit(rt.arrays[index].data());
    return true;
}
std::vector<std::string> as3rt_array_named_keys(uint64_t array) {
    std::vector<std::string> names;
    if (tag_of(array)==9)
        for (const auto& kv:RT().namedEntries(payload(array))) names.push_back(kv.first);
    return names;
}
std::vector<uint64_t> as3rt_dictionary_keys(uint64_t dict) {
    std::vector<uint64_t> result;
    if (!rtIsDictionary(dict)) return result;
    auto& keys=RT().dictionaryKeys;
    if (auto it=keys.find(payload(dict));it!=keys.end())
        for (auto key:it->second.keys) if (tag_of(key)!=15) result.push_back(key);
    return result;
}
void as3rt_dictionary_weak(uint64_t dict,bool weak) {
    if (!rtIsDictionary(dict)) return;
    if (weak) RT().weakDictionaries.insert(payload(dict));
    else RT().weakDictionaries.erase(payload(dict));
}
bool as3rt_dictionary_is_weak(uint64_t dict) {
    return rtIsDictionary(dict) && RT().weakDictionaries.count(payload(dict))!=0;
}
void as3rt_clear_weak_keys(const std::vector<uint8_t>& objects,const std::vector<uint8_t>& arrays,
                          const std::vector<uint8_t>& functions) {
    auto& rt=RT();
    auto dead=[&](uint64_t atom) {
        const auto tag=tag_of(atom);
        const auto* marked=tag==7 || tag==10 ? &objects : tag==9 ? &arrays : tag==8 ? &functions : nullptr;
        return marked && payload(atom)<marked->size() && !(*marked)[payload(atom)];
    };
    for (auto it=rt.weakDictionaries.begin();it!=rt.weakDictionaries.end();) {
        const auto id=*it;
        if (dead(pack(7,id))) {
            it=rt.weakDictionaries.erase(it);
            continue;
        }
        ++it;
        // Erasure invalidates an empty dictionary table. Use a snapshot
        // so the last key and holes in the enumeration order are safe.
        for (auto key:as3rt_dictionary_keys(pack(7,id)))
            if (dead(key)) rt.eraseDictionary(id,rt.dictionaryName(key));
    }
}

std::vector<ObjectSample> as3rt_sample_objects(size_t first) {
    auto& rt=RT();
    std::vector<ObjectSample> rows;
    std::unordered_map<std::string_view,size_t> index;
    for (auto h=first; h<rt.objects.size(); ++h) {
        const auto& name=rt.objClass[h];
        auto [where,fresh]=index.try_emplace(name,rows.size());
        if (fresh) rows.push_back({name});
        auto& row=rows[where->second];
        ++row.instances;
        row.dynamicFields+=rt.objects[h].size();
        row.nativeBindings+=bool(rt.native[h].fn);
        if (!rt.slotArrays[h].empty()) {
            ++row.withSlots;
            row.slotBytes+=rt.slotArrays[h].capacity()*sizeof(uint64_t);
        }
    }
    return rows;
}

bool as3rt_can_collect() {
    auto& rt=RT();
    return !rt.callDepth && !rt.hasThrown && !rt.definingClass && !ListenerProbe::active;
}

#include "as3rt_pages.inl"

StorageRelease as3rt_release_storage(const std::vector<uint8_t>& objects,
                                     const std::vector<uint8_t>& arrays,
                                     const std::vector<uint8_t>& functions) {
    auto& rt=RT();
    StorageRelease stats;
    if (!as3rt_can_collect() || objects.size()!=rt.objects.size() || arrays.size()!=rt.arrays.size() ||
        functions.size()!=rt.funcs.size()) return stats;
    auto clear=[&](auto& values) {
        stats.vectorBytes+=values.capacity()*sizeof(uint64_t);
        using Vector=std::decay_t<decltype(values)>;
        Vector(values.get_allocator()).swap(values);
    };
    // The identity cache may answer a later read of a *live* method.
    // An unreferenced closure must not strongly retain its old receiver.
    stats.boundEntries=pruneMethodCache(rt,functions);
    rt.functionStorage.sweep(functions,[&](size_t h) {
        if (!rt.funcs.resident(h)) return;
        if (!rt.functionFields.empty()) rt.functionFields.erase(h);
        auto& fn=rt.funcs[h];
        // Do not sweep host trampolines or uncaptured method descriptors.
        // Their addresses can be held in a native dispatch table.
        if (fn.kind!=2 && (fn.kind!=1 || fn.scopeEnv.empty())) return;
        clear(fn.scopeEnv);
        fn.name.reset();
        fn.recv=fn.targetAtom=0;
        ++stats.closures;
    });
    rt.arrayStorage.sweep(arrays,[&](size_t h) {
        if (!rt.arrays.resident(h)) return;
        clear(rt.arrays[h]);
        rt.arrayFields.erase(h);
        rt.vectorData[h].retained=0;
        if (rt.vectorData[h].hasWindow) {
            rt.arrayWindows.erase(h);
            rt.vectorData[h].hasWindow=false;
        }
        ++stats.arrays;
    });
    rt.objectStorage.sweep(objects,[&](size_t h) {
        if (!rt.objects.resident(h)) return;
        // Unknown native bindings are rooted during tracing. The host must
        // have detached an owned binding before its object can be released.
        if (rt.native[h].fn || rt.classHandles.count(h) || rt.propHooks.count(h)) return;
        if (rt.hostData.count(h)) rt.hostData.erase(h);
        if (!rt.delegates.empty()) rt.delegates.erase(h);
        rt.objects[h]=Members{};
        rt.methods[h]=Members{};
        clear(rt.slotArrays.writable(h));
        rt.dictionaryKeys.erase(h);
        rt.objClass.clear(h);
        rt.objClassAtom[h]=0;
        rt.binding[h]={};
        ++stats.objects;
    });
    return stats;
}

std::vector<uint64_t> as3rt_dictionary_object_keys(uint64_t dict) {
    std::vector<uint64_t> result;
    if (!rtIsDictionary(dict)) return result;
    auto& keys = RT().dictionaryKeys;
    if (auto it = keys.find(payload(dict)); it != keys.end())
        for (auto key : it->second.keys) if (tag_of(key) == 7) result.push_back(key);
    return result;
}

void as3rt_dict_erase(uint64_t dict, uint64_t key) {
    if (rtIsDictionary(dict)) RT().eraseDictionary(payload(dict), RT().dictionaryName(key));
}

} // namespace bvn
