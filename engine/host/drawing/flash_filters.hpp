#pragma once
#include "bvn/swf_timeline.hpp"
#include <cstdint>

namespace bvn {
struct Raster;
struct FilterMargins {
    int left=0, top=0, right=0, bottom=0;
    void append(FilterMargins other);
};
void installFilterAccessors(uint64_t cls, RtFilter::Type type);
bool refreshDisplacement(RtFilter& filter);
bool readFilter(uint64_t object, RtFilter& filter);
uint64_t writeFilter(const RtFilter& filter);
uint64_t cloneFilter(uint64_t object, int argc, uint64_t* argv);
const char* filterClassName(RtFilter::Type type);
const char* filterShortName(RtFilter::Type type);
FilterMargins filterMargins(const RtFilter& filter);
FilterMargins bitmapFilterMargins(const RtFilter& filter);
void boundedFilterRegion(FilterMargins pad,int sw,int sh,int& x,int& y,int& w,int& h,int& dx,int& dy);
void filterPixels(Raster& raster, const RtFilter& filter, int scale=1);
// A resolved, premultiplied intermediate from the resampler. Returns straight RGBA.
void blurPremultiplied(Raster& raster,const RtFilter& filter,int scale=1);
void convolveRegion(Raster& dest,const Raster& src,int sx,int sy,const RtFilter& filter);
FilterMargins displacementMargins(const RtFilter& filter);
void displacementBounds(const RtFilter& f,int sw,int sh,int& x,int& y,int& w,int& h,int& dx,int& dy);
void displaceRegion(Raster& dest,const Raster& src,int sx,int sy,const RtFilter& filter);
uint64_t generateFilterRect(uint64_t self, int argc, uint64_t* argv);
}
