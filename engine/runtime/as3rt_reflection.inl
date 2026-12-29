// Collected on demand, outside dispatch and construction. The atom, not
// the text of a class name, selects a declaration in an ApplicationDomain.
void as3rt_register_reflection(uint64_t cls,std::shared_ptr<const ClassReflection> description) {
    if (tag_of(cls)==10 && RT().atomMeta(cls)) RT().classAtomMeta.at(payload(cls)).reflection=std::move(description);
}
TypeReflection as3rt_reflect(uint64_t value) {
    TypeReflection out;
    auto& rt=RT();
    auto cls=as3rt_class_atom_value(value);
    if (tag_of(cls)!=10) cls=rt.iterationClass(value);
    if (tag_of(cls)!=10) {
        out.finalType=true;
        return out;
    }
    auto* root=rt.atomMeta(cls);
    const auto flags=root ? root->instanceFlags : -1;
    const bool iface=flags>=0 && (flags&4);
    if (flags>=0) {
        out.dynamic=!(flags&1);
        out.finalType=(flags&2)!=0;
    } else {
        out.dynamic=cls==rt.scalarClasses[0] || cls==rt.builtinArray || cls==rt.builtinFunction ||
                    cls==rt.builtinClass || rt.objClass[payload(cls)]=="MovieClip";
        out.finalType=(tag_of(value)<=3 || tag_of(value)==6 || tag_of(value)==9) && !out.dynamic;
    }
    auto qualify=[&](std::string& text,int domain) {
        if (text.empty() || text=="*" || text=="void" || text=="int" || text=="uint" ||
            text=="Object" || text=="String" || text=="Boolean" || text=="Number") return;
        auto target=rt.referenceType(text.c_str(),domain);
        if (tag_of(target)==10) text=as3rt_qualified_name(target);
        else if (auto k=text.rfind(':');k!=text.npos && (k==0 || text[k-1]!=':')) text.insert(k,":");
    };
    using Decl=ReflectionMember;
    using Map=std::unordered_map<std::string,size_t>;
    Map instance,statics;
    auto add=[&](uint64_t owner,bool isStatic) {
        auto* meta=rt.atomMeta(owner);
        if (!meta || !meta->reflection) return;
        auto& seen=isStatic?statics:instance;
        auto& dest=isStatic?out.statics:out.instance;
        auto& records=isStatic?meta->reflection->statics:meta->reflection->instance;
        auto className=as3rt_qualified_name(owner);
        for (const auto& decl:records) {
            if (decl.kind==Decl::Constructor && owner!=cls) continue;
            auto [pos,added]=seen.try_emplace(decl.name,dest.size());
            if (!added) {
                auto& saved=dest[pos->second];
                const auto first=saved.declaration.kind;
                if ((first==Decl::Getter && decl.kind==Decl::Setter) ||
                    (first==Decl::Setter && decl.kind==Decl::Getter)) saved.readWrite=true;
                continue;
            }
            dest.push_back({decl,className});
            auto& resolved=dest.back().declaration;
            qualify(resolved.type,meta->domainId);
            for (auto& param:resolved.parameters) qualify(param,meta->domainId);
        }
    };
    if (tag_of(value)==10) add(cls,true);
    std::unordered_set<uint64_t> used;
    std::vector<uint64_t> interfaces;
    auto direct=[&](uint64_t node) {
        for (auto atom:rt.interfaceAtomsOf(node))
            if (tag_of(atom)==10 && used.insert(atom).second) interfaces.push_back(atom);
    };
    for (auto c=cls;tag_of(c)==10 && used.insert(c).second;c=rt.prototypeSuper(c)) {
        if (c!=cls) out.bases.push_back(as3rt_qualified_name(c));
        add(c,false);
        direct(c);
        if (iface) break;
    }
    for (size_t i=0;i<interfaces.size();++i) {
        auto it=interfaces[i];
        out.interfaces.push_back(as3rt_qualified_name(it));
        if (iface) add(it,false);
        direct(it);
    }
    return out;
}
