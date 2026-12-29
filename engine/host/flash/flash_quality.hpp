#pragma once
namespace bvn {
// Quality is local to one BitmapData.drawWithQuality traversal. It must
// never affect a subsequent stage draw, including after a failed capture.
struct BitmapQuality {
    inline static thread_local int grid=0;
    int previous;
    explicit BitmapQuality(int value) : previous(grid) { grid=value; }
    ~BitmapQuality() { grid=previous; }
};
}
