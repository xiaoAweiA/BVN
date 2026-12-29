// Gradient noise for BitmapData.perlinNoise. The lattice convention follows
// the SVG 1.1 feTurbulence reference. AIR differs in how it handles channel
// selection, offsets, integer quantization and premultiplied output.
struct NoiseField {
    struct Gradient { double x,y; };
    Gradient grid[4][256];
    uint8_t permutation[256];
    explicit NoiseField(int32_t seed) {
        PixelNoise rng(seed);
        for (auto& layer:grid) for (auto& g:layer) {
            double x=int(rng.next()&511)-256;
            double y=int(rng.next()&511)-256;
            auto length=std::sqrt(x*x+y*y);
            g=length ? Gradient{x/length,y/length} : Gradient{};
        }
        for (unsigned i=0;i<256;++i) permutation[i]=uint8_t(i);
        for (int i=255;i>0;--i) std::swap(permutation[i],permutation[rng.next()&255]);
    }
    struct Index {
        unsigned lo,hi;
        double t,weight;
    };
    struct Axis {
        double frequency,extent;
        Axis(double base,int pixels,bool stitch) {
            frequency=base && std::isfinite(base) ? std::abs(1./base) : 0.;
            extent=0;
            if (stitch && frequency) {
                double cycles=frequency*pixels;
                double lower=std::floor(cycles),upper=std::ceil(cycles);
                extent=lower && cycles/lower<upper/cycles ? lower : upper;
                frequency=extent/pixels;
            }
        }
        Index sample(double coordinate) const {
            double value=coordinate*frequency;
            if (!std::isfinite(value)) value=0;
            auto base=std::floor(value);
            auto index=[&](double v) {
                if (extent>0 && v>=extent) v-=extent;
                if (v<INT32_MIN || v>INT32_MAX) v=std::fmod(v,256.);
                return unsigned(int(v))&255u;
            };
            double t=value-base;
            return {index(base),index(base+1.),t,t*t*(3.-2.*t)};
        }
    };
    // All component planes share the same four lattice indices.
    void add(double* sums,const Index& x,const Index& y,unsigned count,double scale,bool fractal) const {
        unsigned left=permutation[x.lo],right=permutation[x.hi];
        auto tl=permutation[(left+y.lo)&255],tr=permutation[(right+y.lo)&255];
        auto bl=permutation[(left+y.hi)&255],br=permutation[(right+y.hi)&255];
        for (unsigned c=0;c<count;++c) {
            auto row=[&](unsigned a,unsigned b,double t){
                auto& g=grid[c][a];
                auto& h=grid[c][b];
                double u=g.x*x.t+g.y*t,v=h.x*(x.t-1.)+h.y*t;
                return u+(v-u)*x.weight;
            };
            double a=row(tl,tr,y.t),b=row(bl,br,y.t-1.);
            double sample=a+(b-a)*y.weight;
            sums[c]+=scale*(fractal ? sample : std::abs(sample));
        }
    }
};
uint64_t perlinPixels(uint64_t self,int argc,uint64_t* a) {
    if (argc<6 || argc>9) return pixelArity();
    double baseX=as3rt_to_number(a[0]),baseY=as3rt_to_number(a[1]);
    // Further octave amplitudes fall below the precision of an AS3 Number.
    unsigned n=std::min(54u,unsigned(bvnrt_to_int(a[2])));
    auto seed=bvnrt_to_int(a[3]);
    bool stitch=as3rt_to_bool(a[4]),fractal=as3rt_to_bool(a[5]);
    unsigned mask=argc>6 ? unsigned(bvnrt_to_int(a[6])) : 7;
    bool mono=argc>7 && as3rt_to_bool(a[7]);
    if (as3rt_exception_pending()) return as3rt_undefined();
    std::vector<NoiseField::Gradient> offsets(n);
    if (argc>8 && !nullPixelArg(a[8])) {
        uint64_t type;
        if (as3rt_tag_of(a[8])!=9 || as3rt_vector_element(a[8],type))
            return pixelError("TypeError","Error #1034: Cannot convert value to Array.");
        for (unsigned k=0;k<n;++k) {
            auto pt=bvnrt_get_property_dyn(a[8],as3rt_int(k));
            if (as3rt_exception_pending()) return as3rt_undefined();
            if (isPixelType(pt,"Point") && !as3rt_read_point(pt,offsets[k].x,offsets[k].y)) {
                offsets[k].x=as3rt_get_number_prop(pt,"x");
                offsets[k].y=as3rt_get_number_prop(pt,"y");
                if (as3rt_exception_pending()) return as3rt_undefined();
            }
        }
    }
    auto* surface=FlashApi::active->display().surfaces.lookup(self);
    if (!surface) return invalidBitmap();
    int w=int(surface->width),h=int(surface->height);
    int channel[4];
    unsigned count=0;
    if (mono) { channel[0]=channel[1]=channel[2]=0; ++count; }
    else for (unsigned c=0;c<3;++c) channel[c]=(mask&(1u<<c)) ? int(count++) : -1;
    channel[3]=surface->transparent && (mask&8) ? int(count++) : -1;

    // Keep only a row of sums and a table of horizontal coordinates. The
    // memory footprint does not grow with image height or pixel count.
    NoiseField field(seed);
    NoiseField::Axis horizontal(baseX,w,stitch),vertical(baseY,h,stitch);
    std::vector<NoiseField::Index> indices(size_t(w)*n);
    auto workers=pixelWorkers(h,uint64_t(w)*h*std::max(1u,n)*std::max(1u,count));
    std::vector<std::array<double,4>> scratch(size_t(w)*workers);
    for (unsigned k=0;k<n;++k) {
        for (int x=0;x<w;++x) indices[size_t(k)*w+x]=horizontal.sample(x+offsets[k].x);
        horizontal.frequency*=2.; horizontal.extent*=2.;
    }
    auto out=writable(*surface,true);
    if (!out) return invalidBitmap();
    pixelRows(h,workers,[&](unsigned lane,int from,int to) {
        auto sums=scratch.data()+size_t(w)*lane;
        uint8_t* p=out->rgba.data()+size_t(from)*w*4;
        for (int y=from;y<to;++y) {
            std::fill_n(sums,w,std::array<double,4>{});
            double scale=1.;
            auto axis=vertical;
            for (unsigned k=0;k<n;++k) {
                auto ry=axis.sample(y+offsets[k].y);
                auto rx=indices.data()+size_t(k)*w;
                for (int x=0;x<w;++x) field.add(sums[x].data(),rx[x],ry,count,scale,fractal);
                axis.frequency*=2.; axis.extent*=2.;
                scale*=0.5;
            }
            for (int x=0;x<w;++x,p+=4) {
                auto sample=[&](int c) {
                    if (channel[c]<0) return c==3 ? 255 : 0;
                    double v=sums[x][channel[c]];
                    return std::clamp(int(fractal ? v*127.5+127.75 : v*255.+.5),0,255);
                };
                const int alpha=sample(3);
                p[3]=uint8_t(alpha);
                for (int k=0;k<3;++k)
                    p[k]=alpha ? uint8_t((std::min(sample(k),alpha)*255+alpha/2)/alpha) : 0;
            }
        }
    });
    replace(*surface,std::move(out));
    return as3rt_undefined();
}
