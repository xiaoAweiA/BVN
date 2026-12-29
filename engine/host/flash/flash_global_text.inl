// Top-level String functions and flash.utils byte-oriented variants.
extern "C" uint64_t bvnrt_convert_string(uint64_t value);
namespace {
uint64_t globalArityError() {
    as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
    return as3rt_undefined();
}
uint64_t badURI() {
    as3rt_raise_error("URIError","Error #1052: Invalid URI.");
    return as3rt_undefined();
}
std::string globalString(int argc, uint64_t* args) {
    // Omitted optional argument uses the literal default "undefined".
    // Passing undefined through a typed String parameter produces null.
    if (!argc) return "undefined";
    auto tag=as3rt_tag_of(args[0]);
    if (tag==4 || tag==5) return "null";
    auto text=bvnrt_convert_string(args[0]);
    return as3rt_exception_pending() ? std::string() : as3rt_to_string(text);
}
uint64_t validXMLName(uint64_t,int argc,uint64_t* args) {
    if (argc>1) return globalArityError();
    if (!argc || as3rt_tag_of(args[0])==4 || as3rt_tag_of(args[0])==5) return as3rt_boolv(false);
    auto name=globalString(argc,args);
    return as3rt_boolv(xml::validName(unicode::utf16Units(name)));
}

namespace uri {
constexpr std::string_view reserved=";/?:@&=+$,#";
constexpr std::string_view marks="-_.!~*'()";
constexpr std::string_view legacy="@*_+-./";
enum class Mode { Full, Component, Escape, MultiByte };
inline bool alnum(unsigned c) {
    return (c>='a' && c<='z') || (c>='A' && c<='Z') || (c>='0' && c<='9');
}
inline void hexPair(std::string& out,unsigned char b) {
    constexpr char digits[]="0123456789ABCDEF";
    out.push_back(digits[b>>4]);
    out.push_back(digits[b&15]);
}
inline int hex(unsigned c) {
    if (c>='0' && c<='9') return c-'0';
    if (c>='a' && c<='f') return c-'a'+10;
    if (c>='A' && c<='F') return c-'A'+10;
    return -1;
}
// Both byte codecs stop at a literal NUL. AIR 3.4 consumes the
// following unit even on a mismatch. AIR 19 preserves valid suffixes.
void prepareMultiByte(std::string& input) {
    if (auto pos=input.find('\0');pos!=input.npos) input.resize(pos);
    if (input.find(char(0xed))==input.npos) return;
    auto units=unicode::utf16Units(input);
    size_t count=0;
    for (size_t i=0;i<units.size();++i) {
        const auto u=units[i];
        if (u>=0xd800 && u<0xdc00) {
            if (i+1<units.size() && units[i+1]>=0xdc00 && units[i+1]<0xe000) {
                const auto low=units[++i];
                units[count++]=u; units[count++]=low;
            } else {
                if (as3rt_legacy_air() && ++i==units.size()) break;
                units[count++]=0xfffd;
            }
        } else units[count++]=(u>=0xdc00 && u<0xe000) ? 0xfffd : u;
    }
    input=unicode::stringBytes(std::u16string_view(units.data(),count));
}
template<Mode mode>
uint64_t encode(uint64_t,int argc,uint64_t* args) {
    if (argc>1 || (!argc && mode==Mode::MultiByte)) return globalArityError();
    auto text=globalString(argc,args);
    if (as3rt_exception_pending()) return as3rt_undefined();
    if constexpr (mode==Mode::MultiByte) prepareMultiByte(text);
    std::string out;
    out.reserve(text.size());
    if constexpr (mode==Mode::Escape) {
        for (auto c:unicode::utf16Units(text)) {
            if (alnum(c) || (c<128 && legacy.find(char(c))!=legacy.npos)) {
                out.push_back(char(c));
                continue;
            }
            out.push_back('%');
            if (c>255) { out.push_back('u'); hexPair(out,uint8_t(c>>8)); }
            hexPair(out,uint8_t(c));
        }
    } else {
        for (size_t i=0;i<text.size();++i) {
            const auto c=uint8_t(text[i]);
            if constexpr (mode==Mode::MultiByte) {
                if (!c) break;
            } else if (c==0xed && i+1<text.size() && (uint8_t(text[i+1])&0xe0)==0xa0) {
                // A valid surrogate pair has already become four UTF-8 bytes.
                return badURI();
            }
            if (alnum(c) || (mode!=Mode::MultiByte && marks.find(char(c))!=marks.npos) ||
                    (mode==Mode::Full && reserved.find(char(c))!=reserved.npos))
                out.push_back(char(c));
            else { out.push_back('%'); hexPair(out,c); }
        }
    }
    return as3rt_make_string(out);
}
uint64_t unescape(uint64_t,int argc,uint64_t* args) {
    if (argc>1) return globalArityError();
    auto bytes=globalString(argc,args);
    if (as3rt_exception_pending()) return as3rt_undefined();
    auto text=unicode::utf16Units(bytes);
    size_t end=0;
    for (size_t i=0;i<text.size();++i) {
        auto c=text[i];
        if (c=='%' && i+2<text.size()) {
            const bool wide=text[i+1]=='u';
            const size_t count=wide ? 4 : 2;
            size_t pos=i+(wide ? 2 : 1);
            if (pos+count<=text.size()) {
                unsigned value=0;
                size_t k=0;
                for (;k<count;++k) {
                    auto digit=hex(text[pos+k]);
                    if (digit<0) break;
                    value=value*16+digit;
                }
                if (k==count) {
                    c=char16_t(value);
                    i=pos+count-1;
                }
            }
        }
        text[end++]=c;
    }
    return as3rt_make_string_utf16(std::u16string_view(text.data(),end));
}

inline bool readByte(std::string_view s,size_t i,uint8_t& byte) {
    if (i+3>s.size() || s[i]!='%') return false;
    int first=hex(s[i+1]),second=hex(s[i+2]);
    if (first<0 || second<0) return false;
    byte=uint8_t(first*16+second);
    return true;
}
template<Mode mode>
uint64_t decode(uint64_t,int argc,uint64_t* args) {
    if (argc>1) return globalArityError();
    auto s=globalString(argc,args);
    if (as3rt_exception_pending()) return as3rt_undefined();
    std::string out;
    out.reserve(s.size());
    for (size_t i=0;i<s.size();) {
        if (s[i]!='%') { out.push_back(s[i++]); continue; }
        uint8_t b;
        if (!readByte(s,i,b)) return badURI();
        if (b<128) {
            if (mode==Mode::Full && reserved.find(char(b))!=reserved.npos) out.append(s,i,3);
            else out.push_back(char(b));
            i+=3;
            continue;
        }
        if (b<0xc2 || b>0xf4) return badURI();
        unsigned n=b<0xe0 ? 2 : b<0xf0 ? 3 : 4;
        out.push_back(char(b));
        i+=3;
        for (unsigned k=1;k<n;++k,i+=3) {
            uint8_t next;
            if (!readByte(s,i,next) || (next&0xc0)!=0x80) return badURI();
            if (k==1 && ((b==0xe0 && next<0xa0) || (b==0xf0 && next<0x90) ||
                         (b==0xf4 && next>0x8f))) return badURI();
            out.push_back(char(next));
        }
    }
    return as3rt_make_string(out);
}
// flash.utils.unescapeMultiByte accepts legacy single-byte characters
// when a byte cannot begin a well-formed UTF-8 sequence.
uint64_t unescapeMulti(uint64_t,int argc,uint64_t* args) {
    if (argc!=1) return globalArityError();
    auto s=globalString(argc,args);
    if (as3rt_exception_pending()) return as3rt_undefined();
    prepareMultiByte(s);
    size_t count=0;
    // A decoded NUL terminates only the current run of %XX bytes.
    bool truncated=false;
    for (size_t i=0;i<s.size();) {
        if (s[i]!='%') { truncated=false; s[count++]=s[i++]; continue; }
        if (++i>=s.size() || !s[i]) break;
        int high=hex(s[i++]);
        if (high<0) continue;
        if (i>=s.size() || !s[i]) break;
        int low=hex(s[i++]);
        if (!low && !high) truncated=true;
        if (!truncated && low>=0) s[count++]=char(high*16+low);
    }
    std::u16string out;
    out.reserve(count);
    for (size_t i=0;i<count;) {
        uint32_t start=uint8_t(s[i++]);
        if (start<0xc2 || start>=0xf8) { out.push_back(char16_t(start)); continue; }
        unsigned n=start<0xe0 ? 1 : start<0xf0 ? 2 : 3;
        uint32_t code=start&(0x3fu>>n);
        bool valid=i+n<=count;
        for (unsigned k=0;k<n && valid;++k) {
            const auto b=uint8_t(s[i+k]);
            valid=(b&0xc0)==0x80;
            code=(code<<6)|(b&0x3f);
        }
        if (!valid || (n==2 && code<0x800) || (n==3 && code<0x10000)) {
            out.push_back(char16_t(start));
            continue;
        }
        i+=n;
        if (code>=0x10000) {
            code-=0x10000;
            out.push_back(char16_t(0xd800|((code>>10)&1023)));
            code=0xdc00|(code&1023);
        }
        out.push_back(char16_t(code));
    }
    return as3rt_make_string_utf16(out);
}
} // namespace uri
} // namespace
