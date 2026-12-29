#include "bvn/slot_traits.hpp"
#include "bvn/abc_string.hpp"
#include <memory>
#include <cmath>
#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <unordered_map>

namespace bvn {
namespace {
enum Kind : uint8_t { Any=0, Reference, Number, Signed, Unsigned, Boolean, String, Object };
constexpr const char* names[]{"*", "reference", "Number", "int", "uint", "Boolean", "String", "Object"};
Kind classify(std::string_view name) {
    for (unsigned k=Number;k<=Object;++k)
        if (name==names[k]) return Kind(k);
    return name=="*" ? Any : Reference;
}

// The legacy index uses the same concatenation as compiler/avm2/aot_build.py,
// including the reserved zero entry of each DoABC.
class Pool {
    const std::vector<uint8_t>& data;
    size_t pos=4;
    size_t methodCount_=0;
    struct Invalid {};
    void check(size_t n) const {
        if (pos>data.size() || n>data.size()-pos) throw Invalid{};
    }
    uint8_t byte() { check(1); return data[pos++]; }
    uint32_t value() {
        uint32_t n=0;
        for (int shift=0;shift<=28;shift+=7) {
            auto b=byte();
            n|=uint32_t(b&127)<<shift;
            if (!(b&128)) return n;
        }
        throw Invalid{};
    }
    size_t count(bool reserved=true) {
        auto n=value();
        if (n && reserved) --n;
        check(n);
        if (n>4194304) throw Invalid{};
        return n;
    }
    void skipIndices(bool reserved=true) {
        for (size_t i=count(reserved);i;--i) value();
    }
    template<class Visitor> bool strings(Visitor visit) {
        skipIndices(); // int
        skipIndices(); // uint
        auto bytes=8*count();
        check(bytes);
        pos+=bytes;
        for (size_t i=count();i;--i) {
            const size_t n=value();
            check(n);
            if (!visit(std::string_view(reinterpret_cast<const char*>(data.data()+pos),n))) return false;
            pos+=n;
        }
        return true;
    }
public:
    explicit Pool(const std::vector<uint8_t>& src,std::string id={}):data(src),id_(std::move(id)) {}
    bool hasNoncanonicalText() {
        try {
            return !strings([](std::string_view raw) { return normalizedAbcText(raw).empty(); });
        } catch (const Invalid&) {
            return true;
        }
    }
    bool append(std::vector<uint8_t>& out) {
        try {
            // Views borrow the immutable DoABC bytes for this scan only.
            // Copy only the exceptional names that survive the pool.
            strings_.resize(1);
            strings([&](std::string_view raw) {
                auto text=normalizedAbcText(raw);
                if (text.empty()) strings_.push_back(raw);
                else {
                    decoded_.push_back(std::make_unique<std::string>(std::move(text)));
                    strings_.emplace_back(*decoded_.back());
                }
                return true;
            });
            const auto& strings=strings_;
            std::vector<uint8_t> global{1},namespaceKinds{0};
            for (size_t i=count();i;--i) {
                const auto k=byte();
                const auto id=value();
                namespaceKinds.push_back(k);
                uris_.push_back(id<strings.size()?strings[id]:std::string_view{});
                global.push_back((k==0x16 || k==0x08) && id<strings.size() && strings[id].empty());
                // Private namespace identity includes its defining DoABC and
                // pool index, even if its URI is empty. Static protected names
                // in derived classes also admit their instance counterparts.
                auto ns=std::string(1,char(k==0x1a ? 0x18 : k));
                if (k==5) ns+=id_+std::to_string(namespaces_.size());
                else if (id<strings.size()) ns+=strings[id];
                namespaces_.push_back(std::move(ns));
            }
            for (size_t i=count();i;--i) {
                auto& group=sets_.emplace_back();
                for (size_t j=count(false);j;--j) {
                    const auto ns=value();
                    if (ns<global.size() && !global[ns]) group.push_back(ns);
                }
            }
            out.push_back(Any);
            for (size_t i=count();i;--i) {
                auto k=byte();
                uint8_t type=Reference;
                names_.emplace_back();
                switch (k) {
                    case 0x07: case 0x0d: {
                        auto ns=value(),name=value();
                        auto& q=names_.back();
                        if (ns<namespaceKinds.size()) {
                            q.kind=namespaceKinds[ns];
                            q.index=ns;
                            q.global=global[ns]!=0;
                        }
                        if (name<strings.size()) q.text=strings[name];
                        if (q.global && name<strings.size()) type=q.text.empty() ? Any : classify(q.text);
                        break;
                    }
                    case 0x09: case 0x0e: {
                        auto name=value();
                        value();
                        if (name<strings.size()) {
                            names_.back().text=strings[name];
                            type=strings[name].empty() ? Any : classify(strings[name]);
                        }
                        break;
                    }
                    case 0x0f: case 0x10: value(); break;
                    case 0x1b: case 0x1c:
                        names_.back().late=value();
                        haveLate_=true;
                        break;
                    case 0x11: case 0x12: break;
                    case 0x1d: {
                        auto base=value();
                        size_t args=count(false);
                        for (size_t p=0;p<args;++p) {
                            auto arg=value();
                            if (args==1) {
                                names_.back().base=base;
                                names_.back().argument=arg;
                            }
                        }
                        break;
                    }
                    default: throw Invalid{};
                }
                out.push_back(type);
            }
            return true;
        } catch (Invalid&) {
            return false;
        }
    }
    // Read metadata separately. Pre-flag manifests still need to
    // distinguish sealed instances, private class names and script blocks.
    bool definitions(std::vector<ClassAttributes>& classes,size_t& scriptCount,
                     std::vector<MethodArity>* signatures=nullptr) {
        try {
            methodCount_=count(false);
            if (methodCount_>(data.size()-pos)/4) throw Invalid{};
            for (size_t i=methodCount_;i;--i) {
                const auto params=count(false);
                const auto signature=pos;
                bool untyped=value()==0; // return type
                for (size_t j=0;j<params;++j) if (value()!=0) untyped=false;
                value();
                const auto flags=byte();
                const auto optional=(flags&8) ? count(false) : 0;
                if (optional>params) throw Invalid{};
                for (size_t j=optional;j;--j) { value(); byte(); }
                if (flags&128) for (size_t j=0;j<params;++j) value();
                if (signatures) {
                    methods_.push_back({signature,params,params-optional});
                    constexpr int varargs=0x01|0x04|0x10;
                    // AVM2 relaxes fully untyped, non-optional newfunction
                    // closures and accepts extra arguments on zero-arity
                    // closures. A bound method retains its declared signature.
                    const bool loose=!params || (untyped && !(flags&8));
                    signatures->push_back({int(params-optional),(flags&varargs)?-1:int(params),loose,bool(flags&1),int(params)});
                }
            }
            for (size_t i=count(false);i;--i) {
                if (signatures) metadata_.push_back(pos);
                value();
                for (size_t j=count(false);j;--j) { value(); value(); }
            }
            const auto size=count(false);
            for (size_t i=0;i<size;++i) {
                const auto name=value();
                value();
                const auto flags=byte();
                if (flags&8) value();
                skipIndices(false);
                auto ctor=value();
                ClassAttributes attrs{flags,name<names_.size() ? int(names_[name].kind) : 0};
                if (signatures) {
                    attrs.reflection=std::make_shared<ClassReflection>();
                    if (!(flags&4)) method(attrs.reflection->instance,ReflectionMember::Constructor,"",ctor);
                }
                skipTraits(&attrs,nullptr,signatures?&attrs.reflection->instance:nullptr,bool(flags&4));
                classes.push_back(std::move(attrs));
            }
            for (size_t i=0;i<size;++i) {
                value();
                auto& owner=classes[classes.size()-size+i];
                skipTraits(nullptr,&owner.staticFields,signatures?&owner.reflection->statics:nullptr);
            }
            scriptCount=count(false);
            return true;
        } catch (Invalid&) {
            return false;
        }
    }
    // Existing AOT calls carry the runtime key but not the MultinameL
    // index. Recover it from the same checked ABC without relinking. A
    // method using different sets cannot safely inherit either one's rights.
    void readScopes(size_t scripts,size_t limit,std::vector<DynamicScope>& out) {
        if (!haveLate_ || limit<methodCount_) return;
        const auto first=out.size();
        try {
            for (;scripts;--scripts) { value(); skipTraits(); }
            std::unordered_map<uint32_t,size_t> groups;
            for (size_t i=count(false);i;--i) {
                const auto method=value();
                if (method>=methodCount_) throw Invalid{};
                for (int j=0;j<4;++j) value();
                const auto bytes=value();
                check(bytes);
                const auto end=pos+bytes;
                const auto group=lateScope(end);
                pos=end;
                if (group && group<sets_.size() && !sets_[group].empty()) {
                    auto [it,added]=groups.emplace(group,out.size());
                    if (added) {
                        auto& entry=out.emplace_back();
                        for (auto id:sets_[group]) entry.namespaces.push_back(namespaces_[id]);
                    }
                    out[it->second].methods.push_back(limit-methodCount_+method);
                }
                for (size_t j=count(false);j;--j)
                    for (int k=0;k<5;++k) value();
                skipTraits();
            }
            if (pos!=data.size()) throw Invalid{};
        } catch (Invalid&) { out.resize(first); }
    }
    enum Body : uint8_t { Unknown, Empty, Constant, Forward, Code };
    // Only a complete, recognized body is a declaration. In particular,
    // an initializer containing a write, call, branch or catch stays local.
    static Body bodyShape(std::string_view bytes) {
        if (bytes.substr(0,2)=="\xd0\x30") bytes.remove_prefix(2); // local0, pushscope
        if (bytes=="\x47") return Empty;
        if (bytes=="\x20\x48" || bytes=="\x26\x48" || bytes=="\x27\x48" ||
            bytes==std::string_view("\x24\x00\x48",3) || bytes=="\x24\x01\x48")
            return Constant; // null, true, false, 0 or 1
        if (bytes==std::string_view("\xd0\x49\x00\x47",4) ||
            bytes=="\xd0\xd1\x49\x01\x47") return Forward; // super() or super(arg)
        return Code;
    }
    bool scanBodies(std::vector<uint8_t>& result) {
        try {
            std::vector<uint8_t> types;
            std::vector<ClassAttributes> classes;
            size_t n=0;
            if (!append(types) || !definitions(classes,n)) return false;
            for (;n;--n) { value(); skipTraits(); }
            const size_t first=result.size();
            result.resize(first+methodCount_,Unknown);
            for (size_t i=count(false);i;--i) {
                const size_t method=value();
                if (method>=methodCount_ || result[first+method]!=Unknown) return false;
                for (int j=0;j<4;++j) value();
                auto bytes=value();
                check(bytes);
                Body shape=bodyShape(std::string_view(reinterpret_cast<const char*>(data.data()+pos),bytes));
                pos+=bytes;
                for (size_t j=count(false);j;--j) {
                    shape=Code;
                    for (int k=0;k<5;++k) value();
                }
                skipTraits();
                result[first+method]=shape;
            }
            return pos==data.size();
        } catch (Invalid&) {
            return false;
        }
    }
private:
    struct QName {
        std::string_view text;
        uint32_t index=0,late=0,base=0,argument=0;
        uint8_t kind=0;
        bool global=false;
    };
    std::string id_;
    bool haveLate_=false;
    std::vector<std::string> namespaces_{1};
    std::vector<std::string_view> uris_{1};
    // Reconstruct TypeName parameters from the original ABC. Older AOT
    // manifests store only the generic class (Vector) and a pool index.
    std::string declaredType(uint32_t id,int depth=0) const {
        if (!id) return "*";
        if (id>=names_.size() || depth>=32) return {};
        const auto& q=names_[id];
        if (q.base) {
            if (q.base>=names_.size() || names_[q.base].base) return {};
            auto base=declaredType(q.base,depth+1);
            auto arg=declaredType(q.argument,depth+1);
            return base.empty() || arg.empty() ? std::string{} : base+".<"+arg+">";
        }
        if (q.text.empty()) return {};
        if (q.index<uris_.size() && !uris_[q.index].empty())
            return std::string(uris_[q.index])+":"+std::string(q.text);
        return std::string(q.text);
    }
    std::vector<std::vector<uint32_t>> sets_{1};
    std::vector<QName> names_{1};
    uint32_t lateScope(size_t end) {
        // Operand shapes in compiler/avm2/opcodes.py, indexed by opcode. Digits
        // count U30s. B is one byte, J a branch, S a switch and D debug.
        static constexpr char formats[]=
            "-00011101000JJJJ" "JJJJJJJJJJJS0000"  // 00
            "0010B10000001111" "012--0000000000-"  // 20
            "11122220012-2-22" "00011110111--111"  // 40
            "11110B111-1-1111" "000000000000----"  // 60
            "1000001000------" "00101000--------"  // 80
            "0000000000000000" "00100-----------"  // a0
            "00110000--------" "00000000--------"  // c0
            "---------------D" "1110------------"; // e0
        static_assert(sizeof(formats)==257);
        uint32_t group=0;
        while (pos<end) {
            const auto op=byte();
            switch (formats[op]) {
                case '0': break;
                case '1': {
                    const auto id=value();
                    if (op!=0x61 && op!=0x66 && op!=0x68 && op!=0x6a) break;
                    if (id>=names_.size()) return 0;
                    const auto next=names_[id].late;
                    if (next && group && group!=next) return 0;
                    if (next) group=next;
                    break;
                }
                case '2': value(); value(); break;
                case 'B': ++pos; break;
                case 'J': pos+=3; break;
                case 'S': {
                    pos+=3;
                    const size_t n=size_t(value())+1;
                    if (pos>end || n>(end-pos)/3) return 0;
                    pos+=n*3;
                    break;
                }
                case 'D': byte(); value(); byte(); value(); break;
                default: return 0;
            }
        }
        return pos==end ? group : 0;
    }
    struct Signature { size_t offset,total,required; };
    std::vector<Signature> methods_;
    // Views used for reflection and access checks stay stable even when
    // the containing vector grows or the pool is moved.
    std::vector<std::unique_ptr<std::string>> decoded_;
    std::vector<std::string_view> strings_;
    std::vector<size_t> metadata_;
    size_t reflectionBytes_=0;
    // Cap expanded data, including a hostile input that reuses a long
    // string or one signature for many members. A declaration may appear
    // at more than one trait index.
    std::string reflectionText(std::string_view text) {
        constexpr size_t limit=32*1024*1024;
        if (text.size()>limit || reflectionBytes_>limit-text.size()) throw Invalid{};
        reflectionBytes_+=text.size();
        return std::string(text);
    }
    std::string stringValue(uint32_t index) {
        if (index>=strings_.size()) throw Invalid{};
        return reflectionText(strings_[index]);
    }
    void metadata(uint32_t index,ReflectionMember& member) {
        if (index>=metadata_.size()) throw Invalid{};
        auto restore=pos;
        pos=metadata_[index];
        auto& item=member.metadata.emplace_back();
        item.name=stringValue(value());
        const auto n=count(false);
        for (size_t i=0;i<n;++i) item.args.emplace_back(stringValue(value()),"");
        for (auto& pair:item.args) pair.second=stringValue(value());
        pos=restore;
    }
    ReflectionMember* method(std::vector<ReflectionMember>& members,ReflectionMember::Kind kind,
                             std::string_view name,uint32_t index) {
        if (index>=methods_.size()) throw Invalid{};
        const auto& sig=methods_[index];
        if (kind==ReflectionMember::Constructor && !sig.total) return nullptr;
        auto restore=pos;
        pos=sig.offset;
        auto& m=members.emplace_back();
        m.kind=kind;
        m.name=reflectionText(name);
        m.required=sig.required;
        m.type=reflectionText(declaredType(value()));
        for (size_t i=0;i<sig.total;++i) m.parameters.push_back(reflectionText(declaredType(value())));
        if (m.kind==ReflectionMember::Setter && !m.parameters.empty()) m.type=m.parameters.front();
        if (kind==ReflectionMember::Getter || kind==ReflectionMember::Setter) m.parameters.clear();
        pos=restore;
        return &m;
    }
    void skipTraits(ClassAttributes* instance=nullptr,std::vector<FieldType>* statics=nullptr,
                    std::vector<ReflectionMember>* members=nullptr,bool iface=false) {
        struct Member { uint32_t ns=0; bool global=false,constant=false; };
        std::unordered_map<std::string_view,Member> access;
        for (size_t n=count(false);n;--n) {
            auto id=value();
            auto flags=byte();
            const auto* qname=(members && id<names_.size())?&names_[id]:nullptr;
            const bool exposed=qname && !qname->text.empty() &&
                ((qname->kind==0x16 && qname->global) || (iface && qname->kind==0x08));
            ReflectionMember* reflected=nullptr;
            if (instance && id<names_.size()) {
                const auto& q=names_[id];
                if (q.kind && !q.text.empty()) {
                    // A public declaration of the same local name wins.
                    auto& m=access[q.text];
                    if (q.global || !m.global) m={q.index,q.global,(flags&15)==6};
                }
            }
            switch (flags&15) {
                case 0: case 6: {
                    value();
                    const auto type=value();
                    if (instance || statics) {
                        auto& fields=instance ? instance->fields : *statics;
                        const bool pub=id<names_.size() && names_[id].global &&
                                       names_[id].kind==0x16 && (flags&15)==0;
                        fields.push_back({declaredType(type),pub});
                    }
                    if (exposed && (flags&15)==6) {
                        reflected=&members->emplace_back();
                        reflected->kind=ReflectionMember::Constant;
                        reflected->name=reflectionText(qname->text);
                        reflected->type=reflectionText(declaredType(type));
                    }
                    if (value()) byte();
                    break;
                }
                case 1: case 2: case 3: {
                    value();
                    auto idx=value();
                    if (exposed) {
                        auto kind=(flags&15)==1?ReflectionMember::Method:
                                  (flags&15)==2?ReflectionMember::Getter:ReflectionMember::Setter;
                        reflected=method(*members,kind,qname->text,idx);
                    }
                    break;
                }
                case 4: case 5:
                    value(); value();
                    break;
                default: throw Invalid{};
            }
            if (flags&64) for (size_t i=count(false);i;--i) {
                const auto index=value();
                if (reflected) metadata(index,*reflected);
            }
        }
        for (const auto& [name,m]:access) {
            if (!m.global) instance->nonPublic.emplace_back(name,namespaces_[m.ns]);
            if (m.constant) instance->constants.emplace_back(name);
        }
    }
};
}

bool SlotTraits::hasNoncanonicalText(const SwfModuleInfo& movie) {
    for (const auto& block:movie.abcBlocks)
        if (Pool(block.second).hasNoncanonicalText()) return true;
    return false;
}

SlotTraits::SlotTraits(const Json& manifest,const SwfModuleInfo& movie):manifest_(manifest) {
    const auto& classes=manifest.at("classes").array;
    const auto& scripts=manifest.at("scripts").array;
    // Old and new manifests both use the exact SWF for function signatures.
    bool metadata=true;
    for (size_t block=0;block<movie.abcBlocks.size();++block) {
        Pool pool(movie.abcBlocks[block].second,manifest.str("prefix")+"#"+std::to_string(block)+":");
        if (!pool.append(types_)) {
            types_.clear();
            metadata=false;
            break;
        }
        size_t count=0;
        if (!pool.definitions(classes_,count,&arities_)) {
            metadata=false;
            break;
        }
        if (count<=scripts.size()-blocks_.size()) blocks_.insert(blocks_.end(),count,block);
        pool.readScopes(count,arities_.size(),scopes_);
    }
    if (!metadata) { arities_.clear(); scopes_.clear(); }
    // Old manifests have no slot hints. Reject malformed or inapplicable
    // entries without changing the arity or normal method implementation.
    for (const auto& row:manifest.at("slotReads").array) {
        const auto& a=row.array;
        if (a.size()!=3 || !a[0].isNumber() || !a[1].isNumber() || !a[2].isString()) continue;
        const auto id=a[0].number, slot=a[1].number;
        if (!(id>=0 && id<arities_.size() && slot>=1 && slot<=65535) ||
            std::floor(id)!=id || std::floor(slot)!=slot) continue;
        auto& signature=arities_[size_t(id)];
        if (signature.minimum || signature.maximum || signature.needsArguments || signature.declared) continue;
        constexpr SlotRead::Kind kinds[]{SlotRead::Any,SlotRead::None,SlotRead::Number,SlotRead::Signed,
                                         SlotRead::Unsigned,SlotRead::Boolean,SlotRead::String,SlotRead::Object};
        const auto kind=kinds[classify(a[2].string)];
        if (kind!=SlotRead::None) signature.read={uint16_t(slot),kind};
    }
    if (!metadata || classes_.size()!=classes.size()) classes_.clear();
    if (!metadata || blocks_.size()!=scripts.size()) blocks_.clear();
}

bool SlotTraits::isDeclaration(int index,const SwfModuleInfo& movie) {
    const auto& classes=manifest_.at("classes").array;
    if (index<0 || size_t(index)>=classes.size()) return false;
    const auto& c=classes[index];
    const auto attrs=attributes(index);
    if (attrs.namespaceKind!=0x16 || attrs.flags<0 || c.num("index",-1)!=index ||
        !c.at("staticSlots").array.empty() || !c.at("staticTraits").array.empty()) return false;
    if (!checkedBodies_) {
        checkedBodies_=true;
        for (const auto& block:movie.abcBlocks) {
            if (!Pool(block.second).scanBodies(bodies_)) {
                bodies_.clear();
                break;
            }
        }
    }
    auto body=[&](double i) -> uint8_t {
        return i>=0 && i<bodies_.size() && i==std::trunc(i) ? bodies_[size_t(i)] : Pool::Code;
    };
    if (body(c.num("cinit",-1))!=Pool::Empty) return false;
    const bool interfaceType=(attrs.flags&4)!=0;
    if (body(c.num("ctor",-1))!=(interfaceType ? Pool::Unknown : Pool::Forward)) return false;
    const auto& traits=c.at("traits").array;
    // A record with just data fields is usable as-is, not an API shell.
    if (traits.empty() && !c.at("slots").array.empty()) return false;
    for (const auto& t:traits) {
        if (t.array.size()<3 || !t.array[2].isNumber()) return false;
        const auto code=body(t.array[2].number);
        if (interfaceType ? code!=Pool::Unknown : code!=Pool::Empty && code!=Pool::Constant)
            return false;
    }
    return true;
}

ClassAttributes SlotTraits::attributes(int index) const {
    if (index<0) return {};
    if (size_t(index)<classes_.size()) return classes_[index];
    const auto& classes=manifest_.at("classes").array;
    if (size_t(index)>=classes.size()) return {};
    return {int(classes[index].num("instanceFlags",-1)),int(classes[index].num("namespaceKind",0))};
}
size_t SlotTraits::scriptBlock(size_t index) const {
    if (index<blocks_.size()) return blocks_[index];
    const auto& scripts=manifest_.at("scripts").array;
    if (index>=scripts.size()) return 0;
    auto value=scripts[index].num("abcBlock",0);
    return value>=0 && value<4294967296. ? size_t(value) : 0;
}

SlotDef SlotTraits::read(const Json& slot) const {
    const auto& a=slot.array;
    SlotDef d;
    d.name=a[0].string;
    d.slot=int(a[1].number);
    auto id=a.size()>2 ? int(a[2].number) : 0;
    Kind kind=Any;
    if (id>0) {
        auto key=std::to_string(id);
        auto type=manifest_.at("slotTypes").str(key);
        if (type.empty()) type=manifest_.at("numericSlotTypes").str(key);
        if (!type.empty()) kind=classify(type);
        else if (size_t(id)<types_.size()) kind=Kind(types_[id]);
    }
    d.type=names[kind];
    if (a.size()>=5) {
        d.vkind=int(a[3].number);
        if (d.vkind==1 || d.vkind==8) d.str=a[4].string;
        else if (d.vkind==6 && !a[4].isNumber()) d.num=std::numeric_limits<double>::quiet_NaN();
        else d.num=a[4].number;
    }
    if (!d.vkind) {
        switch (kind) {
            case Number: d.vkind=6; d.num=std::numeric_limits<double>::quiet_NaN(); break;
            case Signed: d.vkind=3; break;
            case Unsigned: d.vkind=4; break;
            case Boolean: d.vkind=10; break;
            case Any: break;
            default: d.vkind=12; break;
        }
    }
    return d;
}
} // namespace bvn
