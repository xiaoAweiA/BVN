#pragma once

#include "display.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

// Display coordinates in the AS3 API use integer twentieths of a pixel.
// Standalone Matrix arithmetic and the render graph keep their own precision.
namespace bvn::twips {

inline int32_t integer(double v) {
    constexpr auto low = std::numeric_limits<int32_t>::min();
    if (std::isnan(v)) return 0;
    if (v < low || v >= 2147483648.) return low;
    return static_cast<int32_t>(v);
}
// Color transforms use signed 16-bit storage after the same integer cast.
inline int32_t word(double value) {
    const int32_t low=integer(value)&0xffff;
    return low>=0x8000 ? low-0x10000 : low;
}
inline int32_t coordinate(double v) { return integer(v*20.); }
inline int32_t rounded(float v) { return integer(std::nearbyint(v)); }
inline int32_t sum(int32_t a, int32_t b) {
    return static_cast<int32_t>(static_cast<uint32_t>(a) + static_cast<uint32_t>(b));
}
struct Point { int32_t x = 0, y = 0; };

struct Matrix {
    float a = 1, b = 0, c = 0, d = 1;
    Point offset;

    Point apply(Point p) const {
        // Round the linear part to nearest-even BEFORE adding translation.
        // Translating a half-twip tie by an odd number exposes this order.
        // The diagonal fast path keeps the incoming whole twip intact
        // until multiplication. This also matters for the empty bounds.
        if (!b && !c)
            return {sum(rounded(float(double(a)*p.x)),offset.x),
                    sum(rounded(float(double(d)*p.y)),offset.y)};
        const double x=float(p.x), y=float(p.y);
        return {sum(rounded(float(a*x+c*y)),offset.x),sum(rounded(float(b*x+d*y)),offset.y)};
    }
    Matrix mul(const Matrix& n) const {
        return {float(double(a)*n.a+double(c)*n.b), float(double(b)*n.a+double(d)*n.b),
                float(double(a)*n.c+double(c)*n.d), float(double(b)*n.c+double(d)*n.d),
                apply(n.offset)};
    }
    float determinant() const { return float(double(a)*d-double(b)*c); }
    Matrix inverse() const {
        const float det = determinant();
        if (!det) return {};
        Matrix m{d/det,-b/det,-c/det,a/det,{}};
        m.offset = {rounded(-m.a*offset.x-m.c*offset.y), rounded(-m.b*offset.x-m.d*offset.y)};
        return m;
    }
};

inline Matrix local(const DlNode& n, bool scroll = true) {
    const auto k = n.localBasis();
    Matrix m{float(k.a),float(k.b),float(k.c),float(k.d),{coordinate(n.x),coordinate(n.y)}};
    if (scroll && n.scrollApplied) m.offset=m.apply({n.viewport.dx,n.viewport.dy});
    return m;
}

inline Matrix world(const DisplayList& dl, const DlNode* n) {
    Matrix m;
    for (; n; n=dl.node(n->parentAtom)) {
        // The content origin belongs to the viewport's local twip grid.
        // Move the descendant there before applying the camera scale. If the
        // two translations are scaled separately, both round at this boundary.
        if (n->scrollApplied) {
            m.offset.x=sum(m.offset.x,n->viewport.dx);
            m.offset.y=sum(m.offset.y,n->viewport.dy);
        }
        m=local(*n,false).mul(m);
    }
    return m;
}

} // namespace bvn::twips
