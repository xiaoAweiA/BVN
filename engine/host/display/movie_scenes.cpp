// MovieClip scene-relative AS3 APIs. The display list and frame scripts use
// absolute frames.
#include "display.hpp"
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>

namespace bvn {
namespace {
const RtSceneTable* table(const DlNode* n) {
    return n && n->timeline ? n->timeline->sceneData.get() : nullptr;
}
int sceneCount(const DlNode* n) {
    const auto* data=table(n);
    return data && !data->scenes.empty() ? int(data->scenes.size()) : 1;
}
int currentIndex(const DlNode* n) {
    auto* data=table(n);
    if (!data || data->scenes.size()<2) return 0;
    auto next=std::upper_bound(data->scenes.begin(),data->scenes.end(),n->currentFrame,
        [](int f,const RtSceneTable::Entry& s){return f<s.frame;});
    return std::max(0,int(next-data->scenes.begin())-1);
}
struct Range {
    int first, last;
    std::string name;
};
Range range(const DlNode* n,int i) {
    int last=n && n->timeline ? std::max(1,n->timeline->frameCount()) : 1;
    auto* data=table(n);
    if (!data || data->scenes.empty()) return {1,last,{}};
    if (i+1<int(data->scenes.size())) last=data->scenes[i+1].frame-1;
    return {data->scenes[i].frame,last,data->scenes[i].name};
}
int lookup(const DlNode& n,int index,const std::string& name) {
    if (!n.timeline) return -1;
    auto* data=table(&n);
    if (data && !data->labels.empty()) {
        auto r=range(&n,index);
        for (const auto& label:data->labels)
            if (label.frame>=r.first && label.frame<=r.last && label.name==name) return label.frame;
        return -1;
    }
    auto& tl=*n.timeline;
    if (sceneCount(&n)==1) {
        auto found=tl.labels.find(name);
        if (found!=tl.labels.end()) return found->second;
        if (!tl.labels.empty()) return -1;
    }
    auto r=range(&n,index);
    for (int frame=r.first;frame<=r.last && frame<=tl.frameCount();++frame)
        for (auto& label:tl.frames[frame-1].labels)
            if (label==name) return frame;
    return -1;
}

bool frameNumber(uint64_t value,int& frame) {
    // AIR recognizes signed decimal integers, including numeric strings.
    // Fractional values and hex strings go through the label lookup.
    int tag=as3rt_tag_of(value);
    if (tag<=2) {
        auto f=as3rt_to_number(value);
        if (!std::isfinite(f) || f!=std::trunc(f)) return false;
        frame=int(std::clamp(f,double(INT_MIN),double(INT_MAX)));
        return true;
    }
    auto text=as3rt_to_string(value);
    auto begin=text.c_str();
    char* end=nullptr;
    long parsed=std::strtol(begin,&end,10);
    if (begin==end) return false;
    while (*end==' ' || *end=='\t' || *end=='\r' || *end=='\n') ++end;
    if (end!=begin+text.size()) return false;
    frame=int(std::clamp<long>(parsed,INT_MIN,INT_MAX));
    return true;
}
uint64_t jump(uint64_t self,int argc,uint64_t* argv,bool stop) {
    auto* dl=DisplayList::g_active;
    auto* n=dl ? dl->node(self) : nullptr;
    if (!n || (!n->timeline && n->kind != 2) || !argc || !argv) return as3rt_undefined();
    int index=currentIndex(n);
    if (argc>1 && as3rt_tag_of(argv[1])!=4 && as3rt_tag_of(argv[1])!=5) {
        auto scene=as3rt_to_string(argv[1]);
        for (index=0;index<sceneCount(n);++index)
            if (range(n,index).name==scene) break;
        if (index==sceneCount(n)) {
            as3rt_raise_error("ArgumentError","Error #2108: Scene "+scene+" was not found.");
            return as3rt_undefined();
        }
    }
    int frame;
    if (frameNumber(argv[0],frame)) {
        if (index) {
            int offset=range(n,index).first-1;
            frame=frame>INT_MAX-offset ? INT_MAX : frame+offset;
        }
    } else {
        auto name=as3rt_to_string(argv[0]);
        frame=lookup(*n,index,name);
        if (frame<1) {
            as3rt_raise_error("ArgumentError","Error #2109: Frame label "+name+
                              " was not found in scene "+range(n,index).name+".");
            return as3rt_undefined();
        }
    }
    dl->gotoAndStop(self,frame,stop);
    return as3rt_undefined();
}
uint64_t changeScene(uint64_t self,int step) {
    auto* dl=DisplayList::g_active;
    auto* n=dl ? dl->node(self) : nullptr;
    if (!n) return as3rt_undefined();
    // At the first or last scene AIR restarts the nearest scene.
    int dest=std::clamp(currentIndex(n)+step,0,sceneCount(n)-1);
    dl->gotoAndPlay(self,range(n,dest).first);
    return as3rt_undefined();
}
} // namespace

uint64_t DisplayList::hostGotoAndStop(uint64_t self,int argc,uint64_t* argv) {return jump(self,argc,argv,true);}
uint64_t DisplayList::hostGotoAndPlay(uint64_t self,int argc,uint64_t* argv) {return jump(self,argc,argv,false);}
uint64_t DisplayList::hostNextScene(uint64_t self,int,uint64_t*) {return changeScene(self,1);}
uint64_t DisplayList::hostPrevScene(uint64_t self,int,uint64_t*) {return changeScene(self,-1);}
int DisplayList::frameForLabel(const DlNode& n,const std::string& label) const {
    return lookup(n,currentIndex(&n),label);
}
bool DisplayList::hasCurrentLabel(uint64_t atom,const std::string& name) {
    auto* n=g_active ? g_active->node(atom) : nullptr;
    return n && lookup(*n,currentIndex(n),name)>0;
}
uint64_t DisplayList::hostGetCurrentFrame(uint64_t self,int,uint64_t*) {
    auto* n=g_active ? g_active->node(self) : nullptr;
    if (!n || !n->timeline) return as3rt_int(0);
    const int frame=n->timeline->visibleFrame(n->currentFrame);
    if (!table(n) || !frame) return as3rt_int(frame);
    return as3rt_int(frame-range(n,currentIndex(n)).first+1);
}

uint64_t DisplayList::sceneLabels(const DlNode* n,int index) {
    if (!n || !n->timeline) return as3rt_new_array();
    auto [found,create]=labelPrototypes_.try_emplace(std::make_tuple(n->movieId,n->timeline,index));
    auto& prototypes=found->second;
    if (create) {
        std::vector<std::pair<int,std::string>> labels;
        const auto& tl=*n->timeline;
        const auto r=range(n,index);
        auto* data=table(n);
        if (data && !data->labels.empty()) {
            for (auto& label:data->labels)
                if (label.frame>=r.first && label.frame<=r.last)
                    labels.emplace_back(label.frame,label.name);
        } else {
            for (int f=r.first;f<=r.last && f<=tl.frameCount();++f)
                for (auto& name:tl.frames[f-1].labels) labels.emplace_back(f,name);
            if (labels.empty()) {
                for (auto& [name,f]:tl.labels)
                    if (f>=r.first && f<=r.last) labels.emplace_back(f,name);
                std::stable_sort(labels.begin(),labels.end());
            }
        }
        for (const auto& [frame,name]:labels) {
            auto label=as3rt_new_object("FrameLabel");
            as3rt_set_prop(label,"name",as3rt_make_string(name));
            as3rt_set_prop(label,"frame",as3rt_int(frame-r.first+1));
            prototypes.push_back(label);
        }
    }
    return as3rt_copy_frame_labels(prototypes);
}
uint64_t DisplayList::sceneObject(const DlNode* n,int index) {
    auto scene=as3rt_new_object("Scene");
    auto r=range(n,index);
    as3rt_set_prop(scene,"name",as3rt_make_string(r.name));
    // The final scene's reported span comes from the SWF header. Label
    // lookup still walks every physical frame, including a wrapped count.
    int end=r.last;
    if (n && n->timeline && index==sceneCount(n)-1) end=n->timeline->reportedFrames();
    as3rt_set_prop(scene,"numFrames",as3rt_int(std::max(0,end-r.first+1)));
    as3rt_set_prop(scene,"labels",sceneLabels(n,index));
    return scene;
}
uint64_t DisplayList::hostGetCurrentLabels(uint64_t self,int,uint64_t*) {
    auto* n=g_active ? g_active->node(self) : nullptr;
    return n ? g_active->sceneLabels(n,currentIndex(n)) : as3rt_new_array();
}
uint64_t DisplayList::hostGetCurrentScene(uint64_t self,int,uint64_t*) {
    auto* n=g_active ? g_active->node(self) : nullptr;
    return n ? g_active->sceneObject(n,currentIndex(n)) : as3rt_null();
}
uint64_t DisplayList::hostGetScenes(uint64_t self,int,uint64_t*) {
    auto result=as3rt_new_array();
    if (auto* n=g_active ? g_active->node(self) : nullptr) {
        for (int i=0;i<sceneCount(n);++i)
            as3rt_array_push(result,g_active->sceneObject(n,i));
    }
    return result;
}
} // namespace bvn
