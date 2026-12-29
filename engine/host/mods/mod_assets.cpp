#include "mod_assets.hpp"
#include "bvn/json.hpp"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace bvn {
namespace {
namespace fs=std::filesystem;
bool hex(const std::string& text,size_t length) {
    return text.size()==length && text.find_first_not_of("0123456789abcdef")==std::string::npos;
}
std::string key(std::string value) {
    for (char& ch:value) {
        if (ch=='\\') ch='/';
        if (ch>='A' && ch<='Z') ch=char(ch+'a'-'A');
    }
    return value;
}
bool local(const std::string& rel) {
    if (rel.empty() || rel.front()=='/' || rel.find(':')!=std::string::npos ||
        rel.find('\\')!=std::string::npos || rel.find('\0')!=std::string::npos) return false;
    for (const auto& part:fs::u8path(rel)) if (part==".." || part==".") return false;
    return true;
}
ModProfile loadProfile(const char* env) {
    ModProfile result;
    if (!env || !*env) return result;
    try {
        result.id=env;
        const bool catalog=result.id=="active-all";
        const bool library=result.id=="library";
        if (result.id=="active" || catalog || library) {
            std::ifstream active(library ? "data/mod_cache/library.txt" : "data/mod_cache/active.txt");
            if (!(active>>result.id))
                throw std::runtime_error("还没有导入改版。请将 assets 文件夹拖到 BVN.exe 上。");
        }
        if (!hex(result.id,24)) throw std::runtime_error("改版编号无效。");
        result.settingsId=result.id;
        result.expanded=catalog;
        if (catalog) {
            std::ifstream file("data/mod_cache/profiles/"+result.id+"/catalog.txt");
            if (!(file>>result.id) || !hex(result.id,24))
                throw std::runtime_error("尚未生成完整选人表。请将 assets 文件夹重新拖到 BVN.exe 上。");
        }
        const std::string dir="data/mod_cache/profiles/"+result.id+"/";
        auto doc=parseJson(readTextFile(dir+"profile.json"));
        if (doc.num("version")!=1) throw std::runtime_error("改版清单需要重新生成。");
        auto root=fs::u8path(doc.str("source"));
        bool loose=doc.flag("loose");
        result.library=doc.flag("library");
        result.archive=result.library && doc.flag("archive");
        if (result.archive) {
            for (const auto& [id,c]:doc.at("cards").object) {
                result.cards.emplace(id, ModProfile::Card{c.str("name"),c.str("family"),c.str("group"),
                    c.str("tier"),c.str("variant"),c.str("face"),c.str("cover")});
            }
        }
        std::vector<fs::path> roots;
        if (result.library) {
            for (const auto& source:doc.at("sources").items()) {
                auto path=fs::u8path(source.string);
                if (!path.is_absolute() || !fs::is_directory(path))
                    throw std::runtime_error("人物库的原始目录已移动。请重新导入 "+source.string);
                roots.emplace_back(std::move(path));
            }
            if (roots.empty()) throw std::runtime_error("人物库缺少资源目录。");
        }
        if (!root.is_absolute() || !fs::is_directory(root) ||
            (!loose && !result.library && !fs::is_regular_file(root/"config/fighter.xml")))
            throw std::runtime_error("找不到原资源目录。请将新路径拖到 BVN.exe 上。");
        const auto& training=doc.at("training").items();
        if (training.size()!=5) throw std::runtime_error("改版训练配置无效。");
        result.training={training[0].string,training[1].string,training[2].string,training[3].string,training[4].string};
        if (doc.has("pages")) {
            auto read=[&](const std::string& group,ModProfile::Pages& out) {
                if (!doc.at("pages").has(group)) return;
                const auto& plan=doc.at("pages").at(group);
                const double cols=plan.num("columns"), size=plan.num("size");
                if (!(cols>=1 && cols<=14 && size>=cols && size<=cols*9) ||
                    size_t(cols)!=cols || size_t(size)!=size)
                    throw std::runtime_error("选人分页尺寸无效。");
                std::set<std::string> unique;
                for (auto& id:plan.at("ids").items()) {
                    if (id.string.empty() || !unique.insert(id.string).second)
                        throw std::runtime_error("选人分页存在空白或重复 ID。");
                    out.ids.push_back(id.string);
                }
                out.columns=size_t(cols);
                out.size=size_t(size);
                if (out.count()<2 || out.offset(1)!=out.size)
                    throw std::runtime_error("选人分页数量无效。");
            };
            read("char_list",result.fighters);
            read("assist_list",result.assists);
            if (result.archive) {
                for (auto* list:{&result.fighters,&result.assists}) {
                    // Keep variants adjacent, with the series in its original
                    // priority order. Same rank and family preserve CSV order.
                    struct Entry {
                        const std::string* id;
                        const ModProfile::Card* card;
                        size_t series,rank;
                    };
                    std::map<std::string,size_t> groups;
                    std::vector<Entry> items;
                    const std::vector<std::string> tiers={"S+","S","A","B","C","D","E"};
                    for (const auto& id:list->ids) {
                        auto it=result.cards.find(id);
                        if (it==result.cards.end()) continue;
                        const auto& c=it->second;
                        auto group=groups.emplace(c.group,groups.size()).first;
                        auto tier=std::find(tiers.begin(),tiers.end(),c.tier);
                        items.push_back({&id,&c,group->second,size_t(tier-tiers.begin())});
                    }
                    auto save=[&](std::vector<std::string>& order) {
                        // Preserve random and other authored non-character cells.
                        order=list->ids;
                        auto it=items.begin();
                        for (auto& id:order) if (result.cards.count(id)) {
                            id=*it->id;
                            ++it;
                        }
                    };
                    std::stable_sort(items.begin(),items.end(),[](auto& a,auto& b) {
                        return std::tie(a.series,a.card->family)<std::tie(b.series,b.card->family);
                    });
                    save(list->byFamily);
                    std::stable_sort(items.begin(),items.end(),[](auto& a,auto& b) { return a.rank<b.rank; });
                    save(list->byTier);
                }
            }
            result.expanded=true;
        }
        for (const auto& [url,item]:doc.at("files").object) {
            if (url.rfind("assets/",0)!=0 || !local(url) || !local(item.string))
                throw std::runtime_error("改版资源路径无效。");
            if (!result.library) {
                result.files[key(url)]=(root/fs::u8path(item.string)).generic_u8string();
            } else {
                const auto split=item.string.find('/');
                if (split==std::string::npos || split==0 || split>8 ||
                    item.string.find_first_not_of("0123456789")!=split || !local(item.string.substr(split+1)))
                    throw std::runtime_error("人物库资源路径无效。");
                const auto slot=std::stoul(item.string.substr(0,split));
                if (slot>=roots.size()) throw std::runtime_error("人物库资源目录编号无效。");
                result.files[key(url)]=(roots[slot]/fs::u8path(item.string.substr(split+1))).generic_u8string();
            }
        }
        if (loose && doc.has("portraits")) {
            for (const auto& entry:doc.at("portraits").items()) {
                const auto& name=entry.string;
                const auto ext=name.size()>=64 ? name.substr(64) : std::string{};
                if (!hex(name.substr(0,64),64) || (ext!=".png" && ext!=".jpg" && ext!=".jpeg"))
                    throw std::runtime_error("改版头像缓存编号无效。");
                const auto path="data/mod_cache/portraits/"+name;
                if (!fs::is_regular_file(path))
                    throw std::runtime_error("头像缓存已丢失，请重新拖入人物文件。");
                result.files["assets/cached_faces/"+name]=path;
            }
        }
        for (std::string file:{"fighter","assistant","select","map","preload","mission"}) {
            auto path="config/"+file+".xml";
            if (!fs::is_regular_file(dir+path)) throw std::runtime_error("缺少配置 "+path);
            result.files["assets/"+path]=dir+path;
        }
        for (const auto& [url,sha]:doc.at("movies").object) {
            if (!hex(sha.string,64) || !result.files.count(key(url)))
                throw std::runtime_error("改版 SWF 清单无效。");
            if (loose && !fs::is_regular_file(fs::u8path(result.files.at(key(url)))))
                throw std::runtime_error("找不到 SWF，请重新拖入原文件或人物目录。");
            result.movies.insert(sha.string);
        }
        if (result.library) {
            auto effects=[&](const char* name,auto& entries) {
                if (!doc.has(name)) return;
                for (const auto& [id,url]:doc.at(name).object) {
                    if (id.empty() || !doc.at("movies").has(url.string))
                        throw std::runtime_error("特效文件未登记到人物库。");
                    entries[id]=url.string;
                }
            };
            effects("effectByFighter",result.effectByFighter);
            effects("effectByAssistant",result.effectByAssistant);
        }
        if (doc.has("exports")) for (const auto& [digest,cls]:doc.at("exports").object) {
            if (!result.movies.count(digest) || cls.string.empty())
                throw std::runtime_error("人物库导出符号未绑定到有效 SWF。");
            result.exports[digest]=cls.string;
        }
        if (result.movies.empty()) throw std::runtime_error("改版没有 SWF。");
        // Only children of the mounted movies can resolve through loadBytes.
        // No URLs, filesystem paths or extra roster entries are synthesized.
        {
            // Dynamic children are observed by the opt-in offline compiler
            // through Loader.loadBytes, never guessed from a file name.
            std::vector<Json> sources;
            for (auto path:{"data/mod_cache/index/embedded-v1.json",
                            "data/mod_cache/index/loaded-v1.json"})
                if (fs::is_regular_file(path)) sources.push_back(parseJson(readTextFile(path)));
            std::multimap<std::string,const Json*> children;
            for (const auto& dependencies:sources) for (const auto& kv:dependencies.object)
                if (!kv.second.isArray() || !kv.second.array.empty()) children.emplace(kv.first,&kv.second);
            std::vector<std::string> queue(result.movies.begin(),result.movies.end());
            const auto roots=queue.size();
            for (size_t i=0;i<queue.size();++i) {
                auto range=children.equal_range(queue[i]);
                for (auto it=range.first;it!=range.second;++it) {
                    if (!it->second->isArray() || it->second->array.size()>4096)
                        throw std::runtime_error("内嵌影片索引无效。");
                    for (const auto& sha:it->second->array) {
                        if (!hex(sha.string,64))
                            throw std::runtime_error("内嵌影片编号无效。");
                        result.children[queue[i]].insert(sha.string);
                        if (result.movies.insert(sha.string).second) queue.push_back(sha.string);
                        if (queue.size()-roots>65536) throw std::runtime_error("内嵌影片数量超出限制。");
                    }
                }
            }
        }
    } catch (const std::exception& e) {
        result.error=e.what();
    }
    return result;
}
} // namespace

