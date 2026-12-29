// E4X getdescendants walks the ordered XML children, not the grouped
// properties on an XML node. Leave the nodes themselves shared. An attribute
// query includes the starting element's attributes, an element query does not.
// ABI flags: 1 attribute, 2 any namespace, 4 public plus dxns, 8 direct.
uint64_t bvnrt_get_descendants(uint64_t obj,uint64_t key,uint64_t ns,int32_t flags) {
    auto& rt=RT();
    if (rt.invalidReceiver(obj)) return pack(5,0);
    auto isXml=[&](uint64_t value,const char* kind) {
        return tag_of(value)==7 && rt.objClass[payload(value)]==kind;
    };
    if (!isXml(obj,"XML") && !isXml(obj,"XMLList")) {
        if (flags&8) as3rt_raise_error("ReferenceError","Error #1081: Attribute not found on this object.");
        else as3rt_raise_error("TypeError","Error #1016: Descendants operator not supported on this type.");
        return pack(5,0);
    }
    std::string wanted=rt.scriptString(key);
    if (rt.hasThrown) return pack(5,0);
    bool attr=(flags&1)!=0;
    const bool direct=(flags&8)!=0;
    const bool anyUri=(flags&2)!=0 || (wanted=="*" && tag_of(ns)!=6 && tag_of(ns)!=7);
    if (!wanted.empty() && wanted.front()=='@') {
        wanted.erase(0,1);
        attr=true;
    }
    if (tag_of(ns)==7) ns=as3rt_get_own_prop(ns,"uri");
    const std::string uri=tag_of(ns)==6 ? rt.strValue(ns) : "";
    auto matches=[&](const std::string& qualified,uint64_t actual) {
        if (wanted!="*" && qualified.substr(qualified.rfind(':')+1)!=wanted) return false;
        if (anyUri) return true;
        if (tag_of(actual)!=6) return uri.empty() || (flags&4);
        return rt.strValue(actual)==uri;
    };
    auto out=rt.newObject("XMLList");
    int count=0;
    auto add=[&](uint64_t node) {
        rt.objects[payload(out)].set(std::to_string(count++),node);
    };
    // Iterative depth-first traversal avoids growing the native stack for
    // long chains. An XMLList may legitimately contain the same node twice.
    struct Item { uint64_t value; bool root,leave; };
    std::vector<Item> work;
    std::unordered_set<uint64_t> path;
    auto enqueue=[&](uint64_t list,bool root) {
        if (!isXml(list,"XMLList")) return;
        const auto limit=rt.xmlListSize(list);
        for (auto i=limit;i>0;--i) {
            auto child=as3rt_get_own_prop(list,std::to_string(i-1));
            if (isXml(child,"XML")) work.push_back({child,root,false});
        }
    };
    if (isXml(obj,"XML")) work.push_back({obj,true,false});
    else enqueue(obj,true);
    while (!work.empty()) {
        auto [node,root,leave]=work.back();
        work.pop_back();
        if (leave) { path.erase(node); continue; }
        if (!direct && !path.insert(node).second) continue;
        auto id=payload(node);
        if (attr) {
            // The result list is fresh but the attribute XML is shared by
            // all lookups on the owning node. Never retain a table iterator
            // across allocation of a new XML instance.
            auto appendAttribute=[&](const std::string& name) {
                const auto pos=name.find(':');
                auto actual=pos==std::string::npos ? pack(5,0) :
                    as3rt_get_own_prop(node,"__xmlns:"+name.substr(0,pos));
                if (!matches(name,actual)) return;
                auto value=as3rt_get_own_prop(node,"@"+name);
                if (tag_of(value)!=6) return;
                const auto stored="__attribute:"+name;
                auto item=as3rt_get_own_prop(node,stored);
                if (!isXml(item,"XML")) {
                    item=rt.newObject("XML");
                    auto h=payload(item);
                    rt.objects[h].set("tag",rt.makeString(name));
                    rt.objects[h].set("__attribute",pack(3,1));
                    if (tag_of(actual)==6) rt.objects[h].set("__uri",actual);
                    rt.objects[id].set(stored,item);
                }
                rt.objects[payload(item)].set("text",value);
                rt.objects[payload(item)].set("__markup",value);
                add(item);
            };
            if (!anyUri && uri.empty() && wanted!="*") appendAttribute(wanted);
            else rt.xmlAttributeNames(node,appendAttribute);
        } else if (!root) {
            auto tag=as3rt_get_own_prop(node,"tag");
            if (tag_of(tag)==6 && matches(rt.strValue(tag),as3rt_get_own_prop(node,"__uri"))) add(node);
        }
        if (direct) continue;
        work.push_back({node,false,true});
        enqueue(as3rt_get_own_prop(node,"__childrenList"),false);
    }
    rt.objects[payload(out)].set("length",pack(1,uint32_t(count)));
    return out;
}
