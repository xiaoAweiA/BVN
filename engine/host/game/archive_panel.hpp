// Native views for the page-based archive. AS3 still owns the selection,
// option values, sounds, controllers and transitions between game scenes.
#pragma once
#include "mods/mod_assets.hpp"
#include "panel_art.hpp"
#include <unordered_map>
#include <future>

namespace bvn::panel {
class FrontMenu {
    Image hero_,logo_,startKey_,controls_,items_[6][2],titles_[6];
    std::string labels_[6];
    int n_=-1,over_=-1,down_=-1,current_=-1,cover_=0,prior_=0;
    double start_=0,slide_=0,turn_=0;
    static constexpr float pitch=65.f;
    static float top(int n) { return 141.f+(6-n)*24.f; }
    static uint64_t buttons(uint64_t group) {
        auto child=as3rt_get_prop(group,"_showIngChildrenBtn");
        return as3rt_tag_of(child)==7 ? as3rt_get_prop(child,"children") : as3rt_get_prop(group,"_btns");
    }
    inline static constexpr const char* categories[]={"TEAM PLAY","SINGLE PLAY","OPTION","TRAINING","CREDITS","MORE GAMES"};
    static int artwork(const std::string& label,int fallback) {
        for (int i=0;i<6;++i) if (label==categories[i]) return i;
        return fallback;
    }
    static std::wstring english(const std::string& label) {
        if (label=="TEAM PLAY") return L"TEAM";
        if (label=="SINGLE PLAY") return L"SINGLE";
        if (label=="OPTION") return L"OPTIONS";
        if (label=="MORE GAMES") return L"MORE";
        if (label.find("PEOPLE")!=std::string::npos) return L"VERSUS";
        if (label.find("CPU")!=std::string::npos) return L"VS CPU";
        if (label.find("WATCH")!=std::string::npos) return L"WATCH";
        if (label.find("ACRADE")!=std::string::npos || label.find("ARCADE")!=std::string::npos) return L"ARCADE";
        return wide(label);
    }
    static Image item(Press& p,const std::string& label,bool selected) {
        Canvas c(360,104);
        std::wstring cn;
        if (label=="TEAM PLAY") cn=L"小队模式";
        else if (label=="SINGLE PLAY") cn=L"单人模式";
        else if (label=="OPTION") cn=L"游戏设置";
        else if (label=="TRAINING") cn=L"练习模式";
        else if (label=="CREDITS") cn=L"制作组";
        else if (label=="MORE GAMES") cn=L"更多游戏";
        else if (label.find("PEOPLE")!=std::string::npos) cn=L"双人对战";
        else if (label.find("CPU")!=std::string::npos) cn=L"对战电脑";
        else if (label.find("WATCH")!=std::string::npos) cn=L"观战模式";
        else if (english(label)==L"ARCADE") cn=L"闯关模式";
        if (cn.empty()) cn=wide(label);
        float w=std::clamp(float(cn.size())*41,109.f,195.f);
        if (selected) {
            c.print(p.dry,ink,15,22,w+174,78,1);
            c.print(p.stroke,ink,4,18,w+165,79,-2);
            c.print(p.stroke,yellow,10,12,w+161,78,-2);
            c.type(p.chinese,cn,41,32,w+4,41,ink,-4.8f,1.7f);
            c.type(p.latin,L">",22,49,14,21,ink,-6,0,ink,-.13f);
        } else {
            c.type(p.chinese,cn,35,35,w-16,33,ink,-4.8f,10);
            c.type(p.chinese,cn,32,32,w-16,33,paper,-4.8f,1,paper);
        }
        auto subtitle=english(label);
        if (cn!=subtitle) {
            float x=w+(selected?60.f:33.f), y=selected?35.f:35.f;
            c.type(p.latin,subtitle,x,y,std::min(81.f,subtitle.size()*10.f),selected?19.f:15.f,
                   selected?ink:paper,-5,selected?0.f:4.f,ink,-.14f);
        }
        return c.finish();
    }
    static Image title(Press& p,const std::string& label) {
        Canvas c(480,218);
        auto s=english(label);
        float w=std::min(382.f,78.f*float(s.size()));
        float x=419-w;
        c.type(p.latin,s,x+12,77,w,100,0,-10,2.4f,paper,-.22f);
        c.type(p.latin,s,x+7,70,w,100,ink,-10,8,ink,-.22f);
        c.type(p.latin,s,x,63,w,100,paper,-10,5,ink,-.22f);
        return c.finish();
    }
    void brand(Press& p) {
        if (hero_) return;
        Canvas c(490,420);
        c.print(p.dry,ink,-20,38,490,357,-10);
        c.type(p.latin,L"BLEACH",51,90,371,115,ink,-9,16,ink,-.19f);
        c.type(p.latin,L"NARUTO",33,217,373,115,ink,-9,16,ink,-.19f);
        c.type(p.latin,L"BLEACH",46,81,371,115,paper,-9,6,ink,-.19f);
        c.type(p.latin,L"NARUTO",28,208,373,115,paper,-9,6,ink,-.19f);
        c.type(p.brush,L"VS",162,146,120,103,yellow,-17,8,ink,-.18f);
        c.print(p.stroke,yellow,178,292,239,62,-7);
        c.type(p.brush,L"死神 VS 火影",201,304,195,35,ink,-10,1,ink);
        hero_=c.finish();
        Canvas a(362,106);
        a.print(p.stroke,ink,5,12,340,86,-2);
        a.type(p.latin,L"START",33,38,95,33,yellow,-5,0,ink,-.15f);
        a.type(p.chinese,L"按任意键开始",142,33,165,27,paper,-5);
        startKey_=a.finish();
        Canvas m(340,145);
        m.print(p.dry,ink,-16,3,300,126,-6);
        m.type(p.latin,L"BVN",30,29,128,72,paper,-8,10,ink,-.21f);
        m.type(p.brush,L"死神",179,20,88,43,paper,-5,6);
        m.type(p.brush,L"火影",213,62,90,43,paper,-5,6);
        m.type(p.latin,L"VS",163,68,45,39,yellow,-11,5,ink,-.22f);
        logo_=m.finish();
        Canvas bar(380,48);
        bar.print(p.stroke,ink,-36,0,405,50,1.5f);
        bar.type(p.chinese,L"上下选择      攻击键确认      也可点选",28,17,269,15,paper,-.6f);
        controls_=bar.finish();
    }
public:
    void prepare(Press& p) {
        // Only CPU-side GDI+ work. The render thread owns the device and
        // never waits for individual menu labels during navigation.
        brand(p);
        for (int i=0;i<6;++i) {
            labels_[i]=categories[i];
            for (int on=0;on<2;++on) items_[i][on]=item(p,labels_[i],on!=0);
            titles_[i]=title(p,labels_[i]);
        }
    }
    bool hand() const { return n_>=0 && (n_==0 || over_>=0); }
    bool pointer(ObvnGame& game,PointerAction kind,double x,double y) {
        if (n_<=0 || !game.atMenu()) return false;
        int i=-1;
        if (kind!=PointerAction::Leave && kind!=PointerAction::Cancel && x>=14 && x<355) {
            double local=y-top(n_)+(x-144)*.084;
            if (local>=0 && local<n_*pitch) i=int(local/pitch);
        }
        auto group=as3rt_get_prop(game.scene(),"_btnGroup");
        if (as3rt_tag_of(group)!=7 || !as3rt_to_bool(as3rt_get_prop(group,"enabled"))) return true;
        if (kind==PointerAction::Down) down_=i;
        if (i>=0 && (i!=over_ || (kind==PointerAction::Up && down_==i))) {
            auto target=as3rt_get_prop(buttons(group),std::to_string(i));
            if (as3rt_tag_of(target)==7 && as3rt_has_method(group,"mouseHandler"))
                as3rt_call_method(group,"mouseHandler",{as3rt_make_string(
                    (kind==PointerAction::Up && down_==i)?"click":"mouseOver"),target});
        }
        if (kind==PointerAction::Up || kind==PointerAction::Cancel) down_=-1;
        over_=i;
        return true;
    }
    bool draw(D3DRenderer& r,ObvnGame& game,double ms,Press& p,Covers& covers) {
        if (!game.atMenu()) { n_=-1; return false; }
        auto get=as3rt_get_prop;
        auto ui=as3rt_class_get("net.play5d.game.obvn.ui:GameUI");
        if (as3rt_tag_of(ui)==10 && as3rt_tag_of(get(ui,"_confirmUI"))==7) {
            n_=-1;
            return false;
        }
        auto group=get(game.scene(),"_btnGroup");
        auto list=as3rt_tag_of(group)==7 ? buttons(group) : 0;
        int count=as3rt_tag_of(list)==9 ? int(as3rt_to_number(get(list,"length"))) : 0;
        if (count<0 || count>6) { n_=-1; return false; }
        if (count!=n_) {
            if (n_<0) { cover_=prior_=0; turn_=ms; }
            start_=ms; n_=count; current_=over_=down_=-1;
        }
        if (!count) {
            int idle=int((ms-start_)/6500.)%2;
            if (cover_!=idle) { prior_=cover_; cover_=idle; turn_=ms; }
        }
        int index=n_ ? int(as3rt_to_number(get(group,"_btnIndex"))) : -1;
        bool dirty=false;
        for (int i=0;i<n_;++i) {
            auto button=get(list,std::to_string(i));
            if (as3rt_tag_of(button)!=7) continue;
            auto label=as3rt_to_string(get(button,"label"));
            if (labels_[i]!=label) {
                labels_[i]=label;
                for (auto& image:items_[i]) image.reset();
                titles_[i].reset();
                dirty=true;
            }
            auto& image=items_[i][index==i];
            if (!image) image=item(p,label,index==i);
            if (i==index && !titles_[i]) titles_[i]=title(p,label);
        }
        if (dirty) r.releaseExpiredRasters();
        if (index>=0 && index<n_ && (index!=current_ || dirty)) {
            current_=index;
            slide_=ms;
            int next=artwork(labels_[index],cover_);
            if (next!=cover_) { prior_=cover_; cover_=next; turn_=ms; }
        }
        render(r,covers,ms);
        return true;
    }
    // The extra presentation between slow timeline ticks reads cached art only.
    // No dispatch, no changes to the AS3 object graph or playhead.
    void render(D3DRenderer& r,Covers& covers,double ms) {
        r.setSampling(D3DRenderer::Sampling::Linear);
        const float punch=1-outCubic(progress(ms-turn_,530));
        covers.reveal(r,cover_,prior_,ms,progress(ms-turn_,245),punch*.12f);
        if (!n_) {
            float enter=outCubic(progress(ms-start_,380));
            blit(r,hero_,-8-116*(1-enter),78+6*(1-enter),.93f,.4f+.6f*enter);
            blit(r,startKey_,37+float(std::sin(ms*.005)*4),441,1,progress(ms-start_-80,230));
        } else {
            float focus=outCubic(progress(ms-slide_,220));
            blit(r,logo_,0,-75*(1-outCubic(progress(ms-start_,260))));
            if (current_>=0 && current_<n_)
                blit(r,titles_[current_],337+117*(1-focus),363-19*(1-focus),1,focus);
            blit(r,controls_,0,550);
            for (int pass=0;pass<2;++pass) for (int i=0;i<n_;++i) {
                bool on=i==current_;
                if (int(on)!=pass) continue;
                float appear=progress(ms-start_-i*28.,242.);
                float x=45-i*7.f-260*(1-outCubic(appear));
                if (on) x+=16*focus+7*std::sin(focus*3.14159f)+float(1.4*std::sin(ms*.004));
                blit(r,items_[i][on],x,top(n_)+i*pitch-52+pitch*.5f,1,std::min(1.f,appear*2));
            }
        }
        r.setSampling(D3DRenderer::Sampling::Point);
    }
};

inline void heading(Canvas& c,Press& p,const wchar_t* cn,const wchar_t* en,float w) {
    c.print(p.dry,ink,-36,-6,415,109,1);
    c.type(p.latin,en,24,12,w,53,paper,-3,5,ink,-.17f);
    c.print(p.stroke,yellow,w+26,20,160,59,-3);
    c.type(p.chinese,cn,w+48,32,115,29,ink,-6,1);
}
inline void arrows(Canvas& c,Press& p) {
    c.type(p.latin,L"<",10,259,26,45,paper,0,6);
    c.type(p.latin,L">",764,259,26,45,paper,0,6);
}
inline void backdrop(D3DRenderer& r,Covers& covers,int id,double ms) {
    covers.show(r,id,ms);
    r.drawRect(0,0,800,600,.014f,.013f,.029f,.68f);
}

// The game keeps the map order, random selection and the transition to the
// loading scene. This view uses the same preview bitmap as MapSelectUI.
class MapPanel {
    Image heading_,caption_,index_;
    std::shared_ptr<const std::vector<uint8_t>> picture_;
    std::string key_;
    int current_=-1,total_=0,hover_=0,pressed_=0;
    double start_=0;
    static uint64_t selector(uint64_t scene) {
        if (as3rt_tag_of(scene)!=7 ||
            as3rt_object_class_name(scene)!="net.play5d.game.obvn.stage:SelectFighterStage") return 0;
        auto ui=as3rt_get_prop(scene,"_mapSelectUI");
        return as3rt_tag_of(ui)==7 ? ui : 0;
    }
public:
    bool hand() const { return current_>=0 && hover_; }
    bool pointer(ObvnGame& game,PointerAction kind,double x,double y,int wheel) {
        if (current_<0) return false;
        auto scene=game.scene(), ui=selector(scene);
        if (!ui || !as3rt_to_bool(as3rt_get_prop(ui,"enabled"))) return true;
        int next=0;
        if (kind!=PointerAction::Leave && kind!=PointerAction::Cancel) {
            if (y>=230 && y<342 && (x<62 || x>738)) next=x<62 ? 1 : 2;
            if (x>=65 && x<=735 && y>=110 && y<470) next=3;
            if (x>=550 && x<773 && y>=489 && y<560) next=3;
            if (x>=65 && x<735 && y>=94 && y<110) next=4;
        }
        hover_=next;
        if (kind==PointerAction::Down) pressed_=next;
        int action=(kind==PointerAction::Up && next==pressed_) ? next : 0;
        if (kind==PointerAction::Up || !next) pressed_=0;
        if (kind==PointerAction::Wheel && wheel) action=wheel>0 ? 1 : 2;
        if (action==4 && as3rt_has_method(ui,"showMap"))
            as3rt_call_method(ui,"showMap",{as3rt_int(int((x-65)*total_/670))});
        else if (action>=1 && action<=3)
            as3rt_call_method(scene,action==1 ? "mapPrevHandler" :
                action==2 ? "mapNextHandler" : "mapConfrimHandler",{});
        return true;
    }
    bool draw(D3DRenderer& r,ObvnGame& game,const DisplayList& display,double ms,Press& p,Covers& covers) {
        auto scene=game.scene(),ui=selector(scene);
        if (!ui) {
            if (current_>=0) {
                current_=-1; hover_=pressed_=0;
                picture_.reset(); index_.reset(); caption_.reset();
                r.releaseExpiredRasters();
            }
            return false;
        }
        auto get=as3rt_get_prop;
        auto maps=get(ui,"_maps");
        if (as3rt_tag_of(maps)!=9 || !as3rt_has_method(scene,"mapConfrimHandler") ||
            !as3rt_has_method(scene,"mapPrevHandler") || !as3rt_has_method(scene,"mapNextHandler")) return false;
        int index=int(as3rt_to_number(get(ui,"_curId")));
        total_=int(as3rt_to_number(get(maps,"length")));
        if (index<0 || index>=total_) return false;
        if (!heading_) {
            Canvas c(800,600);
            heading(c,p,L"选择地图",L"STAGE",183);
            arrows(c,p);
            c.print(p.stroke,yellow,535,480,250,81,-2);
            c.type(p.chinese,L"确认出战",573,505,132,31,ink,-5,1);
            c.type(p.latin,L">",718,502,17,24,ink,-6);
            c.box(ink,0,568,800,32);
            c.text(L"左右方向 / 滚轮   切换地图",32,570,291,26,12,paper);
            c.text(L"点击刻度定位     ·     点击预览图确认",464,570,305,26,12,paper,true);
            heading_=c.finish();
        }
        if (current_!=index) {
            auto map=get(maps,std::to_string(index));
            if (as3rt_tag_of(map)!=7) return false;
            key_="loader:"+as3rt_to_string(get(map,"picUrl"));
            picture_.reset();
            for (const auto& surface:display.surfaces)
                for (const auto& layer:surface.second.layers)
                    if (layer.image && layer.imageKey==key_) picture_=layer.image;
            Canvas c(510,68);
            c.text(wide(as3rt_to_string(get(map,"name"))),0,0,506,58,27,paper);
            caption_=c.finish();
            Canvas n(246,80);
            n.type(p.latin,number(index+1),52,14,75,46,paper,-2,3,ink,-.12f);
            n.type(p.latin,L"/ "+number(total_),138,30,72,29,yellow,-2,3,ink,-.12f);
            index_=n.finish();
            r.releaseExpiredRasters();
            start_=ms; current_=index;
        }
        r.setSampling(D3DRenderer::Sampling::Linear);
        backdrop(r,covers,1,ms);
        blit(r,heading_,0,0);
        blit(r,index_,554,0);
        for (int i=0;i<=67;i++)
            r.drawRect(65.f+i*10,97,i%5 ? 1.f : 2.f,i%5 ? 5.f : 9.f,.74f,.73f,.8f,1);
        r.drawRect(62+667.f*index/std::max(1,total_-1),93,8,15,.93f,1,.14f,1);
        float t=float(std::exp(-(ms-start_)/72.));
        auto view=picture_ ? r.loadImage(key_,picture_.get()) : nullptr;
        if (view) r.drawTex(view,65,115+5*t,670,350,1,1,1,1-.42f*t);
        else r.drawText("?",384,256,8,1,.8f,.53f);
        blit(r,caption_,34+14*t,495);
        if (hover_==1 || hover_==2) r.drawRect(hover_==1 ? 10.f : 758.f,314,32,3,.92f,1,.18f,1);
        if (hover_==3) r.drawRect(563,553,182,3,.92f,1,.18f,1);
        r.setSampling(D3DRenderer::Sampling::Point);
        return true;
    }
};

// Mirror the actual temporary key configuration. AS3 receives every key
// event, resolves its display name and commits or cancels the edit.
class KeyPanel {
    struct Binding {
        std::string value;
        Image image;
    };
    Binding mappings_[10];
    Image header_,player_,choices_[4][2],capture_;
    int playerId_=0,index_=-1,hover_=-1,down_=-1,prompt_=-1;
    double changed_=0;
    static uint64_t pane(ObvnGame& game) {
        auto s=game.scene();
        if (as3rt_tag_of(s)!=7 ||
            as3rt_object_class_name(s)!="net.play5d.game.obvn.stage:SettingStage") return 0;
        auto inner=as3rt_get_prop(s,"_innerSetUI");
        if (as3rt_tag_of(inner)!=7) return 0;
        auto ui=as3rt_get_prop(inner,"ui");
        if (as3rt_tag_of(ui)!=7 || !as3rt_to_bool(as3rt_get_prop(ui,"visible"))) return 0;
        auto mappings=as3rt_get_prop(inner,"_keyMappings");
        if (as3rt_tag_of(mappings)!=9 || as3rt_to_number(as3rt_get_prop(mappings,"length"))!=10) return 0;
        return inner;
    }
public:
    bool hand() const { return index_>=0 && hover_>=0 && prompt_<0; }
    bool pointer(ObvnGame& game,PointerAction kind,double x,double y) {
        if (index_<0) return false;
        auto ui=pane(game);
        if (!ui) return false;
        auto g=as3rt_get_prop(ui,"_btnGroup");
        if (as3rt_tag_of(g)!=7 || !as3rt_to_bool(as3rt_get_prop(g,"keyEnable"))) return true;
        int i=kind==PointerAction::Leave || kind==PointerAction::Cancel ||
              x<26 || x>=359 || y<200 || y>=488 ? -1 : int((y-200)/72);
        if (i>=0 && (i!=hover_ || kind==PointerAction::Down))
            as3rt_call_method(g,"setArrowIndex",{as3rt_int(i)});
        if (kind==PointerAction::Down) down_=i;
        if (kind==PointerAction::Up && i>=0 && i==down_) {
            auto btn=as3rt_get_prop(as3rt_get_prop(g,"_btns"),std::to_string(i));
            if (as3rt_tag_of(btn)==7) as3rt_call_method(btn,"select",{});
        }
        if (kind==PointerAction::Up || i<0) down_=-1;
        hover_=i;
        return true;
    }
    bool draw(D3DRenderer& r,ObvnGame& game,double ms,Press& p,Covers& covers) {
        auto ui=pane(game);
        if (!ui) { index_=down_=hover_=prompt_=-1; return false; }
        auto get=as3rt_get_prop;
        auto group=get(ui,"_btnGroup"),config=get(ui,"_tmpKeyConfig");
        if (as3rt_tag_of(group)!=7 || as3rt_tag_of(config)!=7) return false;
        auto btns=get(group,"_btns");
        if (as3rt_tag_of(btns)!=9 || as3rt_to_number(get(btns,"length"))!=4) return false;
        auto list=get(ui,"_keyMappings");
        int id=int(as3rt_to_number(get(config,"id")));
        auto dialog=get(ui,"_dialog");
        // SetBtnDialog starts with isShow=true but its clip is hidden until
        // SET ALL. Do not consume mouse selection or prompt during that gap.
        auto clip=as3rt_tag_of(dialog)==7 ? get(dialog,"ui") : 0;
        int key=as3rt_tag_of(clip)==7 && as3rt_to_bool(get(clip,"visible")) &&
                as3rt_to_bool(get(dialog,"isShow"))
              ? int(as3rt_to_number(get(ui,"_setKeyIndex"))) : -1;
        if (key>=10) return false;
        bool dirty=false;
        if (!header_) {
            Canvas c(800,600);
            heading(c,p,L"按键设置",L"CONTROLS",262);
            c.box(ink,0,568,800,32);
            c.text(L"选择「设置全部」后，按提示依次输入十个按键",29,570,470,26,12,paper);
            c.text(L"应用后回到设置页保存",521,570,247,26,12,yellow,true);
            header_=c.finish();
        }
        if (id!=playerId_ || !player_) {
            playerId_=id;
            Canvas c(270,120);
            c.type(p.latin,std::to_wstring(id)+L"P",23,17,93,78,yellow,-5,5,ink,-.22f);
            c.type(p.latin,L"PLAYER",124,53,112,33,paper,-5,4,ink,-.15f);
            player_=c.finish();
            dirty=true;
        }
        int index=int(as3rt_to_number(get(group,"_arrowIndex")));
        if (index!=index_) { changed_=ms; index_=index; }
        r.setSampling(D3DRenderer::Sampling::Linear);
        backdrop(r,covers,2,ms);
        blit(r,header_,0,0);
        blit(r,player_,27,87);
        for (int i=0;i<4;++i) {
            bool on=i==index;
            auto& slot=choices_[i][on];
            if (!slot) {
                Canvas c(340,90);
                auto b=get(btns,std::to_string(i));
                auto label=wide(as3rt_to_string(get(b,"label")));
                auto cn=wide(as3rt_to_string(get(b,"_cn")));
                unsigned fg=on ? ink : paper;
                if (on) c.print(p.stroke,yellow,0,4,337,77,-.5f);
                c.type(p.chinese,cn,30,31,std::min(136.f,cn.size()*32.f),31,fg,-3,on?1.f:5.f);
                c.type(p.latin,label,178,30,std::min(118.f,label.size()*11.f),23,fg,-3,on?0.f:4.f,ink,-.14f);
                slot=c.finish();
            }
            blit(r,slot,18+(on ? 18*outCubic(progress(ms-changed_,160)) : 0),191+i*72.f,1,key<0?1.f:.48f);
        }
        for (int i=0;i<10;++i) {
            auto km=get(list,std::to_string(i)),text=get(km,"_keyTxt");
            auto value=as3rt_to_string(get(text,"text"));
            auto name=wide(as3rt_to_string(get(km,"cn")));
            auto& b=mappings_[i];
            std::string code=value+(key==i ? "*" : "");
            if (!b.image || b.value!=code) {
                Canvas c(380,49);
                bool on=key==i;
                c.print(p.stroke,on ? yellow : ink,0,-3,383,53,1.4f);
                unsigned fg=on ? ink : paper;
                c.type(p.chinese,name,40,14,std::min(100.f,name.size()*22.f),21,fg,-1,1,fg);
                c.text(on ? L"请按键" : wide(value),151,0,187,46,20,on ? ink : yellow,true);
                b.image=c.finish(); b.value=code;
                dirty=true;
            }
            blit(r,b.image,397-(key==i ? 12.f : 0),82+i*47.f);
            if (key==i && key!=prompt_) {
                Canvas c(360,66);
                c.print(p.stroke,ink,0,0,353,66);
                c.type(p.chinese,L"请按下「"+name+L"」对应的按键",26,22,291,22,yellow,-2);
                capture_=c.finish();
            }
        }
        prompt_=key;
        if (key>=0) blit(r,capture_,35,493);
        if (dirty) r.releaseExpiredRasters();
        r.setSampling(D3DRenderer::Sampling::Point);
        return true;
    }
};

// Read the live SetBtnGroup, including its configured option arrays. Changes
// go through SetBtn events so key rebinding and persisted values stay in AS3.
class OptionsPanel {
    struct Row {
        std::string key;
        Image image;
    };
    Row rows_[9];
    Image background_;
    int selected_=-1,hover_=-1,pressed_=-1;
    double slide_=0;
    static uint64_t group(ObvnGame& game) {
        auto scene=game.scene();
        if (as3rt_tag_of(scene)!=7 ||
            as3rt_object_class_name(scene)!="net.play5d.game.obvn.stage:SettingStage") return 0;
        auto g=as3rt_get_prop(scene,"_btnGroup");
        if (as3rt_tag_of(g)!=7 || !as3rt_to_bool(as3rt_get_prop(g,"keyEnable")) ||
            !as3rt_to_bool(as3rt_get_prop(g,"visible"))) return 0;
        auto list=as3rt_get_prop(g,"_btns");
        return as3rt_tag_of(list)==9 && as3rt_to_number(as3rt_get_prop(list,"length"))==9 ? g : 0;
    }
    static Image item(Press& p,int i,bool on,const std::string& label,const std::string& title,const std::string& value) {
        Canvas c(658,57);
        unsigned fg=on ? ink : paper;
        if (on) c.print(p.stroke,yellow,-20,-4,706,66,1);
        c.type(p.latin,number(i+1),19,17,25,21,on ? ink : yellow,-3,0,ink,-.13f);
        c.type(p.chinese,wide(title),72,16,std::min(192.f,25.f*wide(title).size()),23,fg,-1,1,fg);
        c.type(p.latin,wide(label),288,19,std::min(138.f,8.f*label.size()),16,fg,-1,0,ink,-.1f);
        if (!value.empty()) {
            c.type(p.latin,L"<",435,17,11,18,fg);
            c.text(wide(value),451,2,147,47,18,fg,true);
        }
        c.type(p.latin,L">",606,17,11,18,fg);
        return c.finish();
    }
public:
    bool hand() const { return selected_>=0 && hover_>=0; }
    bool pointer(ObvnGame& game,PointerAction kind,double x,double y) {
        if (selected_<0) return false;
        auto g=group(game);
        if (!g) return false;
        int next=(kind==PointerAction::Leave || kind==PointerAction::Cancel ||
                  x<71 || x>729 || y<94 || y>=553) ? -1 : int((y-94)/51);
        if (next>=0 && (next!=hover_ || kind==PointerAction::Down))
            as3rt_call_method(g,"setArrowIndex",{as3rt_int(next)});
        if (kind==PointerAction::Down) pressed_=next;
        if (kind==PointerAction::Up && next>=0 && next==pressed_) {
            auto btn=as3rt_get_prop(as3rt_get_prop(g,"_btns"),std::to_string(next));
            bool choice=as3rt_tag_of(as3rt_get_prop(btn,"_options"))==9;
            as3rt_call_method(btn,!choice ? "select" : x>=471 && x<594 ? "prevOption" : "nextOption",{});
        }
        if (kind==PointerAction::Up || next<0) pressed_=-1;
        hover_=next;
        return true;
    }
    bool draw(D3DRenderer& r,ObvnGame& game,double ms,Press& p,Covers& covers) {
        auto g=group(game);
        if (!g) { selected_=hover_=pressed_=-1; return false; }
        if (!background_) {
            Canvas c(800,600);
            heading(c,p,L"游戏设置",L"OPTIONS",223);
            c.box(0xb008080f,0,89,800,467);
            c.box(ink,0,568,800,32);
            c.text(L"左右方向 / 点击箭头    更改选项",33,571,345,24,12,paper);
            c.text(L"选择「应用」保存设置",536,571,252,24,12,yellow,true);
            background_=c.finish();
        }
        auto get=as3rt_get_prop;
        auto list=get(g,"_btns");
        int index=int(as3rt_to_number(get(g,"_arrowIndex")));
        if (index!=selected_) { selected_=index; slide_=ms; }
        r.setSampling(D3DRenderer::Sampling::Linear);
        backdrop(r,covers,2,ms);
        blit(r,background_,0,0);
        bool dirty=false;
        for (int i=0;i<9;i++) {
            auto btn=get(list,std::to_string(i));
            auto options=get(btn,"_options");
            auto label=as3rt_to_string(get(btn,"label"));
            auto title=as3rt_to_string(get(btn,"_cn"));
            std::string value;
            if (as3rt_tag_of(options)==9) {
                auto choice=get(options,as3rt_to_string(get(btn,"_optionIndex")));
                if (as3rt_tag_of(choice)==7) value=as3rt_to_string(get(choice,"cn"));
            }
            auto& row=rows_[i];
            auto key=label+"|"+title+"|"+value+(index==i ? "*" : "");
            if (row.key!=key) {
                row.key=key;
                row.image=item(p,i,index==i,label,title,value);
                dirty=true;
            }
            float lift=index==i ? 9.f+float(6*std::exp(-(ms-slide_)/85.)) : 0;
            blit(r,row.image,66+lift,92+i*51.f);
        }
        if (dirty) r.releaseExpiredRasters();
        r.setSampling(D3DRenderer::Sampling::Point);
        return true;
    }
};

class ArchivePanel {
    ULONG_PTR token_=0;
    FrontMenu menu_;
    std::future<void> warming_;
    MapPanel map_;
    OptionsPanel options_;
    KeyPanel keys_;
    std::unique_ptr<Press> press_;
    std::unique_ptr<Covers> covers_;
    bool front_=false;
    Image sheet_,names_[2];
    std::string selected_[2];
    bool active_[2]{},assist_=false;
    unsigned order_=0;
    size_t page_=0,columns_=0,first_=0,length_=0;
    float x_=0,y_=0,dx_=0,dy_=0;
    int hover_=-1,pressed_=-1;
    double change_=0;
    using Bytes=std::shared_ptr<const std::vector<uint8_t>>;
    std::unordered_map<std::string,Bytes> portraits_;
    const ModProfile::Pages& pages() const { return assist_ ? modProfile().assists : modProfile().fighters; }
    const ModProfile::Card* card(const std::string& id) const {
        const auto& cards=modProfile().cards;
        auto found=cards.find(id);
        return found==cards.end() ? nullptr : &found->second;
    }
    float x(size_t i) const { return x_+float(i%columns_)*dx_; }
    float y(size_t i) const { return y_+float(i/columns_)*dy_; }
    void layout(const ObvnGame::CatalogStatus& status,const DisplayList& display) {
        page_=status.page; assist_=status.assists; order_=status.order;
        hover_=pressed_=-1;
        const auto& plan=pages();
        columns_=plan.columns;
        first_=plan.offset(page_-1);
        length_=plan.offset(page_)-first_;
        const size_t rows=(plan.size+columns_-1)/columns_;
        dx_=std::min(54.f,680.f/float(columns_));
        dy_=std::min(54.f,388.f/float(rows));
        x_=400-columns_*dx_*.5f;
        y_=287-rows*dy_*.5f;
        if (portraits_.empty()) {
            for (auto& item:display.surfaces) for (auto& layer:item.second.layers)
                if (layer.image && layer.imageKey.rfind("loader:assets/lib/",0)==0)
                    portraits_.emplace(layer.imageKey.substr(7),layer.image);
        }
        Canvas c(800,600);
        auto& p=*press_;
        heading(c,p,assist_ ? L"选择援助" : L"选择斗士",assist_ ? L"ASSIST" : L"FIGHTER",202);
        arrows(c,p);
        c.print(p.stroke,paper,409,14,138,52,-1);
        c.type(p.latin,L"F2",424,28,24,22,ink,-4,0,ink,-.12f);
        c.type(p.chinese,order_==0?L"默认排序":order_==1?L"系列排序":L"等级排序",
               456,27,75,19,ink,-4,1);
        c.type(p.latin,number(page_),559,9,45,36,paper,-2,4,ink,-.1f);
        c.type(p.latin,L"/ "+number(plan.count()),615,19,49,23,yellow,-2,3,ink,-.1f);
        size_t total=plan.ids.size()-(std::find(plan.ids.begin(),plan.ids.end(),"random")!=plan.ids.end());
        c.text(std::to_wstring(total)+(assist_ ? L" 援助" : L" 斗士"),680,17,98,29,14,paper,true);
        for (size_t i=0;i<plan.count();i++) {
            float d=211.f/plan.count();
            c.box(i==page_-1 ? yellow : 0xff918d9a,558+i*d,57,std::max(1.f,d-2),i==page_-1 ? 6.f : 3.f);
        }
        c.type(p.brush,L"VS",377,508,44,38,yellow,-10,5);
        c.box(ink,0,568,800,32);
        c.text(L"PgUp / PgDn   翻页     ·     点击页码下方刻度跳转",24,570,417,26,12,paper);
        c.text(L"方向键移动     ·     也可用鼠标点选",478,570,308,26,12,paper,true);
        for (size_t i=0;i<length_;i++) {
            auto entry=card(plan.ordered(order_)[first_+i]);
            float left=x(i),top=y(i);
            c.box(ink,left+1,top+1,dx_-2,dy_-2);
            c.box(i%2 ? 0xff34313d : 0xff2a2633,left+2,top+2,dx_-4,dy_-4);
            std::wstring name=entry ? wide(entry->family) : L"?";
            if (name.size()>3) name.resize(3);
            if (!entry || !portraits_.count(entry->face))
                c.text(name,left+1,top,dx_-2,dy_,entry ? 11.f : 24.f,paper,true);
        }
        sheet_=c.finish();
    }
    Image label(int side,const ModProfile::Card* entry,bool locked,bool waiting=false) const {
        Canvas c(348,68);
        unsigned color=side ? mint : yellow;
        auto& p=*press_;
        c.print(p.stroke,ink,-23,-8,357,82,1.5f);
        if (entry) c.box(color,7,4,60,60);
        else c.type(p.latin,L"?",24,13,23,42,color,-6,2);
        c.type(p.latin,side ? L"2P" : L"1P",77,9,22,15,color,-3,0,ink,-.15f);
        auto group=waiting ? L"STANDBY" : entry ? wide(entry->group) : L"RANDOM";
        c.text(group,106,6,154,21,10,paper);
        c.text(waiting ? L"" : locked ? L"已锁定" : L"选择中",261,6,64,21,10,color,true);
        auto title=waiting ? L"等待选择" : entry ? wide(entry->name) : L"随机";
        c.text(title,68,22,252,25,17,paper);
        if (entry) {
            std::wstring variant=wide(entry->variant);
            std::wstring sub=wide(entry->family);
            if (sub!=variant) sub+=L"   /   "+variant;
            c.text(sub,69,44,217,15,9,0xffb9bdd2);
            c.text(wide(entry->tier),283,42,41,18,13,color,true);
        }
        return c.finish();
    }
    bool photo(D3DRenderer& r,const std::string& url,float x,float y,float w,float h) {
        if (url.empty() || url=="random") return false;
        auto it=portraits_.find(url);
        if (it==portraits_.end()) return false;
        auto view=r.loadImage("loader:"+url,it->second.get());
        if (!view) return false;
        r.drawTex(view,x,y,w,h);
        return true;
    }
public:
    explicit ArchivePanel(D3DRenderer& r,bool training) {
        if (training || !modProfile().archive) return;
        gd::GdiplusStartupInput config;
        if (gd::GdiplusStartup(&token_,&config,nullptr)!=gd::Ok) return;
        press_=std::make_unique<Press>();
        covers_=std::make_unique<Covers>(r);
        warming_=std::async(std::launch::async,[this] { menu_.prepare(*press_); });
    }
    ~ArchivePanel() {
        if (warming_.valid()) warming_.wait();
        press_.reset();
        if (token_) gd::GdiplusShutdown(token_);
    }
    bool front() const { return front_; }
    void interpolate(D3DRenderer& r,double ms) {
        if (front_) menu_.render(r,*covers_,ms);
    }
    bool pointer(ObvnGame& game,PointerAction kind,double px,double py,int wheel) {
        if (press_ && (menu_.pointer(game,kind,px,py) || keys_.pointer(game,kind,px,py) || options_.pointer(game,kind,px,py) ||
                     map_.pointer(game,kind,px,py,wheel))) return true;
        if (!page_ || !game.catalogStatus().count) return false;
        if (kind==PointerAction::Wheel) {
            if (wheel) game.turnCatalog(wheel>0 ? -1 : 1);
            return true;
        }
        int next=-1;
        if (kind!=PointerAction::Leave && kind!=PointerAction::Cancel) {
            if (px>=x_ && px<x_+columns_*dx_ && py>=y_) {
                int slot=int((px-x_)/dx_)+int((py-y_)/dy_)*int(columns_);
                if (slot>=0 && size_t(slot)<length_) next=slot;
            }
            if (py>=245 && py<326 && (px<49 || px>751)) next=px<49 ? -2 : -3;
            if (py>=13 && py<68 && px>=408 && px<547) next=-1000;
            if (py>=49 && py<74 && px>=558 && px<769)
                next=-4-int((px-558)*pages().count()/211.);
        }
        if (kind==PointerAction::Down) pressed_=next;
        bool click=kind==PointerAction::Up && next==pressed_;
        if (kind==PointerAction::Up || kind==PointerAction::Cancel || kind==PointerAction::Leave) pressed_=-1;
        if (next>=0 && (next!=hover_ || click)) game.catalogPointer(size_t(next),click);
        if (click && next==-1000) game.sortCatalog();
        else if (click && next<-1) game.turnCatalog(next==-2 ? -1 : next==-3 ? 1 : -3-next-int(page_));
        hover_=next;
        return true;
    }
    bool hand() const { return menu_.hand() || keys_.hand() || options_.hand() || map_.hand() || (page_ && hover_!=-1); }
    bool draw(D3DRenderer& r,ObvnGame& game,const DisplayList& display,double ms) {
        if (!press_) return false;
        if (warming_.valid()) {
            if (!game.atMenu()) return false;
            warming_.get();
        }
        front_=false;
        const auto status=game.catalogStatus();
        if (!status.count && page_) {
            page_=0; sheet_.reset(); portraits_.clear();
            for (int i=0;i<2;i++) { names_[i].reset(); selected_[i].clear(); }
            r.releaseExpiredRasters();
        }
        if (keys_.draw(r,game,ms,*press_,*covers_) || options_.draw(r,game,ms,*press_,*covers_)) return true;
        front_=menu_.draw(r,game,ms,*press_,*covers_);
        if (front_) return true;
        if (!status.count) return map_.draw(r,game,display,ms,*press_,*covers_);
        if (page_!=status.page || assist_!=status.assists || order_!=status.order) {
            layout(status,display);
            change_=ms;
            r.releaseExpiredRasters();
        }
        auto get=as3rt_get_prop;
        auto screen=game.scene();
        int focus[2]={-1,-1};
        for (int side=0;side<2;side++) {
            if (!names_[side]) names_[side]=label(side,nullptr,false,true);
            auto cursor=get(screen,side ? "_p2Slt":"_p1Slt");
            if (as3rt_tag_of(cursor)!=7) continue;
            auto fighter=get(cursor,"currentFighter");
            auto id=as3rt_tag_of(fighter)==7 ? as3rt_to_string(get(fighter,"id")) : "";
            bool active=as3rt_to_bool(get(cursor,"enabled"));
            if (id.empty()) continue;
            if (active_[side]!=active || selected_[side]!=id || !names_[side]) {
                selected_[side]=id;
                active_[side]=active;
                names_[side]=label(side,card(id),!active);
            }
            if (active) for (size_t i=0;i<length_;i++)
                if (pages().ordered(order_)[first_+i]==id) focus[side]=int(i);
        }
        r.setSampling(D3DRenderer::Sampling::Linear);
        backdrop(r,*covers_,assist_?3:0,ms);
        r.drawTex(r.loadRaster(sheet_),0,0,800,600);
        float pulse=float(.5+.5*std::sin(ms*.0065)),enter=float(std::max(0.,1.-(ms-change_)/150.));
        for (size_t i=0;i<length_;i++) {
            auto e=card(pages().ordered(order_)[first_+i]);
            if (e) photo(r,e->face,x(i)+2,y(i)+2+enter*3,dx_-4,dy_-4);
        }
        for (int side=0;side<2;side++) {
            if (focus[side]>=0) {
                int i=focus[side];
                float u=x(i),v=y(i),grow=2+1.5f*pulse;
                if (hover_==i && pressed_==i) grow=0;
                float a=side?.28f:.93f,b=side?.91f:1.f,d=side?1.f:.15f;
                auto e=card(pages().ordered(order_)[first_+i]);
                if (e && portraits_.count(e->face)) {
                    r.drawRect(u-grow-2,v-grow-2,dx_+grow*2+4,dy_+grow*2+4,.025f,.04f,.09f,1);
                    r.drawRect(u-grow,v-grow,dx_+grow*2,dy_+grow*2,a,b,d,1);
                    photo(r,e->face,u-grow+2,v-grow+2,dx_+grow*2-4,dy_+grow*2-4);
                } else {
                    // Leave the text badge on the page visible inside the selection.
                    r.drawRect(u-grow,v-grow,dx_+grow*2,3,a,b,d,1);
                    r.drawRect(u-grow,v+dy_+grow-3,dx_+grow*2,3,a,b,d,1);
                    r.drawRect(u-grow,v-grow,3,dy_+grow*2,a,b,d,1);
                    r.drawRect(u+dx_+grow-3,v-grow,3,dy_+grow*2,a,b,d,1);
                }
                r.drawRect(u-grow,v-grow-6,20,11,a,b,d,1);
                r.drawText(side?"2P":"1P",u-grow+3,v-grow-4,1,0,0,0);
            }
            if (names_[side]) {
                float left=side?426.f:29.f;
                r.drawTex(r.loadRaster(names_[side]),left,494,348,68);
                auto e=card(selected_[side]);
                if (e) photo(r,e->face,left+10,501,54,54);
            }
        }
        r.setSampling(D3DRenderer::Sampling::Point);
        if (hover_==-1000) r.drawRect(424,62,103,3,.93f,1,.14f,1);
        if (hover_==-2 || hover_==-3) r.drawRect(hover_==-2?10.f:758.f,314,32,3,.93f,1,.14f,1);
        return true;
    }
};
} // namespace bvn::panel
