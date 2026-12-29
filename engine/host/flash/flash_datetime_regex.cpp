#include "flash_datetime_regex.hpp"
#include "bvn/as3rt.hpp"

#include <windows.h>
#include <icu.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <limits>
#include <list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace bvn {
namespace {
using Atom=uint64_t;
using Native=Atom(*)(Atom,int,Atom*);
using Text=std::basic_string<UChar>;
constexpr double invalid=std::numeric_limits<double>::quiet_NaN();

Text utf16(const std::string& s) {
    Text out(s.size()+1,0);
    UErrorCode error=U_ZERO_ERROR;
    int32_t size=0;
    u_strFromUTF8WithSub(out.data(),int32_t(out.size()),&size,s.data(),int32_t(s.size()),0xfffd,nullptr,&error);
    out.resize(U_SUCCESS(error)?size:0);
    return out;
}
Atom utf8(const UChar* data,int32_t length) {
    std::string out(size_t(length)*3+1,0);
    UErrorCode error=U_ZERO_ERROR;
    int32_t size=0;
    u_strToUTF8WithSub(out.data(),int32_t(out.size()),&size,data,length,0xfffd,nullptr,&error);
    out.resize(U_SUCCESS(error)?size:0);
    return as3rt_make_string(out);
}
void method(Atom cls,const std::string& name,Native fn) {
    as3rt_class_add_method(cls,name,as3rt_make_host_function(name,fn));
}
void property(Atom cls,const std::string& name,Native get,Native set=nullptr) {
    as3rt_class_add_getter(cls,name,as3rt_make_host_function(name,get));
    if (set) as3rt_class_add_setter(cls,name,as3rt_make_host_function(name,set));
}

// AS3 supports PCRE's (?P<name>...) syntax. Normalize these names for ICU,
// keeping the original names for the extra properties on the result Array.
struct Pattern {
    std::string source, flags;
    std::vector<std::pair<std::string,int>> names;
    std::unique_ptr<URegularExpression,decltype(&uregex_close)> re{nullptr,&uregex_close};

