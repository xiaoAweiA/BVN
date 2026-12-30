#pragma once
#include <cmath>

namespace bvn {
struct DlNode;
// Perspective projection restricted to the local Z=0 plane. Intersecting
// the same plane for mouse events is the inverse of this homography.
struct PlaneProjection {
    double a=1,b=0,c=0,d=1,tx=0,ty=0;
    double p=0,q=0,w=1;
    PlaneProjection compose(const PlaneProjection& local) const {
        const auto& m=local;
        return {a*m.a+c*m.b+tx*m.p, b*m.a+d*m.b+ty*m.p,
                a*m.c+c*m.d+tx*m.q, b*m.c+d*m.d+ty*m.q,
                a*m.tx+c*m.ty+tx*m.w, b*m.tx+d*m.ty+ty*m.w,
                p*m.a+q*m.b+w*m.p, p*m.c+q*m.d+w*m.q, p*m.tx+q*m.ty+w*m.w};
    }
    bool inverse(PlaneProjection& out) const {
        const double det=a*(d*w-ty*q)-c*(b*w-ty*p)+tx*(b*q-d*p);
        if (!std::isfinite(det) || std::abs(det)<1e-16) return false;
        out={(d*w-ty*q)/det,(ty*p-b*w)/det,(tx*q-c*w)/det,(a*w-tx*p)/det,
             (c*ty-tx*d)/det,(tx*b-a*ty)/det,(b*q-d*p)/det,(p*c-a*q)/det,
             (a*d-c*b)/det};
        return true;
    }
    double depth(double x,double y) const { return p*x+q*y+w; }
    bool project(double& x,double& y) const {
        double z=depth(x,y);
        if (!std::isfinite(z) || std::abs(z)<1e-10) return false;
        const auto xx=(a*x+c*y+tx)/z;
        y=(b*x+d*y+ty)/z;
        x=xx;
        return std::isfinite(x) && std::isfinite(y);
    }
    bool unproject(double& x,double& y) const {
        const double ax=a-p*x, bx=c-q*x, ay=b-p*y, by=d-q*y;
        const double det=ax*by-ay*bx;
        if (std::abs(det)<1e-12) return false;
        const double dx=x*w-tx, dy=y*w-ty;
        x=(dx*by-dy*bx)/det;
        y=(dy*ax-dx*ay)/det;
        return std::isfinite(x) && std::isfinite(y);
    }
};
// Include the origin node if supplied. An ordinary 2D path returns false.
bool flashProjection(const DlNode& node,PlaneProjection& result,double z=0,
                     const DlNode* origin=nullptr,bool renderPlane=false);
} // namespace bvn