const ModProfile& modProfile() {
    static const ModProfile current=loadProfile(std::getenv("BVN_MOD_PROFILE"));
    return current;
}
std::string ModProfile::asset(const std::string& url) const {
    if (!*this) return {};
    auto it=files.find(key(url));
    return it==files.end() ? std::string{} : it->second;
}
bool ModProfile::imports(const std::string& parent,const std::string& child) const {
    if (!movies.count(parent) || !movies.count(child)) return false;
    std::set<std::string> seen{parent};
    std::vector<std::string> queue{parent};
    for (size_t i=0;i<queue.size();++i) {
        auto next=children.find(queue[i]);
        if (next==children.end()) continue;
        for (const auto& digest:next->second) {
            if (digest==child) return true;
            if (seen.insert(digest).second) queue.push_back(digest);
        }
    }
    return false;
}

std::string ModProfile::pack(const std::string& sha) const {
    return *this && movies.count(sha) ? "mod_"+sha.substr(0,24) : std::string{};
}
std::string graphicsPath(const std::string& id) {
    if (id.rfind("mod_",0)==0 && hex(id.substr(4),24))
        return "data/mod_cache/gfxpack/gfxpack_"+id+".json";
    return "data/gfxpack/gfxpack_"+id+".json";
}
uint64_t resolveScriptDefinition(int domainId,const std::string& name) {
    if (auto declared=as3rt_public_definition(domainId,name)) return declared;
    // Old BVN code introspects the engine using getDefinitionByName and
    // ApplicationDomain. Prefer the exact class in the loaded SWF. Only the
    // legacy engine namespace may fall back to an exported OBVN controller.
    constexpr std::string_view legacy="net.play5d.game.bvn";
    constexpr std::string_view current="net.play5d.game.obvn";
    if (name.size()<=legacy.size()+1 || name.compare(0,legacy.size(),legacy)!=0 ||
        (name[legacy.size()]!='.' && name[legacy.size()]!=':')) return 0;
    if (!modProfile() && !as3rt_public_definition(domainId,"GameCtrl")) return 0;
    const auto port=std::string(current)+name.substr(legacy.size());
    if (auto cls=as3rt_public_definition(domainId,port)) return cls;
    // Some engine classes also moved packages, e.g. fighter.events to
    // fighter.event. The VM returns zero for ambiguous unqualified names.
    auto tail=name.substr(name.find_last_of(".:")+1);
    auto match=as3rt_domain_get_definition(domainId,tail);
    auto canonical=as3rt_class_qname(match);
    // A class may have moved packages, or a controller may have been
    // renamed within the same package. A short linker alias alone cannot
    // establish both changes. Explicit exports were resolved above.
    auto package=[](std::string_view type) {
        auto i=type.find_last_of(".:");
        if (i==std::string_view::npos) return std::string_view{};
        if (i && type[i]==':' && type[i-1]==':') --i;
        return type.substr(0,i);
    };
    if (canonical.substr(canonical.find_last_of(".:")+1)!=tail && package(canonical)!=package(port))
        return 0;
    if (canonical.size()<=current.size() || canonical.compare(0,current.size(),current)!=0 ||
        (canonical[current.size()]!=':' && canonical[current.size()]!='.')) return 0;
    return match;
}

