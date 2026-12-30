// Path stencils are sampled on Flash's quarter-pixel grid. A texture
// stretched to the exact floating point bounds changes every sample as
// the tween widens, even if an edge is fixed in object space.
namespace {
struct StencilPoint { double x,y; };
struct StencilScan {
    static constexpr int64_t unit=4096;
    std::vector<std::vector<int>> rows;
    int budget=1<<21;

    bool part(StencilPoint a,StencilPoint c,StencilPoint b,bool straight) {
        if (a.y>b.y) std::swap(a,b);
        int top=int(std::round(a.y)),bottom=int(std::round(b.y));
        if (top==bottom) return true;
        if (top<0 || bottom>int(rows.size())) return false;
        if (straight) {
            if ((budget-=bottom-top)<0) return false;
            for (int y=top;y<bottom;++y) {
                double x=a.x+(b.x-a.x)*(y-top)/(bottom-top);
                rows[y].push_back(int(std::nearbyint(x)));
            }
            return true;
        }
        // Advance the two first differences at twice the largest
        // vertical control delta. Use the first crossing of each row.
        int mid=std::clamp(int(std::round(c.y)),top,bottom);
        int count=2*std::max(mid-top,bottom-mid);
        if ((budget-=count)<0) return false;
        auto velocity=[&](double v){return std::llround(2*unit*v/count);};
        auto accel=[&](double v){return std::llround(2*unit*v/count/count);};
        int64_t x=std::llround(a.x*unit),y=int64_t(top)*unit;
        int64_t vx=velocity(c.x-a.x),vy=velocity(mid-top);
        auto ax=accel(a.x-2*c.x+b.x),ay=accel(top-2*mid+bottom);
        int scan=top;
        for (int i=0;i<=count && scan<bottom;++i) {
            while (scan<bottom && y>=int64_t(scan)*unit) {
                rows[scan++].push_back(int(std::nearbyint(double(x)/unit)));
            }
            x+=vx; y+=vy; vx+=ax; vy+=ay;
        }
        while (scan<bottom) rows[scan++].push_back(int(std::nearbyint(b.x)));
        return true;
    }
    // Split at t=1/2 until the third difference is below one subpixel.
    // Both quadratic halves share an endpoint, including at a cusp.
    bool cubic(StencilPoint a,StencilPoint b,StencilPoint c,StencilPoint d,int depth=0) {
        if (--budget<0 || depth>10) return false;
        const double dx=d.x-3*c.x+3*b.x-a.x,dy=d.y-3*c.y+3*b.y-a.y;
        if (std::max(std::abs(dx),std::abs(dy))<=2)
            return segment(a,d,{(3*(b.x+c.x)-a.x-d.x)*.25,(3*(b.y+c.y)-a.y-d.y)*.25},true);
        auto half=[](StencilPoint p,StencilPoint q){return StencilPoint{(p.x+q.x)*.5,(p.y+q.y)*.5};};
        auto l=half(a,b),m=half(b,c),r=half(c,d);
        auto u=half(l,m),v=half(m,r),mid=half(u,v);
        return cubic(a,l,u,mid,depth+1) && cubic(mid,v,r,d,depth+1);
    }
    bool segment(StencilPoint a,StencilPoint b,StencilPoint c,bool curve) {
        auto valid=[](StencilPoint p) {
            return std::abs(p.x)<65536 && std::abs(p.y)<65536;
        };
        if (!valid(a) || !valid(b) || (curve && !valid(c))) return false;
        if (!curve || (c.y>=std::min(a.y,b.y) && c.y<=std::max(a.y,b.y)))
            return part(a,c,b,!curve);
        // Split at the vertical extremum, not at the parameter midpoint.
        double t=(a.y-c.y)/(a.y-2*c.y+b.y);
        auto at=[&](StencilPoint p,StencilPoint q) {
            return StencilPoint{p.x+t*(q.x-p.x),p.y+t*(q.y-p.y)};
        };
        auto snap=[](StencilPoint p){return StencilPoint{std::floor(p.x+.5),std::floor(p.y+.5)};};
        auto l=snap(at(a,c)),r=snap(at(c,b)),m=snap(at(l,r));
        return part(a,l,m,false) && part(m,r,b,false);
    }
};
static std::shared_ptr<const Raster> scanPath(const MaskSource& source,RtBounds& box,int grid=4,bool stencil=true) {
    const auto& shapes=source.node->graphics->shapes;
    const Primitive* path=nullptr;
    for (const auto& p:shapes) {
        if (!p.paint.filled) continue;
        if (path || (p.kind!=Primitive::Path && p.kind!=Primitive::Circle &&
                     p.kind!=Primitive::Ellipse && p.kind!=Primitive::Rect)) return {};
        path=&p;
    }
    if (!path || path->nonzero) return {};
    if (stencil) {
        // When rasterizing a stretched stencil, evaluate straight edges
        // at the same quarter-pixel row origins as the curved ones.
        if (path->kind==Primitive::Path && source.local.a<=1 && source.local.d<=1 &&
            !std::any_of(path->edges.begin(),path->edges.end(),
                         [](const Segment& e){return e.kind==Segment::Quad;})) return {};
    } else if (shapes.size()!=1 || path->paint.stroke || path->paint.bitmap ||
               !path->paint.gradient.empty() || path->paint.strokeFill) return {};
    RtBounds area{std::floor(box.xmin),std::floor(box.ymin),std::ceil(box.xmax),std::ceil(box.ymax),true};
    if (!(area.width()>=1 && area.width()<=2048 && area.height()>=1 && area.height()<=2048))
        return {};
    int w=int(area.width()),h=int(area.height());
    auto point=[&](D2D1_POINT_2F p) {
        float x,y;
        source.local.apply(p.x,p.y,x,y);
        return StencilPoint{std::floor((x-area.xmin)*grid+.5),std::floor((y-area.ymin)*grid+.5)};
    };
    StencilScan scan;
    scan.rows.resize(grid*h);
    StencilPoint pen{},start{};
    std::vector<Segment> boundary;
    if (path->kind==Primitive::Rect) {
        const auto b=path->bounds;
        boundary={{Segment::Move,{b.xmin,b.ymin}},{Segment::Line,{b.xmax,b.ymin}},
                  {Segment::Line,{b.xmax,b.ymax}},{Segment::Line,{b.xmin,b.ymax}}};
    } else if (path->kind==Primitive::Circle || path->kind==Primitive::Ellipse) {
        // Split each quadrant into two tangent-continuous quadratic arcs.
        auto e=path->ellipse();
        auto vertex=[&](float x,float y) {
            return D2D1::Point2F(e.point.x+x*e.radiusX,e.point.y+y*e.radiusY);
        };
        constexpr float c=.7071067812f,t=.4142135624f;
        boundary={{Segment::Move,vertex(1,0)},
            {Segment::Quad,vertex(c,c),vertex(1,t)},{Segment::Quad,vertex(0,1),vertex(t,1)},
            {Segment::Quad,vertex(-c,c),vertex(-t,1)},{Segment::Quad,vertex(-1,0),vertex(-1,t)},
            {Segment::Quad,vertex(-c,-c),vertex(-1,-t)},{Segment::Quad,vertex(0,-1),vertex(-t,-1)},
            {Segment::Quad,vertex(c,-c),vertex(t,-1)},{Segment::Quad,vertex(1,0),vertex(1,-t)}};
    }
    for (auto& edge:boundary.empty() ? path->edges : boundary) {
        auto end=point(edge.end);
        if (edge.kind==Segment::Cubic) {
            if (!scan.cubic(pen,point(edge.c1),point(edge.c2),end)) return {};
        } else if (edge.kind==Segment::Move) {
            if (!scan.segment(pen,start,{},false)) return {};
            start=end;
        } else if (!scan.segment(pen,end,point(edge.c1),edge.kind==Segment::Quad)) return {};
        pen=end;
    }
    if (!scan.segment(pen,start,{},false)) return {};
    auto result=std::make_shared<Raster>();
    result->width=w; result->height=h;
    result->rgba.resize(size_t(w)*h*4,255);
    if (stencil) result->coverage4x4.resize(size_t(w)*h);
    uint32_t ink=stencil ? 0xffffffff : path->paint.fill;
    std::vector<int> coverage(w);
    for (int y=0;y<h;++y) {
        std::fill(coverage.begin(),coverage.end(),0);
        for (int j=0;j<grid;++j) {
            auto& row=scan.rows[grid*y+j];
            if (row.size()&1) return {};
            std::sort(row.begin(),row.end());
            for (size_t k=0;k<row.size();k+=2) {
                int left=std::max(0,row[k]),right=std::min(grid*w,row[k+1]);
                if (stencil) {
                    for (int x=left;x<right;++x) {
                        ++coverage[x/4];
                        result->coverage4x4[size_t(y)*w+x/4]|=uint16_t(1u<<(4*j+x%4));
                    }
                } else if (right>left) {
                    const int first=left/grid,last=(right-1)/grid;
                    if (first==last) coverage[first]+=right-left;
                    else {
                        coverage[first]+=(first+1)*grid-left;
                        for (int x=first+1;x<last;++x) coverage[x]+=grid;
                        coverage[last]+=right-last*grid;
                    }
                }
            }
        }
        for (int x=0;x<w;++x) {
            auto p=result->rgba.data()+(size_t(y)*w+x)*4;
            p[0]=uint8_t(ink>>16); p[1]=uint8_t(ink>>8); p[2]=uint8_t(ink);
            p[3]=uint8_t(coverage[x]*(ink>>24)/(grid*grid));
        }
    }
    box=area;
    return result;
}
}
