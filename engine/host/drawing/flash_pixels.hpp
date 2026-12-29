#pragma once
#include "display/display.hpp"

namespace bvn {
void installPixelMethods(uint64_t dataClass);
void attachBitmapSource(DlLeaf& leaf,const RtSwfTimeline& tl);
bool bindBitmapSymbol(DisplayList& dl,DisplayList::Surface& surface,int movieId,int symbolId);
std::shared_ptr<const Raster> symbolPixels(int movie,int symbol);
uint64_t invalidBitmap();
uint64_t bitmapAlias(uint64_t bitmap);
void filterReferences(const DlNode& node,std::vector<uint64_t>& edges);
std::shared_ptr<const Raster> bitmapSnapshot(DisplayList::Surface& surface);
std::shared_ptr<const Raster> isolatedBitmap(const DisplayList::Surface& surface, bool group);
bool groupBitmapDraw(DisplayList::Surface& surface, size_t first, int mode);
void compositeContainer(const DlNode& node, std::vector<DlLeaf>& leaves, size_t first,
                        int mode, double alpha, bool viewport=false);
void resolveBitmapDraw(DisplayList::Surface& surface);
void fillSurface(DisplayList::Surface& surface, uint32_t argb);
void applyLeafColor(DlLeaf& leaf, uint64_t colorTransform);
void setDisplayFilters(DlNode& node, uint64_t array);
void setTimelineFilters(DlNode& node, const RtFilterList& filters);
uint64_t getDisplayFilters(uint64_t self, int, uint64_t*);
void renderDisplayFilters(const DlNode& node, RtBounds bounds, const Movement& world, double alpha,
                          const RtBounds& clip, std::vector<DlLeaf>& leaves, size_t first,bool allowMatrix=true,bool viewport=false);
}
