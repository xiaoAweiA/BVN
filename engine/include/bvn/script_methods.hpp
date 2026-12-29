#pragma once
#include "bvn/as3rt.hpp"
#include "bvn/json.hpp"
#include <cmath>
#include <limits>

namespace bvn {
// An ABC script can export functions as well as classes. Register the
// qualified names before any initializer runs. Do this in the movie's
// application domain so that separate SWFs can use the same package name.
inline bool bindScriptMethods(const Json& manifest,int domainId,std::string& error) {
    const std::string prefix=manifest.str("prefix");
    std::vector<std::pair<std::string,uint64_t>> exports;
    for (const auto& script:manifest.at("scripts").array) {
        if (script.has("slots")) {
            const auto& slots=script.at("slots");
            if (!slots.isArray()) { error="invalid script slot table"; return false; }
            for (const auto& slot:slots.array) {
                const auto& fields=slot.array;
                if (fields.size()!=3 || fields[0].string.empty() || !fields[1].isNumber() ||
                    !(fields[1].number>=0 && fields[1].number<=255) ||
                    fields[1].number!=std::floor(fields[1].number)) {
                    error="invalid script slot entry";
                    return false;
                }
                auto value=as3rt_undefined();
                const auto& initial=fields[2];
                switch (int(fields[1].number)) {
                    case 1: value=as3rt_make_string(initial.string); break;
                    case 8:
                        value=as3rt_new_object("Namespace");
                        as3rt_set_prop(value,"uri",as3rt_make_string(initial.string));
                        break;
                    case 3: case 4:
                        if (!initial.isNumber() || !(initial.number>=-2147483648.0 && initial.number<=4294967295.0)) {
                            error="invalid integer script slot";
                            return false;
                        }
                        value=as3rt_pack(int(fields[1].number)-2,uint32_t(int64_t(initial.number)));
                        break;
                    case 6: value=as3rt_double(initial.isNumber() ? initial.number :
                                               std::numeric_limits<double>::quiet_NaN()); break;
                    case 10: case 11: value=as3rt_boolv(fields[1].number==11); break;
                    case 12: value=as3rt_null(); break;
                }
                exports.emplace_back(fields[0].string,value);
            }
        }
        if (!script.has("methods")) continue;
        const auto& methods=script.at("methods");
        if (!methods.isArray()) { error="invalid script method table"; return false; }
        for (const auto& method:methods.array) {
            const auto& fields=method.array;
            if (fields.size()!=2 || fields[0].string.empty() || !fields[1].isNumber() ||
                !(fields[1].number>=0 && fields[1].number<=0x3fffffff) ||
                fields[1].number!=std::floor(fields[1].number)) {
                error="invalid script method entry";
                return false;
            }
            const auto symbol=prefix+"m"+std::to_string(int(fields[1].number));
            const auto address=as3rt_aot_func(symbol);
            if (!address) {
                error="unresolved script method "+fields[0].string+" ("+symbol+")";
                return false;
            }
            exports.emplace_back(fields[0].string,as3rt_aot_fn_atom(address,symbol));
        }
    }
    auto global=as3rt_domain_get_global(domainId);
    for (const auto& [name,fn]:exports) {
        as3rt_set_prop(global,name,fn);
        as3rt_domain_set_global(domainId,name,fn);
    }
    return true;
}
} // namespace bvn
