// Desktop implementation of the two empty IGameInterface callbacks in
// FighterTester. GameData still decides when to save, load and apply changes.
#include "obvn_game.hpp"
#include "io/load_profile.hpp"
#include <process.h>
#include "bvn/json.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace bvn {
namespace {
namespace fs=std::filesystem;
constexpr char pathKey[]="profilePath";
constexpr char loadedKey[]="profileLoaded";
constexpr char saveId[]="bvn3.01";
constexpr const char* controls[]={"up","down","left","right","attack","jump","dash","skill","superKill","beckons"};
constexpr const char* fields[]={"AI_level","fighterHP","fightTime","quality","soundVolume","bgmVolume","keyInputMode"};

static Json asJson(uint64_t v) {
    auto tag=as3rt_tag_of(v);
    if (tag==6) return Json::makeString(as3rt_to_string(v));
    if (tag==0 || tag==1 || tag==2) return Json::makeNumber(as3rt_to_number(v));
    return Json::makeNull();
}

// Project only the fields owned by ConfigVO. Imported data is passed to
// readSaveObj, which assigns by key, so never forward arbitrary properties.
static Json exportSave(uint64_t data) {
    auto prop=as3rt_get_prop;
    Json obj=Json::makeObject(),cfg=Json::makeObject();
    obj.set("id",asJson(prop(data,"id")));
    auto config=prop(data,"config");
    for (auto key:fields) cfg.set(key,asJson(prop(config,key)));
    for (auto player:{"key_p1","key_p2"}) {
        auto keys=prop(config,player);
        Json mapping=Json::makeObject();
        for (auto key:controls) mapping.set(key,asJson(prop(keys,key)));
        // The menu confirmation codes are distinct from attack after a
        // remap. Preserve the original array even when it has one element.
        auto selects=prop(keys,"selects");
        if (as3rt_tag_of(selects)==9) {
            Json codes=Json::makeArray();
            double length=as3rt_to_number(prop(selects,"length"));
            for (int i=0;i<length && i<256;++i)
                codes.push(asJson(prop(selects,std::to_string(i))));
            mapping.set("selects",std::move(codes));
        }
        cfg.set(player,std::move(mapping));
    }
    obj.set("config",std::move(cfg));
    return obj;
}

static bool valid(const Json& obj) {
    if (obj.str("id")!=saveId || !obj.has("config")) return false;
    auto& cfg=obj.at("config");
    auto option=[&](const char* field,std::initializer_list<double> allowed) {
        auto v=cfg.num(field,NAN);
        return std::find(allowed.begin(),allowed.end(),v)!=allowed.end();
    };
    auto quality=cfg.str("quality");
    if (quality!="low" && quality!="medium" && quality!="high" && quality!="higher" && quality!="best")
        return false;
    if (!option("AI_level",{1,2,3,4,5,6}) || !option("fighterHP",{.5,1,2,3,5}) ||
        !option("fightTime",{-1,30,60,90}) || !option("keyInputMode",{0,1})) return false;
    for (auto volume:{"soundVolume","bgmVolume"})
        if (!option(volume,{0,.1,.3,.5,.7,1})) return false;
    for (auto player:{"key_p1","key_p2"}) {
        if (!cfg.has(player)) return false;
        auto isKey=[](double n){return n>=1 && n<=255 && n==std::floor(n);};
        for (auto key:controls) {
            if (!isKey(cfg.at(player).num(key))) return false;
        }
        if (cfg.at(player).has("selects")) {
            auto& codes=cfg.at(player).at("selects");
            if (!codes.isArray() || codes.array.size()>255) return false;
            for (auto& code:codes.array) if (!code.isNumber() || !isKey(code.number)) return false;
        }
    }
    return true;
}

static uint64_t importSave(const Json& obj) {
    auto& cfg=obj.at("config");
    auto data=as3rt_new_object("Object"),config=as3rt_new_object("Object");
    as3rt_set_prop(data,"id",as3rt_make_string(saveId));
    as3rt_set_prop(data,"config",config);
    for (auto key:fields) {
        auto& x=cfg.at(key);
        as3rt_set_prop(config,key,x.isString()?as3rt_make_string(x.string):as3rt_double(x.number));
    }
    for (auto player:{"key_p1","key_p2"}) {
        auto mapping=as3rt_new_object("Object");
        auto& keys=cfg.at(player);
        for (auto key:controls) as3rt_set_prop(mapping,key,as3rt_int(int(keys.num(key))));
        if (keys.has("selects")) {
            auto codes=as3rt_new_array();
            for (auto& code:keys.at("selects").array) as3rt_array_push(codes,as3rt_int(int(code.number)));
            as3rt_set_prop(mapping,"selects",codes);
        }
        as3rt_set_prop(config,player,mapping);
    }
    return data;
}

static fs::path filename(uint64_t self) {
    auto value=as3rt_host_data(self,pathKey);
    if (as3rt_tag_of(value)!=6) throw std::runtime_error("no profile bound to this receiver");
    return fs::u8path(as3rt_to_string(value));
}

static bool writeProfile(const fs::path& path,const std::string& bytes) {
    LoadProfile timing;
    auto tmp=path;
    tmp+="."+std::to_string(_getpid())+".tmp";
    try {
        if (path.has_parent_path()) fs::create_directories(path.parent_path());
        std::ofstream file(tmp,std::ios::binary | std::ios::trunc);
        file.exceptions(std::ios::badbit | std::ios::failbit);
        file.write(bytes.data(),std::streamsize(bytes.size()));
        file.close();
        fs::rename(tmp,path);
        if (timing.active) printf("[settings] committed %zu bytes in %.2f ms\n",bytes.size(),timing.lap());
        return true;
    } catch (const std::exception& e) {
        std::error_code ignored;
        fs::remove(tmp,ignored);
        fprintf(stderr,"[settings] could not save: %s\n",e.what());
        return false;
    }
}

static uint64_t save(uint64_t self,int argc,uint64_t* argv) {
    if (!argc) return as3rt_undefined();
    try {
        auto data=exportSave(argv[0]);
        if (!valid(data)) throw std::runtime_error("invalid GameData, keeping previous profile");
        auto path=filename(self);
        auto bytes=data.dump(2)+"\n";
        auto* api=FlashApi::active;
        if (api) {
            // Only immutable bytes cross threads. A second APPLY commits
            // after the first and cannot overwrite a newer save on shutdown.
            auto previous=api->profileWrite;
            if (previous.valid() && previous.wait_for(std::chrono::seconds(0))==std::future_status::ready)
                previous={};
            try {
                api->profileWrite=std::async(std::launch::async,[path,bytes,previous] {
                    if (previous.valid()) previous.wait();
                    return writeProfile(path,bytes);
                }).share();
                return as3rt_undefined();
            } catch (const std::system_error&) {
                if (previous.valid()) previous.wait();
                api->profileWrite={};
            }
        }
        if (writeProfile(path,bytes)) as3rt_set_host_data(self,loadedKey,as3rt_boolv(true));
    } catch (const std::exception& e) {
        fprintf(stderr,"[settings] could not save: %s\n",e.what());
    }
    return as3rt_undefined();
}

static uint64_t load(uint64_t self,int,uint64_t*) {
    try {
        auto path=filename(self);
        if (auto* api=FlashApi::active; api && api->profileWrite.valid()) api->profileWrite.wait();
        if (!fs::exists(path)) return as3rt_null();
        std::ifstream file(path,std::ios::binary|std::ios::ate);
        auto n=file.tellg();
        if (n<=0 || n>16384) throw std::runtime_error("unexpected file length");
        std::string text(size_t(n),'\0');
        file.seekg(0);
        if (!file.read(text.data(),n)) throw std::runtime_error("short read");
        // Three levels of objects plus one selects array per player.
        if (std::count(text.begin(),text.end(),'{')>4 || std::count(text.begin(),text.end(),'[')>2)
            throw std::runtime_error("unexpected nesting");
        auto obj=parseJson(text);
        if (!valid(obj)) throw std::runtime_error("wrong version or incomplete profile");
        as3rt_set_host_data(self,loadedKey,as3rt_boolv(true));
        return importSave(obj);
    } catch (const std::exception& e) {
        fprintf(stderr,"[settings] using defaults: %s\n",e.what());
        return as3rt_null();
    }
}
} // namespace

ObvnGame::~ObvnGame() {
    // The window may be closed in the same frame as APPLY. Drain while the
    // process and its worker pool are still alive, before global destruction.
    if (manager_ && api_.profileWrite.valid()) api_.profileWrite.wait();
}

bool ObvnGame::bindSettings(std::string& error) {
    if (settingsPath_.empty()) return true;
    auto iface=as3rt_class_get("net.play5d.game.obvn.data:GameInterface");
    manager_=as3rt_get_prop(iface,"instance");
    if (as3rt_object_class_name(manager_)!="net.play5d.game.obvn.data:GameInterfaceManager") {
        error="GameInterfaceManager unavailable";
        return false;
    }
    // The game's asynchronous resource load has not called loadData yet.
    as3rt_set_host_data(manager_,pathKey,as3rt_make_string(settingsPath_));
    as3rt_make_host_method(manager_,"saveGame",save);
    as3rt_make_host_method(manager_,"loadGame",load);
    return true;
}

bool ObvnGame::settingsLoaded() const {
    if (manager_ && api_.profileWrite.valid()) return api_.profileWrite.get();
    return manager_ && as3rt_to_bool(as3rt_host_data(manager_,loadedKey));
}

} // namespace bvn
