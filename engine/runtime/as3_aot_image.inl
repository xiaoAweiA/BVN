// The AOT compiler emits ELF64/AMD64 relocatable objects with the Windows
// calling convention. Relocate our two code models here, then publish all
// functions at once. No dependency on a Python or LLVM runtime in the game.
bool Runtime::linkAotImage(const std::vector<uint8_t>& obj,std::string* err) {
    auto fail=[&](const std::string& why) {
        if (err) *err=why;
        return false;
    };
    auto valid=[&](uint64_t off,uint64_t bytes) {
        return off<=obj.size() && bytes<=obj.size()-off;
    };
    struct Header {
        uint8_t ident[16];
        uint16_t type,machine;
        uint32_t version;
        uint64_t entry,phoff,shoff;
        uint32_t flags;
        uint16_t ehsize,phentsize,phnum,shentsize,shnum,shstrndx;
    };
    struct Section {
        uint32_t name,type;
        uint64_t flags,addr,off,size;
        uint32_t link,info;
        uint64_t align,entsize;
    };
    struct Symbol {
        uint32_t name;
        uint8_t info,other;
        uint16_t section;
        uint64_t value,size;
    };
    struct Rela { uint64_t offset,info; int64_t addend; };
    static_assert(sizeof(Header)==64 && sizeof(Section)==64 && sizeof(Symbol)==24 && sizeof(Rela)==24);
    Header header;
    if (!valid(0,sizeof(header))) return fail("not ELF object");
    std::memcpy(&header,obj.data(),sizeof(header));
    if (std::memcmp(header.ident,"\177ELF\2\1\1",7) || header.type!=1 || header.machine!=62 ||
        header.version!=1 || header.ehsize!=sizeof(Header) || header.shentsize!=sizeof(Section) ||
        header.shstrndx>=header.shnum || !valid(header.shoff,sizeof(Section)*header.shnum))
        return fail("invalid AOT ELF header");

    std::vector<Section> sections(header.shnum);
    std::memcpy(sections.data(),obj.data()+header.shoff,sizeof(Section)*sections.size());
    const auto& names=sections[header.shstrndx];
    if (names.type!=3) return fail("missing section names");
    struct Chunk { uint64_t address=0; bool literal=false; };
    std::vector<Chunk> chunks(header.shnum);
    auto getName=[&](const Section& table,uint32_t offset,std::string_view& out) {
        if (offset>=table.size) return false;
        const char* s=reinterpret_cast<const char*>(obj.data()+table.off+offset);
        const char* end=static_cast<const char*>(std::memchr(s,0,size_t(table.size-offset)));
        if (!end) return false;
        out={s,size_t(end-s)};
        return true;
    };
    size_t symbolsIndex=0;
    for (size_t i=1;i<sections.size();++i) {
        const auto& s=sections[i];
        if (s.type!=8 && !valid(s.off,s.size)) return fail("truncated AOT section");
        if (s.type==2) symbolsIndex=i;
        if (s.type==4 && (s.info>=sections.size() || s.entsize!=sizeof(Rela) || s.size%sizeof(Rela)))
            return fail("invalid AOT relocation table");
    }
    if (!symbolsIndex) return fail("no .symtab");
    const auto& symtab=sections[symbolsIndex];
    if (symtab.link>=sections.size() || sections[symtab.link].type!=3 ||
        symtab.entsize!=sizeof(Symbol) || symtab.size%sizeof(Symbol))
        return fail("invalid AOT symbol table");
    const auto& strings=sections[symtab.link];
    struct Entry {
        Symbol sym{};
        uint64_t address=0;
        std::string name;
        bool indirectFlag=false;
    };
    std::vector<Entry> entries(size_t(symtab.size/sizeof(Symbol)));
    bool needStackProbe=false;
    for (size_t i=0;i<entries.size();++i) {
        auto& e=entries[i];
        auto& sym=e.sym;
        std::memcpy(&sym,obj.data()+symtab.off+i*sizeof(sym),sizeof(sym));
        std::string_view name;
        if (!getName(strings,sym.name,name)) return fail("invalid AOT symbol name");
        if (sym.section) {
            if (sym.section==0xfff1) { e.address=sym.value; continue; } // SHN_ABS
            if (sym.section>=sections.size() || sym.value>sections[sym.section].size ||
                sym.size>sections[sym.section].size-sym.value)
                return fail("invalid AOT symbol extent");
            if ((sym.info&15)==2) e.name.assign(name);
            continue;
        }
        if (name.empty()) continue;
        if (name=="_GLOBAL_OFFSET_TABLE_") { e.name.assign(name); continue; }
        // Resolve once per symbol. One package can call the same import
        // thousands of times, including during every timeline placement.
        e.name.assign(name);
        e.indirectFlag=name=="bvnrt_exception_cell";
        e.address=e.indirectFlag ? reinterpret_cast<uintptr_t>(&hasThrown) : lookupSymbol(e.name);
        if (!e.address) return fail("unsupported AOT runtime import: "+e.name);
        if (name=="__chkstk") needStackProbe=true;
    }
    // Keep machine code, constants and mutable data on distinct pages.
    // Only the first region becomes executable, and only after relocation.
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    const uint64_t page=info.dwPageSize;
    auto alignUp=[](uint64_t pos,uint64_t n) { return (pos+n-1)&~(n-1); };
    uint64_t size=0;
    auto layout=[&](uint64_t flags) {
        for (size_t i=1;i<sections.size();++i) {
            const auto& s=sections[i];
            if (s.type!=1 || !s.size || (s.flags&7)!=flags) continue;
            if (s.align>page || (s.align && (s.align&(s.align-1)))) return false;
            size=alignUp(size,std::max<uint64_t>(s.align,16));
            if (size>INT32_MAX || s.size>INT32_MAX-size) return false;
            std::string_view name;
            if (!getName(names,s.name,name)) return false;
            chunks[i]={size,flags==2 && (name.find(".rodata")==0 || name.find(".lrodata")==0)};
            size+=s.size;
        }
        return true;
    };
    if (!layout(6)) return fail("invalid AOT text");
    const auto probeOffset=alignUp(size,16);
    if (needStackProbe) size=probeOffset+16;
    uint64_t codeEnd=size=alignUp(size,page);
    if (!layout(2)) return fail("invalid AOT constants");
    const auto gotOffset=alignUp(size,16);
    size=gotOffset+sizeof(uint64_t)*entries.size();
    uint64_t readEnd=size=alignUp(size,page);
    if (!layout(3) || !size || size>INT32_MAX) return fail("invalid AOT data");
    struct Region {
        void* ptr;
        ~Region() { if (ptr) VirtualFree(ptr,0,MEM_RELEASE); }
    } region{VirtualAlloc(nullptr,size,MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE)};
    if (!region.ptr) return fail("VirtualAlloc failed");
    const auto base=reinterpret_cast<uintptr_t>(region.ptr);
    for (size_t i=1;i<sections.size();++i) {
        const auto& s=sections[i];
        if (s.type!=1 || !(s.flags&2) || !s.size) continue;
        if ((s.flags&7)==7) return fail("writable executable AOT section");
        chunks[i].address+=base;
        std::memcpy(reinterpret_cast<void*>(chunks[i].address),obj.data()+s.off,size_t(s.size));
    }
    const auto got=base+gotOffset;
    const auto probe=base+probeOffset;
    for (size_t i=0;i<entries.size();++i) {
        auto& e=entries[i];
        const auto sec=e.sym.section;
        if (!sec && e.name=="_GLOBAL_OFFSET_TABLE_") e.address=got;
        if (sec && sec<sections.size()) {
            if (chunks[sec].address) e.address=chunks[sec].address+e.sym.value;
        }
        const auto cell=got+sizeof(uint64_t)*i;
        std::memcpy(reinterpret_cast<void*>(cell),&e.address,sizeof(e.address));
        if (e.indirectFlag) e.address=cell;
        if (needStackProbe && e.name=="__chkstk" && !sec) {
            // The Windows backend emits PLT32 for the stack probe even
            // under nonlazybind. A standard x86-64 PLT tail jump through
            // the GOT leaves RAX and the caller's return address intact.
            auto* plt=reinterpret_cast<uint8_t*>(probe);
            plt[0]=0xff;
            plt[1]=0x25;
            const auto displacement=int32_t(cell-(probe+6));
            std::memcpy(plt+2,&displacement,sizeof(displacement));
        }
    }
    for (const auto& section:sections) {
        if (section.type!=4) continue;
        const auto address=chunks[section.info].address;
        if (!address) continue;
        if (section.link!=symbolsIndex) return fail("invalid AOT relocation symbols");
        const auto extent=sections[section.info].size;
        for (size_t k=0;k<section.size;k+=sizeof(Rela)) {
            Rela r;
            std::memcpy(&r,obj.data()+section.off+k,sizeof(r));
            const uint32_t kind=uint32_t(r.info);
            const auto index=r.info>>32;
            if (index>=entries.size()) return fail("invalid AOT relocation symbol");
            const auto& e=entries[size_t(index)];
            const bool narrow=kind==2 || kind==4 || kind==9 || kind==41 || kind==42;
            if (r.offset>extent || (narrow?4u:8u)>extent-r.offset)
                return fail("invalid AOT relocation extent");
            const uint64_t place=address+r.offset;
            const auto target=e.address;
            uint64_t value;
            switch (kind) {
                case 1: value=target+r.addend; break; // 64
                case 25: value=target+r.addend-got; break;           // GOTOFF64
                case 29: value=got+r.addend-place; break;           // GOTPC64
                case 24: case 2: value=target+r.addend-place; break; // PC64 / PC32
                case 4:                                             // PLT32
                    value=(needStackProbe && e.name=="__chkstk" ? probe : target)+r.addend-place;
                    break;
                case 9: case 41: case 42:                           // GOTPCREL(X)
                    value=got+index*sizeof(uint64_t)+r.addend-place;
                    break;
                default: return fail("unsupported AOT relocation "+std::to_string(kind));
            }
            auto* destination=reinterpret_cast<void*>(place);
            if (narrow) {
                const int32_t rel=int32_t(value);
                if (uint64_t(int64_t(rel))!=value) return fail("AOT relocation out of range");
                std::memcpy(destination,&rel,sizeof(rel));
            } else std::memcpy(destination,&value,sizeof(value));
        }
    }
    DWORD old=0;
    if (readEnd>codeEnd && !VirtualProtect(reinterpret_cast<void*>(base+codeEnd),
                                          readEnd-codeEnd,PAGE_READONLY,&old))
        return fail("cannot protect AOT constants");
    if (codeEnd && (!VirtualProtect(region.ptr,codeEnd,PAGE_EXECUTE_READ,&old) ||
                    !FlushInstructionCache(GetCurrentProcess(),region.ptr,codeEnd)))
        return fail("cannot publish AOT code");
    allocations.push_back(region.ptr);
    region.ptr=nullptr;
    for (size_t i=1;i<sections.size();++i)
        if (chunks[i].literal) constantSections.emplace_back(chunks[i].address,chunks[i].address+sections[i].size);
    for (auto& e:entries) {
        if ((e.sym.info&15)==2 && e.sym.section && e.sym.section<sections.size() &&
            (sections[e.sym.section].flags&4) && e.address)
            aotFuncs.try_emplace(std::move(e.name),e.address);
    }
    return true;
}
