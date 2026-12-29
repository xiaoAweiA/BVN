#pragma once
#include "bvn/as3rt.hpp"
#include "bvn/as3_unicode.hpp"
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

extern "C" uint64_t bvnrt_del_property_dyn(uint64_t,uint64_t);

namespace bvn::flashjson {
using Atom=uint64_t;

// Object keys need the same escaping as string values. Otherwise a valid
// settings file can become unreadable after one edit and a restart.
inline void quote(std::string& out, const std::string& bytes) {
    constexpr char hex[]="0123456789abcdef";
    out.push_back('"');
    for (unsigned char c:bytes) {
        switch (c) {
            case '"':  out+="\\\""; break;
            case '\\': out+="\\\\"; break;
            case '\b': out+="\\b"; break;
            case '\f': out+="\\f"; break;
            case '\n': out+="\\n"; break;
            case '\r': out+="\\r"; break;
            case '\t': out+="\\t"; break;
            default:
                if (c<0x20) {
                    out+="\\u00";
                    out.push_back(hex[c>>4]);
                    out.push_back(hex[c&15]);
                } else out.push_back(static_cast<char>(c));
        }
    }
    out.push_back('"');
}

// ABC strings index UTF-16 code units. Keep escapes in that same form until
// a complete string is available, including paired and isolated surrogates.
// The package reader accepts NaN and partial documents, JSON.parse cannot.
class Reader {
    struct Invalid {};
    struct TooDeep {};
    std::u16string text;
    size_t pos=0;
    char16_t next() const {return pos<text.size()?text[pos]:0;}
    bool eat(char16_t c) {
        if (pos>=text.size() || text[pos]!=c) return false;
        ++pos;
        return true;
    }
    void ws() {
        while (eat(' ') || eat('\n') || eat('\t') || eat('\r')) {}
    }
    void expect(char16_t c) {if (!eat(c)) throw Invalid{};}
    void literal(std::u16string_view word) {
        for (auto c:word) expect(c);
    }
    std::u16string str() {
        std::u16string out;
        expect('"');
        while (!eat('"')) {
            if (next()<0x20) throw Invalid{};
            if (!eat('\\')) {out.push_back(text[pos++]);continue;}
            if (pos==text.size()) throw Invalid{};
            auto c=text[pos++];
            switch (c) {
            case '"':case '/':case '\\': break;
            case 'n': c='\n';break;
            case 't': c='\t';break;
            case 'b': c='\b';break;
            case 'f': c='\f';break;
            case 'r': c='\r';break;
            case 'u': {
                c=0;
                for (int i=0;i<4;++i) {
                    auto h=next();
                    if (h>='0' && h<='9') h-='0';
                    else if (h>='A' && h<='F') h-='A'-10;
                    else if (h>='a' && h<='f') h-='a'-10;
                    else throw Invalid{};
                    c=char16_t(c*16+h);
                    ++pos;
                }
                break;
            }
            default: throw Invalid{};
            }
            out.push_back(c);
        }
        return out;
    }
    void digits() {
        size_t at=pos;
        while (next()>='0' && next()<='9') ++pos;
        if (at==pos) throw Invalid{};
    }
    Atom number() {
        const auto start=pos;
        eat('-');
        if (!eat('0')) digits();
        if (eat('.')) digits();
        if (eat('e') || eat('E')) {
            if (!eat('-')) eat('+');
            digits();
        }
        std::string ascii;
        ascii.reserve(pos-start);
        for (auto i=start;i<pos;++i) ascii.push_back(static_cast<char>(text[i]));
        return as3rt_double(std::strtod(ascii.c_str(),nullptr));
    }
    Atom value(unsigned depth) {
        if (depth>512) throw TooDeep{};
        ws();
        switch (next()) {
        case '"':return as3rt_make_string_utf16(str());
        case 't':literal(u"true");return as3rt_boolv(true);
        case 'f':literal(u"false");return as3rt_boolv(false);
        case 'n':literal(u"null");return as3rt_null();
        case '{': {
            ++pos;
            auto object=as3rt_new_object("Object");
            ws();
            if (eat('}')) return object;
            do {
                ws();
                auto name=unicode::stringBytes(str());
                ws();
                expect(':');
                auto item=value(depth+1);
                as3rt_set_prop(object,name,item);
                ws();
            } while (eat(','));
            expect('}');
            return object;
        }
        case '[': {
            ++pos;
            auto array=as3rt_new_array();
            ws();
            if (eat(']')) return array;
            do {
                as3rt_array_push(array,value(depth+1));
                ws();
            } while (eat(','));
            expect(']');
            return array;
        }
        default:return number();
        }
    }

    // Revive in postorder, using a snapshot of the original member names.
    // Returning undefined removes an array index without shrinking length.
    static Atom visit(Atom holder,const std::string& key,Atom reviver,unsigned depth) {
        if (depth>512) throw TooDeep{};
        auto v=as3rt_get_prop(holder,key);
        auto child=[&](const std::string& k) {
            auto item=visit(v,k,reviver,depth+1);
            if (as3rt_exception_pending()) return false;
            if (as3rt_tag_of(item)==5) bvnrt_del_property_dyn(v,as3rt_make_string(k));
            else as3rt_set_prop(v,k,item);
            return !as3rt_exception_pending();
        };
        if (as3rt_tag_of(v)==9) {
            const auto n=static_cast<size_t>(as3rt_to_number(as3rt_get_prop(v,"length")));
            for (size_t i=0;i<n;++i) if (!child(std::to_string(i))) return as3rt_undefined();
        } else if (as3rt_tag_of(v)==7) {
            for (auto& name:as3rt_object_keys(v)) if (!child(name)) return as3rt_undefined();
        }
        Atom args[]{as3rt_make_string(key),v};
        return as3rt_aot_call(reviver,holder,2,args);
    }
public:
    explicit Reader(Atom input):text(unicode::utf16Units(as3rt_to_string(input))) {}
    static Atom parse(Atom,int argc,Atom* argv) try {
        if (!argc || as3rt_tag_of(argv[0])==4 || as3rt_tag_of(argv[0])==5) throw Invalid{};
        Reader parser(argv[0]);
        auto result=parser.value(0);
        parser.ws();
        if (parser.pos!=parser.text.size()) throw Invalid{};
        if (argc<2 || as3rt_tag_of(argv[1])!=8) return result;
        auto root=as3rt_new_object("Object");
        as3rt_set_prop(root,"",result);
        return visit(root,"",argv[1],0);
    } catch (const Invalid&) {
        as3rt_raise_error("SyntaxError","Error #1132: Invalid JSON parse input.");
        return as3rt_undefined();
    } catch (const TooDeep&) {
        as3rt_raise_error("Error","Error #1023: Stack overflow occurred.");
        return as3rt_undefined();
    }
};
} // namespace bvn::flashjson
