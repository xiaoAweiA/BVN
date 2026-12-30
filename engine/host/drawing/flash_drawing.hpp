#pragma once
#include "display/display.hpp"

namespace bvn {
void installDrawingClasses(uint64_t global);
void initMorph(DlNode& node,std::shared_ptr<const RtMorph> morph);
void initTextField(DlNode& node, const RtSwfTimeline* movie = nullptr, const RtText* def = nullptr);
RtBounds textBounds(const DlNode& node);
RtBounds graphicsBounds(const DlNode& node,bool includeStroke=true,bool script=false);
void graphicsReferences(const DlNode& node,std::vector<uint64_t>& out);
// Local display-object coordinates. Transparent paints still participate in hit testing.
bool graphicsContains(const DlNode& node, double x, double y);
bool graphicsPathMask(const DlNode& node);
bool renderText(const DlNode& node, DlLeaf& leaf);
bool renderGraphics(const DlNode& node, DlLeaf& leaf);
// A single unrotated rectangle only needs a clip. Other fills additionally
// provide a cached alpha texture independent of the source paint's opacity.
struct MaskSource {
    const DlNode* node;
    Movement local;
};
std::shared_ptr<const WindowStencil> timelineStencil(const DisplayList& dl,const DlNode& owner,
    const std::vector<MaskSource>& parts,const RtBounds& area,bool scissor=false,
    const Movement* snapshot=nullptr);
bool graphicsMask(const MaskSource* sources,size_t count,bool axisAligned,RtBounds& bounds,
                  std::shared_ptr<const Raster>& raster);
}
