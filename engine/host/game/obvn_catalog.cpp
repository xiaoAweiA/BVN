// Optional paging for generated catalogs. Keep the tester's fighter models,
// hit data, select handlers, retained team selections and input focus intact.
#include "mods/mod_assets.hpp"
#include <algorithm>
#include <cstdio>

namespace bvn {
namespace {
using Atom=uint64_t;
auto get=as3rt_get_prop;
auto set=as3rt_set_prop;
auto call=as3rt_call_method;
bool object(Atom v) {return as3rt_tag_of(v)==7;}
std::string cell(size_t i,size_t w) {
    return std::to_string(i%w)+","+std::to_string(i/w);
}
}
ObvnGame::CatalogStatus ObvnGame::catalogStatus() const {
    const auto& profile=modProfile();
    if (!profile.paged()) return {};
    auto screen=scene();
    if (!object(screen) || as3rt_object_class_name(screen)!="net.play5d.game.obvn.stage:SelectFighterStage")
        return {};
    auto state=as3rt_to_number(get(screen,"_selectState"));
    if (state!=0 && state!=1) return {};
    auto grid=get(screen,"_itemObj");
    if (!object(grid)) return {};
    const auto& plan=state==1 ? profile.assists : profile.fighters;
    if (plan.count()<2) return {};
    size_t index=lastCatalogGrid_==grid ? catalogIndex_ : 0;
    return {state==1,index+1,plan.count(),plan.ids.size(),lastCatalogGrid_==grid ? catalogOrder_ : 0u};
}

bool ObvnGame::catalogPointer(size_t slot,bool click) {
    auto status=catalogStatus();
    if (!status.count) return false;
    const auto& plan=status.assists ? modProfile().assists : modProfile().fighters;
    if (slot>=plan.offset(status.page)-plan.offset(status.page-1)) return false;
    auto screen=scene();
    auto input=as3rt_class_get("net.play5d.game.obvn.input:GameInputer");
    if (!as3rt_to_bool(get(input,"enabled"))) return false;
    auto item=get(get(screen,"_itemObj"),cell(slot,plan.columns));
    if (!object(item) || !as3rt_has_method(screen,"selectFighterMouseHandler")) return false;
    // Same hover, lock-in, sound and duplicate checks as the authored cells.
    call(screen,"selectFighterMouseHandler",{as3rt_make_string("mouseOver"),item});
    if (click && !as3rt_exception_pending())
        call(screen,"selectFighterMouseHandler",{as3rt_make_string("click"),item});
    return !as3rt_exception_pending();
}

bool ObvnGame::turnCatalog(int direction) {
    return changeCatalog(direction,false);
}

bool ObvnGame::sortCatalog() {
    return modProfile().archive && changeCatalog(0,true);
}

bool ObvnGame::changeCatalog(int direction,bool reorder) {
    auto status=catalogStatus();
    auto reject=[](const char* what,size_t index=0) {
        std::fprintf(stderr,"[catalog] %s slot=%zu\n", what,index);
        return false;
    };
    if (!status.count || (!direction && !reorder)) return false;
    auto screen=scene();
    auto grid=get(screen,"_itemObj");
    auto input=as3rt_class_get("net.play5d.game.obvn.input:GameInputer");
    if (!as3rt_to_bool(get(input,"enabled"))) return reject("input disabled");
    auto p1=get(screen,"_p1Slt"), p2=get(screen,"_p2Slt");
    auto active=[](Atom slt){return object(slt) && as3rt_to_bool(get(slt,"enabled"));};
    if (!active(p1) && !active(p2)) return reject("no active cursor");
    const auto& plan=status.assists ? modProfile().assists : modProfile().fighters;
    auto n=static_cast<int64_t>(status.count);
    size_t page=reorder ? 0 : size_t((int64_t(status.page-1)+direction%n+n)%n);
    if (!reorder && page==status.page-1) return true;
    unsigned order=reorder ? (status.order+1)%3 : status.order;
    const auto& ids=plan.ordered(order);
    if (ids.size()!=plan.ids.size()) return reject("incomplete order");
    size_t begin=plan.offset(page), end=plan.offset(page+1);
    auto model=get(as3rt_class_get(status.assists ? "net.play5d.game.obvn.model:AssisterModel" :
                                                   "net.play5d.game.obvn.model:FighterModel"),"I");
    std::vector<Atom> cells, targets;
    for (size_t i=0;i<plan.size;++i) {
        auto v=get(grid,cell(i,plan.columns));
        if (!object(v) && i+1==plan.size) v=get(grid,"__unused");
        if (!object(v) || !as3rt_has_method(v,"setFighterData")) return reject("no cell",i);
        cells.push_back(v);
        if (begin+i>=end) continue;
        auto data=call(model,status.assists ? "getAssister":"getFighter",
                       {as3rt_make_string(ids[begin+i])});
        if (as3rt_exception_pending() || !object(data)) return reject("no model entry",begin+i);
        targets.push_back(data);
    }
    if (!as3rt_has_method(screen,"moveToSelectFighter")) return false;
    // Reuse each DisplayObject and its original AS3 mouse listeners. A short
    // page keeps the spare cell under a non-coordinate key for clear().
    auto next=as3rt_new_object("Object");
    for (size_t i=0;i<cells.size();++i) {
        auto v=cells[i];
        bool visible=i<targets.size();
        set(next,visible ? cell(i,plan.columns) : "__unused",v);
        set(get(v,"ui"),"visible",as3rt_boolv(visible));
        if (!visible) continue;
        call(v,"setFighterData",{targets[i]});
        if (as3rt_exception_pending()) return reject("setFighterData",i);
        set(v,"_orgFighterData",targets[i]);
    }
    set(screen,"_itemObj",next);
    for (auto slt:{p1,p2}) if (active(slt)) {
        auto current=get(slt,"currentSelectFighterItem");
        auto at=std::find(cells.begin(),cells.begin()+targets.size(),current);
        call(screen,"moveToSelectFighter",{slt,at==cells.begin()+targets.size() ? cells.front() : current});
        if (as3rt_exception_pending()) return reject("moveToSelectFighter");
    }
    if (get(screen,"_itemObj")!=next) return reject("model grid unchanged");
    lastCatalogGrid_=next;
    catalogIndex_=page;
    catalogOrder_=order;
    return true;
}
}
