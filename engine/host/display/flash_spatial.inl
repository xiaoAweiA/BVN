// Display-space transforms. The attached Matrix3D is a live AS3 object, not
// a snapshot. Coordinates pass through the twip grid only at API boundaries.
namespace {
using SpatialMatrix=std::array<double,16>;
void updateBasis(DlNode& n) {
    auto& a=*n.spatial;
    double x=a.rotationX*radians,y=a.rotationY*radians,z=n.rot*radians;
    const double cx=std::cos(x),cy=std::cos(y),cz=std::cos(z);
    const double sx=std::sin(x),sy=std::sin(y),sz=std::sin(z);
    // Column vectors: rotate around X, then Y, then Z.
    a.local={
        n.sx*cz*cy,n.sx*sz*cy,-n.sx*sy,0,
        n.sy*(cz*sy*sx-sz*cx),n.sy*(sz*sy*sx+cz*cx),n.sy*cy*sx,0,
        a.scaleZ*(cz*sy*cx+sz*sx),a.scaleZ*(sz*sy*cx-cz*sx),a.scaleZ*cy*cx,0,
        n.x,n.y,a.z,1};
    for (auto& v:a.local) v=float(v);
}
bool enableSpatial(DlNode& n) {
    if (!n.spatial) attach3D(n,lifted(local(n)));
    return n.spatial!=nullptr;
}
SpatialMatrix localSpace(const DlNode& n) {
    if (n.spatial) return n.spatial->local;
    const auto m=local(n);
    return {m.a,m.b,0,0,m.c,m.d,0,0,0,0,1,0,m.tx,m.ty,0,1};
}
SpatialMatrix concatSpace(const SpatialMatrix& a,const SpatialMatrix& b) {
    SpatialMatrix c{};
    for (unsigned i=0;i<16;i+=4)
        for (unsigned j=0;j<4;++j)
            c[i+j]=a[j]*b[i]+a[j+4]*b[i+1]+a[j+8]*b[i+2]+a[j+12]*b[i+3];
    return c;
}
bool spatialAncestor(const DlNode* n,const DlNode* origin=nullptr) {
    while (n) {
        if (n->spatial) return true;
        if (n==origin) break;
        n=nodeOf(n->parentAtom);
    }
    return false;
}
} // namespace

bool flashSpatialField(DlNode& n,std::string_view key,Atom& value,bool write) {
    const bool translate=key=="x" || key=="y" || key=="z";
    if (!translate && key!="scaleX" && key!="scaleY" && key!="scaleZ" &&
        key!="rotation" && key!="rotationX" && key!="rotationY" && key!="rotationZ")
        return false;
    if (!n.spatial && !write) {
        value=as3rt_double(key=="scaleZ" ? 1. : 0.);
        return true;
    }
    const double incoming=write ? as3rt_to_number(value) : 0;
    if (!enableSpatial(n)) return false;
    auto& data=*n.spatial;
    double& field=key=="x"?n.x : key=="y"?n.y : key=="z"?data.z :
        key=="rotationX"?data.rotationX : key=="rotationY"?data.rotationY :
        key=="scaleX"?n.sx : key=="scaleY"?n.sy : key=="scaleZ"?data.scaleZ : n.rot;
    if (!write) { value=as3rt_double(field); return true; }
    n.scriptedAppearance=true;
    if (translate) {
        field=float(incoming*20.)/20.;
        data.local[key=="x"?12:key=="y"?13:14]=float(field);
    } else {
        field=incoming;
        updateBasis(n);
    }
    flashStoreMatrix3D(current3D(n),data.local);
    return true;
}

void flashUpdateAttachedMatrix3D(Atom matrix,const SpatialMatrix& m) {
    auto* n=ownerOf(matrix);
    if (!n || current3D(*n)!=matrix) return;
    if (!n->spatial) n->spatial=std::make_shared<DlNode::Spatial>();
    auto& d=*n->spatial;
    for (int i=0;i<16;++i) d.local[i]=float(m[i]);
    const auto axes=flashSpatialAxes(d.local);
    n->basisSource=DlNode::BasisSource::Matrix3D;
    n->scriptedAppearance=true;
    n->sx=axes[0]; n->sy=axes[1]; d.scaleZ=axes[2];
    d.rotationX=axes[3]; d.rotationY=axes[4]; n->rot=axes[5];
    n->x=float(m[12]*20.)/20.;
    n->y=float(m[13]*20.)/20.;
    d.z=float(m[14]*20.)/20.;
    n->skew=0;
}

