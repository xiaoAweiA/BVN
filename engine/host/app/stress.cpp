#include <windows.h>
#include "game/obvn_game.hpp"
#include "game/obvn_lifetime.hpp"
#include "swf_stage.hpp"
#include "stress.hpp"
#include "bvn/as3rt_storage.hpp"
#include "render/blend.hpp"
#include <array>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <cstdlib>

namespace bvn {
namespace {
using Clock=std::chrono::steady_clock;
double ms(Clock::time_point start) { return std::chrono::duration<double,std::milli>(Clock::now()-start).count(); }
struct Times {
    std::vector<double> samples;
    double total=0;
    int missed=0;
    void add(double t) { samples.push_back(t);total+=t;missed+=t>1000./60; }
    void summarize(FILE* f,const char* name) {
        if (samples.empty()) return;
        std::sort(samples.begin(),samples.end());
        auto pct=[&](double x){return samples[size_t(std::ceil(samples.size()*x))-1];};
        fprintf(f,"%s frames=%zu mean=%.3f p50=%.3f p95=%.3f p99=%.3f max=%.3f over16.67=%d\n",
                name,samples.size(),total/samples.size(),pct(.5),pct(.95),pct(.99),samples.back(),missed);
    }
};
struct RunLog {
    std::filesystem::path dir;
    FILE* file=nullptr;
    std::ofstream csv;
    explicit RunLog(const char* name) {
        const auto* output=_wgetenv(L"BVN_STRESS_OUTPUT");
        dir=std::filesystem::path(output && *output ? output : L"run")/name;
        std::error_code ec;
        std::filesystem::create_directories(dir,ec);
        if (ec) return;
        file=_wfopen((dir/"result.log").c_str(),L"w");
        if (file) setvbuf(file,nullptr,_IONBF,0);
        csv.open(dir/"frames.csv");
        csv.precision(12);
    }
    ~RunLog(){ if(file) fclose(file); }
};
} // namespace

// Exercise actual FighterMain, FighterKeyCtrler, frame scripts, hit tests and
// GameStage rendering. One player input controls the whole attacking team.
// There is one additional opposing fighter in the stock training scene.
int stressLive(SwfStage& stage,D3DRenderer& ren,int actors,int frames) {
    RunLog log("stress-live");
    if (!log.file || !log.csv) return 2;
    auto& api=stage.api();
    auto& dl=stage.display();
    ObvnGame game(api);
    std::string error;
    auto verify=[&](bool ok) {
        if (as3rt_exception_pending()) error=as3rt_describe_error(as3rt_exception_take());
        if (!dl.exceptions.empty()) error=dl.exceptions.front().text;
        if (!api.loadErrors.empty()) error=api.loadErrors.front();
        if (!ok || !error.empty()) fprintf(log.file,"failed tick=%d %s\n",api.tickCount,error.c_str());
        return ok && error.empty();
    };
    const auto start=Clock::now();
    if (!verify(game.boot(error))) return 1;
    while (!game.ready() && api.tickCount<500) api.tick();
    game.showDiagnostics(false);
    if (!verify(game.ready() && game.startTraining(error))) return 1;
    auto prop=as3rt_get_prop;
    auto gc=prop(as3rt_class_get("net.play5d.game.obvn.ctrler.game_ctrler:GameCtrler"),"I");
    while (!as3rt_to_bool(prop(gc,"actionEnable")) && api.tickCount<1000) api.tick();
    auto data=prop(gc,"gameRunData");
    auto p1=prop(prop(data,"p1FighterGroup"),"currentFighter");
    auto original=prop(p1,"mc");
    auto cls=as3rt_class_atom_value(original),fighterCls=as3rt_class_atom_value(p1);
    fprintf(log.file,"mode=AS3_live actors=%d opponent=1 size=%dx%d frames=%d loaded=%.2f\n",
            actors,ren.width(),ren.height(),frames,ms(start));
    if (!verify(dl.node(original) && as3rt_has_method(gc,"addFighter"))) {
        fprintf(log.file,"root=%s class=%s addFighter=%d\n",as3rt_object_class_name(original).c_str(),
                as3rt_class_qname(cls).c_str(),int(as3rt_has_method(gc,"addFighter")));
        return 1;
    }
    std::vector<uint64_t> fighters,clips;
    std::set<std::string> ids;
    for (int i=0;i<actors;++i) {
        auto fighter=p1;
        if (i) {
            auto root=api.instantiateClass(cls,nullptr,0,&error);
            if (!verify(dl.node(root)!=nullptr)) return 1;
            fighter=as3rt_instance_new(fighterCls,{root});
            as3rt_set_prop(fighter,"data",prop(p1,"data"));
            as3rt_call_method(gc,"addFighter",{fighter,as3rt_int(1)});
            as3rt_set_prop(fighter,"x",as3rt_double(521+(i%10)*13));
            as3rt_set_prop(fighter,"y",prop(p1,"y"));
            as3rt_set_prop(fighter,"qi",as3rt_int(300));
        }
        auto mc=prop(prop(fighter,"mc"),"mc");
        if (!verify(dl.node(mc) && dl.node(mc)->stageAtom && !dl.node(mc)->frameScripts.empty())) {
            fprintf(log.file,"failed to attach actor %d\n",i);
            return 1;
        }
        ids.insert(as3rt_to_string(prop(fighter,"id")));
        fighters.push_back(fighter);
        clips.push_back(mc);
    }
    fprintf(log.file,"created=%zu unique=%zu nodes=%d ms=%.2f\n",fighters.size(),ids.size(),dl.nodeCount(),ms(start));
    if (ids.size()!=fighters.size()) return 1;
    const bool strict = std::getenv("BVN_STRESS_STRICT")!=nullptr;
    const bool barrier = strict || std::getenv("BVN_STRESS_GPU_SYNC");
    const bool offscreen = std::getenv("BVN_STRESS_OFFSCREEN")!=nullptr;
    if (offscreen && !ren.createOffscreen(ren.width(),ren.height())) return 1;
    auto begin=[&]{if (offscreen) ren.beginOffscreen(0,0,0); else ren.beginFrame(0,0,0);};
    auto end=[&]{if (offscreen) ren.endOffscreen(); else ren.endFrame(false);};
    // Keep loading and first resource creation visible, separately from the
    // timed fighting sequence. No attack is executed during preparation.
    auto cold=Clock::now();
    stage.prepareDocument(ren,true);
    if (!ren.waitForUploads()) {
        fprintf(log.file,"texture preparation timed out\n");
        return 1;
    }
    fprintf(log.file,"atlasPrepare=%.2f residentMiB=%.1f budgetMiB=%.1f\n",ms(cold),
            ren.residentTextureBytes()/1048576.,ren.textureBudget()/1048576.);
    cold=Clock::now();
    begin();
    auto coldCommands=stage.drawDocument(ren);
    end();
    if (!verify(coldCommands && ren.finishGpu())) return 1;
    fprintf(log.file,"adapter=%s\n",ren.adapterName().c_str());
    fprintf(log.file,"firstDraw=%.2f commands=%zu device=%s gpuSync=%d strict=%d\n",
            ms(cold),coldCommands,ren.softwareDevice()?"WARP":"hardware",int(barrier),int(strict));
    fprintf(log.file,"target=%s\n",offscreen ? "offscreen" : "swapchain");
    Times logic,submission,present,fence,draw,total;
    std::ofstream detail;
    if (std::getenv("BVN_STRESS_DETAIL")) {
        detail.open(log.dir/"quads.tsv");
        detail << "frame\tpack\tsymbol\twidth\theight\tx\ty\tx1\ty1\tx3\ty3\talpha\tblend\talphaOffset\tmatrix\traster\tmask\tuvWidth\tuvHeight\n";
    }
    // A mobile CPU can change clock speed during one ABBA run. Per-thread
    // cycles are an optional diagnostic. Wall time including the GPU fence
    // remains the only criterion for the frame budget.
    const bool measureCycles=std::getenv("BVN_STRESS_CYCLES")!=nullptr;
    const auto thread=GetCurrentThread();
    const bool withLifetime=std::getenv("BVN_STRESS_LIFETIME")!=nullptr;
    ObvnDisplayLifetime lifetime;
    std::vector<uint64_t> retained;
    uint64_t checked=0, suspended=0, sweeps=0, reclaimed=0, releasedPages=0;
    if (withLifetime) {
        retained=fighters;
        retained.insert(retained.end(),clips.begin(),clips.end());
    }
    log.csv << "frame,logic_ms,draw_ms,total_ms,attacking,commands,nodes,voices,batches,rasters,images,decode_ms,upload_ms,submit_ms,present_ms,fence_ms";
    log.csv << ",culled,occluded,sparse,fragments,atlas_reuse,saved_stage_area";
    if (measureCycles) log.csv << ",tick,logic_cycles";
    if (withLifetime) log.csv << ",lifetime_ms,clock_checks,suspended,sweeps,reclaimed,object_handles,array_handles,released_pages";
    log.csv << '\n';
    std::ofstream allocations;
    if (std::getenv("BVN_STRESS_ALLOCATIONS")) {
        allocations.open(log.dir/"allocations.tsv");
        if (!allocations) return 1;
        allocations << "frame\tclass\tinstances\twithSlots\tslotBytes\tdynamicFields\tnativeBindings\n";
    }
    int peak=0,bursts=0;
    bool full=false;
    size_t maxCmd=0;
    for (int i=0;i<frames;++i) {
        const int first=allocations.is_open() ? as3rt_live_object_count() : 0;
        ULONG64 before=0,after=0;
        if (measureCycles && !QueryThreadCycleTime(thread,&before)) return 2;
        auto frameStart=Clock::now();
        int phase=i%120;
        if (phase==5 || phase==8) game.key('U',phase==5);
        api.tick();
        double lifetimeMs=0;
        if (withLifetime) {
            const auto tickEnd=Clock::now();
            auto result=lifetime.afterTick(api,game,retained);
            if (result.ran) {
                ++sweeps;
                ren.releaseExpiredRasters();
            }
            reclaimed+=result.reclaimed;
            releasedPages+=result.releasedPages;
            checked+=result.checked;
            suspended+=result.suspended;
            lifetimeMs=ms(tickEnd);
        }
        double logicMs=ms(frameStart);
        if (measureCycles && (!QueryThreadCycleTime(thread,&after) || after<before)) return 2;
        if (!verify(true)) return 1;
        auto drawStart=Clock::now();
        begin();
        size_t commands=stage.drawDocument(ren);
        auto submitMs=ms(drawStart);
        end();
        auto presentMs=ms(drawStart)-submitMs;
        if (!commands || (barrier && !ren.finishGpu())) {
            fprintf(log.file,"render failed at %d\n",i);
            return 1;
        }
        double drawMs=ms(drawStart),frameMs=ms(frameStart);
        auto fenceMs=drawMs-presentMs-submitMs;
        // Sampling is opt-in and outside the timed frame. Keep the original
        // class name in the runtime even for unusual identifier spellings.
        if (allocations.is_open()) {
            for (auto& row:as3rt_sample_objects(first)) {
                for (char& c:row.className)
                    if (c=='\t' || c=='\r' || c=='\n') c=' ';
                allocations << i << '\t' << row.className << '\t' << row.instances << '\t'
                            << row.withSlots << '\t' << row.slotBytes << '\t' << row.dynamicFields
                            << '\t' << row.nativeBindings << '\n';
            }
        }
        if (detail.is_open()) {
            for (const auto& c:stage.lastCommands()) {
                detail << i << '\t' << c.gfxpackId << '\t' << c.charId << '\t' << c.texWidth << '\t' << c.texHeight
                       << '\t' << c.x0 << '\t' << c.y0 << '\t' << c.x1 << '\t' << c.y1 << '\t' << c.x3 << '\t' << c.y3
                       << '\t' << c.alpha*c.ma << '\t' << c.blendMode << '\t' << c.aa << '\t' << bool(c.colorMatrix)
                       << '\t' << bool(c.raster) << '\t' << !c.maskPath.empty() << '\t' << c.u1-c.u0 << '\t' << c.v1-c.v0 << '\n';
            }
        }
        submission.add(submitMs); present.add(presentMs); fence.add(fenceMs);
        int active=0;
        for (auto actor:clips) active+=dl.currentLabel(actor)=="招1";
        if (active==actors && !full) ++bursts;
        full=active==actors;
        peak=std::max(peak,active);
        maxCmd=std::max(maxCmd,commands);
        logic.add(logicMs); draw.add(drawMs); total.add(frameMs);
        log.csv << i << ',' << logicMs << ',' << drawMs << ',' << frameMs << ',' << active << ','
                << commands << ',' << dl.nodeCount() << ',' << api.audio.stats().active << ','
                << ren.stats.batches << ',' << ren.stats.rasters << ',' << ren.stats.images << ','
                << ren.stats.decode << ',' << ren.stats.upload << ',' << submitMs << ','
                << presentMs << ',' << fenceMs;
        log.csv << ',' << ren.stats.culled << ',' << ren.stats.occluded << ',' << ren.stats.sparse
                << ',' << ren.stats.fragments << ',' << ren.stats.atlasReuse << ',' << ren.stats.skippedArea;
        if (measureCycles) log.csv << ',' << api.tickCount << ',' << (after-before);
        if (withLifetime)
            log.csv << ',' << lifetimeMs << ',' << checked << ',' << suspended << ',' << sweeps
                    << ',' << reclaimed << ',' << as3rt_live_object_count() << ',' << as3rt_live_array_count() << ',' << releasedPages;
        log.csv << '\n';
        if (i%30==0 || i==5 || i==12) {
            fprintf(log.file,"frame=%d inMove=%d logic=%.2f draw=%.2f nodes=%d commands=%zu\n",
                    i,active,logicMs,drawMs,dl.nodeCount(),commands);
            log.csv.flush();
        }
    }
    if (!ren.finishGpu()) return 1;
    logic.summarize(log.file,"logic");
    submission.summarize(log.file,"submit");
    present.summarize(log.file,"present");
    fence.summarize(log.file,"fence");
    draw.summarize(log.file,"draw");
    total.summarize(log.file,"total");
    auto stats=api.audio.stats();
    fprintf(log.file,"peak=%d synchronizedBursts=%d peakCommands=%zu audio=%llu voices=%zu failures=%llu refused=%llu\n",
            peak,bursts,maxCmd,stats.played,stats.peakVoices,stats.failed,stats.refused);
    if (withLifetime)
        fprintf(log.file,"lifetime checks=%llu suspended=%llu sweeps=%llu reclaimed=%llu releasedPages=%llu\n",checked,suspended,sweeps,reclaimed,releasedPages);
    int expected=(frames+114)/120;
    auto pass=peak==actors && bursts>=expected && !stats.failed && !stats.refused &&
              stats.played>=uint64_t(actors) && log.csv.good();
    fprintf(log.file,"expectedBursts=%d functional=%s budget60=%s\n",expected,
            pass?"PASS":"FAIL",total.missed?"FAIL":"PASS");
    return !pass ? 1 : strict && total.missed ? 3 : 0;
}

namespace {
using Pose=std::vector<RenderCommand>;
using Motion=std::vector<Pose>;
struct Player {
    float x,y,scale,pan;
    int frame,style;
};
struct Cue { Clip clip; RtSoundEvent sound; };

// Preserve original SWF depth order, masks, UVs and filters. Only immutable
// geometry is reused. A pose is not a screenshot or an atlas of characters.
static void appendPose(Pose& queue,const Pose& pose,float x,float y,float sx,float sy) {
    const Movement m{sx,0,0,sy,x,y};
    for (const auto& src:pose) {
        auto& q=queue.emplace_back(src);
        q.x0=x+sx*q.x0; q.x1=x+sx*q.x1; q.x2=x+sx*q.x2; q.x3=x+sx*q.x3;
        q.y0=y+sy*q.y0; q.y1=y+sy*q.y1; q.y2=y+sy*q.y2; q.y3=y+sy*q.y3;
        if (q.hasScrollRect || q.masked) {
            q.srX=x+sx*(q.srX+(sx<0?q.srW:0));
            q.srY=y+sy*q.srY;
            q.srW*=std::abs(sx);
            q.srH*=sy;
        }
        if (!q.maskPath.empty()) q.maskToWorld=m.mul(q.maskToWorld);
    }
}
} // namespace

// Renderer and audio isolation run. The source action is driven once by
// the original AOT controller. For the full combat simulation see stressLive.
int stressEffects(SwfStage& stage,D3DRenderer& ren,int actors,int frames) {
    RunLog log("stress");
    if (!log.file || !log.csv) return 2;
    auto& api=stage.api();
    auto& dl=stage.display();
    auto started=Clock::now();
    const bool strict=std::getenv("BVN_STRESS_STRICT")!=nullptr;
    constexpr int cycle=90;
    constexpr int pulse=30;
    fprintf(log.file,"mode=SWF_render_audio actors=%d resolution=%dx%d frames=%d cycle=%d pulse=%d gpuSync=1 strict=%d\n",
            actors,ren.width(),ren.height(),frames,cycle,pulse,int(strict));
    fprintf(log.file,"adapter=%s\n",ren.adapterName().c_str());
    std::string error;
    ObvnGame game(api);
    auto check=[&](bool ok,const char* where) {
        if (as3rt_exception_pending()) error=as3rt_describe_error(as3rt_exception_take());
        if (!dl.exceptions.empty()) error=dl.exceptions.front().text;
        if (!api.loadErrors.empty()) error=api.loadErrors.front();
        if (!ok || !error.empty()) fprintf(log.file,"failed %s: %s\n",where,error.c_str());
        return ok && error.empty();
    };
    if (!check(game.boot(error),"boot")) return 1;
    while (!game.ready() && api.tickCount<500) api.tick();
    game.showDiagnostics(false);
    if (!check(game.ready() && game.startTraining(error),"training")) return 1;
    auto prop=as3rt_get_prop;
    auto gc=prop(as3rt_class_get("net.play5d.game.obvn.ctrler.game_ctrler:GameCtrler"),"I");
    while (!as3rt_to_bool(prop(gc,"actionEnable")) && api.tickCount<1000) api.tick();
    auto p1=prop(prop(prop(gc,"gameRunData"),"p1FighterGroup"),"currentFighter");
    auto root=prop(p1,"mc"),fight=prop(root,"mc");
    if (!check(dl.node(root) && dl.node(fight) && dl.node(fight)->stageAtom,"fighter")) return 1;
    const int movie=dl.node(fight)->movieId;
    std::map<std::string,GfxPack*> packs;
    int effects=0;
    for (const auto& m:dl.movies()) {
        if (!m.gfxpackId.empty()) packs[m.gfxpackId]=dl.graphicsPack(m.gfxpackId);
        if (m.gfxpackId=="effect") effects=m.id;
    }
    if (!check(effects && dl.movie(effects)->timeline,"effect library")) return 1;
    std::vector<Cue> cues;
    Motion action(cycle);
    std::set<int> poses;
    const auto previous=dl.soundEvent;
    dl.soundEvent=[&](const DlNode& n,const RtSoundEvent& event) {
        if (n.movieId==movie && !event.stop) {
            int id=event.id;
            if (!event.className.empty()) {
                const auto& symbols=dl.movie(movie)->timeline->classToSymbol;
                auto it=symbols.find(event.className);
                if (it!=symbols.end()) id=it->second;
            }
            if (auto clip=api.movieSound(movie,id)) cues.push_back({clip,event});
        }
        if (previous) previous(n,event);
    };
    for (int t=0;t<cycle;++t) {
        if (t==0 || t==3) game.key('U',!t);
        api.tick();
        auto* node=dl.node(root);
        if (!node) break;
        poses.insert(dl.currentFrame(fight));
        Pose commands;
        buildRenderCommands(dl,packs,commands,root);
        appendPose(action[t],commands,-float(node->x),-float(node->y),1,1);
    }
    dl.soundEvent=previous;
    if (!check(poses.size()>1 && !cues.empty(),"action or sound cues")) return 1;
    constexpr std::array names{"XG_bs","XG_cbs","XG_fire","XG_kanx"};
    std::array<Motion,names.size()> bursts;
    for (size_t i=0;i<names.size();++i) {
        auto* m=dl.movie(effects);
        auto symbol=m->timeline->classToSymbol.find(names[i]);
        if (!check(symbol!=m->timeline->classToSymbol.end(),names[i])) return 1;
        auto sprite=m->timeline->sprites.find(symbol->second);
        if (!check(sprite!=m->timeline->sprites.end(),names[i])) return 1;
        auto& tl=sprite->second;
        auto clip=dl.makeMovieClip(&tl,symbol->second,names[i],effects);
        for (int j=1;j<=tl.frameCount();++j) {
            dl.gotoAndStop(clip,j);
            auto& pose=bursts[i].emplace_back();
            buildRenderCommands(dl,packs,pose,clip);
            for (auto& cmd:pose) if (!cmd.blendMode) cmd.blendMode=Add;
        }
        fprintf(log.file,"%s frames=%zu\n",names[i],bursts[i].size());
    }
    api.audio.stopAll();
    api.audio.setMaster({});
    for (auto& cue:cues) {
        if (!check(cue.clip->frames()>0,"decode")) return 1;
        // Each player has an independent channel in the polyphony test.
        cue.sound.noMultiple=false;
    }
    if (!check(ren.createOffscreen(ren.width(),ren.height()),"offscreen")) return 1;
    const int cols=int(std::ceil(std::sqrt(double(actors)))),rows=(actors+cols-1)/cols;
    const float w=800.f/cols,h=600.f/rows,s=std::min(w/80.f,h/60.f);
    std::vector<Player> players;
    for (int i=0;i<actors;++i) {
        float x=(i%cols+.5f)*w;
        players.push_back({x,(i/cols+.88f)*h,s,x/400-1,0,i%int(bursts.size())});
    }
    fprintf(log.file,"preparation=%.3f distinctFighterFrames=%zu cues=%zu\n",ms(started),poses.size(),cues.size());
    Pose queue;
    queue.reserve(actors*10);
    int peakCommands=0,peakEffects=0,peakFighters=0,visibleBursts=0;
    auto render=[&](bool sound,int& bodies,int& flashes,double& prepareMs,bool bodyOnly=false) {
        auto begin=Clock::now();
        queue.clear();
        bodies=flashes=0;
        for (auto& p:players) {
            int age=p.frame%pulse,wave=p.frame/pulse;
            const auto& fx=bursts[(p.style+wave)%bursts.size()];
            auto& pose=action[p.frame];
            auto face=((p.style+wave)&1)?-1.f:1.f;
            float size=.58f*p.scale;
            if (!pose.empty()) ++bodies;
            appendPose(queue,pose,p.x-16*face*p.scale,p.y,size*face,size);
            size=.235f*p.scale;
            const auto& layer=fx[size_t(age)*fx.size()/pulse];
            if (!layer.empty()) ++flashes;
            if (!bodyOnly) appendPose(queue,layer,p.x+16*face*p.scale,p.y-21*p.scale,size*face,size);
            if (sound && !age) {
                auto& play=cues[(wave+p.style)%cues.size()];
                api.audio.play(play.clip,play.sound,AudioGain::from(.8f/actors,p.pan));
            }
            if (!bodyOnly) p.frame=(p.frame+1)%cycle;
        }
        if (sound) api.audio.advance(1000./60);
        prepareMs=ms(begin);
        ren.stats={};
        ren.beginOffscreen(.035f,.065f,.115f);
        drawRenderCommands(ren,"",queue);
        ren.endOffscreen();
        return ren.finishGpu();
    };
    int bodies=0,flashes=0;
    double setupMs=0;
    auto warm=Clock::now();
    double worstWarm=0;
    for (int i=0;i<cycle;++i) {
        auto begin=Clock::now();
        if (!render(false,bodies,flashes,setupMs)) return 1;
        worstWarm=std::max(worstWarm,ms(begin));
    }
    fprintf(log.file,"warmupFrames=%d elapsed=%.3f worstWarm=%.3f\n",cycle,ms(warm),worstWarm);
    // Outside the measurement window, verify actual GPU output in every
    // occupied tile, both with the source pose and after drawing the effect.
    for (auto& p:players) p.frame=6;
    std::vector<uint8_t> a,b;
    int rw=0,rh=0;
    if (!check(render(false,bodies,flashes,setupMs,true) && ren.readbackOffscreen(a,&rw,&rh) &&
               render(false,bodies,flashes,setupMs) && ren.readbackOffscreen(b) && a.size()==b.size() &&
               D3DRenderer::writePng((log.dir/"fighters.png").u8string(),a,rw,rh) &&
               D3DRenderer::writePng((log.dir/"burst.png").u8string(),b,rw,rh),"readback")) return 1;
    int visible=0,changed=0;
    for (int i=0;i<actors;++i) {
        int x=i%cols,y=i/cols,pixels=0,difference=0;
        for (int r=rh*y/rows;r<rh*(y+1)/rows;++r) {
            for (int c=rw*x/cols;c<rw*(x+1)/cols;++c) {
                int offset=(rw*r+c)*4;
                pixels+=std::abs(int(a[offset])-9)+std::abs(int(a[offset+1])-17)+std::abs(int(a[offset+2])-29)>24;
                difference+=std::abs(int(a[offset])-b[offset])+std::abs(int(a[offset+1])-b[offset+1])+
                            std::abs(int(a[offset+2])-b[offset+2])>24;
            }
        }
        visible+=pixels>=8;
        changed+=difference>=8;
    }
    fprintf(log.file,"checkedTiles=%d fightersVisible=%d changedByEffect=%d\n",actors,visible,changed);
    if (!check(visible==actors && changed==actors,"coverage")) return 1;
    for (auto& p:players) p.frame=0;
    const auto before=api.audio.stats();
    Times setup,draw,total;
    log.csv << "frame,pose_audio_ms,gpu_ms,total_ms,actors,effects,commands,batches,voices,uploads\n";
    bool counted=false;
    for (int i=0;i<frames;++i) {
        auto begin=Clock::now();
        if (!render(true,bodies,flashes,setupMs)) return 1;
        double elapsed=ms(begin);
        if (!(i%pulse)) counted=false;
        if (!counted && bodies==actors && flashes==actors) { counted=true; ++visibleBursts; }
        peakEffects=std::max(peakEffects,flashes);
        peakFighters=std::max(peakFighters,bodies);
        peakCommands=std::max(peakCommands,int(queue.size()));
        setup.add(setupMs);
        draw.add(elapsed-setupMs);
        total.add(elapsed);
        log.csv << i << ',' << setupMs << ',' << elapsed-setupMs << ',' << elapsed << ',' << bodies << ','
                << flashes << ',' << queue.size() << ',' << ren.stats.batches << ',' << api.audio.stats().active
                << ',' << ren.stats.images+ren.stats.rasters << '\n';
    }
    setup.summarize(log.file,"poseAudio");
    draw.summarize(log.file,"drawWithGpu");
    total.summarize(log.file,"total");
    auto stats=api.audio.stats();
    auto voices=stats.played-before.played;
    auto waves=(frames+pulse-1)/pulse;
    bool pass=peakEffects==actors && peakFighters==actors && visibleBursts>=std::max(1,frames/pulse) &&
              voices==uint64_t(actors)*waves && stats.audibleFrames>before.audibleFrames &&
              !stats.failed && !stats.refused && log.csv.good();
    fprintf(log.file,"peakFighters=%d peakEffects=%d peakCommands=%d synchronizedBursts=%d audio=%llu peakVoices=%zu refused=%llu failed=%llu\n",
            peakFighters,peakEffects,peakCommands,visibleBursts,voices,stats.peakVoices,stats.refused,stats.failed);
    fprintf(log.file,"functional=%s budget60=%s\n",pass?"PASS":"FAIL",total.missed?"FAIL":"PASS");
    return !pass ? 1 : strict && total.missed ? 3 : 0;
}
} // namespace bvn
