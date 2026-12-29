    // A function constructor captures its current prototype before the body
    // runs. Changing the same object stays visible. Replacing f.prototype
    // must affect only subsequent instances.
    std::unordered_map<size_t,uint64_t> delegates;
    uint64_t delegateOf(uint64_t atom) const {
        if (tag_of(atom)!=7 || delegates.empty()) return 0;
        auto it=delegates.find(payload(atom));
        return it==delegates.end() ? 0 : it->second;
    }
    void installDelegate(uint64_t instance,uint64_t fn) {
        auto proto=functionPrototype(fn);
        if (tag_of(proto)==5) {
            // Explicit null or undefined discards the old default object.
            // AIR creates a plain Object without a constructor backlink.
            proto=newObject("Object");
            writableFunction(fn).prototype=proto;
        }
        const auto h=payload(instance);
        if (objects.trial) objects.trial->touched(7,h);
        delegates[h]=proto;
    }
    bool delegateValue(uint64_t owner,const std::string& name,uint64_t& out,bool existence) {
        auto h=payload(owner);
        switch(tag_of(owner)) {
        case 7: {
            const auto& values=objects[h];
            if (objClass[h]=="Dictionary") {
                auto i=values.find(dictionaryField(name));
                if (i==values.end()) return false;
                out=i->second;
                return true;
            }
            // The prototype lookup sees dynamic fields, never a delegate's
            // declared instance traits, slots or native property getters.
            if (auto i=values.find(name);i!=values.end() && (!objClassAtom[h] || scriptField(h,name))) {
                out=i->second;
                return true;
            }
            return false;
        }
        case 8: {
            const auto& values=functionValues(owner);
            auto i=values.find(name);
            if (i==values.end()) return false;
            out=i->second;
            return true;
        }
        case 9: {
            bool typed=vectorData[h].type!=nullptr;
            if (!typed && name=="length" && !existence) { out=pack(1,arrays[h].size()); return true; }
            size_t index;
            if (arrayIndex(name,index)) {
                if (index>=arrays[h].size() || arrays[h][index]==arrayHole()) return false;
                out=typed ? pack(5,0) : arrays[h][index];
                return true;
            }
            const auto& named=namedEntries(h);
            auto i=named.find(name);
            if (i==named.end()) return false;
            out=i->second;
            return true;
        }
        case 10:
            if (scriptField(h,name)) {
                auto i=objects[h].find(name);
                if (i!=objects[h].end()) { out=i->second; return true; }
            }
            return false;
        default: return false;
        }
    }
    bool readDelegate(uint64_t owner,const std::string& name,uint64_t& out,bool existence) {
        while (owner) {
            if (delegateValue(owner,name,out,existence)) return true;
            auto next=delegateOf(owner);
            if (!next) break;
            owner=next;
        }
        auto cls=iterationClass(owner);
        if (name=="constructor") {
            auto it=prototypeOwners.find(owner);
            if (it!=prototypeOwners.end()) { out=it->second; return true; }
        }
        for (int depth=0;cls && depth<64;++depth,cls=iterationSuper(cls)) {
            auto it=prototypes.find(cls);
            if (it!=prototypes.end() && delegateValue(it->second,name,out,existence)) return true;
            if (name=="constructor") { out=cls; return true; }
        }
        return delegateBuiltin(owner,name,out,existence);
    }
    bool nextOnDelegate(uint64_t owner,uint64_t cursor,unsigned depth) {
        auto i=depth==iterationDepth(cursor) ? uint32_t(payload(cursor)) : 0u;
        auto h=payload(owner);
        size_t next=0;
        if (tag_of(owner)==9) next=nextArrayIndex(h,i);
        else if (tag_of(owner)==7 && objClass[h]=="Dictionary") {
            auto dict=dictionaryKeys.find(h);
            if (dict!=dictionaryKeys.end()) next=dict->second.next(i);
        } else if (i<iterKeysOf(owner).size()) next=size_t(i)+1;
        if (!next) return false;
        iterIdx=(uint64_t(depth)<<32)|next;
        return true;
    }
    // Only the callback source differs. A delegated iteration must
    // expose the actual receiver and observe edits during callbacks.
    template<bool delegated>
    uint64_t iterateArray(uint64_t obj,const std::string& nm,int argc,uint64_t* argv,size_t length) {
        const bool map=nm=="map", filter=nm=="filter", every=nm=="every", some=nm=="some";
        const auto ai=payload(obj);
        const auto* type=delegated ? nullptr : vectorData[ai].type;
        uint64_t fn = argc > 0 ? argv[0] : pack(5, 0);
        uint64_t thisArg = argc > 1 ? argv[1] : pack(4, 0);
        uint64_t out = map || filter ? (delegated ? newArray(0) : likeArray(ai)) : pack(5, 0);
        if (tag_of(fn)!=8) {
            if (tag_of(fn)!=4 && tag_of(fn)!=5) {
                as3rt_raise_error("TypeError","Error #1034: Cannot convert callback to Function");
                return pack(5,0);
            }
            if (every || some) return pack(3,every);
            return out;
        }
        const auto& callback=funcs[payload(fn)];
        if (tag_of(thisArg)==4 || tag_of(thisArg)==5) {
            // An unbound closure receives the global of its own domain.
            if (callback.kind==1 && callback.domain!=curDomain()) {
                DomainGuard dg(this,callback.domain);
                thisArg=getGlobal();
            } else if (callback.kind!=2) thisArg=getGlobal();
        } else if (callback.kind==2 && !map) {
            as3rt_raise_error("TypeError","Error #1510: A method callback requires a null thisObject");
            return pack(5,0);
        }
        // Array and Vector share the generic iterator. Capture only the
        // length. A callback can edit, shrink or extend its source.
        for (size_t i=0; i<length; ++i) {
            const uint64_t item=delegated ? getProperty(obj,std::to_string(i)) : indexedValue(ai,i);
            if (hasThrown) return pack(5,0);
            uint64_t a2[3] = {item, pack(2, (uint32_t)i), obj};
            uint64_t r = callFunction(fn, thisArg, 3, a2);
            if (hasThrown) return pack(5,0);
            if (map) {
                if (type) r=vectorValue(*type,r);
                if (hasThrown) return pack(5,0);
                arrays[payload(out)].push_back(r);
            }
            else if (filter) { if (r==pack(3,1)) arrays[payload(out)].push_back(item); }
            else if (every) { if (r!=pack(3,1)) return pack(3, 0); }
            else if (some) { if (r==pack(3,1)) return pack(3, 1); }
        }
        if (every) return pack(3, 1);
        if (some) return pack(3, 0);
        return nm == "forEach" ? pack(5, 0) : out;
    }
    // A non-Array object can inherit a public Array.prototype operation
    // through a user-assigned prototype. The operation receives that object,
    // while the original array stays untouched.
    static bool delegateArrayMethod(const std::string& op) {
        static constexpr std::string_view methods[]={
            "toString","toLocaleString","join","pop","push","shift","unshift","reverse",
            "concat","slice","splice","indexOf","lastIndexOf","sort","sortOn",
            "forEach","map","filter","every","some"
        };
        return std::find(std::begin(methods),std::end(methods),op)!=std::end(methods);
    }
    static uint64_t incompatibleDelegate(const char* expected) {
        as3rt_raise_error("TypeError",std::string("Error #1034: Type Coercion failed: cannot convert object to ")+expected+".");
        return pack(5,0);
    }
    bool delegateBuiltin(uint64_t owner,const std::string& name,uint64_t& out,bool existence) {
        const auto type=tag_of(owner);
        if (type==8 && (name=="toString" || name=="toLocaleString")) {
            if (!existence) out=functionRead(owner,"toString",false);
            return true;
        }
        if (type==8 && (name=="call" || name=="apply")) {
            if (existence) return true;
            auto& fn=nativeMethods[nullptr]["Function.prototype."+name];
            if (!fn) fn=addHostFn([name](uint64_t self,int argc,uint64_t* argv) {
                if (tag_of(self)==8) return g_rt->callMethod(self,name,argc,argv);
                return g_rt->incompatibleDelegate("Function");
            },name);
            out=fn;
            return true;
        }
        if (type!=9 || !delegateArrayMethod(name)) return false;
        if (const auto* vector=vectorData[payload(owner)].type) {
            if (name=="sortOn") return false;
            if (existence) return true;
            // Numeric Vectors have separate prototypes. Reference types
            // share Vector.<*>. Cache only the family, never the Class.
            const auto family=tag_of(vector->initial);
            auto& fn=nativeMethods[nullptr]["Vector.prototype."+std::to_string(family)+"."+name];
            if (!fn) fn=addHostFn([name,family](uint64_t self,int argc,uint64_t* argv) {
                if (tag_of(self)==9) {
                    const auto* target=g_rt->vectorData[payload(self)].type;
                    if (target && tag_of(target->initial)==family)
                        return g_rt->callMethod(self,name,argc,argv,CallOrigin::ArrayIntrinsic);
                }
                return incompatibleDelegate("Vector");
            },name);
            out=fn;
            return true;
        }
        if (existence) return true;
        auto& fn=nativeMethods[nullptr]["Array.prototype."+name];
        if (!fn) fn=addHostFn([name](uint64_t self,int argc,uint64_t* argv) {
            return g_rt->invokeArrayDelegate(self,name,argc,argv);
        },name);
        out=fn;
        return true;
    }
    uint64_t invokeArrayDelegate(uint64_t obj,const std::string& op,int argc,uint64_t* argv) {
        const bool typed=tag_of(obj)==9 && vectorData[payload(obj)].type;
        if (tag_of(obj)==9) {
            // An extracted method bypasses dynamic keys on the receiver.
            // Borrowing Array.map/slice/etc. still returns an Array.
            if (!typed || op=="push" || op=="pop" || op=="shift" || op=="unshift" || op=="reverse" || op=="join")
                return callMethod(obj,op,argc,argv,CallOrigin::ArrayIntrinsic);
        } else if (tag_of(obj)!=7) return incompatibleDelegate("Array");
        if (op=="toString" || op=="toLocaleString") return incompatibleDelegate("Array");
        if (op=="concat") return callMethod(newArray(0),op,argc,argv);
        if (op=="splice" && !argc) return pack(5,0);
        const auto n=uint32_t(scriptInt(getProperty(obj,"length")));
        if (hasThrown) return pack(5,0);
        // Respect the VM's single-container allocation ceiling before
        // copying a user-controlled length to a native table or snapshot.
        constexpr size_t capacity=256u*1024*1024;
        constexpr size_t element=sizeof(std::pair<const std::string,uint64_t>);
        if (size_t(n)+size_t(argc)>capacity/element) {
            as3rt_raise_error("MemoryError","Array exceeds the native allocation limit");
            return pack(5,0);
        }
        auto read=[&](size_t i) { return hasThrown ? pack(5,0) : getProperty(obj,std::to_string(i)); };
        auto store=[&](size_t i,uint64_t v) { if (!hasThrown) setProperty(obj,std::to_string(i),v,true); };
        auto erase=[&](size_t i) { deleteInstanceField(obj,std::to_string(i)); };
        auto length=[&](size_t count) {
            auto value=pack(1,count);
            setProperty(obj,"length",value,true);
            return value;
        };
        if (op=="push" || op=="unshift") {
            if (op=="unshift" && argc) {
                // Only move own entries; inherited entries remain in place.
                for (size_t i=n;i-->0 && !hasThrown;) {
                    if (as3rt_has_own_prop(obj,std::to_string(i))) store(i+argc,read(i));
                    else erase(i+argc);
                }
            }
            for (int i=0;i<argc && !hasThrown;++i) store((op=="push"?n:0)+i,argv[i]);
            return hasThrown ? pack(5,0) : length(n+argc);
        }
        if (op=="pop" || op=="shift") {
            const auto item=n?read(op=="shift"?0:n-1):pack(5,0);
            if (op=="shift") for (size_t i=1;i<n && !hasThrown;++i) store(i-1,read(i));
            if (n && !hasThrown) erase(n-1);
            if (!hasThrown) length(n?n-1:0);
            return item;
        }
        if (op=="reverse") {
            for (size_t i=0;i<n/2 && !hasThrown;++i) {
                auto left=read(i), right=read(n-i-1);
                store(i,right);
                store(n-i-1,left);
            }
            return obj;
        }
        if (op=="forEach" || op=="map" || op=="filter" || op=="every" || op=="some")
            return iterateArray<true>(obj,op,argc,argv,n);

        // Snapshot only the visible values for the ordinary Array routines.
        // Splice and sort write back their affected ranges to the receiver.
        auto tmp=newArray(0);
        const auto handle=payload(tmp);
        if (!resizeArray(handle,n)) return pack(5,0);
        for (size_t i=0;i<n && !hasThrown;++i) arrays[handle][i]=read(i);
        if (hasThrown) return pack(5,0);
        size_t first=0;
        std::vector<uint64_t> normalized;
        if (op=="splice") {
            double raw=std::trunc(scriptNumber(argv[0]));
            if (hasThrown) return pack(5,0);
            if (raw<0) raw+=n;
            first=!(raw>0)?0:raw>=n?n:size_t(raw);
            normalized.assign(argv,argv+argc);
            normalized[0]=pack(1,first);
            argv=normalized.data();
        }
        auto result=callMethod(tmp,op,argc,argv);
        if (hasThrown) return pack(5,0);
        if (op=="sort" || op=="sortOn" || op=="splice") {
            const size_t count=arrays[handle].size();
            for (size_t i=first;i<count && !hasThrown;++i) store(i,arrayValue(arrays[handle][i]));
            if (!typed) for (size_t i=count;i<n && !hasThrown;++i) erase(i);
            if (op=="splice" && !hasThrown) length(count);
            if (result==tmp) return obj;
        }
        return result;
    }
