// Called only after conversion of both operands. Do not hold any ByteArray
// pointer across user code or across AVM2 instructions.
uint64_t bvnrt_float4(uint64_t x,uint64_t y,uint64_t z,uint64_t w) {
    auto obj=as3rt_new_object("float4");
    const char* keys[]={"x","y","z","w"};
    const uint64_t values[]={x,y,z,w};
    for (int k=0;k<4;k++)
        as3rt_set_prop(obj,keys[k],from_double(float(RT().scriptNumber(values[k]))));
    return obj;
}
uint64_t bvnrt_extended_conversion(int32_t code,uint64_t val) {
    auto& rt=RT();
    if (code==0x71 || code==0x72) {
        auto s=rt.scriptString(val);
        if (rt.hasThrown) return as3rt_undefined();
        std::string out;
        const bool attr=code==0x72;
        for (char ch:s) {
            if (ch=='&') out+="&amp;";
            else if (ch=='<') out+="&lt;";
            else if (ch=='>' && !attr) out+="&gt;";
            else if (attr && ch=='"') out+="&quot;";
            else if (attr && ch=='\t') out+="&#x9;";
            else if (attr && ch=='\n') out+="&#xA;";
            else if (attr && ch=='\r') out+="&#xD;";
            else out+=ch;
        }
        return rt.makeString(out);
    }
    if ((code==0x7a || code==0x7b) && tag_of(val)==7 &&
        as3rt_object_class_name(val)=="float4") return val;
    auto n=rt.scriptNumber(val);
    if (rt.hasThrown) return as3rt_undefined();
    if (code==0x7a) return from_double(n);
    uint64_t f=from_double(float(n));
    return code==0x7b ? bvnrt_float4(f,f,f,f) : f;
}
uint64_t bvnrt_memory_op(int32_t op,uint64_t addr,uint64_t value) {
    auto& rt=RT();
    const uint32_t index=uint32_t(rt.scriptInt(addr));
    if (rt.hasThrown) return as3rt_undefined();
    const bool wide=(op==0xa || op==0xb);
    const bool store=op==0xb || op>=0x3a;
    const int type=wide?5:op-(store?0x3a:0x35);
    if (type<0 || type>5) {
        as3rt_raise_error("VerifyError","Error #1011: Illegal memory opcode.");
        return as3rt_undefined();
    }
    constexpr size_t sizes[]={1,2,4,4,8,16};
    const auto width=sizes[type];
    // Windows x64 is little endian. memcpy also supports unaligned operations.
    uint32_t i=0;
    double d=0;
    float f[4]={};
    if (store) {
        if (type<3) i=uint32_t(rt.scriptInt(value));
        else if (type==3) f[0]=float(rt.scriptNumber(value));
        else if (type==4) d=rt.scriptNumber(value);
        else {
            const char* keys[]={"x","y","z","w"};
            value=bvnrt_extended_conversion(0x7b,value);
            for (int k=0;k<4 && !rt.hasThrown;k++)
                f[k]=float(rt.scriptNumber(as3rt_get_own_prop(value,keys[k])));
        }
        if (rt.hasThrown) return as3rt_undefined();
    }
    auto& domain=rt.dom(rt.curDomain());
    size_t length=0;
    uint8_t* bytes=nullptr;
    if (domain.memory && domainBytes) {
        bytes=domainBytes(domain.memory,store,length);
        if (rt.hasThrown) return as3rt_undefined();
    }
    if (length<minDomainBytes) {
        if (domain.scratch.empty()) domain.scratch.resize(minDomainBytes);
        bytes=domain.scratch.data(); length=domain.scratch.size();
    }
    if (!bytes || width>length || size_t(index)>length-width) {
        as3rt_raise_error("RangeError","Error #1506: The specified range is invalid.");
        return as3rt_undefined();
    }
    void* slot=type<3 ? static_cast<void*>(&i) :
               type==4 ? static_cast<void*>(&d) : static_cast<void*>(f);
    if (store) {
        std::memcpy(bytes+index,slot,width);
        return as3rt_undefined();
    }
    std::memcpy(slot,bytes+index,width);
    if (type<3) return bvnrt_push_int(int32_t(i));
    if (type==5) return bvnrt_float4(from_double(f[0]),from_double(f[1]),from_double(f[2]),from_double(f[3]));
    return from_double(type==4 ? d : double(f[0]));
}
uint64_t bvnrt_outer_scope(int32_t index,int32_t declared,int32_t count,uint64_t* scopes) {
    // A method on a class can have an implicit global preceding its
    // captured chain. Never read into the body's local scope stack.
    if (index>=0 && index<declared) {
        if (!index && count<declared) return RT().getGlobal();
        const int slot=index-(declared>count ? declared-count : 0);
        if (slot>=0 && slot<count && scopes) return scopes[slot];
    }
    as3rt_raise_error("VerifyError","Error #1019: Scope object out of bounds.");
    return as3rt_undefined();
}
uint64_t bvnrt_call_static(const char* name,uint64_t self,int32_t argc,uint64_t* args) {
    if (tag_of(self)==4 || tag_of(self)==5) {
        as3rt_raise_error("TypeError",tag_of(self)==4 ? "Error #1009: Null receiver." : "Error #1010: Undefined receiver.");
        return as3rt_undefined();
    }
    auto fn=bvnrt_new_closure(name,0,nullptr);
    if (tag_of(fn)!=8) {
        as3rt_raise_error("VerifyError","Error #1107: Invalid static method.");
        return as3rt_undefined();
    }
    return bvnrt_call_function(fn,self,argc,args);
}