// Old character scripts ask for the short names of the host controllers.
// Bind the existing singletons inside this SWF's domain, never in the FT
// parent or ahead of a controller that the SWF itself defines.
extern "C" void bvnrt_register_class(const char*,uint64_t);
// Timeline projects often compile against declaration-only copies of a
// previous engine API. Bind the same class atom for QName, newclass and
// superclass resolution. Never edit the host's slots or class initializer.
uint64_t linkApiDeclaration(int domainId,const std::string& name,int abc,int index) {
    if (domainId!=as3rt_domain_current() || index<0 || name.rfind("net.play5d.game.bvn.",0)!=0) return 0;
    auto host=resolveScriptDefinition(domainId,name);
    // The earlier action interface spells the three input queries waiKai.
    // Only callers importing that interface should see its old names.
    if (name=="net.play5d.game.bvn.interfaces:IFighterActionCtrl") {
        auto actions=as3rt_public_definition(0,"net.play5d.game.obvn.interfaces:IFighterActionCtrler");
        if (!host) host=actions;
        if (host==actions && as3rt_tag_of(host)==10) {
            for (auto cls:{"net.play5d.game.obvn.fighter.ctrler:FighterKeyCtrler",
                           "net.play5d.game.obvn.fighter.ctrler:FighterAICtrler"}) {
                auto target=as3rt_public_definition(0,cls);
                for (auto suffix:{"","W","S"})
                    as3rt_domain_alias_method(domainId,target,std::string("waiKai")+suffix,
                                               std::string("wanKai")+suffix);
            }
        }
    }
    if (as3rt_tag_of(host)!=10) return 0;
    auto type=as3rt_class_qname(host);
    if (type.rfind("net.play5d.game.obvn.",0)!=0 || as3rt_public_definition(0,type)!=host) return 0;
    bvnrt_register_class(name.c_str(),host);
    as3rt_domain_bind_class_index(domainId,abc,index,host);
    return host;
}

