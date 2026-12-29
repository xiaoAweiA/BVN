#pragma once
#include "bvn/swf_timeline.hpp"

namespace bvn {
// DefineMorphShape / DefineMorphShape2. Indices stay one-based, with zero
// denoting an unpainted edge. Correspondence is by edge, not by record:
// the EndEdges stream normally omits all the style changes.
struct RtMorph {
    struct Stop {
        uint8_t position[2]{};
        uint32_t argb[2]{};
    };
    struct Paint {
        unsigned type=0;
        uint32_t argb[2]{};
        unsigned bitmap=0, spread=0, interpolation=0;
        RtMatrix matrix[2];
        std::vector<Stop> stops;
        float focus[2]{};
    };
    struct Stroke {
        Paint paint;
        float width[2]{}, miter=3;
        unsigned startCap=0, endCap=0, join=0;
        bool noClose=false, noScaleX=false, noScaleY=false, pixelHint=false;
    };
    struct Point { int x=0,y=0; }; // exact twips until interpolation
    struct Segment {
        Point from,control,to;
        bool curve=false;
    };
    struct Edge {
        Segment shape[2];
        unsigned left=0,right=0,line=0;
        bool move=false;
    };
    int id=0;
    RtBounds bounds[2], edgeBounds[2];
    std::vector<Paint> fills;
    std::vector<Stroke> strokes;
    std::vector<Edge> edges;
    RtBounds box(int ratio,bool includeStroke=true) const;
};
std::shared_ptr<const RtMorph> readMorph(const uint8_t* payload,size_t length,bool extended);
}
