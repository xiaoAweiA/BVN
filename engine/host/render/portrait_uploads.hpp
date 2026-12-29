// Selection hints use only already loaded files. No file is opened, nor is
// any AS3 method invoked on behalf of an upload job.
#pragma once
#include "mods/mod_assets.hpp"
#include "bvn/json.hpp"
#include "image_read_ahead.hpp"
#include "d3d11_renderer.h"
#include <algorithm>
#include <unordered_map>
#include <set>

namespace bvn {
class PortraitUploads {
    using Pages=std::vector<std::vector<std::string>>;
    Pages fighters_,assists_;
public:
    void load(const ModProfile& mod,FlashApi& api,const TrainingSetup* training=nullptr) {
        if (!mod.library) return;
        try {
            auto hints=parseJson(readTextFile("data/mod_cache/profiles/"+mod.id+"/portraits.json"));
            auto collect=[&](const char* name,Pages& out) {
                for (auto& page:hints.at(name).items()) {
                    out.emplace_back();
                    for (auto& url:page.items()) {
                        if (!url.string.empty() && !mod.asset(url.string).empty())
                            out.back().push_back("loader:"+url.string);
                    }
                }
            };
            collect("char_list",fighters_);
            collect("assist_list",assists_);
            if (!std::getenv("BVN_SYNC_IMAGES") && !std::getenv("BVN_NO_EARLY_IMAGES")) {
                if (training && hints.has("training")) {
                    auto add=[&](const char* group,const std::string& id) {
                        const auto& items=hints.at("training").at(group);
                        if (!items.has(id)) return;
                        for (const auto& url:items.at(id).items())
                            if (api.earlyImageKeys.size()<16 && !url.string.empty() &&
                                !mod.asset(url.string).empty())
                                api.earlyImageKeys.insert("loader:"+url.string);
                    };
                    add("char_list",training->p1);
                    add("char_list",training->p2);
                    add("assist_list",training->assist1);
                    add("assist_list",training->assist2);
                } else if (!training && !fighters_.empty()) {
                    // The first page has priority. Further pages are still
                    // scheduled by catalog requests as the cursor moves.
                    for (const auto& key:fighters_.front())
                        if (api.earlyImageKeys.size()<128) api.earlyImageKeys.insert(key);
                }
            }
            if (hints.has("images") && !std::getenv("BVN_SYNC_READS")) {
                std::vector<ImageReadAhead::Request> files;
                for (auto& hint:hints.at("images").items()) {
                    auto path=mod.asset(hint.string);
                    if (!path.empty()) files.push_back({hint.string,std::move(path)});
                }
                if (!files.empty()) api.imageReadAhead=std::make_shared<ImageReadAhead>(std::move(files));
            }
        } catch (const std::exception&) {
            // Older libraries have no hints. Ordinary uploads remain valid.
            api.earlyImageKeys.clear();
            fighters_.clear();
            assists_.clear();
        }
    }
    void request(D3DRenderer& renderer,const DisplayList& display,bool assist=false,
                 size_t page=0,unsigned order=0) const {
        if (std::getenv("BVN_SYNC_IMAGES")) return;
        Pages sorted;
        if (order) {
            const auto& mod=modProfile();
            const auto& plan=assist ? mod.assists : mod.fighters;
            auto n=plan.count();
            if (!n || page>=n) return;
            sorted.resize(n);
            for (auto p:{page,(page+1)%n,(page+n-1)%n}) {
                for (size_t i=plan.offset(p);i<plan.offset(p+1);++i) {
                    auto card=mod.cards.find(plan.ordered(order)[i]);
                    if (card!=mod.cards.end()) sorted[p].push_back("loader:"+card->second.face);
                }
            }
        }
        const auto& current=order ? sorted : assist ? assists_ : fighters_;
        if (page>=current.size()) return;
        std::unordered_map<std::string,const DlLeaf*> images;
        for (auto& item:display.surfaces)
            for (auto& layer:item.second.layers)
                if (layer.image && !layer.imageKey.empty()) images.emplace(layer.imageKey,&layer);
        size_t limit=std::min<size_t>((renderer.textureBudget()*3)/8,240u<<20);
        size_t amount=0,count=0;
        auto add=[&](const Pages& pages,size_t index) {
            if (index>=pages.size()) return;
            for (auto& key:pages[index]) {
                auto it=images.find(key);
                if (it==images.end()) continue;
                auto* leaf=it->second;
                images.erase(it);
                if (leaf->imageWidth<1 || leaf->imageHeight<1 || leaf->imageWidth>16384 ||
                    leaf->imageHeight>16384) continue;
                size_t bytes=size_t(leaf->imageWidth)*size_t(leaf->imageHeight)*4;
                if (bytes>limit-amount || bytes>(24u<<20)) continue;
                renderer.prefetchImage(key,leaf->image,bytes);
                amount+=bytes;
                ++count;
            }
        };
        add(current,page);
        if (!assist) add(assists_,0);
        if (current.size()>1) {
            add(current,(page+1)%current.size());
            add(current,(page+current.size()-1)%current.size());
        }
        if (std::getenv("BVN_TEXTURE_TRACE"))
            std::printf("[portraits] page=%zu assist=%d requested=%zu bytes=%zu limit=%zu\n",
                        page+1,int(assist),count,amount,limit);
    }
};
} // namespace bvn
