// Windows player for the compiled AS3 game and its imported asset library.
#include <windows.h>
#include <d3d11.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include <cmath>
#include "render/d3d11_renderer.h"
#include "app/swf_stage.hpp"
#include "app/stress.hpp"
#include "game/obvn_game.hpp"
#include "game/obvn_lifetime.hpp"
#include "mods/mod_assets.hpp"
#include "render/portrait_uploads.hpp"
#include "mods/mod_launcher.hpp"
#include "events/stage_keyboard.hpp"
#include "game/archive_panel.hpp"
#include <filesystem>
#include "bvn/as3rt.hpp"
#include "bvn/swf_reader.hpp"
#include <fstream>

using namespace bvn;

static D3DRenderer g_ren;
static HWND g_hwnd = nullptr;
static int g_winW = 1280, g_winH = 960;

struct KeyState {
    bool down[256] = {};
    bool pressed[256] = {};
};
static KeyState g_keys;
static StageKeyboard g_keyboard;
static bool g_useStageKeyboard=false;
static bool g_pendingResize = false;
static void beginInputFrame() { memset(g_keys.pressed, 0, sizeof(g_keys.pressed)); }
static bool keyPressed(int vk) { return g_keys.pressed[vk]; }
static bool keyDown(int vk) { return g_keys.down[vk]; }

// Queue events so AS3 dispatch never occurs recursively inside a Win32 call.
// Use the renderer's letterbox transform, including after a live resize.
struct MouseInput {
    PointerAction kind;
    double x=0, y=0;
    int wheel=0;
    unsigned modifiers=0;
};
static std::vector<MouseInput> g_pointer;
static bool g_playing=false, g_hand=false, g_tracking=false;
static void queuePointer(HWND h,UINT msg,WPARAM w,LPARAM l) {
    POINT p{static_cast<short>(LOWORD(l)),static_cast<short>(HIWORD(l))};
    if (msg==WM_MOUSEWHEEL) ScreenToClient(h,&p);
    const double scale=std::min(g_winW/double(g_ren.canvasWidth),g_winH/600.);
    if (scale<=0) return;
    double x=(p.x-(g_winW-g_ren.canvasWidth*scale)*.5)/scale;
    double y=(p.y-(g_winH-600*scale)*.5)/scale;
    MouseInput input{PointerAction::Move,x,y};
    input.modifiers=((w&MK_CONTROL)?1u:0u) | ((w&MK_SHIFT)?2u:0u) | (GetKeyState(VK_MENU)<0?4u:0u);
    if (msg==WM_MOUSEMOVE && !g_tracking) {
        TRACKMOUSEEVENT track{sizeof(track),TME_LEAVE,h,0};
        g_tracking=TrackMouseEvent(&track)!=FALSE;
    }
    if (x<0 || x>=g_ren.canvasWidth || y<0 || y>=600) {
        g_pointer.push_back({PointerAction::Leave});
        if (msg==WM_LBUTTONUP) g_pointer.push_back({PointerAction::Cancel});
        return;
    }
    if (msg==WM_LBUTTONDOWN) input.kind=PointerAction::Down;
    if (msg==WM_LBUTTONUP) input.kind=PointerAction::Up;
    if (msg==WM_MOUSEWHEEL) {
        input.kind=PointerAction::Wheel;
        input.wheel=GET_WHEEL_DELTA_WPARAM(w)*3/WHEEL_DELTA;
    }
    if (input.kind==PointerAction::Move && !g_pointer.empty() && g_pointer.back().kind==input.kind)
        g_pointer.back()=input;
    else g_pointer.push_back(input);
}

LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_CLOSE: PostQuitMessage(0); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    case WM_KILLFOCUS:
        g_keys = {};
        g_keyboard.loseFocus();
        if (g_playing) { g_pointer.clear(); g_pointer.push_back({PointerAction::Cancel}); }
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(l)==HTCLIENT && g_hand) { SetCursor(LoadCursorW(nullptr,MAKEINTRESOURCEW(32649))); return TRUE; }
        break;
    case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_MOUSEWHEEL:
        if (g_playing) {
            if (msg==WM_LBUTTONDOWN && IsWindowVisible(h)) { SetFocus(h); SetCapture(h); }
            queuePointer(h,msg,w,l);
            if (msg==WM_LBUTTONUP && GetCapture()==h) ReleaseCapture();
            return 0;
        }
        break;
    case WM_MOUSELEAVE:
        g_tracking=false;
        if (g_playing) g_pointer.push_back({PointerAction::Leave});
        return 0;
    case WM_SYSKEYDOWN:
    case WM_KEYDOWN: {
        int vk = (int)w;
        if (vk >= 0 && vk < 256) {
            if (!g_keys.down[vk]) g_keys.pressed[vk] = true;
            g_keys.down[vk] = true;
            if (g_useStageKeyboard) g_keyboard.push(StageKey::fromMessage(vk,true,
                (l>>16)&255,(l&(1<<24))!=0,keyDown(VK_SHIFT),keyDown(VK_CONTROL),
                keyDown(VK_MENU),(GetKeyState(VK_CAPITAL)&1)!=0));
        }
        return msg==WM_SYSKEYDOWN ? DefWindowProcW(h,msg,w,l) : 0;
    }
    case WM_SYSKEYUP:
    case WM_KEYUP: {
        int vk = (int)w;
        if (vk >= 0 && vk < 256) g_keys.down[vk] = false;
        if (g_useStageKeyboard) g_keyboard.push(StageKey::fromMessage(vk,false,
            (l>>16)&255,(l&(1<<24))!=0,keyDown(VK_SHIFT),keyDown(VK_CONTROL),
            keyDown(VK_MENU),(GetKeyState(VK_CAPITAL)&1)!=0));
        return msg==WM_SYSKEYUP ? DefWindowProcW(h,msg,w,l) : 0;
    }
    case WM_SIZE: {
        int nw = LOWORD(l), nh = HIWORD(l);
        if (nw > 0 && nh > 0) {
            g_winW = nw;
            g_winH = nh;
            g_pendingResize = true;
        }
        return 0;
    }
    }
    return DefWindowProcW(h, msg, w, l);
}

// AS3 Loader URLs and pack metadata are relative to the game directory.
// Resolve it from the binary even when a shortcut supplies a different cwd.
static bool setGameDirectory() {
    namespace fs = std::filesystem;
    wchar_t path[32768];
    DWORD length = GetModuleFileNameW(nullptr, path, _countof(path));
    if (!length || length >= _countof(path)) return false;
    auto dir = fs::path(path).parent_path();
    std::error_code ec;
    // Release lives in the project root, debug builds in engine/build/<config>.
    for (int depth = 0; depth <= 3; ++depth) {
        if (fs::is_directory(dir / L"data", ec) && fs::is_directory(dir / L"reference", ec)) {
            fs::current_path(dir, ec);
            return !ec;
        }
        if (dir == dir.root_path()) break;
        dir = dir.parent_path();
    }
    return false;
}

static int hostError(const std::string& message) {
    fprintf(stderr, "[BVN] %s\n", message.c_str());
    if (!std::getenv("BVN_HOST_AUTO") && !std::getenv("BVN_HOST_FRAMES") && !std::getenv("BVN_HOST_SECONDS")) {
        std::wstring wide(message.size(), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, message.data(), (int)message.size(), wide.data(), (int)wide.size());
        MessageBoxW(g_hwnd, wide.c_str(), L"BVN", MB_OK | MB_ICONERROR);
    }
    return 1;
}

static SwfStage g_stage;

// A deterministic input trace for the real desktop path. It goes through
// the same client-to-stage conversion, key state and event queue as WndProc.
// It never moves the OS pointer, changes focus, or sends input to other apps.
static void runOptionsTrace(int frame) {
    auto pointer=[&](double x,double y,bool click) {
        const double scale=std::min(g_winW/double(g_ren.canvasWidth),g_winH/600.);
        const int px=int(std::lround((g_winW-g_ren.canvasWidth*scale)*.5+x*scale));
        const int py=int(std::lround((g_winH-600*scale)*.5+y*scale));
        const auto pos=MAKELPARAM(px,py);
        queuePointer(g_hwnd,WM_MOUSEMOVE,0,pos);
        if (click) {
            queuePointer(g_hwnd,WM_LBUTTONDOWN,MK_LBUTTON,pos);
            queuePointer(g_hwnd,WM_LBUTTONUP,0,pos);
        }
    };
    if (frame==61) pointer(400,300,true);
    if (frame==120 || frame==124) {
        if (modProfile().archive) pointer(146,323,frame==124);
        else pointer(390,275,frame==124);
    }
    if (frame==200) pointer(165,modProfile().archive ? 218 : 186,false);
    if (frame==215) {
        if (modProfile().archive) pointer(682,218,true);
        else pointer(465,151,true);
    }
    if (frame==229) pointer(171,modProfile().archive ? 118 : 12,true);
    auto keys=[&](int start,const char* seq) {
        for (int i=0;seq[i];++i) {
            const int dt=frame-start-i*12;
            if (dt==0 || dt==2) WndProc(g_hwnd,dt ? WM_KEYUP : WM_KEYDOWN,seq[i],0);
        }
    };
    keys(265,"JQERTYFGHBNSSJ");
    keys(465,"SSSSSSASASJ");
}

