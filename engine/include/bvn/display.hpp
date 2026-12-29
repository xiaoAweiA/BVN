// 完整 DisplayList / MovieClip 运行时（P0 #3）：
//   - DisplayObject 字段：parent/root/stage/name/visible/alpha/transform(matrix)/x/y/rotation/scale/width/height/opaqueBackground
//   - DisplayObjectContainer：addChild/removeChild/addChildAt/removeChildAt/getChildAt/getChildByName/numChildren/contains/swapChildren/setChildIndex
//   - MovieClip：currentFrame/totalFrames/currentLabel/currentLabels/play/stop/gotoAndStop/gotoAndPlay/addFrameScript
//   - 逐帧 PlaceObject2/3 语义：保留(retain)/创建(create)/更新(update)/替换(replace)/删除(remove)，clipDepth/mask/blend/alpha/ct
//   - 独立子时间轴 + ENTER_FRAME / ADDED_TO_STAGE / REMOVED_FROM_STAGE / FRAME_CONSTRUCTED 事件顺序
//   - 事件监听 addEventListener/removeEventListener/dispatchEvent（Event 对象池）
//   - 通过 Stage 持有 display tree root；CPU 遍历生成 RenderLeaf 供 D3D11 渲染
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "bvn/swf_timeline.hpp"
#include "bvn/gfx.hpp"

namespace bvn {

class MovieClipRT;

// 事件对象
struct RtEvent {
    std::string type;
    uint64_t target = 0;       // 显示对象 atom / 句柄
    uint64_t currentTarget = 0;
    int keyCode = 0;
    double localX = 0, localY = 0;
    bool bubbles = false;
    bool stopPropagation = false;
    void* native = nullptr;
};

// 监听器（fnAtom 为 AS3 函数 atom；host 回调可选）
using RtListenerFn = std::function<void(RtEvent&)>;

struct RtListener {
    uint64_t id = 0;
    uint64_t fnAtom = 0;       // AS3 函数（0 表示仅 host 回调）
    RtListenerFn host;
    bool useCapture = false;
    bool removed = false;
};

struct RtDisplayBase {
    uint64_t id = 0;                 // 对象句柄（运行时对象 atom payload）
    std::string name;
    uint64_t parent = 0;
    uint64_t stage = 0;
    bool visible = true;
    double alpha = 1.0;
    double x = 0, y = 0;
    double rotation = 0;             // degrees
    double scaleX = 1, scaleY = 1;
    double regX = 0, regY = 0;
    bool mouseEnabled = true;
    bool hasOpaque = false;
    uint32_t opaqueColor = 0;
    int blendMode = 0;
    int maskId = 0;
    std::vector<RtListener> listeners;
    bool addedToStageFired = false;
};

// 显示列表容器节点
struct RtChildEntry {
    uint64_t obj = 0;
    int depth = 0;            // AS3 子索引 (0-based) = depth 顺序
    int swfDepth = 0;         // SWF depth (时间轴驱动时)
    int charId = 0;           // SWF character id（由时间轴用）
    int clipDepth = 0;
    std::string name;
    RtMatrix matrix;
    RtCxform ct;
    bool visible = true;
    bool fromTimeline = false;
};

// 显示对象类型
enum class RtObjKind { Sprite, MovieClip, Shape, TextField, Bitmap, SimpleButton, Stage, Other };

struct RtDisplayObject {
    RtDisplayBase base;
    RtObjKind kind = RtObjKind::Sprite;
    int charId = 0;           // SWF symbol id（图形资源）
    // 容器子对象（按 depth / child index 排序）
    std::vector<RtChildEntry> children;
    // MovieClip 时间轴状态
    int timelineSymbol = 0;
    const RtSpriteTimeline* timeline = nullptr;
    bool isMovieClip = false;
    bool playing = true;
    int currentFrame = 1;     // 1-based
    int swfFrameDepth = 0;
    std::map<int, uint64_t> frameScripts;     // frame(1-based) -> fnAtom
    // 动态显卡：命令列表（Graphics API 由外部填充）
    int graphicsOps = 0;
    // TextField
    std::string text;
};

} // namespace bvn
