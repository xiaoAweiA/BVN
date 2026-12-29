#pragma once
#include "game/obvn_game.hpp"
#include <map>
#include <set>
#include <tuple>
#include <vector>
#include <string>

namespace bvn {
// One read-only mount per process. The original application, settings,
// compiled code and the user's raw assets have separate roots.
struct ModProfile {
    std::string id, settingsId;
    bool expanded=false, library=false, archive=false;
    TrainingSetup training;
    struct Pages {
        std::vector<std::string> ids;
        // Views over the same IDs. Never rewrite the profile or select XML.
        std::vector<std::string> byFamily, byTier;
        const std::vector<std::string>& ordered(unsigned order) const {
            return order==1 ? byFamily : order==2 ? byTier : ids;
        }
        size_t columns=0, size=0;
        size_t count() const { return size ? (ids.size()+size-1)/size : 0; }
        size_t offset(size_t page) const {
            const auto pages=count();
            return pages ? (ids.size()*page+pages-1)/pages : 0;
        }
    };
    Pages fighters, assists;
    struct Card { std::string name,family,group,tier,variant,face,cover; };
    std::map<std::string,Card> cards;
    bool paged() const { return fighters.size || assists.size; }
    std::map<std::string,std::string> files, exports;
    std::map<std::string,std::string> effectByFighter, effectByAssistant;
    std::set<std::string> movies;
    std::map<std::string,std::set<std::string>> children;
    bool imports(const std::string& parent,const std::string& child) const;
    std::string error;
    explicit operator bool() const { return !id.empty() && error.empty(); }
    std::string asset(const std::string& relative) const;
    std::string pack(const std::string& sha) const;
};

const ModProfile& modProfile();
bool archivePreparing();
std::string graphicsPath(const std::string& id);
uint64_t resolveScriptDefinition(int domainId,const std::string& name);
uint64_t linkApiDeclaration(int domainId,const std::string& name,int abc,int index);
void bindLegacyControllers(int domainId);
void bindLegacyFighterClass(uint64_t cls, const std::vector<std::tuple<std::string,int,uint64_t>>& methods);
void bindLegacyFighter(uint64_t content);
} // namespace bvn