// GameCtrl.gameState in the earlier BVN API is the current GameStage.
// Read through the controller at every access. Holding a copy here would
// keep the previous round's camera and map alive after a stage transition.
static uint64_t currentGameStage(uint64_t self,int,uint64_t*) {
    return as3rt_get_prop(self,"gameStage");
}
static uint64_t assignGameStage(uint64_t self,int argc,uint64_t* args) {
    if (argc) as3rt_set_prop(self,"gameStage",args[0]);
    return as3rt_undefined();
}
void bindLegacyControllers(int domainId) {
    if (domainId<=0 || domainId!=as3rt_domain_current()) return;
    struct Alias { const char* from; const char* to; };
    constexpr Alias aliases[]={
        {"GameCtrl","net.play5d.game.obvn.ctrler.game_ctrler:GameCtrler"},
        {"EffectCtrl","net.play5d.game.obvn.ctrler:EffectCtrler"},
        {"GameLoger","net.play5d.game.obvn.utils:GameLogger"},
        {"FighterEffectCtrl","net.play5d.game.obvn.fighter.ctrler:FighterEffectCtrler"},
        {"FighterAICtrl","net.play5d.game.obvn.fighter.ctrler:FighterAICtrler"},
        {"FighterKeyCtrl","net.play5d.game.obvn.fighter.ctrler:FighterKeyCtrler"}
    };
    // Audited package and spelling changes between the 3.3 ABC and the
    // host. Resolve both lexical and reflective lookups to the same class
    // object. Keep declarations in the input movie (and its parents) first.
    constexpr Alias renamed[]={
        {"net.play5d.game.bvn.ctrl.game_ctrls:FighterEventCtrl", "net.play5d.game.obvn.ctrler.game_ctrler:FighterEventCtrler"},
        {"net.play5d.game.bvn.ctrl.game_ctrls:GameEndCtrl", "net.play5d.game.obvn.ctrler.game_ctrler:GameEndCtrler"},
        {"net.play5d.game.bvn.ctrl.game_ctrls:GameStartCtrl", "net.play5d.game.obvn.ctrler.game_ctrler:GameStartCtrler"},
        {"net.play5d.game.bvn.ctrl:StateCtrl", "net.play5d.game.obvn.ctrler:StateCtrler"},
        {"net.play5d.game.bvn.fighter.ctrler:AssisiterCtrler", "net.play5d.game.obvn.fighter.ctrler:AssisterCtrler"},
        {"net.play5d.game.bvn.interfaces:IFighterActionCtrl", "net.play5d.game.obvn.interfaces:IFighterActionCtrler"},
        {"net.play5d.game.bvn.interfaces:ILoger", "net.play5d.game.obvn.interfaces:ILogger"},
        {"net.play5d.game.bvn.state:CongratulateState", "net.play5d.game.obvn.stage:CongratulateStage"},
        {"net.play5d.game.bvn.state:CreditsState", "net.play5d.game.obvn.stage:CreditsStage"},
        {"net.play5d.game.bvn.state:GameLoadingState", "net.play5d.game.obvn.stage:GameLoadingStage"},
        {"net.play5d.game.bvn.state:GameOverState", "net.play5d.game.obvn.stage:GameOverStage"},
        {"net.play5d.game.bvn.state:GameState", "net.play5d.game.obvn.stage:GameStage"},
        {"net.play5d.game.bvn.state:HowToPlayState", "net.play5d.game.obvn.stage:HowToPlayStage"},
        {"net.play5d.game.bvn.state:LoadingState", "net.play5d.game.obvn.stage:LoadingStage"},
        {"net.play5d.game.bvn.state:LogoState", "net.play5d.game.obvn.stage:LogoStage"},
        {"net.play5d.game.bvn.state:MenuState", "net.play5d.game.obvn.stage:MenuStage"},
        {"net.play5d.game.bvn.state:SettingState", "net.play5d.game.obvn.stage:SettingStage"},
        {"net.play5d.game.bvn.state:WinnerState", "net.play5d.game.obvn.stage:WinnerStage"},
        {"net.play5d.game.bvn.ui.dialog:ConfrimUI", "net.play5d.game.obvn.ui.dialog:ConfirmUI"},
        {"net.play5d.game.bvn:GameQuailty", "net.play5d.game.obvn.data:GameQuality"},
    };
    for (const auto& alias:renamed) {
        if (as3rt_public_definition(domainId,alias.from)) continue;
        auto cls=as3rt_public_definition(0,alias.to);
        if (as3rt_tag_of(cls)==10 && as3rt_class_qname(cls)==alias.to)
            bvnrt_register_class(alias.from,cls);
    }
    // A full legacy effects implementation can cross back through a host
    // attacker's typed effect field. Reuse the actual controller, including
    // its state, if its slot layout and legacy entry points agree.
    if (auto local=as3rt_public_definition(domainId,"net.play5d.game.bvn.fighter.ctrler:FighterEffectCtrl")) {
        auto host=as3rt_public_definition(0,"net.play5d.game.obvn.fighter.ctrler:FighterEffectCtrler");
        as3rt_link_controller_type(local,host,
            {"destory","setBishaFace","shine","shake","startShake","endShake","shadow","endShadow",
             "dash","bisha","endBisha","startWanKai","endWanKai","walk","jump","jumpAir","touchFloor",
             "hitFloor","slowDown","energyExplode","replaceSkill","ghostStep","endGhostStep","startGlow","endGlow"},
            {"playSoundHit1","playSoundHit2"});
    }
    for (const auto& alias : aliases) {
        if (as3rt_domain_get_definition(domainId,alias.from)) continue;
        auto cls=as3rt_domain_get_definition(domainId,alias.to);
        if (as3rt_tag_of(cls)!=10 || as3rt_class_qname(cls)!=alias.to) continue;
        if (std::string_view(alias.from)=="GameCtrl" && !as3rt_has_own_prop(cls,"gameState")) {
            as3rt_class_add_getter(cls,"gameState",as3rt_make_host_function("get gameState",currentGameStage));
            as3rt_class_add_setter(cls,"gameState",as3rt_make_host_function("set gameState",assignGameStage));
        }
        bvnrt_register_class(alias.from,cls);
        // The older ctrl package predates ctrler. Its exact qualified
        // name is used by getDefinitionByName in frame-one initializers.
        if (std::string_view(alias.from)=="EffectCtrl") {
            constexpr auto effects="net.play5d.game.bvn.ctrl:EffectCtrl";
            if (!as3rt_public_definition(domainId,effects)) bvnrt_register_class(effects,cls);
        }
        if (std::string_view(alias.from)=="GameCtrl") {
            for (auto name:{"net.play5d.game.bvn.ctrl.game_ctrls:GameCtrl",
                            "net.play5d.game.bvn.ctrler.game_ctrls:GameCtrl"})
                if (!as3rt_public_definition(domainId,name)) bvnrt_register_class(name,cls);
        }
    }
}