    Pattern(std::string s,std::string f) : source(std::move(s)),flags(std::move(f)) {
        uint32_t opts=0;
        for (char flag:flags) {
            if (flag=='i') opts|=UREGEX_CASE_INSENSITIVE;
            if (flag=='m') opts|=UREGEX_MULTILINE;
            if (flag=='s') opts|=UREGEX_DOTALL;
            if (flag=='x') opts|=UREGEX_COMMENTS;
        }
        std::string pattern;
        bool inClass=false;
        for (size_t i=0;i<source.size();++i) {
            char c=source[i];
            if (c=='\\' && i+1<source.size()) {
                // The Flash player uses ASCII word and digit classes. ICU
                // defaults to Unicode categories (including CJK letters).
                const char token=source[i+1];
                if (token=='w' || token=='W' || token=='d' || token=='D' || token=='s' || token=='S') {
                    bool negate=token=='W' || token=='D' || token=='S';
                    pattern+=negate?"[^":"[";
                    if (token=='w' || token=='W') pattern+="a-zA-Z_0-9";
                    else if (token=='d' || token=='D') pattern+="0-9";
                    else pattern+="\\x09-\\x0d\\x20";
                    pattern+="]";
                    ++i;
                    continue;
                }
                pattern+=c;
                pattern+=source[++i];
                continue;
            }
            if (c=='[') inClass=true;
            if (c==']') inClass=false;
            if (!inClass && c=='(' && source.compare(i,4,"(?P<")==0) {
                const auto end=source.find('>',i+4);
                if (end==std::string::npos || end==i+4) return;
                names.emplace_back(source.substr(i+4,end-i-4),0);
                pattern+="(?<N"+std::to_string(names.size())+">";
                i=end;
            } else pattern+=c;
        }
        auto text=utf16(pattern.empty()?"(?:)":pattern);
        UErrorCode err=U_ZERO_ERROR;
        re.reset(uregex_open(text.data(),int32_t(text.size()),opts,nullptr,&err));
        if (U_FAILURE(err) || !re) return; // Invalid AS3 patterns never match.
        uregex_setTimeLimit(re.get(),20,&err);
        uregex_setStackLimit(re.get(),1024*1024,&err);
        for (size_t i=0;i<names.size();++i) {
            auto name=utf16("N"+std::to_string(i+1));
            names[i].second=uregex_groupNumberFromName(re.get(),name.data(),int32_t(name.size()),&err);
        }
        if (U_FAILURE(err)) re.reset();
    }
};

// Retain only compiled expressions, never VM handles or pointers to input.
Pattern& compiled(std::string source,std::string flags) {
    static thread_local std::list<Pattern> cache;
    for (auto i=cache.begin();i!=cache.end();++i) {
        if (i->source==source && i->flags==flags) {
            cache.splice(cache.begin(),cache,i);
            return cache.front();
        }
    }
    if (cache.size()>=32) cache.pop_back();
    cache.emplace_front(std::move(source),std::move(flags));
    return cache.front();
}

constexpr const char* sourceKey="\001pattern";
constexpr const char* flagsKey="\001flags";
constexpr const char* indexKey="\001lastIndex";
constexpr const char* flagNames[]={"global","ignoreCase","multiline","dotall","extended"};
constexpr char flagCodes[]="gimsx";
Atom reCtor(Atom self,int n,Atom* a) {
    const bool opts=n>1 && as3rt_tag_of(a[1])!=5;
    Atom source=as3rt_make_string(""), flags=source;
    if (n && as3rt_tag_of(a[0])==7 && as3rt_class_atom_value(a[0])==as3rt_class_get("RegExp")) {
        if (opts) {
            as3rt_raise_error("TypeError","Error #1100: Cannot supply flags when constructing one RegExp from another.");
            return as3rt_undefined();
        }
        source=as3rt_get_prop(a[0],sourceKey);
        flags=as3rt_get_prop(a[0],flagsKey);
    } else {
        if (n && as3rt_tag_of(a[0])!=5) source=as3rt_make_string(as3rt_to_string(a[0]));
        if (opts) {
            auto text=as3rt_to_string(a[1]);
            std::string normalized;
            for (size_t i=0;i<5;++i) if (text.find(flagCodes[i])!=std::string::npos) normalized+=flagCodes[i];
            flags=as3rt_make_string(normalized);
        }
    }
    as3rt_set_prop(self,sourceKey,source);
    as3rt_set_prop(self,flagsKey,flags);
    as3rt_set_prop(self,indexKey,as3rt_int(0));
    return as3rt_undefined();
}
template<int I> Atom getFlag(Atom self,int,Atom*) {
    return as3rt_boolv(as3rt_to_string(as3rt_get_prop(self,flagsKey)).find(flagCodes[I])!=std::string::npos);
}
Atom reIndex(Atom self,int n,Atom* a) {
    if (n) {
        const double value=as3rt_to_number(a[0]);
        auto i=std::isfinite(value)?int64_t(std::fmod(std::trunc(value),4294967296.)):0;
        as3rt_set_prop(self,indexKey,as3rt_int(int32_t(i)));
    }
    return as3rt_get_prop(self,indexKey);
}

template<bool testOnly> Atom runPattern(Atom self,int n,Atom* a) {
    const auto input=n?as3rt_to_string(a[0]):std::string();
    const auto source=as3rt_to_string(as3rt_get_prop(self,sourceKey));
    const auto flags=as3rt_to_string(as3rt_get_prop(self,flagsKey));
    const bool global=flags.find('g')!=std::string::npos;
    auto miss=[&]() {
        if (global) as3rt_set_prop(self,indexKey,as3rt_int(0));
        return testOnly?as3rt_boolv(false):as3rt_null();
    };
    // Bound compilation, input and capture expansion independently. The ICU
    // matcher also enforces a work limit and a backtracking stack limit.
    if (source.size()>16384 || input.size()>8u*1024*1024) {
        as3rt_raise_error("RangeError","RegExp input exceeds the native limit");
        return miss();
    }
    auto& pattern=compiled(source,flags);
    auto re=pattern.re.get();
    if (!re) return miss();
    auto text=utf16(input);
    // AIR reports RegExp offsets in Unicode code points, including when a
    // supplementary character takes two code units in String.length.
    int32_t requested=global?int32_t(as3rt_to_number(as3rt_get_prop(self,indexKey))):0;
    if (requested<0 || size_t(requested)>text.size()) return miss();
    int32_t start=0;
    for (int32_t i=0;i<requested;++i) {
        if (size_t(start)>=text.size()) return miss();
        auto ch=text[start++];
        if (ch>=0xd800 && ch<=0xdbff && size_t(start)<text.size()) ++start;
    }
    UErrorCode err=U_ZERO_ERROR;
    uregex_setText(re,text.data(),int32_t(text.size()),&err);
    struct ResetInput {
        URegularExpression* re;
        ~ResetInput() {
            UErrorCode error=U_ZERO_ERROR;
            static const UChar empty[]={0};
            uregex_setText(re,empty,0,&error);
        }
    } reset{re};
    auto ok=uregex_find(re,start,&err);
    if (!ok || U_FAILURE(err)) return miss();
    if (global) as3rt_set_prop(self,indexKey,as3rt_int(u_countChar32(text.data(),uregex_end(re,0,&err))));
    if (testOnly) return as3rt_boolv(true);
    const int groups=uregex_groupCount(re,&err);
    auto result=as3rt_new_array();
    as3rt_set_prop(result,"index",as3rt_int(u_countChar32(text.data(),uregex_start(re,0,&err))));
    as3rt_set_prop(result,"input",as3rt_make_string(input));
    std::vector<Atom> captures(size_t(groups)+1,as3rt_undefined());
    size_t total=0;
    for (int i=0;i<=groups;++i) {
        int left=uregex_start(re,i,&err),right=uregex_end(re,i,&err);
        if (U_FAILURE(err)) return miss();
        if (left<0) continue;
        total+=right-left;
        if (total>16u*1024*1024) {
            as3rt_raise_error("RangeError","RegExp captures exceed the native limit");
            return miss();
        }
        captures[i]=utf8(text.data()+left,right-left);
    }
    for (auto v:captures) as3rt_array_push(result,v);
    for (const auto& [name,i]:pattern.names)
        as3rt_set_prop(result,name,size_t(i)<captures.size()?captures[i]:as3rt_undefined());
    return result;
}
void installRegExp(Atom cls) {
    as3rt_class_add_slot(cls,sourceKey,1);
    as3rt_class_add_slot(cls,flagsKey,2);
    as3rt_class_add_slot(cls,indexKey,3);
    as3rt_class_set_ctor(cls,as3rt_make_host_function("RegExp",reCtor));
    method(cls,"test",runPattern<true>);
    method(cls,"exec",runPattern<false>);
    method(cls,"toString",[](Atom self,int,Atom*) {
        return as3rt_make_string("/"+as3rt_to_string(as3rt_get_prop(self,sourceKey))+"/"+
                                  as3rt_to_string(as3rt_get_prop(self,flagsKey)));
    });
    property(cls,"source",[](Atom self,int,Atom*) { return as3rt_get_prop(self,sourceKey); });
    property(cls,"lastIndex",reIndex,reIndex);
    const Native getters[]={getFlag<0>,getFlag<1>,getFlag<2>,getFlag<3>,getFlag<4>};
    for (size_t i=0;i<5;++i) property(cls,flagNames[i],getters[i]);
}

// Dates store a UTC millisecond snapshot. ICU supplies Windows' local time
// zone and daylight saving rules. Reset calendar state for each operation.
constexpr const char* timeKey="\001dateMs";
constexpr double maxTime=8640000000000000.;
constexpr UCalendarDateFields fields[]={
    UCAL_EXTENDED_YEAR,UCAL_MONTH,UCAL_DATE,UCAL_HOUR_OF_DAY,
    UCAL_MINUTE,UCAL_SECOND,UCAL_MILLISECOND,UCAL_DAY_OF_WEEK
};
double clip(double t) {
    return std::abs(t)<=maxTime?std::trunc(t):invalid;
}
Atom storeTime(Atom self,double t) {
    auto value=as3rt_double(clip(t));
    as3rt_set_prop(self,timeKey,value);
    return value;
}
double timeValue(Atom self) {
    return as3rt_to_number(as3rt_get_prop(self,timeKey));
}
Atom getTime(Atom self,int,Atom*) { return as3rt_get_prop(self,timeKey); }
Atom setTime(Atom self,int n,Atom* a) { return storeTime(self,n?as3rt_to_number(a[0]):invalid); }
double now() {
    using namespace std::chrono;
    return double(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}
UCalendar* calendar(bool utc) {
    using Handle=std::unique_ptr<UCalendar,decltype(&ucal_close)>;
    auto open=[](bool utc) {
        UErrorCode err=U_ZERO_ERROR;
        Handle cal(ucal_open(utc?u"GMT":nullptr,-1,"en_US",UCAL_GREGORIAN,&err),&ucal_close);
        if (cal) ucal_setGregorianChange(cal.get(),-maxTime,&err);
        if (U_FAILURE(err)) cal.reset();
        return cal;
    };
    static thread_local auto local=open(false),gmt=open(true);
    return utc?gmt.get():local.get();
}
using Parts=std::array<double,7>;
double compose(bool utc,const Parts& parts) {
    auto cal=calendar(utc);
    if (!cal) return invalid;
    ucal_clear(cal);
    for (size_t i=0;i<parts.size();++i) {
        if (!(std::abs(parts[i])<2147483648.)) return invalid;
        ucal_set(cal,fields[i],int32_t(parts[i]));
    }
    UErrorCode err=U_ZERO_ERROR;
    double t=ucal_getMillis(cal,&err);
    return U_SUCCESS(err)?clip(t):invalid;
}
double fromArgs(bool utc,int n,Atom* a) {
    if (n<2) return invalid;
    Parts parts={0,0,1,0,0,0,0};
    for (int i=0;i<std::min(7,n);++i) parts[i]=std::trunc(as3rt_to_number(a[i]));
    if (parts[0]>=0 && parts[0]<=99) parts[0]+=1900;
    return compose(utc,parts);
}

using DateFormat=std::unique_ptr<UDateFormat,decltype(&udat_close)>;
DateFormat formatter(const UChar* format,bool utc,UErrorCode& err) {
    return DateFormat(udat_open(UDAT_PATTERN,UDAT_PATTERN,"en_US",utc?u"GMT":nullptr,-1,
                                format,-1,&err),&udat_close);
}
constexpr auto localFormat=u"EEE MMM d HH:mm:ss 'GMT'Z yyyy";
constexpr auto utcFormat=u"EEE MMM d HH:mm:ss yyyy 'UTC'";
double parseDate(const std::string& s) {
    if (s.empty() || s.size()>1024) return invalid;
    auto text=utf16(s);
    for (auto format:{utcFormat,localFormat,u"EEE, dd MMM yyyy HH:mm:ss z",u"MMM d yyyy HH:mm:ss",
                       u"yyyy-MM-dd'T'HH:mm:ss.SSSXXX",u"yyyy-MM-dd'T'HH:mm:ssXXX",
                       u"yyyy-MM-dd HH:mm:ss",u"yyyy-MM-dd",u"M/d/yyyy HH:mm:ss",u"M/d/yyyy"}) {
        UErrorCode err=U_ZERO_ERROR;
        auto parser=formatter(format,format==utcFormat,err);
        if (!parser || U_FAILURE(err)) continue;
        udat_setLenient(parser.get(),false);
        int32_t pos=0;
        double t=udat_parse(parser.get(),text.data(),int32_t(text.size()),&pos,&err);
        if (U_SUCCESS(err) && pos==int32_t(text.size())) return clip(t);
    }
    return invalid;
}
Atom dateCtor(Atom self,int n,Atom* a) {
    double t;
    if (!n) t=now();
    else if (n>1) t=fromArgs(false,n,a);
    else if (as3rt_tag_of(a[0])==6) t=parseDate(as3rt_to_string(a[0]));
    else if (as3rt_tag_of(a[0])==7 && as3rt_class_atom_value(a[0])==as3rt_class_get("Date"))
        t=timeValue(a[0]);
    else t=as3rt_to_number(a[0]);
    storeTime(self,t);
    return as3rt_undefined();
}
template<int I,bool UTC> Atom getPart(Atom self,int,Atom*) {
    auto cal=calendar(UTC);
    auto t=timeValue(self);
    if (!cal || !std::isfinite(t)) return as3rt_double(invalid);
    UErrorCode err=U_ZERO_ERROR;
    ucal_setMillis(cal,t,&err);
    int32_t result;
    if constexpr (I==8) result=-(ucal_get(cal,UCAL_ZONE_OFFSET,&err)+ucal_get(cal,UCAL_DST_OFFSET,&err))/60000;
    else result=ucal_get(cal,fields[I],&err)-(I==7?1:0);
    return as3rt_double(U_SUCCESS(err)?result:invalid);
}
template<int I,bool UTC> Atom setPart(Atom self,int n,Atom* a) {
    auto cal=calendar(UTC);
    auto t=timeValue(self);
    if (!cal || !n || (I!=0 && !std::isfinite(t))) return storeTime(self,invalid);
    UErrorCode err=U_ZERO_ERROR;
    ucal_setMillis(cal,std::isfinite(t)?t:0,&err);
    Parts parts;
    for (int j=0;j<7;++j) parts[j]=ucal_get(cal,fields[j],&err);
    if (U_FAILURE(err)) return storeTime(self,invalid);
    for (int j=0;j<n && I+j<(I<3?3:7);++j) parts[I+j]=as3rt_to_number(a[j]);
    return storeTime(self,compose(UTC,parts));
}
template<int I> Atom formatDate(Atom self,int,Atom*) {
    const UChar* formats[]={localFormat,utcFormat,u"EEE MMM d yyyy",u"HH:mm:ss 'GMT'Z",
                            u"EEE MMM d yyyy hh:mm:ss a",u"hh:mm:ss a"};
    auto t=timeValue(self);
    UErrorCode err=U_ZERO_ERROR;
    if (std::isfinite(t)) {
        auto fmt=formatter(formats[I],I==1,err);
        if (fmt && U_SUCCESS(err)) {
            UChar buffer[128];
            auto n=udat_format(fmt.get(),t,buffer,128,nullptr,&err);
            if (U_SUCCESS(err)) return utf8(buffer,n);
        }
    }
    return as3rt_make_string("Invalid Date");
}
template<int I> void datePart(Atom cls,const std::string& name) {
    std::string prop=name;
    prop[0]=char(prop[0]-'A'+'a');
    method(cls,"get"+name,getPart<I,false>);
    method(cls,"getUTC"+name,getPart<I,true>);
    if constexpr (I!=7) {
        method(cls,"set"+name,setPart<I,false>);
        method(cls,"setUTC"+name,setPart<I,true>);
        property(cls,prop,getPart<I,false>,setPart<I,false>);
        property(cls,prop+"UTC",getPart<I,true>,setPart<I,true>);
    } else {
        property(cls,prop,getPart<I,false>);
        property(cls,prop+"UTC",getPart<I,true>);
    }
}
void installDate(Atom cls) {
    as3rt_class_add_slot(cls,timeKey,1);
    as3rt_class_set_ctor(cls,as3rt_make_host_function("Date",dateCtor));
    property(cls,"time",getTime,setTime);
    method(cls,"getTime",getTime);
    method(cls,"setTime",setTime);
    method(cls,"valueOf",getTime);
    method(cls,"getTimezoneOffset",getPart<8,false>);
    property(cls,"timezoneOffset",getPart<8,false>);
    datePart<0>(cls,"FullYear");
    datePart<1>(cls,"Month");
    datePart<2>(cls,"Date");
    datePart<3>(cls,"Hours");
    datePart<4>(cls,"Minutes");
    datePart<5>(cls,"Seconds");
    datePart<6>(cls,"Milliseconds");
    datePart<7>(cls,"Day");
    method(cls,"toString",formatDate<0>);
    method(cls,"toUTCString",formatDate<1>);
    method(cls,"toDateString",formatDate<2>);
    method(cls,"toLocaleDateString",formatDate<2>);
    method(cls,"toTimeString",formatDate<3>);
    method(cls,"toLocaleString",formatDate<4>);
    method(cls,"toLocaleTimeString",formatDate<5>);
    as3rt_set_prop(cls,"UTC",as3rt_make_host_function("Date.UTC",[](Atom,int n,Atom* a) {
        return as3rt_double(fromArgs(true,n,a));
    }));
    as3rt_set_prop(cls,"parse",as3rt_make_host_function("Date.parse",[](Atom,int n,Atom* a) {
        return as3rt_double(n?parseDate(as3rt_to_string(a[0])):invalid);
    }));
}
} // namespace

void flashApiInstallDateTimeRegex() {
    installRegExp(as3rt_class_get("RegExp"));
    installDate(as3rt_class_get("Date"));
}
} // namespace bvn
