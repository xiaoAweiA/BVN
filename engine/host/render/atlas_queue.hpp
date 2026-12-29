#pragma once
#include "bvn/gfx.hpp"
#include <algorithm>
#include <deque>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace bvn {
// Access is serialized by the renderer's upload lock. Keys, unlike shared
// pointer identities, survive multiple loaders opening the same archive.
class AtlasPageQueue {
public:
    using Page=std::shared_ptr<const TexturePage>;
    enum class Priority { Background, Initial, Visible };

    void request(const Page& page,Priority priority) {
        if (!pending.insert(page->key).second) {
            auto it=find(page->key);
            if (it==queue.end()) return; // already decoding, ready or visible
            it->speculative=false;
            if (priority==Priority::Background) return;
            queue.erase(it);
        }
        if (priority==Priority::Visible) visible.push_back(page);
        else if (priority==Priority::Initial) queue.push_front({page,false});
        else queue.push_back({page,false});
    }

    // Replace obsolete hints on a seek. A real request promoted from the
    // loading queue still owns its slot if a later forecast omits it.
    void expect(const std::vector<Page>& ordered) {
        queue.erase(std::remove_if(queue.begin(),queue.end(),[&](const Item& item) {
            if (item.speculative) pending.erase(item.page->key);
            return item.speculative;
        }),queue.end());
        for (auto p=ordered.rbegin();p!=ordered.rend();++p) {
            bool speculative=pending.insert((*p)->key).second;
            if (!speculative) {
                auto it=find((*p)->key);
                if (it==queue.end()) continue;
                speculative=it->speculative;
                queue.erase(it);
            }
            queue.push_front({*p,speculative});
        }
    }

    void cancel(const std::string& key) {
        if (!pending.count(key)) return;
        auto job=find(key);
        if (job!=queue.end()) queue.erase(job);
        else {
            auto i=std::find_if(visible.begin(),visible.end(),
                [&](const Page& page) { return page->key==key; });
            if (i==visible.end()) return;
            visible.erase(i);
        }
        pending.erase(key);
    }

    bool empty() const { return visible.empty() && queue.empty(); }
    Page take() {
        if (!visible.empty()) {
            auto page=std::move(visible.front());
            visible.pop_front();
            return page;
        }
        auto page=std::move(queue.front().page);
        queue.pop_front();
        return page;
    }
    // Image jobs share the same pending set. The render thread removes
    // in-flight keys only after accepting their completions.
    std::set<std::string> pending;
private:
    struct Item { Page page; bool speculative; };
    std::deque<Item> queue;
    std::deque<Page> visible;
    std::deque<Item>::iterator find(const std::string& key) {
        return std::find_if(queue.begin(),queue.end(),[&](const Item& item) {
            return item.page->key==key;
        });
    }
};
} // namespace bvn