// Older timeline documents expose independent setters on frame 1. Let the
// shipped FighterMain own the transition to startFrame + 1, where the SWF
// defines its hit data and calls FighterCtrler.initMc on its own MovieClip.
static uint64_t initLegacyFighter(uint64_t self,int argc,uint64_t* argv) {
    if (!argc || as3rt_tag_of(argv[0])!=7) {
        as3rt_raise_error("ArgumentError","Missing fighter controller ports");
        return as3rt_undefined();
    }
    struct Port { const char* method; const char* key; };
    constexpr Port ports[]={{"setFighterCtrler","fighter_ctrler"},
                            {"setFighterMcCtrler","mc_ctrler"},
                            {"setEffectCtrler","effect_ctrler"}};
    for (const auto& port:ports) {
        if (!as3rt_has_method(self,port.method)) continue;
        as3rt_call_method(self,port.method,{as3rt_get_prop(argv[0],port.key)});
        if (as3rt_exception_pending()) break;
    }
    return as3rt_undefined();
}

// A summoned fighter can be a placed symbol or an instance constructed by AS3,
// without a Loader of its own. Link the old port protocol to its class so
// both forms receive controllers before FighterMain advances the timeline.
void bindLegacyFighterClass(uint64_t cls,const std::vector<std::tuple<std::string,int,uint64_t>>& methods) {
    bool fighter=false,mc=false;
    for (const auto& [name,kind,fn]:methods) {
        if (kind!=1 || as3rt_tag_of(fn)!=8) continue;
        if (name=="setFighterCtrler") fighter=true;
        if (name=="setFighterMcCtrler") mc=true;
    }
    if (fighter && mc && !as3rt_class_has_trait(cls,"initFighter"))
        as3rt_class_add_method(cls,"initFighter",as3rt_make_host_function("initFighter",initLegacyFighter));
}

void bindLegacyFighter(uint64_t content) {
    if (!as3rt_has_method(content,"initFighter") && as3rt_has_method(content,"setFighterCtrler") &&
        as3rt_has_method(content,"setFighterMcCtrler"))
        as3rt_make_host_method(content,"initFighter",initLegacyFighter);
}

} // namespace bvn