bool flashProjection(const DlNode& leaf,PlaneProjection& out,double z,const DlNode* origin,bool renderPlane) {
    if (!spatialAncestor(&leaf,origin)) return false;
    const DlNode::Lens* lens=nullptr;
    SpatialMatrix total{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,z,1};
    for (const auto* n=&leaf;n;n=nodeOf(n->parentAtom)) {
        if (n->lens && !lens) lens=n->lens.get();
        if (n->scrollApplied && !(renderPlane && n==&leaf)) {
            total[12]+=n->viewport.dx/20.;
            total[13]+=n->viewport.dy/20.;
        }
        total=concatSpace(localSpace(*n),total);
        if (n==origin) break;
    }
    const double cx=lens?lens->cx:stageSize("stageWidth")*.5;
    const double cy=lens?lens->cy:stageSize("stageHeight")*.5;
    const double focalDistance=lens?lens->focal:cx/std::tan(defaultFov*radians*.5);
    const double inv=focalDistance ? 1./focalDistance : 0.;
    const auto& m=total;
    out={m[0]+cx*m[2]*inv,m[1]+cy*m[2]*inv,
         m[4]+cx*m[6]*inv,m[5]+cy*m[6]*inv,
         m[12]+cx*m[14]*inv,m[13]+cy*m[14]*inv,
         m[3]+m[2]*inv,m[7]+m[6]*inv,m[15]+m[14]*inv};
    return true;
}

namespace {
void mapSpatial(const DlNode& node,const PlaneProjection& mapping,bool inverse,
                bool vectorArgument,double& x,double& y) {
    auto rounded=[](double v,double unit) {
        return std::nearbyint(v*unit)/unit;
    };
    if (!node.stageAtom) {
        // With no viewport AIR uses the unprojected, local XY basis.
        const auto m=local(node);
        if (!inverse) {
            const double a=vectorArgument?0:rounded(m.a*x+m.c*y+m.tx*5,1)/20.;
            y=vectorArgument?0:rounded(m.b*x+m.d*y+m.ty*5,1)/20.;
            x=a;
        } else {
            PlaneProjection localPlane{m.a,m.b,m.c,m.d,m.tx*5,m.ty*5};
            x=y=0;
            if (localPlane.unproject(x,y)) { x=rounded(x,20); y=rounded(y,20); }
        }
        return;
    }
    if (inverse) {
        if (!mapping.unproject(x,y)) { x=y=0; return; }
        x=rounded(x,20);
        y=rounded(y,20);
    } else {
        if (!mapping.project(x,y)) { x=y=0; return; }
        x=rounded(x,4);
        y=rounded(y,4);
        if (!vectorArgument) { x=rounded(x,1); y=rounded(y,1); }
    }
}
template<bool inverse> Atom spatialPoint(Atom self,int argc,Atom* argv) {
    auto* node=nodeOf(self);
    if (!node) return as3rt_null();
    if (argc!=1) return fail("ArgumentError","Error #1063");
    if (as3rt_tag_of(argv[0])==4 || as3rt_tag_of(argv[0])==5) return nullArgument();
    auto expected=as3rt_domain_get_definition(0,inverse?"Point":"Vector3D");
    if (!as3rt_to_bool(bvnrt_op_istype(argv[0],expected))) return fail("TypeError","Error #1034");
    auto x=number(argv[0],"x"),y=number(argv[0],"y");
    auto z=inverse ? 0. : number(argv[0],"z");
    if (!inverse && !enableSpatial(*node)) return as3rt_null();
    PlaneProjection matrix;
    if (!flashProjection(*node,matrix,z)) return fail("ArgumentError","Error #2004");
    mapSpatial(*node,matrix,inverse,true,x,y);
    if (inverse) return make("Vector3D",{x,y,0,1});
    return make("Point",{x,y});
}
} // namespace
void flashInstallSpatialMethods(uint64_t target) {
    as3rt_make_host_method(target,"local3DToGlobal",spatialPoint<false>);
    as3rt_make_host_method(target,"globalToLocal3D",spatialPoint<true>);
}
bool flashProjectPoint(const DlNode& n,bool inverse,double& x,double& y) {
    PlaneProjection matrix;
    if (!flashProjection(n,matrix)) return false;
    mapSpatial(n,matrix,inverse,false,x,y);
    return true;
}
