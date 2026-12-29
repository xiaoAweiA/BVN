#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace bvn {

// ---- 与官方 GameConfig（3.4 / 3.7 公共值）对齐的常量 -------------------------
namespace cfg {

constexpr double G = 12.0;
constexpr double G_ADD = 1.2;
constexpr double G_ON_FLOOR = 4.0;

constexpr int FPS_GAME = 60;
constexpr int FPS_ANIMATE = 30;

constexpr double JUMP_DAMPING = 0.5;
constexpr int JUMP_DELAY_FRAME = 2;
constexpr int JUMP_DELAY_FRAME_AIR = 1;

constexpr int HURT_GAP_FRAME = 4;
constexpr int HURT_JUMP_FRAME = 15;
constexpr int HURT_FRAME_OFFSET = 3;
constexpr double HURT_DAMPING_X = 0.1;
constexpr double HURT_DAMPING_Y = 0.5;
constexpr double HURT_Y_ADD = 6.0;
constexpr double HURT_Y_ADD_INAIR = 3.0;

constexpr double HURT_FLY_DAMPING_X = 0.0;
constexpr double HURT_FLY_DAMPING_Y = 0.5;
constexpr double HIT_FLOOR_DAMPING_X = 2.0;
constexpr int HIT_DOWN_FRAME = 15;
constexpr int HIT_DOWN_BY_HITY = 5;

constexpr int DEFENSE_GAP_FRAME = 4;
constexpr double DEFENSE_LOSE_HP_RATE = 0.05;
constexpr double DEFENSE_DAMPING_X = 1.0;

constexpr int FIGHTER_HP_MAX = 1000;
constexpr int QI_ADD_HIT_MAX = 15;
constexpr int QI_ADD_HURT_MAX = 20;

constexpr int X_SIDE_OFFSET = 10;
constexpr double NO_TOUCH_BAN_ON_VECY = 5.0;
constexpr double HURT_DOWN_JUMP_DAMPING = 1.0;

// 一帧内先做逻辑（60Hz），每 2 个逻辑帧推进一次动画（30Hz）。
// speedPlus = 30/60 = 0.5，沿用原版 GameConfig.SPEED_PLUS。
constexpr double SPEED_PLUS = static_cast<double>(FPS_ANIMATE) / FPS_GAME;

} // namespace cfg

// ---- 基础几何 ---------------------------------------------------------------

struct Vec2 {
    double x = 0.0;
    double y = 0.0;
};

struct Rect {
    double x = 0.0, y = 0.0, w = 0.0, h = 0.0;
    double right() const { return x + w; }
    double bottom() const { return y + h; }
    bool empty() const { return w <= 0.0 || h <= 0.0; }
};

inline bool intersect(const Rect& a, const Rect& b, Rect* out = nullptr) {
    double x = std::max(a.x, b.x);
    double y = std::max(a.y, b.y);
    double r = std::min(a.right(), b.right());
    double bot = std::min(a.bottom(), b.bottom());
    if (r <= x || bot <= y) {
        if (out) *out = Rect{};
        return false;
    }
    if (out) *out = Rect{x, y, r - x, bot - y};
    return true;
}

// 与 KyoUtils.num_wake 相同：把速度朝 0 削掉 k，减过头夹到 0。
inline double weaken(double n, double k) {
    if (n > 0) {
        n -= k;
        if (n < 0) n = 0;
    } else if (n < 0) {
        n += k;
        if (n > 0) n = 0;
    }
    return n;
}

// 与 RectUtils.apply 相同：把角色局部矩形按朝向翻到世界坐标。
// 局部矩形 x 轴以角色原点为参考，朝右时直接平移，朝左时镜像水平位置。
inline Rect toWorldRect(const Rect& local, int direct, double x, double y) {
    Rect r;
    r.x = local.x * direct + x;
    if (direct < 0) r.x -= local.w;
    r.y = local.y + y;
    r.w = local.w;
    r.h = local.h;
    return r;
}

// AS3 的 int() 向 0 截断。
inline int toInt(double v) { return static_cast<int>(v); }

} // namespace bvn
