    // E4X 11.5.1: only a singleton XMLList compares as its element.
    // Empty XMLLists compare equal to undefined or to another empty list.
    enum class XmlKind { Other, Node, List };
    XmlKind xmlKind(uint64_t atom) {
        if (tag_of(atom)!=7) return XmlKind::Other;
        const auto& cls=objClass[payload(atom)];
        if (cls=="XML") return XmlKind::Node;
        return cls=="XMLList" ? XmlKind::List : XmlKind::Other;
    }
    size_t xmlListSize(uint64_t list) {
        if (tag_of(list)!=7) return 0;
        auto length=as3rt_get_own_prop(list,"length");
        if (tag_of(length)!=1 && tag_of(length)!=2) return 0;
        return std::min<size_t>(payload(length),objects[payload(list)].size());
    }
    std::string xmlStringField(uint64_t node,const std::string& field) {
        auto v=as3rt_get_own_prop(node,field);
        return tag_of(v)==6 ? strValue(v) : "";
    }
    // Members is a hash table. Preserve the lexical order of XML attributes
    // independently; namespace declarations never appear in @* selections.
    template<class F>
    void xmlAttributeNames(uint64_t node,F each) {
        const auto order=xmlStringField(node,"__attributeOrder");
        size_t pos=0;
        while (pos<order.size()) {
            const auto end=order.find('\t',pos);
            each(order.substr(pos,end-pos));
            if (end==std::string::npos) break;
            pos=end+1;
        }
    }
    bool xmlNodesEqual(uint64_t a,uint64_t b) {
        // Element equality is structural. Namespaces compare by URI,
        // attributes by expanded name, and children in document order.
        auto attrSet=[&](uint64_t v) {
            std::unordered_map<std::string,std::string> attrs;
            xmlAttributeNames(v,[&](const std::string& name) {
                auto colon=name.find(':');
                auto uri=colon==std::string::npos ? "" : xmlStringField(v,"__xmlns:"+name.substr(0,colon));
                attrs.emplace(uri+'\0'+name.substr(colon+1),xmlStringField(v,"@"+name));
            });
            return attrs;
        };
        std::vector<std::pair<uint64_t,uint64_t>> pairs{{a,b}};
        while (!pairs.empty()) {
            auto [left,right]=pairs.back();
            pairs.pop_back();
            if (left==right) continue;
            if (xmlKind(left)!=XmlKind::Node || xmlKind(right)!=XmlKind::Node) return false;
            auto ln=xmlStringField(left,"tag"),rn=xmlStringField(right,"tag");
            auto lv=ln.empty() || asBool(as3rt_get_own_prop(left,"__attribute"));
            auto rv=rn.empty() || asBool(as3rt_get_own_prop(right,"__attribute"));
            if (lv || rv) {
                if (asBool(as3rt_get_own_prop(left,"__complex")) ||
                    asBool(as3rt_get_own_prop(right,"__complex")) ||
                    xmlStringField(left,"text")!=xmlStringField(right,"text")) return false;
                continue;
            }
            if (ln.substr(ln.rfind(':')+1)!=rn.substr(rn.rfind(':')+1) ||
                xmlStringField(left,"__uri")!=xmlStringField(right,"__uri") ||
                attrSet(left)!=attrSet(right)) return false;
            auto l=as3rt_get_own_prop(left,"__childrenList"),r=as3rt_get_own_prop(right,"__childrenList");
            auto n=xmlListSize(l);
            if (n!=xmlListSize(r)) return false;
            for (size_t i=0;i<n;++i) {
                const auto k=std::to_string(i);
                pairs.emplace_back(as3rt_get_own_prop(l,k),as3rt_get_own_prop(r,k));
            }
        }
        return true;
    }
    uint64_t xmlListEquals(uint64_t list,uint64_t other) {
        if (list==other) return pack(3,1);
        const auto n=xmlListSize(list);
        if (xmlKind(other)!=XmlKind::List) {
            if (n==1) {
                auto item=as3rt_get_own_prop(list,"0");
                if (xmlKind(item)==XmlKind::Node) return opEquals(item,other);
            }
            return pack(3,n==0 && tag_of(other)==5);
        }
        if (n!=xmlListSize(other)) return pack(3,0);
        for (size_t i=0;i<n;++i) {
            auto k=std::to_string(i);
            if (!xmlNodesEqual(as3rt_get_own_prop(list,k),as3rt_get_own_prop(other,k))) return pack(3,0);
        }
        return pack(3,1);
    }
