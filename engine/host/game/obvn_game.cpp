#include "obvn_game.hpp"
#include "render/image_read_ahead.hpp"
#include "io/local_asset_path.hpp"
#include <algorithm>
#include "events/stage_keyboard.hpp"
#include "mods/mod_assets.hpp"
#include "bvn/json.hpp"
#include "bvn/swf_reader.hpp"
#include <fstream>
#include <iterator>

namespace bvn {

bool ObvnGame::boot(std::string& error) {
    if (!modProfile().error.empty()) {error=modProfile().error; return false;}
    // The SWF reserves the rightmost 200 pixels for tester controls. The game
    // sprite itself has its original 800 x 600 scrollRect.
    api_.setStage(api_.display().initStage(1000, 600));
    api_.installGlobalClasses(as3rt_get_global_object());
    document_ = api_.loadDocument("reference/swf_output_344/extracted/swf_output/FighterTester.swf",
                                  "data/aot/FighterTester.json", error);
    return api_.display().node(document_) != nullptr && bindSettings(error);
}

bool ObvnGame::bootDesktop(std::string& error) try {
    auto meta=parseJson(readTextFile("document.json"));
    auto id=meta.str("entry");
    if (meta.str("schema")!="bvn-document/1" || meta.str("document")!="content/launch.swf" ||
        id.size()!=28 || id.compare(0,4,"doc_") || id.find_first_not_of("0123456789abcdef",4)!=std::string::npos) {
        error="Invalid application package";
        return false;
    }
    std::ifstream file("content/launch.swf",std::ios::binary);
    std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(file),{}};
    SwfModuleInfo info;
    if (bytes.empty() || !parseSwfModule(bytes.data(),bytes.size(),info)) {
        error="Cannot parse launch.swf";
        return false;
    }
    desktop_=true;
    api_.applicationRoots={"content/"};
    // Read the same mounted URL bytes early. Only the original Loader
    // consumes them, schedules completion and constructs display objects.
    if (api_.backgroundLoads && !std::getenv("BVN_SYNC_IMAGES") && meta.has("files")) {
        std::vector<ImageReadAhead::Request> images;
        for (const auto& item:meta.at("files").object) {
            const auto& url=item.first;
            auto dot=url.find_last_of('.');
            if (dot==std::string::npos || url.size()-dot>5) continue;
            auto ext=url.substr(dot);
            for (auto& c:ext) if ('A'<=c && c<='Z') c=char(c+'a'-'A');
            if (ext!=".png" && ext!=".jpg" && ext!=".jpeg" && ext!=".gif") continue;
            if (desktopAssetPath(url)!=url) continue;
            images.push_back({url,"content/"+url});
            if (images.size()>=8192) break;
        }
        if (!images.empty()) api_.imageReadAhead=std::make_shared<ImageReadAhead>(
            std::move(images),32u<<20,"data/gfxpack/portraits.bvi");
    }
    api_.display().setAirRuntime(meta.str("airRuntime"));
    api_.setStage(api_.display().initStage(info.stageWidth,info.stageHeight));
    api_.installGlobalClasses(as3rt_get_global_object());
    if (info.frameRate>0) as3rt_set_prop(api_.stage(),"frameRate",as3rt_double(info.frameRate));
    if (!settingsPath_.empty() && !api_.mountUserFile("bvnsave.sav",settingsPath_,error)) return false;
    document_=api_.loadSwfBytes(bytes,0,"launch.swf",&error,"data/aot/"+id+".json");
    if (!error.empty() || !api_.display().node(document_)) return false;
    api_.display().addChild(api_.stage(),document_);
    api_.display().finishFrameScripts();
    return true;
} catch (const std::exception& e) {
    error=e.what();
    return false;
}

bool ObvnGame::atMenu() const {
    auto current=scene();
    return as3rt_tag_of(current)==7 && as3rt_object_class_name(current)==
        (desktop_?"net.play5d.game.bvn.state:MenuState":"net.play5d.game.obvn.stage:MenuStage");
}

bool ObvnGame::ready() const {
    if (desktop_) return document_ && api_.display().node(document_);
    // initBackHandler creates this panel only after MainGame finishes loading.
    return api_.display().node(as3rt_get_prop(document_, "_testUI")) != nullptr;
}

void ObvnGame::showDiagnostics(bool enable) {
    if (desktop_) return;
    // FighterTester installs its FPS, scene count and mode labels directly on
    // the stage. In-game captions are children of the document and stay visible.
    auto stage = api_.display().node(api_.stage());
    if (!stage) return;
    for (auto child : stage->children) {
        if (as3rt_object_class_name(child) == "net.play5d.kyo.display:BitmapText")
            as3rt_set_prop(child, "visible", as3rt_boolv(enable));
    }
}

uint64_t ObvnGame::scene() const {
    auto main = as3rt_class_get(desktop_?"net.play5d.game.bvn:MainGame":"net.play5d.game.obvn:MainGame");
    if (as3rt_tag_of(main)!=10) return 0;
    auto controller = as3rt_get_prop(main, desktop_?"stageCtrl":"stageCtrler");
    return as3rt_tag_of(controller) == 7 ? as3rt_get_prop(controller, "_curStage") : 0;
}

void ObvnGame::key(int code, bool down) {
    key(StageKey::fromMessage(code,down,0,false,false,false,false,false));
}

