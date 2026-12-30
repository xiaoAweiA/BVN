#include "flash/flash_api.hpp"
#include "io/load_profile.hpp"
#include "flash_pixels.hpp"
#include "flash/flash_quality.hpp"
#include "render/blend.hpp"
#include <algorithm>
#include <cmath>

namespace bvn {
extern "C" int32_t bvnrt_to_int(uint64_t);
extern "C" uint64_t bvnrt_op_istype(uint64_t,uint64_t);
uint64_t invalidBitmap() {
    as3rt_raise_error("ArgumentError","Error #2015: Invalid BitmapData.");
    return as3rt_undefined();
}

namespace {
float field(uint64_t obj, const char* key, float fallback = 0) {
    if (as3rt_tag_of(obj) != 7) return fallback;
    double value = as3rt_to_number(as3rt_get_prop(obj, key));
    return std::isfinite(value) ? float(value) : fallback;
}

uint64_t bitmapCtor(uint64_t self, int argc, uint64_t* args) {
    auto& dl = FlashApi::active->display();
    if (!dl.node(self)) dl.attachObject(self, 0, nullptr, 0);
    if (auto* node=dl.node(self)) node->isBitmap=true;
    // Even Bitmap() declares bitmapData. Otherwise AVM2 findproperty in
    // subclasses such as BitmapText writes to the global object.
    as3rt_set_prop(self, "bitmapData", argc ? args[0] : as3rt_null());
    as3rt_set_prop(self, "pixelSnapping", argc>1 ? args[1] : as3rt_make_string("auto"));
    as3rt_set_prop(self, "smoothing", argc>2 ? args[2] : as3rt_boolv(false));
    return as3rt_undefined();
}

uint64_t readOnlyField(uint64_t,int,uint64_t*) {
    as3rt_raise_error("ReferenceError","Error #1074: Illegal write to read-only BitmapData property.");
    return as3rt_undefined();
}
template<int property>
uint64_t dataField(uint64_t atom,int,uint64_t*) {
    auto* surface=FlashApi::active->display().surfaces.lookup(atom);
    if (!surface) return invalidBitmap();
    if constexpr (property==0) return as3rt_int(int(surface->width));
    if constexpr (property==1) return as3rt_int(int(surface->height));
    if constexpr (property==2) return as3rt_boolv(surface->transparent);
    // A caller can modify the returned Rectangle independently of later reads.
    uint64_t args[]={as3rt_int(0),as3rt_int(0),as3rt_double(surface->width),as3rt_double(surface->height)};
    auto rect=as3rt_new_object("Rectangle");
    auto cls=as3rt_domain_get_definition(0,"Rectangle");
    as3rt_copy_class_methods(rect,cls);
    as3rt_call_ctor(rect,cls,4,args);
    return rect;
}

// BitmapData mutations already stay on the display thread. Changes are
// published together when a frame is collected. Readback during a lock
// must still see the new bytes, including in nested lock/unlock pairs.
uint64_t updateBitmap(uint64_t self,int,uint64_t*) {
    return FlashApi::active->display().surfaces.lookup(self) ? as3rt_undefined() : invalidBitmap();
}

uint64_t dataCtor(uint64_t self, int argc, uint64_t* args) {
    auto& dl = FlashApi::active->display();
    auto& surface = dl.surfaces[self];
    auto dimension = [](uint64_t v) {
        int d=bvnrt_to_int(v);
        return (d>0 && d<=32767) ? float(d) : 0.f;
    };
    surface.width = argc > 0 ? dimension(args[0]) : 0;
    surface.height = argc > 1 ? dimension(args[1]) : 0;
    // SWF BitmapData subclasses use the dimensions of the exported symbol.
    const auto& symbols = FlashApi::active->classSymbols_;
    auto binding = symbols.find(as3rt_class_atom_value(self));
    if (binding != symbols.end()) {
        auto [movieId, symbolId] = binding->second;
        bindBitmapSymbol(dl,surface,movieId,symbolId);
    }
    if (!surface.width || !surface.height) {
        dl.surfaces.erase(self);
        return invalidBitmap();
    }
    bool transparent = argc <= 2 || as3rt_to_bool(args[2]);
    surface.transparent=transparent;
    if (surface.layers.empty()) {
        uint32_t fill = argc > 3 ? uint32_t(bvnrt_to_int(args[3])) : 0xffffffff;
        fillSurface(surface, transparent ? fill : fill | 0xff000000);
    }
    return as3rt_undefined();
}

uint64_t draw(uint64_t self, int argc, uint64_t* args) {
    if (!argc) return as3rt_undefined();
    uint64_t m = argc > 1 ? args[1] : 0;
    Movement matrix{field(m,"a",1), field(m,"b"), field(m,"c"), field(m,"d",1), field(m,"tx"), field(m,"ty")};
    auto& dl = FlashApi::active->display();
    auto dst = dl.surfaces.find(self);
    if (dst == dl.surfaces.end()) return invalidBitmap();
    const bool hasBlend = argc > 3 && as3rt_tag_of(args[3]) == 6;
    const auto modeName=hasBlend ? as3rt_to_string(args[3]) : std::string{};
    const Blend mode=hasBlend ? blendId(modeName) : Normal;
    // AIR applies alpha/erase to DisplayObject sources. A raw BitmapData
    // passed directly to draw() leaves the destination unchanged.
    if ((mode == Alpha || mode == Erase) && dl.surfaces.count(args[0])) return as3rt_undefined();
    LoadProfile timing;
    dst->second.readCache.reset();
    auto& layers = dst->second.layers;
    size_t first = layers.size();
    auto src = dl.surfaces.find(args[0]);
    if (src==dl.surfaces.end() && as3rt_tag_of(args[0])==7 && !dl.node(args[0]) &&
        as3rt_to_bool(bvnrt_op_istype(args[0],as3rt_domain_get_definition(0,"BitmapData")))) {
        as3rt_raise_error("ArgumentError","Error #2005: Invalid draw source.");
        return as3rt_undefined();
    }
    if (src != dl.surfaces.end()) {
        // A draw samples the already composed source. Taking a snapshot
        // also makes overlapping draws and draws from this surface stable.
        auto image=bitmapSnapshot(src->second);
        if (!image) return as3rt_undefined();
        DlLeaf layer;
        layer.imageWidth=src->second.width;
        layer.imageHeight=src->second.height;
        layer.raster=std::move(image);
        layer.sampling=argc>5 && as3rt_to_bool(args[5]) ? DlLeaf::Sampling::Linear : DlLeaf::Sampling::Point;
        // draw() translates on the same quarter-pixel grid used when
        // traversing a Bitmap child. Keep the texture scale unrounded.
        if (!matrix.b && !matrix.c) {
            matrix.tx=std::trunc(matrix.tx*4.f)*.25f;
            matrix.ty=std::trunc(matrix.ty*4.f)*.25f;
        }
        layer.world=matrix;
        layers.push_back(std::move(layer));
    } else dl.drawToSurface(self, args[0], matrix);
    double sourceMs=timing.lap();
    auto inputs=layers.size()-first;
    bool clip=argc>4 && as3rt_tag_of(args[4])==7;
    float x=0,y=0,right=0,bottom=0;
    if (clip) {
        x=field(args[4],"x"); y=field(args[4],"y");
        right=x+field(args[4],"width"); bottom=y+field(args[4],"height");
    }
    for (size_t i = first; i < layers.size(); ++i) {
        auto& layer=layers[i];
        if (argc > 2 && as3rt_tag_of(args[2]) == 7) applyLeafColor(layer,args[2]);
        if (clip) {
            double left=x,top=y,r=right,b=bottom;
            if (layer.hasScrollRect) {
                left=std::max<double>(left,layer.srX); top=std::max<double>(top,layer.srY);
                r=std::min<double>(r,layer.srX+layer.srW); b=std::min<double>(b,layer.srY+layer.srH);
            }
            layer.hasScrollRect=true;
            layer.srX=left; layer.srY=top;
            layer.srW=std::max(0.,r-left); layer.srH=std::max(0.,b-top);
        }
    }
    // Explicit normal retains the children's own modes. Other modes
    // address the resulting image, including the isolating "layer" mode.
    if ((mode!=Normal || modeName=="layer") && !groupBitmapDraw(dst->second,first,mode)) {
        // Preserve mask-aware rendering when no CPU composition is available.
        for (size_t i=first;i<layers.size();++i) layers[i].blendMode=mode;
    }
    // A single RGB blend over transparent pixels leaves the source unchanged.
    // The blend belongs to draw(), not to a Bitmap later showing this surface.
    if (src==dl.surfaces.end() && !first && !layers.empty()) {
        auto& firstMode=layers.front().blendMode;
        if (firstMode!=Alpha && firstMode!=Erase && firstMode!=Subtract && firstMode!=Invert)
            firstMode=Normal;
    }
    // Apply draw()'s sampling mode before a Bitmap resamples its contents.
    double groupMs=timing.lap();
    if (src!=dl.surfaces.end()) resolveBitmapDraw(dst->second);
    double rasterMs=timing.lap();
    if (timing.active && sourceMs+groupMs+rasterMs>0.5) {
        auto* node=dl.node(args[0]);
        printf("[bitmap-draw] tick=%d src=%s symbol=%d dst=%.0fx%.0f layers=%zu+%zu mode=%d "
               "matrix=%.3f,%.3f,%.3f,%.3f,%.3f,%.3f source=%.3f group=%.3f raster=%.3f\n",
               FlashApi::active->tickCount,as3rt_object_class_name(args[0]).c_str(),node?node->symbol:0,
               dst->second.width,dst->second.height,first,inputs,int(mode),
               matrix.a,matrix.b,matrix.c,matrix.d,matrix.tx,matrix.ty,sourceMs,groupMs,rasterMs);
    }
    return as3rt_undefined();
}

uint64_t drawWithQuality(uint64_t self,int argc,uint64_t* a) {
    auto error=[](const char* message){
        as3rt_raise_error("ArgumentError",message);
        return as3rt_undefined();
    };
    if (argc<1 || argc>7) return error("Error #1063: Argument count mismatch.");
    const auto nullish=[](uint64_t v){return as3rt_tag_of(v)==4 || as3rt_tag_of(v)==5;};
    auto& dl=FlashApi::active->display();
    if (!dl.surfaces.lookup(self)) return invalidBitmap();
    if (!dl.node(a[0]) && !dl.surfaces.lookup(a[0])) return error("Error #2005: Invalid draw source.");
    if (argc>3 && !nullish(a[3])) {
        auto mode=as3rt_to_string(a[3]);
        if (blendId(mode)==Normal && mode!="normal" && mode!="layer")
            return error("Error #2008: Invalid blend mode.");
    }
    int grid=4;
    if (argc==7 && !nullish(a[6])) {
        auto quality=as3rt_to_string(a[6]);
        if (quality=="low") grid=1;
        else if (quality=="medium") grid=2;
        else if (quality=="8x8" || quality=="8x8linear") grid=8;
        else if (quality=="16x16" || quality=="16x16linear") grid=16;
        else if (quality!="high" && quality!="best") return error("Error #2004: Invalid quality.");
    }
    BitmapQuality requested(grid);
    return draw(self,std::min(6,argc),a);
}

uint64_t cloneData(uint64_t self, int, uint64_t*) {
    auto& surfaces = FlashApi::active->display().surfaces;
    auto it = surfaces.find(self);
    if (it == surfaces.end()) return invalidBitmap();
    auto copy = as3rt_new_object("BitmapData");
    as3rt_copy_class_methods(copy, as3rt_class_get("BitmapData"));
    surfaces[copy] = it->second;
    return copy;
}

uint64_t dispose(uint64_t self, int, uint64_t*) {
    FlashApi::active->display().surfaces.erase(self);
    return as3rt_undefined();
}

} // namespace

uint64_t bitmapAlias(uint64_t bitmap) {
    if (!FlashApi::active) return as3rt_null();
    auto& surfaces=FlashApi::active->display().surfaces;
    auto entry=surfaces.find(bitmap);
    if (entry==surfaces.end()) return as3rt_null();
    auto result=as3rt_new_object("BitmapData");
    as3rt_copy_class_methods(result,as3rt_domain_get_definition(0,"BitmapData"));
    surfaces.alias(result,entry->first);
    return result;
}

void FlashApi::installBitmapClasses() {
    auto bitmap = as3rt_class_get("Bitmap"), data = as3rt_class_get("BitmapData");
    // Bitmap is a sealed DisplayObject. AIR fails an unknown lookup
    // (including getChildByName) before the call, so an
    // effect script's catch (ReferenceError) can handle a trail bitmap.
    as3rt_set_class_attributes(bitmap,1,0x16);
    as3rt_class_set_ctor(bitmap, as3rt_make_host_function("Bitmap", bitmapCtor));
    as3rt_class_add_getter(bitmap, "width", as3rt_make_host_function("width", DisplayList::hostGetWidth));
    as3rt_class_add_getter(bitmap, "height", as3rt_make_host_function("height", DisplayList::hostGetHeight));
    as3rt_class_add_setter(bitmap, "width", as3rt_make_host_function("setWidth", DisplayList::hostSetWidth));
    as3rt_class_add_setter(bitmap, "height", as3rt_make_host_function("setHeight", DisplayList::hostSetHeight));
    as3rt_class_add_getter(bitmap, "transform", as3rt_make_host_function("transform", DisplayList::hostGetTransform));
    as3rt_class_set_ctor(data, as3rt_make_host_function("BitmapData", dataCtor));
    as3rt_class_add_getter(data,"width",as3rt_make_host_function("width",dataField<0>));
    as3rt_class_add_getter(data,"height",as3rt_make_host_function("height",dataField<1>));
    as3rt_class_add_getter(data,"transparent",as3rt_make_host_function("transparent",dataField<2>));
    as3rt_class_add_getter(data,"rect",as3rt_make_host_function("rect",dataField<3>));
    for (auto name:{"width","height","transparent","rect"})
        as3rt_class_add_setter(data,name,as3rt_make_host_function(name,readOnlyField));
    as3rt_class_add_method(data,"lock",as3rt_make_host_function("lock",updateBitmap));
    as3rt_class_add_method(data,"unlock",as3rt_make_host_function("unlock",updateBitmap));
    as3rt_class_add_method(data, "draw", as3rt_make_host_function("draw", draw));
    as3rt_class_add_method(data,"drawWithQuality",as3rt_make_host_function("drawWithQuality",drawWithQuality));
    as3rt_class_add_method(data, "clone", as3rt_make_host_function("clone", cloneData));
    as3rt_class_add_method(data, "dispose", as3rt_make_host_function("dispose", dispose));
    installPixelMethods(data);
}

} // namespace bvn
