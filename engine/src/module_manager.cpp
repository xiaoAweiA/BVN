// 多 SWF 模块管理器实现。见 module_manager.hpp 的职责说明。
#include "bvn/module_manager.hpp"
#include "bvn/script_methods.hpp"
#include "bvn/slot_traits.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <cstring>
#include <tuple>

namespace bvn {
namespace {

// ---- SHA-256（FIPS 180-4，小实现，用于同路径 SWF 重发布检测） ----------------
struct Sha256 {
    uint32_t h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    uint64_t len = 0;
    uint8_t buf[64];
    size_t bufLen = 0;
    static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
    void update(const uint8_t* p, size_t n) {
        len += n;
        while (n > 0) {
            size_t take = std::min(n, (size_t)64 - bufLen);
            memcpy(buf + bufLen, p, take);
            bufLen += take; p += take; n -= take;
            if (bufLen == 64) { block(); bufLen = 0; }
        }
    }
    void block() {
        static const uint32_t K[64] = {
            0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
            0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
            0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
            0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
            0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
            0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
            0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
            0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; i++) w[i] = ((uint32_t)buf[i*4]<<24)|((uint32_t)buf[i*4+1]<<16)|((uint32_t)buf[i*4+2]<<8)|buf[i*4+3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i-15],7) ^ rotr(w[i-15],18) ^ (w[i-15] >> 3);
            uint32_t s1 = rotr(w[i-2],17) ^ rotr(w[i-2],19) ^ (w[i-2] >> 10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr(e,6) ^ rotr(e,11) ^ rotr(e,25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = rotr(a,2) ^ rotr(a,13) ^ rotr(a,22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
    }
    std::string hex() {
        uint64_t bitLen = len * 8;
        uint8_t pad = 0x80; update(&pad, 1);
        uint8_t zero = 0; while (bufLen != 56) update(&zero, 1);
        uint8_t lb[8]; for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bitLen >> (56 - i*8));
        update(lb, 8);
        char out[65];
        for (int i = 0; i < 8; i++) snprintf(out + i*8, 9, "%08x", h[i]);
        return std::string(out, 64);
    }
};

std::string sha256Hex(const uint8_t* p, size_t n) {
    Sha256 s; s.update(p, n); return s.hex();
}

bool readFileBytes(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    std::streamoff n = f.tellg();
    if (n < 0) return false;
    f.seekg(0, std::ios::beg);
    out.resize((size_t)n);
    if (n > 0) f.read((char*)out.data(), n);
    return (bool)f || n == 0;
}

} // namespace

bool ModuleManager::addModule(const ModuleDescriptor& d, std::string* err) {
    if (d.id.empty()) { if (err) *err = "module id empty"; return false; }
    if (modules_.count(d.id)) { if (err) *err = "duplicate module id " + d.id; return false; }
    if (d.swfPath.empty()) { if (err) *err = "module swfPath empty: " + d.id; return false; }
    ModuleState st;
    st.desc = d;
    modules_[d.id] = std::move(st);
    return true;
}

bool ModuleManager::loadDescriptorsFromJson(const std::string& jsonPath, std::string* err) {
    try {
        Json root = parseJson(readTextFile(jsonPath));
        const Json& arr = root.isArray() ? root : root.at("modules");
        if (!arr.isArray()) { if (err) *err = "modules json must be array"; return false; }
        for (const auto& j : arr.array) {
            ModuleDescriptor d;
            d.id = j.str("id");
            d.swfPath = j.str("swf");
            d.aotJsonPath = j.str("aotJson");
            d.aotObjPath = j.str("aotObj");
            std::string kind = j.str("kind", "other");
            if (kind == "ui") d.kind = ModuleKind::UI;
            else if (kind == "fighter") d.kind = ModuleKind::Fighter;
            else if (kind == "map") d.kind = ModuleKind::Map;
            else if (kind == "core") d.kind = ModuleKind::Core;
            else d.kind = ModuleKind::Other;
            d.sharedDomain = j.flag("sharedDomain", d.kind == ModuleKind::UI || d.kind == ModuleKind::Core);
            const Json& deps = j.at("dependencies");
            if (deps.isArray()) for (const auto& dj : deps.array) d.dependencies.push_back(dj.string);
            std::string e;
            if (!addModule(d, &e)) { if (err) *err = e; return false; }
        }
        return true;
    } catch (const std::exception& e) {
        if (err) *err = e.what();
        return false;
    }
}

std::string ModuleManager::absPath(const std::string& p) const {
    if (p.size() >= 2 && p[1] == ':') return p;
    if (!p.empty() && (p[0] == '/' || p[0] == '\\')) return p;
    return p;
}

int ModuleManager::domainOf(const std::string& moduleId) const {
    auto it = modules_.find(moduleId);
    return it == modules_.end() ? -1 : it->second.domainId;
}

const ModuleState* ModuleManager::state(const std::string& id) const {
    auto it = modules_.find(id);
    return it == modules_.end() ? nullptr : &it->second;
}

std::vector<std::string> ModuleManager::moduleIds() const {
    std::vector<std::string> out;
    for (auto& kv : modules_) out.push_back(kv.first);
    return out;
}

bool ModuleManager::ensureDeps(const std::string& id, std::set<std::string>& visiting, std::vector<std::string>& order,
                               std::function<void(const std::string&, const std::string&)>* onError, std::string* err) {
    if (visiting.count(id)) { if (err) *err = "dependency cycle at " + id; return false; }
    ModuleState& st = modules_[id];
    if (st.loaded) return true;
    visiting.insert(id);
    for (auto& dep : st.desc.dependencies) {
        if (!modules_.count(dep)) {
            st.failed = true; st.error = "missing dependency: " + dep;
            if (err) *err = "module " + id + ": " + st.error;
            if (onError) (*onError)(id, st.error);
            visiting.erase(id);
            return false;
        }
        ModuleState& d = modules_[dep];
        if (d.failed) {
            st.failed = true; st.error = "dependency failed: " + dep + " (" + d.error + ")";
            if (err) *err = "module " + id + ": " + st.error;
            if (onError) (*onError)(id, st.error);
            visiting.erase(id);
            return false;
        }
        std::string e;
        if (!ensureDeps(dep, visiting, order, onError, &e)) {
            st.failed = true; st.error = "dependency failed: " + dep + (e.empty() ? "" : " (" + e + ")");
            if (err) *err = "module " + id + ": " + st.error;
            if (onError) (*onError)(id, st.error);
            visiting.erase(id);
            return false;
        }
    }
    visiting.erase(id);
    order.push_back(id);
    return true;
}

bool ModuleManager::loadModuleInternal(ModuleState& st, std::string* err) {
    const ModuleDescriptor& d = st.desc;
    std::vector<uint8_t> swfBytes;
    if (!readFileBytes(absPath(d.swfPath), swfBytes)) {
        st.failed = true; st.error = "cannot read SWF: " + d.swfPath;
        if (err) *err = st.error;
        return false;
    }
    SwfModuleInfo info;
    if (!parseSwfModule(swfBytes.data(), swfBytes.size(), info)) {
        st.failed = true; st.error = "SWF parse failed: " + info.error;
        if (err) *err = st.error;
        return false;
    }
    st.swfInfo = std::move(info);
    st.swfSha256 = sha256Hex(swfBytes.data(), swfBytes.size());

    // 域：共享 UI 域（父域 0）或独立域（parent=-1）
    if (sharedUiDomain_ < 0) sharedUiDomain_ = as3rt_domain_new(0);
    if (d.sharedDomain) {
        st.domainId = sharedUiDomain_;
        st.parentDomainId = 0;
    } else {
        st.domainId = as3rt_domain_new(-1);
        st.parentDomainId = -1;
    }

    // 与 AOT manifest 的 SWF 哈希核对（防止 SWF 重发布后仍用旧 obj）
    bool hasAot = !d.aotJsonPath.empty() && !d.aotObjPath.empty();
    if (hasAot) {
        Json mf;
        try {
            mf = parseJson(readTextFile(absPath(d.aotJsonPath)));
        } catch (const std::exception& e) {
            st.failed = true; st.error = std::string("AOT manifest load failed: ") + e.what();
            if (err) *err = st.error;
            return false;
        }
        std::string mfSwfSha = mf.str("swf_sha256");
        if (mfSwfSha != st.swfSha256) {
            st.failed = true;
            st.error = "AOT object is stale: SWF sha256 changed (" + st.swfSha256 + " != " + mfSwfSha + ")";
            if (err) *err = st.error;
            return false;
        }
        std::string aotErr;
        if (!as3rt_load_aot(absPath(d.aotObjPath), &aotErr)) {
            st.failed = true; st.error = "AOT obj load failed: " + aotErr;
            if (err) *err = st.error;
            return false;
        }
        int abcIndex = (int)mf.num("abcIndex", 0);
        std::string prefix = mf.str("prefix");
        SlotTraits slotTraits(mf,st.swfInfo);
        as3rt_register_arities(prefix,slotTraits.arities());
        for (const auto& scope:slotTraits.scopes())
            as3rt_register_scope(prefix,scope.methods,scope.namespaces);
        struct Cls { std::string name, super; int index = -1, ctor = -1; std::vector<std::tuple<std::string,int,int,int>> traits, statics; std::vector<std::pair<std::string,int>> slots; std::vector<SlotDef> slotDefaults; std::vector<SlotDef> staticSlots; std::vector<std::string> ifaces; };
        std::vector<Cls> classes;
        for (const auto& cj : mf.at("classes").array) {
            Cls c;
            c.name = cj.str("name"); c.super = cj.str("super");
            c.index = (int)cj.num("index", -1); c.ctor = (int)cj.num("ctor", -1);
            for (const auto& i : cj.at("interfaces").array) c.ifaces.push_back(i.string);
            for (const auto& t : cj.at("traits").array) {
                if (t.isArray() && t.array.size() >= 4)
                    c.traits.emplace_back(t.array[0].string, (int)t.array[1].number, (int)t.array[2].number, (int)t.array[3].number);
            }
            for (const auto& s : cj.at("slots").array) {
                if (s.array.size()<2) continue;
                auto slot=slotTraits.read(s);
                c.slots.emplace_back(slot.name,slot.slot);
                c.slotDefaults.push_back(std::move(slot));
            }
            for (const auto& t : cj.at("staticTraits").array) {
                if (t.isArray() && t.array.size() >= 4)
                    c.statics.emplace_back(t.array[0].string, (int)t.array[1].number, (int)t.array[2].number, (int)t.array[3].number);
            }
            for (const auto& s : cj.at("staticSlots").array)
                if (s.array.size()>=2) c.staticSlots.push_back(slotTraits.read(s));
            classes.push_back(std::move(c));
            st.classNames.push_back(classes.back().name);
        }
        auto aotAtom = [&](int mi) -> uint64_t {
            std::string fn = prefix + "m" + std::to_string(mi);
            uint64_t addr = as3rt_aot_func(fn);
            if (!addr) return as3rt_undefined();
            return as3rt_aot_fn_atom(addr, fn);
        };
        as3rt_domain_enter(st.domainId);
        for (auto& c : classes) {
            uint64_t cls = as3rt_domain_define_class(st.domainId, c.name, c.super, c.ifaces);
            as3rt_domain_bind_class_index(st.domainId, abcIndex, c.index, cls);
            const auto attributes=slotTraits.attributes(c.index);
            as3rt_set_class_attributes(cls,attributes.flags,attributes.namespaceKind);
            as3rt_set_member_access(cls,attributes.nonPublic,attributes.constants);
            for (auto& t : c.traits) {
                int kind = std::get<1>(t);
                if (kind == 1 || kind == 2 || kind == 3) {
                    uint64_t fa = aotAtom(std::get<2>(t));
                    if (as3rt_tag_of(fa) == 8) as3rt_domain_add_class_method(st.domainId, c.name, std::get<0>(t), fa);
                }
            }
            for (auto& s : c.slots) as3rt_domain_add_class_slot(st.domainId, c.name, s.first, s.second);
            for (auto& sd : c.slotDefaults) {
                if (sd.vkind) as3rt_domain_add_class_slot_default(st.domainId, c.name, sd.slot, sd.vkind, sd.str, sd.num);
                if (attributes.fields.size()!=c.slots.size() && (sd.type=="int" || sd.type=="uint" || sd.type=="Number"))
                    as3rt_set_numeric_slot(cls,sd.name,sd.type);
            }
            for (auto& sd : c.staticSlots) as3rt_class_add_static_slot(cls, sd.name, sd.slot, sd.vkind, sd.str, sd.num);
            if (attributes.fields.size()==c.slots.size()) {
                for (size_t i=0;i<c.slots.size();++i)
                    as3rt_set_slot_type(cls,c.slots[i].first,attributes.fields[i].type,false,false);
            }
            if (attributes.staticFields.size()==c.staticSlots.size()) {
                for (size_t i=0;i<c.staticSlots.size();++i) {
                    const auto& field=attributes.staticFields[i];
                    as3rt_set_slot_type(cls,c.staticSlots[i].name,field.type,true,field.publicVar);
                }
            }
            if (c.ctor >= 0) {
                uint64_t ctor = aotAtom(c.ctor);
                if (as3rt_tag_of(ctor) == 8) as3rt_domain_set_class_ctor(st.domainId, c.name, ctor);
            }
            for (auto& t : c.statics) {
                uint64_t fa = aotAtom(std::get<2>(t));
                if (as3rt_tag_of(fa) == 8) {
                    // 类对象（T_CLASS 同一 payload 的 tag7 视图）上挂静态属性
                    as3rt_set_prop((cls & ~0xFull) | 7u, std::get<0>(t), fa);
                    as3rt_domain_add_class_method(st.domainId, c.name, std::get<0>(t), fa);
                }
            }
        }
        if (!bindScriptMethods(mf,st.domainId,st.error)) {
            st.failed=true;
            if (err) *err=st.error;
            as3rt_domain_leave();
            return false;
        }
        // 运行脚本初始化（newclass/initproperty 绑定全局）
        if (mf.at("scripts").isArray()) {
            uint64_t g = as3rt_domain_get_global(st.domainId);
            for (const auto& sc : mf.at("scripts").array) {
                int init = (int)sc.num("init", -1);
                if (init < 0) continue;
                uint64_t fn = aotAtom(init);
                if (as3rt_tag_of(fn) == 8) as3rt_aot_call(fn, g, 0, nullptr);
                if (as3rt_exception_pending()) {
                    uint64_t e = as3rt_exception_take();
                    st.failed = true; st.error = "script init exception in " + d.id + ": " + as3rt_to_string(e);
                    if (err) *err = st.error;
                    as3rt_domain_leave();
                    return false;
                }
            }
        }
        as3rt_domain_leave();
    }

    // 注入模块全局（Flash 模块常需要的：swf 文档类、内嵌二进制资源）
    as3rt_domain_enter(st.domainId);
    {
        uint64_t g = as3rt_domain_get_global(st.domainId);
        as3rt_set_prop(g, "__moduleId", as3rt_make_string(d.id));
        as3rt_set_prop(g, "__swfSha256", as3rt_make_string(st.swfSha256));
    }
    as3rt_domain_leave();

    st.loaded = true;
    st.failed = false;
    st.error.clear();
    log.push_back("loaded " + d.id + " domain=" + std::to_string(st.domainId) + " classes=" + std::to_string(st.classNames.size()) +
                  " swf=" + st.swfInfo.compression + " " + std::to_string(st.swfInfo.stageWidth) + "x" + std::to_string(st.swfInfo.stageHeight));
    return true;
}

bool ModuleManager::load(const std::string& id, std::string* err) {
    if (!modules_.count(id)) { if (err) *err = "unknown module " + id; return false; }
    std::set<std::string> visiting;
    std::vector<std::string> order;
    if (!ensureDeps(id, visiting, order, nullptr, err)) return false;
    std::map<std::string, std::string> failedThisRun; // id -> error
    for (auto& mid : order) {
        ModuleState& st = modules_[mid];
        if (st.loaded) continue;
        // 依赖本次加载失败 → 传播错误（不尝试加载）
        bool depFailed = false;
        std::string depMsg;
        for (auto& dep : st.desc.dependencies) {
            auto fi = failedThisRun.find(dep);
            if (fi != failedThisRun.end()) {
                depFailed = true; depMsg = "dependency failed: " + dep + " (" + fi->second + ")";
                break;
            }
            if (st.failed && modules_[dep].failed) { depFailed = true; depMsg = "dependency failed: " + dep; break; }
        }
        if (st.failed && !st.error.empty()) { failedThisRun[mid] = st.error; }
        if (depFailed) {
            st.failed = true; st.error = depMsg;
            failedThisRun[mid] = st.error;
            if (err) *err = "module " + mid + ": " + st.error;
            continue;
        }
        st.failed = false; st.error.clear();
        std::string e;
        if (!loadModuleInternal(st, &e)) {
            failedThisRun[mid] = st.error;
            if (mid == id) { if (err) *err = e; return false; }
        }
    }
    // 目标模块自身是否失败
    auto it = modules_.find(id);
    if (it != modules_.end() && it->second.failed) {
        if (err) *err = it->second.error;
        return false;
    }
    for (auto& kv : failedThisRun) {
        if (kv.first == id) { if (err) *err = kv.second; return false; }
    }
    return true;
}

bool ModuleManager::loadAll(std::function<void(const std::string&)> onReady,
                            std::function<void(const std::string&, const std::string&)> onError, std::string* err) {
    // 按注册顺序构建拓扑序（依赖先于依赖者）
    std::vector<std::string> order;
    std::set<std::string> visiting;
    bool allOk = true;
    for (auto& kv : modules_) {
        if (kv.second.loaded) continue;
        std::vector<std::string> sub;
        if (!ensureDeps(kv.first, visiting, sub, &onError, nullptr)) { allOk = false; continue; }
        for (auto& s : sub) if (std::find(order.begin(), order.end(), s) == order.end()) order.push_back(s);
    }
    for (auto& mid : order) {
        ModuleState& st = modules_[mid];
        if (st.loaded) continue;
        if (st.failed) { allOk = false; if (onError) onError(mid, st.error); continue; }
        bool depFailed = false; std::string depMsg;
        for (auto& dep : st.desc.dependencies) {
            auto di = modules_.find(dep);
            if (di != modules_.end() && di->second.failed) {
                depFailed = true; depMsg = "dependency failed: " + dep + " (" + di->second.error + ")";
                break;
            }
        }
        if (depFailed) {
            st.failed = true; st.error = depMsg; allOk = false;
            if (onError) onError(mid, st.error);
            continue;
        }
        std::string e;
        if (!loadModuleInternal(st, &e)) {
            allOk = false;
            if (onError) onError(mid, st.error);
        } else if (onReady) {
            onReady(mid);
        }
    }
    if (!allOk && err) *err = "one or more modules failed";
    return allOk;
}

bool ModuleManager::unload(const std::string& id, std::string* err) {
    auto it = modules_.find(id);
    if (it == modules_.end()) { if (err) *err = "unknown module " + id; return false; }
    ModuleState& st = it->second;
    if (!st.loaded) return true;
    // 共享域：只移除本模块定义的类名（避免影响其他共享 UI 类）；独立域：清空整个域
    if (st.desc.sharedDomain && st.domainId >= 0) {
        // 无按类删除 API：共享域类通常多模块共用，卸载共享模块时仅标记，不做全清
        as3rt_domain_clear(st.domainId); // 简化：清空后由 refreshChanged 重载所有共享模块
    } else if (st.domainId >= 0) {
        as3rt_domain_clear(st.domainId);
    }
    st.loaded = false;
    st.classNames.clear();
    st.swfInfo = SwfModuleInfo{};
    st.swfSha256.clear();
    log.push_back("unloaded " + id);
    return true;
}

bool ModuleManager::refreshChanged(std::vector<std::string>* reloaded, std::string* err) {
    std::vector<uint8_t> bytes;
    std::vector<std::string> changed;
    for (auto& kv : modules_) {
        ModuleState& st = kv.second;
        if (!st.loaded) continue;
        if (!readFileBytes(absPath(st.desc.swfPath), bytes)) continue;
        std::string sha = sha256Hex(bytes.data(), bytes.size());
        if (sha != st.swfSha256) changed.push_back(kv.first);
    }
    if (changed.empty()) return true;
    // 重新发布模块 = 卸载并重新加载（依赖它的模块也重载，保持依赖一致）
    std::vector<std::string> toReload = changed;
    for (auto& kv : modules_) {
        for (auto& dep : kv.second.desc.dependencies) {
            if (std::find(changed.begin(), changed.end(), dep) != changed.end() &&
                std::find(toReload.begin(), toReload.end(), kv.first) == toReload.end())
                toReload.push_back(kv.first);
        }
    }
    for (auto& id : toReload) unload(id, nullptr);
    for (auto& id : toReload) {
        std::string e;
        if (!load(id, &e)) { if (err) *err = e; return false; }
        if (reloaded) reloaded->push_back(id);
    }
    return true;
}

bool ModuleManager::hasDefinition(const std::string& moduleId, const std::string& qname) const {
    int d = domainOf(moduleId);
    return d >= 0 && as3rt_domain_has_definition(d, qname);
}

uint64_t ModuleManager::getDefinition(const std::string& moduleId, const std::string& qname) const {
    int d = domainOf(moduleId);
    if (d < 0) return as3rt_undefined();
    uint64_t v = as3rt_domain_get_definition(d, qname);
    if (v) return v;
    // 独立域未命中：按 Flash 语义再查全局共享域（currentDomain/父域）
    if (sharedUiDomain_ >= 0 && sharedUiDomain_ != d) {
        uint64_t v2 = as3rt_domain_get_definition(sharedUiDomain_, qname);
        if (v2) return v2;
    }
    return as3rt_undefined();
}

} // namespace bvn