void ObvnGame::key(const StageKey& event) {
    auto code=event.code;
    bool down=event.down;
    if (code==113 && modProfile().archive && catalogStatus().count) { // F2
        if (down) sortCatalog();
        return;
    }
    if ((code==35 || code==36) && modProfile().archive) {
        auto status=catalogStatus();
        if (status.count) {
            if (down) turnCatalog(int(code==36 ? 1 : status.count)-int(status.page));
            return;
        }
    }
    if ((code==33 || code==34) && modProfile().paged() && catalogStatus().count) {
        if (down) turnCatalog(code==33 ? -1 : 1);
        return;
    }
    event.dispatch(api_);
}

void StageKey::dispatch(FlashApi& api_) const {
    const auto& event=*this;
    // A focused control handles the key first. Detached objects must not
    // keep receiving a former scene's input through the Stage.focus field.
    auto& list=api_.display();
    auto stage=api_.stage();
    auto focus=as3rt_get_own_prop(stage,"focus");
    auto* node=list.node(focus);
    auto target=node && node->stageAtom==stage ? focus : stage;
    DlEvent ev;
    ev.target=ev.currentTarget=target;
    ev.type=down ? "keyDown" : "keyUp";
    ev.keyCode=code;
    ev.charCode=event.character();
    ev.keyLocation=event.location;
    ev.keyModifiers=(event.ctrl ? 1 : 0) | (event.shift ? 2 : 0) | (event.alt ? 4 : 0);
    ev.bubbles=true;
    list.dispatchEvent(target,ev);
}

static bool checkCall(std::string& error) {
    if (!as3rt_exception_pending()) return true;
    error = as3rt_describe_error(as3rt_exception_take());
    return false;
}

bool ObvnGame::openMenu(std::string& error) {
    auto game = as3rt_get_prop(document_, "_mainGame");
    if (!ready() || !as3rt_has_method(game, "goMenu")) {
        error = "MainGame.goMenu is unavailable";
        return false;
    }
    // Let ConfigVO update FPS_GAME, SPEED_PLUS and effects together. MainGame
    // still owns the 30 Hz menu and will switch rates when entering a battle.
    auto data = as3rt_class_get("net.play5d.game.obvn.data:GameData");
    auto config = as3rt_get_prop(as3rt_get_prop(data, "I"), "config");
    if (!as3rt_has_method(config, "applyConfig")) {
        error = "GameData.config.applyConfig is unavailable";
        return false;
    }
    if (battleFps_ == 30 || (!settingsLoaded() && as3rt_to_string(as3rt_get_prop(config, "quality")) == "low")) {
        as3rt_set_prop(config, "quality", as3rt_make_string(battleFps_ == 30 ? "low" : "medium"));
        as3rt_call_method(config, "applyConfig", {});
        if (!checkCall(error)) return false;
    }
    as3rt_call_method(game, "goMenu", {});
    return checkCall(error);
}

bool ObvnGame::startTraining(std::string& error, const TrainingSetup& setup) {
    auto* panel = api_.display().node(as3rt_get_prop(document_, "_testUI"));
    uint64_t button = 0;
    if (panel) for (auto c : panel->children) {
        auto* child = api_.display().node(c);
        if (!child) continue;
        std::string text = child->text;
        for (auto cc : child->children) {
            if (auto* node = api_.display().node(cc)) text += node->text;
        }
        if (text.find("开始测试") != std::string::npos) { button = c; break; }
    }
    if (!button) {
        error = "FighterTester start button missing";
        return false;
    }
    // Ask the live AS3 configuration so renamed and added IDs are accepted
    // without maintaining a second roster in the executable.
    auto known = [&](const char* model, const char* getter, const std::string& id, const char* kind) {
        auto type = as3rt_class_get(std::string("net.play5d.game.obvn.model:") + model);
        auto instance = as3rt_get_prop(type, "I");
        auto entry = as3rt_call_method(instance, getter, {as3rt_make_string(id)});
        if (!checkCall(error)) return false;
        if (as3rt_tag_of(entry) == 7 && as3rt_to_string(as3rt_get_prop(entry, "id")) == id) return true;
        error = std::string("找不到") + kind + " ID " + id + "，请检查原版 assets/config 配置及大小写。";
        return false;
    };
    if (!known("FighterModel", "getFighter", setup.p1, "主战") ||
        !known("FighterModel", "getFighter", setup.p2, "主战") ||
        !known("AssisterModel", "getAssister", setup.assist1, "援助") ||
        !known("AssisterModel", "getAssister", setup.assist2, "援助") ||
        !known("MapModel", "getMap", setup.map, "地图")) return false;
    error.clear();
    const char* fields[][2] = {
        {"_p1InputId", setup.p1.c_str()}, {"_p2InputId", setup.p2.c_str()},
        {"_p1FzInputId", setup.assist1.c_str()}, {"_p2FzInputId", setup.assist2.c_str()},
        {"_mapInputId", setup.map.c_str()}, {"_fpsInput", battleFps_ == 30 ? "30" : "60"}, {"_autoReceiveHp", "0"}
    };
    for (auto& field : fields) {
        auto entry = as3rt_get_prop(document_, field[0]);
        if (as3rt_tag_of(entry) != 7) {
            error = std::string("FighterTester missing ") + field[0];
            return false;
        }
        as3rt_set_prop(entry, "text", as3rt_make_string(field[1]));
    }
    // Keep the AS3 click handler in charge of mode, selections and LoadingStage.
    api_.dispatch(button, "click", 0, true);
    return checkCall(error);
}

} // namespace bvn