static int runObvn(bool training, const bvn::TrainingSetup& setup, bool desktop) {
    auto& stage = g_stage;
    auto& api = stage.api();
    const bool silent = std::getenv("BVN_HOST_AUTO") || std::getenv("BVN_MUTE");
    api.player.enabled = !desktop;
    api.backgroundLoads = true;
    if (!api.audio.startDevice(silent))
        fprintf(stderr,"[audio] device unavailable, using frame clock\n");
    bvn::ObvnDisplayLifetime lifetime;
    ObvnGame game(api, 60);
    // Windows exposes narrow environment values in the active code page.
    // The file API expects UTF-8, including paths supplied by debug tools.
    if (const auto* profile=_wgetenv(L"BVN_SETTINGS_PATH"); profile && *profile)
        game.settingsPath(std::filesystem::path(profile).u8string());
    else if (desktop && !std::getenv("BVN_HOST_AUTO")) game.settingsPath("data/user/bvnsave.sav");
    else if (!std::getenv("BVN_HOST_AUTO")) {
        const auto& mod=bvn::modProfile();
        game.settingsPath(mod ? "data/user/mods/"+mod.settingsId+"/settings.json" : "data/user/settings.json");
    }
    std::string error;
    using Clock = std::chrono::steady_clock;
    api.clockMs = [epoch = Clock::now()] {
        return std::chrono::duration<double, std::milli>(Clock::now() - epoch).count();
    };
    const auto& assets=bvn::modProfile();
    bvn::panel::ArchivePanel catalog(g_ren,training || desktop);
    bool compiling=false;
    bvn::PortraitUploads portraits;
    if (!desktop) portraits.load(assets,api,training ? &setup : nullptr);
    const wchar_t* title=training ? L"BVN · 训练场" : L"BVN";
    std::wstring titleText(title);
    size_t displayedPage=0;
    unsigned displayedOrder=0;
    bool displayedAssists=false;
    SetWindowTextW(g_hwnd, title);
    if (desktop) {
        if (!game.bootDesktop(error))
            return hostError("无法启动独立 SWF 应用，请检查编译后的目录。\n" + error);
    } else if (!game.boot(error)) {
        return hostError("无法加载 AS3 游戏，请检查 data 和 reference 目录。\n" + error);
    }
    auto start = Clock::now(), next = start;
    auto extraPaint=Clock::time_point::max();
    // Wake for input or the next deadline. Keep an absolute clock so a late
    // wakeup does not permanently shift subsequent frames.
    std::unique_ptr<void, decltype(&CloseHandle)> timer(
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                               TIMER_MODIFY_STATE | SYNCHRONIZE), &CloseHandle);
    const char* limit = std::getenv("BVN_HOST_SECONDS");
    const auto* capture = _wgetenv(L"BVN_HOST_CAPTURE_DIR");
    const char* trace = std::getenv("BVN_HOST_AUTO");
    const bool autoMode = trace != nullptr;
    const bool optionsTrace = autoMode && !training && !strcmp(trace,"options");
    const bool menuTrace = autoMode && !training && !strcmp(trace,"menu");
    const bool sortTrace = autoMode && !training && !strcmp(trace,"sort");
    const bool archiveTrace = sortTrace || (autoMode && !training && !strcmp(trace,"archive"));
    const char* frameLimit = std::getenv("BVN_HOST_FRAMES");
    const bool profile = std::getenv("BVN_HOST_PROFILE") != nullptr;
    bool showFps = false;
    auto sampleStart = start, lastPresent = start;
    double intervals[60] = {};
    double logicMs = 0, drawMs = 0, presentMs = 0, worstMs = 0;
    int samples = 0;
    // Keep the AS3 and presentation clocks separate in the diagnostics.
    double menuIntervals[120]{};
    int paints=0;
    auto lastMenuPaint=start;
    auto noteMenuPaint=[&](Clock::time_point time) {
        if (!profile && !showFps) return;
        if (paints<120)
            menuIntervals[paints++]=std::chrono::duration<double,std::milli>(time-lastMenuPaint).count();
        lastMenuPaint=time;
    };
    g_useStageKeyboard=true;
    int frames = 0;
    bool started = false;
    int documentTitle=-1;
    std::string previous;
    for (;;) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return 0;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        auto now = Clock::now();
        if (limit && std::chrono::duration<double>(now - start).count() >= atof(limit)) break;
        if (frameLimit && frames >= atoi(frameLimit)) break;
        if (now < next) {
            // Menus can move at 60 Hz even if the movie requests 30 fps.
            // Do not resample input, advance AS3 or delay its next tick.
            if (now>=extraPaint) {
                extraPaint=Clock::time_point::max();
                if (catalog.front() && !g_pendingResize && next-now>std::chrono::milliseconds(4)) {
                    g_ren.beginFrame(0,0,0);
                    catalog.interpolate(g_ren,api.clockMs());
                    g_ren.endFrame(false);
                    noteMenuPaint(Clock::now());
                    continue;
                }
            }
            auto wake=std::min(next,extraPaint);
            if (!api.timers.empty()) {
                // Between visual frames AIR services timers without another
                // input sample or timeline advance. Never spin on a zero
                // delay or replay a burst of overdue callbacks after a stall.
                constexpr auto idle=FlashApi::TimerPulse::Idle;
                double delay=api.nextTimerDelayMs(idle);
                if (delay<=0.) {
                    api.pumpTimers(idle);
                    now=Clock::now();
                    if (now>=next) continue;
                    delay=api.nextTimerDelayMs(idle);
                }
                delay=std::max(1.,delay);
                if (delay<std::chrono::duration<double,std::milli>(wake-now).count())
                    wake=now+std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double,std::milli>(delay));
            }
            LARGE_INTEGER due;
            due.QuadPart = -std::max<LONGLONG>(1, std::chrono::duration_cast<std::chrono::nanoseconds>(wake - now).count() / 100);
            HANDLE h = timer.get();
            if (h && SetWaitableTimer(h, &due, 0, nullptr, nullptr, FALSE))
                MsgWaitForMultipleObjects(1, &h, FALSE, INFINITE, QS_ALLINPUT);
            else
                MsgWaitForMultipleObjects(0, nullptr, FALSE, 1, QS_ALLINPUT);
            continue;
        }
        double fps = api.frameRate();
        auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / fps));
        // Do not burst through missed inputs after a long SWF load or a window drag.
        if (now - next > period * 2) next = now;
        next += period;
        if (keyPressed(VK_F3)) {
            showFps = !showFps;
            game.showDiagnostics(showFps);
            if (!showFps) SetWindowTextW(g_hwnd, titleText.c_str());
            sampleStart = lastPresent = lastMenuPaint = now;
            paints=0;
            samples = 0;
            logicMs = drawMs = presentMs = worstMs = 0;
        }
        if (optionsTrace) runOptionsTrace(frames);
        g_keyboard.dispatch([&](const StageKey& key){ game.key(key); });
        beginInputFrame();
        if (started && !g_pointer.empty()) {
            std::vector<MouseInput> pending;
            pending.swap(g_pointer);
            for (const auto& event:pending)
                if (desktop || !catalog.pointer(game,event.kind,event.x,event.y,event.wheel))
                    stage.display().pointer(event.kind,event.x,event.y,event.wheel,event.modifiers);
            if (bool hand=catalog.hand() || stage.display().handCursor(); hand!=g_hand) {
                g_hand=hand;
                SetCursor(LoadCursorW(nullptr,MAKEINTRESOURCEW(hand ? 32649 : 32512)));
            }
        }
        if (autoMode && desktop) {
            // Exercise the unmodified desktop menu via Stage keyboard events.
            // The application owns selection, loading and scene transitions.
            if (!strcmp(trace,"air-panel") && g_ren.canvasWidth>800) {
                struct Click { int tick,x,y; };
                static constexpr Click clicks[]={{199,1010,510},{241,920,160}};
                for (auto event:clicks) if (event.tick==frames) {
                    const double sc=std::min(g_winW/double(g_ren.canvasWidth),g_winH/600.);
                    auto pos=MAKELPARAM(int((g_winW-g_ren.canvasWidth*sc)*.5+event.x*sc),
                                        int((g_winH-600*sc)*.5+event.y*sc));
                    queuePointer(g_hwnd,WM_MOUSEMOVE,0,pos);
                    queuePointer(g_hwnd,WM_LBUTTONDOWN,MK_LBUTTON,pos);
                    queuePointer(g_hwnd,WM_LBUTTONUP,0,pos);
                }
            }
            if (!strcmp(trace,"desktop")) {
                auto doc=game.document();
                if (documentTitle<0 && stage.display().numChildren(doc) &&
                    as3rt_object_class_name(stage.display().getChildAt(doc,0))=="stg_title")
                    documentTitle=frames;
                if (documentTitle>=0) {
                    const int age=frames-documentTitle;
                    struct Key { int tick,key,length; };
                    static constexpr Key events[]={
                        {48,'J',3},{109,'S',3},{126,'S',3},{143,'S',3},{160,'S',3},{182,'J',3},
                        {240,'J',3},{310,'J',3},{352,'J',3},{394,'J',3},{454,'D',5},{502,'J',5},
                        {903,'D',43},{952,'J',8},{984,'J',3},{1038,'U',3},{1128,'I',3},{1218,'O',3}
                    };
                    for (auto event:events) if (age==event.tick || age==event.tick+event.length)
                        game.key(event.key,age==event.tick);
                }
            }
        } else if (autoMode && training) {
            // Profile actual frame handlers and effects using the original key map.
            struct Input { int tick, key; };
            static constexpr Input script[] = {
                {320,'K'}, {410,'L'}, {480,'U'}, {600,'O'}, {730,'I'}, {1040,'J'}
            };
            for (auto input : script) {
                if (frames == input.tick || frames == input.tick + 3)
                    game.key(input.key, frames == input.tick);
            }
        } else if (menuTrace) {
            // Let both title illustrations run, then visit each main entry.
            // Never activate an external link or write user preferences.
            if (frames==245 || frames==247) game.key('J',frames==245);
            if (frames>=307 && frames<=457 && (frames-307)%30==0)
                catalog.pointer(game,PointerAction::Move,155,173+65*((frames-307)/30),0);
        } else if (archiveTrace) {
            auto click=[&](double x,double y) {
                for (auto event:{PointerAction::Move,PointerAction::Down,PointerAction::Up})
                    catalog.pointer(game,event,x,y,0);
            };
            if (frames==61 || frames==63) game.key('J',frames==61);
            if (frames==154) click(146,380);
            if (sortTrace) {
                if (frames==198 || frames==200) game.key(VK_F2,frames==198);
                if (frames==231 || frames==256) click(467,39);
            }
            if (frames==220) catalog.pointer(game,PointerAction::Wheel,0,0,-3);
            if (frames==245) click(26,285);
            if (frames==267) click(79,112);
            if (frames==323) click(521,112);
            if (frames==379) click(79,112);
            if (frames==435) click(550,112);
            if (frames==490) click(771,282);
            if (frames==530) catalog.pointer(game,PointerAction::Wheel,400,230,3);
            if (frames==557) click(65,101);
            if (frames==581) click(626,513);
        } else if (autoMode && !optionsTrace) {
            // Keyboard-only smoke run. AS3 selects the four default fighters
            // and assistants, then moves left twice from Random to Forest.
            struct Input { int tick, key; };
            static constexpr Input script[] = {
                {61,'J'}, {120,'S'}, {134,'S'}, {148,'S'}, {177,'J'},
                {256,'J'}, {312,'J'}, {368,'J'}, {424,'J'}, {480,'A'}, {496,'A'}, {512,'J'}
            };
            for (auto input : script) {
                if (frames == input.tick || frames == input.tick + 2)
                    game.key(input.key, frames == input.tick);
            }
        }
        // An input listener can request an immediate paint before the
        // clock advances. Coalesce multiple requests from this input batch.
        if (stage.display().takeRedrawRequest() && started && !g_pendingResize) {
            g_ren.beginFrame(0,0,0);
            if (!catalog.draw(g_ren,game,stage.display(),api.clockMs())) stage.drawDocument(g_ren);
            g_ren.endFrame(false);
        }
        api.tick();
        if (api.exitRequested) return api.exitCode;
        if (lifetime.afterTick(api, game).ran) g_ren.releaseExpiredRasters();
        if (started && assets.paged() && !training) {
            const auto info=game.catalogStatus();
            if (info.page!=displayedPage || info.assists!=displayedAssists || info.order!=displayedOrder) {
                displayedPage=info.page;
                displayedOrder=info.order;
                displayedAssists=info.assists;
                titleText=title;
                if (info.count) {
                    portraits.request(g_ren,stage.display(),info.assists,info.page-1,info.order);
                    titleText=info.assists ? L"BVN · 选择援助" : L"BVN · 选择人物";
                    titleText+=L"   "+std::to_wstring(info.page)+L" / "+std::to_wstring(info.count)+
                        L"    |    PgUp / PgDn 翻页    |    共 "+std::to_wstring(info.total)+L" 项";
                }
                SetWindowTextW(g_hwnd,titleText.c_str());
            }
        }
        auto logicEnd = Clock::now();
        if (!started && game.ready()) {
            if (!desktop && api.imageReadAhead) api.imageReadAhead->stop();
            if (!training && !desktop) portraits.request(g_ren,stage.display());
            game.showDiagnostics(showFps);
            started = desktop || (training ? game.startTraining(error, setup) : game.openMenu(error));
            g_playing=started && !autoMode;
            if (!started) break;
            printf("[as3] ready at tick %d\n", api.tickCount);
        }
        if (started) ++frames;
        if (!api.display().exceptions.empty() || !api.loadErrors.empty() || as3rt_exception_pending()) {
            if (as3rt_exception_pending()) error = as3rt_describe_error(as3rt_exception_take());
            else if (!api.display().exceptions.empty()) error = api.display().exceptions.front().text;
            else error = api.loadErrors.front();
            fprintf(stderr, "[as3] error at tick %d\n", api.tickCount);
            break;
        }
        if (g_pendingResize) {
            g_pendingResize = false;
            g_ren.resize(g_winW, g_winH);
        }
        g_ren.beginFrame(0, 0, 0);
        stage.display().takeRedrawRequest(); // this paint covers the timer callbacks
        auto count = catalog.draw(g_ren,game,stage.display(),api.clockMs()) ? size_t(0) : stage.drawDocument(g_ren);
        if (archivePreparing()!=compiling) {
            compiling=!compiling;
            SetWindowTextW(g_hwnd,compiling ? L"BVN · 首次编译人物与贴图，请稍候…" : titleText.c_str());
        }
        if (started && (frames == 1 || frames % 30 == 0)) {
            auto scene = game.scene();
            auto name = as3rt_tag_of(scene) == 7 ? as3rt_object_class_name(scene) : "?";
            if (name != previous || capture) {
                printf("[as3] frame=%d scene=%s fps=%g commands=%zu nodes=%d\n",
                       frames, name.c_str(), fps, count, stage.display().nodeCount());
                previous = name;
            }
            if (capture && *capture && frames <= 840) {
                auto file = (std::filesystem::path(capture) /
                             ("frame_" + std::to_string(frames) + ".png")).u8string();
                if (!g_ren.saveBackbufferPng(file)) fprintf(stderr, "[as3] cannot save %s\n", file.c_str());
            }
        }
        auto drawEnd = Clock::now();
        // The AS3 clock already paces this loop. A second wait for vblank can
        // force it to half refresh when a frame misses a display interval.
        g_ren.endFrame(false);
        // The first menu image can arrive well after the last loader tick.
        // Give it one full display interval, even after a slow startup.
        if (frames==1) next=Clock::now()+period;
        extraPaint=(catalog.front() && fps<=30.1) ? next-period/2 : Clock::time_point::max();
        if (profile || showFps) {
            auto end = Clock::now();
            using Ms = std::chrono::duration<double, std::milli>;
            if (catalog.front()) noteMenuPaint(end);
            else { paints=0; lastMenuPaint=end; }
            intervals[samples] = Ms(end - lastPresent).count();
            lastPresent = end;
            logicMs += Ms(logicEnd - now).count();
            drawMs += Ms(drawEnd - logicEnd).count();
            presentMs += Ms(end - drawEnd).count();
            worstMs = std::max(worstMs, Ms(end - now).count());
            if (++samples == 60 || frames == 1 || (!profile && samples >= fps)) {
                double actual = samples * 1000.0 / Ms(end - sampleStart).count();
                std::sort(intervals, intervals + samples);
                double p95 = intervals[(samples * 95 + 99) / 100 - 1];
                double menuRate=0,menuP95=0;
                if (paints>=samples && catalog.front()) {
                    double total=0;
                    for (int i=0;i<paints;i++) total+=menuIntervals[i];
                    std::sort(menuIntervals,menuIntervals+paints);
                    menuRate=paints*1000./std::max(.001,total);
                    menuP95=menuIntervals[(paints*95+99)/100-1];
                    if (profile) printf("[menu] frame=%d presents=%d rate=%.2f interval_p95=%.2f ms\n",
                                        frames,paints,menuRate,menuP95);
                }
                paints=0;
                if (profile) {
                    printf("[perf] frame=%d target=%.1f actual=%.2f logic=%.2f draw=%.2f present=%.2f max=%.2f interval_p95=%.2f ms\n",
                           frames, fps, actual, logicMs / samples, drawMs / samples, presentMs / samples, worstMs, p95);
                    fflush(stdout);
                }
                if (showFps) {
                    wchar_t text[160];
                    if (menuRate>0)
                        swprintf_s(text,L"%ls  |  UI %.1f FPS  |  P95 %.1f ms  |  AS3 %.1f / %.0f Hz",
                                   titleText.c_str(),menuRate,menuP95,actual,fps);
                    else swprintf_s(text, L"%ls  |  %.1f / %.0f FPS  |  AS3 %.1f ms  |  P95 %.1f ms",
                               titleText.c_str(), actual, fps, logicMs / samples, p95);
                    SetWindowTextW(g_hwnd, text);
                }
                samples = 0;
                logicMs = drawMs = presentMs = worstMs = 0;
                sampleStart = end;
            }
        }
    }
    const auto stats = api.audio.stats();
    printf("[audio] device=%d silent=%d decoded=%llu failed=%llu played=%llu finished=%llu active=%zu peakVoices=%zu audibleFrames=%llu underruns=%llu refused=%llu pcmKB=%zu\n",
           int(api.audio.hasDevice()),int(silent),stats.decoded,stats.failed,stats.played,stats.finished,
           stats.active,stats.peakVoices,stats.audibleFrames,stats.underruns,stats.refused,stats.pcmBytes/1024);
    printf("[callbacks] navigation=%llu script=%llu exceptions=%zu\n",
           api.display().navigationErrorCount,api.display().scriptErrorCount,api.display().exceptions.size());
    printf("[as3] ticks=%d frames=%d missing=%zu exceptions=%zu loadErrors=%zu\n",
           api.tickCount, frames, api.missingApi.size(), api.display().exceptions.size(), api.loadErrors.size());
    if (!error.empty()) return hostError("AS3 运行出错。\n" + error);
    return (started && api.display().exceptions.empty() && api.loadErrors.empty()) ? 0 : 1;
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, LPWSTR, int show) {
    SetProcessDPIAware();
    if (std::getenv("BVN_HOST_CONSOLE")) {
        AllocConsole();
        FILE* fp = nullptr;
        freopen_s(&fp, "CONOUT$", "w", stdout);
        freopen_s(&fp, "CONOUT$", "w", stderr);
    }

    namespace fs=std::filesystem;
    // Keep folder paths and fighter IDs in Unicode all the way to the XML.
    std::vector<std::string> args;
    for (int i=0;i<__argc;++i) args.push_back(fs::path(__wargv[i]).u8string());
    // A converted desktop game carries its own manifest beside the player.
    // Explicit command-line options still take precedence.
    if (args.size()==1) {
        wchar_t module[32768];
        const DWORD n=GetModuleFileNameW(nullptr,module,_countof(module));
        if (n && n<_countof(module)) {
            auto folder=fs::path(module).parent_path();
            std::error_code ec;
            if (fs::is_regular_file(folder/L"document.json",ec)) {
                args.emplace_back("--document");
                args.emplace_back(folder.u8string());
            }
        }
    }
    std::vector<fs::path> importSources;
    bool singleDrop=false;
    if (args.size()>1 && (args[1]=="--assets" || args[1].rfind("-",0)!=0)) {
        const int index=args[1]=="--assets"?2:1;
        if (args.size()<=index) return hostError("请提供 assets 目录。");
        std::error_code ec;
        auto end=size_t(index);
        while (end<args.size() && args[end].rfind("-",0)!=0) {
            importSources.push_back(fs::absolute(fs::u8path(args[end]),ec));
            if (ec) return hostError("无法定位指定的 assets 目录。");
            ++end;
        }
        if (importSources.empty()) return hostError("请提供一个或多个资源目录。");
        singleDrop=importSources.size()==1 && fs::is_regular_file(importSources.front(),ec);
        args.erase(args.begin()+1,args.begin()+end);
    }
    const bool desktop=args.size()>1 && args[1]=="--document";
    if (desktop) {
        if (args.size()!=3 || !importSources.empty())
            return hostError("用法 BVN.exe --document 已编译的应用目录");
        std::error_code ec;
        auto dir=fs::absolute(fs::u8path(args[2]),ec);
        if (ec || !fs::is_regular_file(dir/"document.json",ec) ||
            !fs::is_regular_file(dir/"content"/"launch.swf",ec) ||
            !fs::is_regular_file(dir/"data"/"aot"/"embedded"/"registry.json",ec))
            return hostError("请选择由 bvncc document 生成的应用目录。");
        fs::current_path(dir,ec);
        if (ec) return hostError("无法进入应用目录。");
        // Keep a caller's mod selection out of an independent application.
        _putenv_s("BVN_MOD_PROFILE","");
    } else if (!setGameDirectory())
        return hostError("找不到游戏资源。请将 BVN.exe 与 data、reference 文件夹放在同一目录中。");
    const auto count=args.size();
    const std::string mode=count>1 ? args[1] : "";
    bool training=mode=="--training";
    const bool stress=mode=="--stress-live" || mode=="--stress";
    if (training && count>2 && count!=4 && count!=6 && count!=7)
        return hostError("用法 BVN.exe --training 主战1 主战2 [援助1 援助2 [地图]]");
    if (stress && count>4) return 2;
    if (!desktop && !training && !stress && count>1)
        return hostError("双击进入游戏。将人物 SWF 拖入可试打，同时拖入多个资源目录可合并人物库。");
    std::string singleProfile;
    if (!importSources.empty()) {
        auto error=bvn::importModAssets(importSources, show!=SW_HIDE && !std::getenv("BVN_HOST_AUTO"),singleProfile);
        if (!error.empty()) return hostError(error);
    }
    if (!singleProfile.empty()) {
        _putenv_s("BVN_MOD_PROFILE",singleProfile.c_str());
        if (singleDrop && count==1) training=true;
    } else if (!desktop && !stress && !std::getenv("BVN_MOD_PROFILE")) {
        // Prefer the integrated library. A broken installed profile should
        // report its actual missing folder instead of silently changing games.
        if (fs::is_regular_file("data/mod_cache/library.txt")) _putenv_s("BVN_MOD_PROFILE","library");
        else if (fs::is_regular_file("data/mod_cache/active.txt")) _putenv_s("BVN_MOD_PROFILE","active");
    }
    const auto& mod=bvn::modProfile();
    if (!mod.error.empty()) return hostError(mod.error);
    bvn::TrainingSetup setup=mod ? mod.training : bvn::TrainingSetup{};
    if (training && count>2) {
        setup.p1=args[2]; setup.p2=args[3];
        if (count>=6) { setup.assist1=args[4]; setup.assist2=args[5]; }
        if (count==7) setup.map=args[6];
    }

    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.lpszClassName = L"BvnNativeHost";
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassW(&wc);

    // Some AIR testers present two independent SWFs side by side. Use the
    // panel's actual authored width without enlarging the game scrollRect.
    if (desktop) {
        std::error_code ec;
        const auto panel=fs::path("content/assets/tester.swf");
        const auto bytes=fs::file_size(panel,ec);
        if (!ec && bytes && bytes<=64u<<20 && fs::is_directory("content/fightertest",ec)) {
            std::ifstream file(panel,std::ios::binary);
            std::vector<uint8_t> data(static_cast<size_t>(bytes));
            SwfModuleInfo info;
            if (file.read(reinterpret_cast<char*>(data.data()),bytes) &&
                parseSwfModule(data.data(),data.size(),info) && info.stageHeight==600 &&
                info.stageWidth>=100 && info.stageWidth<=600) {
                g_ren.canvasWidth+=float(info.stageWidth);
                g_winW=int(g_ren.canvasWidth);
                g_winH=600;
            }
        }
    }
    RECT rc = {0, 0, g_winW, g_winH};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    g_hwnd = CreateWindowW(L"BvnNativeHost", L"BVN", WS_OVERLAPPEDWINDOW,
                           CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
                           nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_hwnd) return hostError("无法创建游戏窗口。");
    ShowWindow(g_hwnd, show);
    UpdateWindow(g_hwnd);

    if (!g_ren.init(g_hwnd, g_winW, g_winH)) return hostError("无法初始化 Direct3D 11，请检查显卡驱动。");

    as3rt_startup();
    if (stress) {
        int actors=count>2 ? atoi(args[2].c_str()) : 100;
        int frames=count>3 ? atoi(args[3].c_str()) : 240;
        if (actors<1 || actors>256 || frames<6 || frames>36000) return 2;
        int result=mode=="--stress-live" ? bvn::stressLive(g_stage,g_ren,actors,frames)
                                        : bvn::stressEffects(g_stage,g_ren,actors,frames);
        g_ren.shutdown();
        return result;
    }
    const int result=runObvn(training,setup,desktop);
    g_ren.shutdown();
    return result;
}
