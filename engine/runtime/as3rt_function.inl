    // The usual listener and method closure has no dynamic storage.
    // A function gets a side table only on a write or prototype access.
    // The entries stay owned by the function, not the global root list.
    struct FunctionFields {
        Members values;
        uint64_t prototype=0;
    };
    std::unordered_map<size_t,FunctionFields> functionFields;
    uint64_t methodClosureClass=0;
    bool isBound(uint64_t fn) const {
        const auto& f=funcs[payload(fn)];
        return f.kind==2 || f.exportedMethod;
    }
    uint64_t functionClass(uint64_t fn) const {
        return isBound(fn) ? methodClosureClass : domains[0].classes.at("Function");
    }
    FunctionFields& writableFunction(uint64_t fn) {
        auto h=payload(fn);
        if (funcs.trial) funcs.trial->touched(8,h);
        return functionFields[h];
    }
    const Members& functionValues(uint64_t fn) const {
        static const Members empty;
        if (functionFields.empty()) return empty;
        auto it=functionFields.find(payload(fn));
        return it==functionFields.end() ? empty : it->second.values;
    }
    uint64_t functionLength(uint64_t fn) const {
        const auto& f=funcs[payload(fn)];
        const auto& target=f.kind==2 ? funcs[payload(f.targetAtom)] : f;
        // Forwarders retain the complete original signature, including
        // optional parameters. Bound and unbound reads must agree.
        if (target.kind==0 && tag_of(target.targetAtom)==8) return functionLength(target.targetAtom);
        if (target.kind==1) {
            auto it=arities.find(target.aotAddr);
            if (it==arities.end()) return pack(1,0);
            const auto& sig=it->second;
            return pack(1,sig.declared>=0 ? sig.declared : std::max(sig.minimum,sig.maximum));
        }
        // Native methods have no ABC. Their signatures describe reflection
        // only; method invocation keeps the original native checks.
        const auto& name=target.label();
        if (f.kind==2 && tag_of(f.recv)<=2 && (name=="toString" || name=="toLocaleString")) return pack(1,1);
        static const std::unordered_map<std::string,int> lengths={
            {"abs",1},{"acos",1},{"asin",1},{"atan",1},{"atan2",2},{"ceil",1},{"cos",1},{"exp",1},
            {"floor",1},{"log",1},{"max",2},{"min",2},{"pow",2},{"round",1},{"sin",1},{"sqrt",1},{"tan",1},
            {"formatToString",1},{"isNaN",1},{"isFinite",1},{"isXMLName",1},{"parseInt",2},{"parseFloat",1},
            {"encodeURI",1},{"encodeURIComponent",1},{"decodeURI",1},{"decodeURIComponent",1},
            {"escape",1},{"unescape",1},{"escapeMultiByte",1},{"unescapeMultiByte",1},
            {"call",1},{"apply",2},{"hasOwnProperty",1},{"propertyIsEnumerable",1},{"setPropertyIsEnumerable",2},
            {"indexOf",2},{"lastIndexOf",2},{"slice",2},{"join",1},{"sortOn",2},{"map",2},{"every",2},
            {"some",2},{"filter",2},{"forEach",2},{"substring",2},{"substr",2},{"charAt",1},{"charCodeAt",1},
            {"split",2},{"replace",2},{"toPrecision",1},{"toExponential",1},{"toFixed",1},
            {"addChild",1},{"addChildAt",2},{"getChildAt",1},{"getChildByName",1},{"removeChild",1},
            {"removeChildAt",1},{"removeChildren",2},{"contains",1},{"getChildIndex",1},{"setChildIndex",2},
            {"swapChildren",2},{"swapChildrenAt",2},{"addEventListener",5},{"removeEventListener",3},
            {"dispatchEvent",1},{"hasEventListener",1},{"willTrigger",1},{"hitTestObject",1},{"hitTestPoint",3},
            {"getBounds",1},{"getRect",1},{"globalToLocal",1},{"localToGlobal",1},{"gotoAndPlay",2},{"gotoAndStop",2}
        };
        auto it=lengths.find(name);
        return pack(1,it==lengths.end()?0:it->second);
    }
    uint64_t functionPrototype(uint64_t fn) {
        if (isBound(fn)) return pack(4,0);
        auto& prop=writableFunction(fn).prototype;
        if (!prop) {
            prop=newObject("Object");
            auto& fields=objects[payload(prop)];
            fields.set("constructor",fn);
            fields.setEnumerable("constructor",false);
        }
        return prop;
    }
    bool functionOwn(uint64_t fn,const std::string& name) const {
        if (name=="length" || name=="prototype" || functionValues(fn).count(name)) return true;
        auto it=prototypeOwners.find(fn);
        if (it==prototypeOwners.end()) return false;
        return name=="constructor" || (it->second!=methodClosureClass &&
            (name=="toString" || name=="call" || name=="apply"));
    }
    // A MethodClosure inherits from its private prototype, then
    // Function.prototype and Object.prototype, with no duplicate filtering.
    bool functionField(uint64_t fn,const std::string& name,uint64_t& out) const {
        const auto& own=functionValues(fn);
        if (auto i=own.find(name);i!=own.end()) { out=i->second; return true; }
        if (prototypeFields.empty() || !prototypeFields.count(name)) return false;
        auto lookup=[&](uint64_t cls) {
            auto proto=prototypes.find(cls);
            if (proto==prototypes.end() || proto->second==fn) return false;
            auto obj=proto->second;
            const auto& fields=tag_of(obj)==8 ? functionValues(obj) : objects[payload(obj)];
            if (auto i=fields.find(name);i!=fields.end()) { out=i->second; return true; }
            return false;
        };
        if (isBound(fn) && lookup(methodClosureClass)) return true;
        return lookup(domains[0].classes.at("Function")) || lookup(scalarClasses[0]);
    }
    bool functionHas(uint64_t fn,const std::string& name) const {
        uint64_t field=0;
        return name=="length" || name=="prototype" || name=="constructor" ||
               name=="apply" || name=="call" || objectOperation(name) || functionField(fn,name,field);
    }
    uint64_t functionRead(uint64_t fn,const std::string& name,bool script) {
        if (name=="length") return functionLength(fn);
        if (name=="prototype") return functionPrototype(fn);
        if (name=="call" || name=="apply" || objectTrait(name)) return bindMethod(fn,intrinsicMethod(name));
        uint64_t value=0;
        if (functionField(fn,name,value)) return value;
        if (name=="constructor") {
            auto i=prototypeOwners.find(fn);
            return i==prototypeOwners.end() ? functionClass(fn) : i->second;
        }
        if (name=="toString") {
            auto& target=nativeMethods[nullptr]["Function.toString"];
            if (!target) target=addHostFn([](uint64_t,int,uint64_t*) {
                return g_rt->makeString("function Function() {}");
            },"Function.toString");
            return target;
        }
        if (objectOperation(name)) {
            auto target=objectDefault(name);
            return target ? target : intrinsicMethod(name);
        }
        if (script && isBound(fn))
            as3rt_raise_error("ReferenceError","Error #1069: Property "+name+" not found on MethodClosure.");
        return pack(5,0);
    }
    void functionWrite(uint64_t fn,const std::string& name,uint64_t value) {
        if (name=="length" || (name=="prototype" && isBound(fn))) {
            as3rt_raise_error("ReferenceError","Error #1074: Illegal write to read-only property "+name+".");
        } else if (objectTrait(name) || name=="call" || name=="apply") {
            as3rt_raise_error("ReferenceError","Error #1037: Cannot assign to a method "+name+".");
        } else if (isBound(fn)) {
            as3rt_raise_error("ReferenceError","Error #1056: Cannot create property "+name+" on MethodClosure.");
        } else if (name=="prototype") {
            auto tag=tag_of(value);
            if (tag<4 || tag==6)
                as3rt_raise_error("TypeError","Error #1049: Prototype objects must be vanilla Objects.");
            else writableFunction(fn).prototype=tag<7 ? pack(5,0) : value;
        } else {
            if (prototypeOwners.count(fn)) prototypeFields.insert(name);
            writableFunction(fn).values.set(name,value);
        }
    }
    uint64_t deleteFunctionField(uint64_t fn,const std::string& name) {
        if (isBound(fn) || name=="length" || name=="prototype" ||
            name=="call" || name=="apply" || objectTrait(name)) return pack(3,0);
        if (functionValues(fn).count(name)) writableFunction(fn).values.erase(name);
        return pack(3,1);
    }
