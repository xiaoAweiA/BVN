// Members of Runtime. An application domain can define a class with the
// same QName as a class in another domain, so intern by actual element Class
// atom. Instance handles are in the array arena, never in the class map.
struct VectorType {
    uint64_t cls=0,element=0,initial=0;
    bool numeric=false;
    std::string name;
};
struct VectorStorage {
    const VectorType* type=nullptr;
    bool fixed=false;
    bool hasWindow=false;
    uint32_t retained=0; // AIR can reuse spare Array cells after a truncation.
};
std::unordered_map<uint64_t,VectorType> vectorTypes;
std::unordered_map<uint64_t,uint64_t> vectorClasses;
HandleTable<VectorStorage> vectorData;
uint64_t vectorClass(uint64_t element) {
    if (tag_of(element)!=10) element=0;
    if (auto it=vectorClasses.find(element);it!=vectorClasses.end()) return it->second;
    VectorType v;
    v.element=element;
    const auto& system=domains[0].classes;
    v.initial=pack(4,0);
    if (element==system.at("int")) v.initial=pack(1,0);
    if (element==system.at("uint")) v.initial=pack(2,0);
    if (element==system.at("Number")) v.initial=from_double(0.);
    v.numeric=tag_of(v.initial)!=4;
    v.name="__AS3__.vec::Vector.<"+(element?as3rt_qualified_name(element):"*")+">";
    auto h=payload(newObject("Vector"));
    classHandles.insert(h);
    v.cls=pack(10,h);
    vectorClasses.emplace(element,v.cls);
    vectorTypes.emplace(v.cls,v);
    return v.cls;
}
const VectorType* vectorType(uint64_t cls) const {
    if (vectorTypes.empty()) return nullptr;
    auto it=vectorTypes.find(cls);
    return it==vectorTypes.end()?nullptr:&it->second;
}
uint64_t vectorError(int id) {
    if (id==1126) as3rt_raise_error("RangeError","Error #1126: Cannot change the length of a fixed Vector.");
    else if (id==1125) as3rt_raise_error("RangeError","Error #1125: The index is out of range.");
    else if (id==1056) as3rt_raise_error("ReferenceError","Error #1056: Cannot create property on Vector.");
    else if (id==1069) as3rt_raise_error("ReferenceError","Error #1069: Property not found on Vector.");
    else as3rt_raise_error("TypeError","Error #1034: Vector element type coercion failed.");
    return pack(5,0);
}
uint64_t vectorValue(const VectorType& type,uint64_t v) {
    auto elem=type.element;
    if (!elem) return v;
    switch (tag_of(type.initial)) {
    case 1: case 2: return pack(tag_of(type.initial),uint32_t(scriptInt(v)));
    case 0: return from_double(scriptNumber(v));
    }
    const auto& sys=domains[0].classes;
    if (elem==sys.at("Boolean")) return pack(3,asBool(v));
    if (tag_of(v)==4 || tag_of(v)==5) return pack(4,0);
    if (elem==sys.at("String")) return scriptStringAtom(v);
    if (isType(v,elem)) return v;
    return vectorError(1034);
}
uint64_t newVector(const VectorType& type,size_t count,bool fixed=false) {
    auto atom=newArray(0);
    auto index=payload(atom);
    vectorData[index].type=&type;
    if (!resizeArray(index,count)) return pack(5,0);
    vectorData[index].fixed=fixed;
    return atom;
}
uint64_t likeArray(size_t source) {
    auto* type=vectorData[source].type;
    return type ? newVector(*type,0) : newArray(0);
}
uint64_t constructVector(const VectorType& type,int argc,const uint64_t* argv) {
    auto n=argc ? uint32_t(scriptInt(argv[0])) : 0;
    if (hasThrown) return pack(5,0);
    return newVector(type,n,argc>1 && asBool(argv[1]));
}
uint64_t convertVector(const VectorType& type,int argc,uint64_t* argv) {
    if (argc!=1) {
        as3rt_raise_error("ArgumentError","Error #1112: Vector conversion requires one argument.");
        return pack(5,0);
    }
    auto src=argv[0];
    if (tag_of(src)!=9) return vectorError(1034);
    auto i=payload(src);
    if (vectorData[i].type==&type) return src;
    auto n=arrays[i].size();
    auto result=newVector(type,n);
    if (hasThrown) return pack(5,0);
    for (size_t j=0;j<n;++j) {
        auto item=j<arrays[i].size() ? arrayValue(arrays[i][j]) : pack(5,0);
        auto v=vectorValue(type,item);
        if (hasThrown) return pack(5,0);
        arrays[payload(result)][j]=v;
    }
    return result;
}
bool vectorIndexName(const std::string& key) const {
    if (key.empty()) return false;
    const auto* end=key.data()+key.size();
    double dummy;
    auto p=std::from_chars(key.data(),end,dummy);
    return p.ptr==end && p.ec==std::errc{};
}
// Validate and coerce a whole argument list before modifying dense storage.
// The conversion may invoke user code. Do not hold element pointers over it.
bool vectorArgs(size_t h,const std::string& method,int argc,uint64_t*& argv,
                std::vector<uint64_t>& converted) {
    const auto info=vectorData[h];
    int start=argc;
    bool lengthChange=false;
    if (method=="push" || method=="unshift") { start=0; lengthChange=argc>0; }
    if (method=="pop" || method=="shift" || method=="removeAt") lengthChange=true;
    if (method=="insertAt") { start=1; lengthChange=true; }
    if (method=="splice") start=2;
    if ((method=="indexOf" || method=="lastIndexOf") && argc) {
        converted.assign(argv,argv+argc);
        converted[0]=vectorValue(*info.type,argv[0]);
        argv=converted.data();
        return !hasThrown;
    }
    if (lengthChange && info.fixed) {
        vectorError(1126);
        return false;
    }
    if (start<argc) {
        converted.assign(argv,argv+argc);
        for (int i=start;i<argc;++i) {
            converted[i]=vectorValue(*info.type,argv[i]);
            if (hasThrown) return false;
        }
        argv=converted.data();
    }
    return true;
}
