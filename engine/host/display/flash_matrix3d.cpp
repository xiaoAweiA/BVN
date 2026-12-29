#include "flash_transform.hpp"
#include "flash_matrix3d.hpp"
#include "bvn/as3rt.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>

// Vector.<T> and Array share indexed storage in the native runtime.
extern "C" {
uint64_t bvnrt_get_property_dyn(uint64_t obj, uint64_t key);
void bvnrt_set_property_dyn(uint64_t obj, uint64_t key, uint64_t value);
}

namespace bvn {
namespace {

using Atom = uint64_t;
using Method = Atom (*)(Atom, int, Atom*);
using Matrix = std::array<double, 16>;
constexpr Matrix identity{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
constexpr double radians = 3.14159265358979323846 / 180.0;

struct Vector {
    double x = 0, y = 0, z = 0, w = 0;
};

Vector operator+(Vector a, Vector b) { return {a.x+b.x, a.y+b.y, a.z+b.z}; }
Vector operator-(Vector a, Vector b) { return {a.x-b.x, a.y-b.y, a.z-b.z}; }
Vector operator*(Vector a, double n) { return {a.x*n, a.y*n, a.z*n}; }
double dot(Vector a, Vector b) { return a.x*b.x + a.y*b.y + a.z*b.z; }
double length(Vector a) { return std::sqrt(dot(a, a)); }
Vector unit(Vector a) {
    double n = length(a);
    return n == 0 ? Vector{} : a * (1 / n);
}
Vector cross(Vector a, Vector b) {
    return {a.y*b.z-a.z*b.y, a.z*b.x-a.x*b.z, a.x*b.y-a.y*b.x};
}

Atom fail(const char* name, const char* message) {
    as3rt_raise_error(name, message);
    return as3rt_undefined();
}
bool absent(Atom a) { return as3rt_tag_of(a) == 4 || as3rt_tag_of(a) == 5; }
Atom missing() { return fail("TypeError", "Error #2007"); }
Atom invalid() { return fail("ArgumentError", "Error #2004"); }

double number(int argc, Atom* argv, int i) {
    return i < argc ? as3rt_to_number(argv[i]) : 0;
}
Vector coordinates(int argc, Atom* argv) {
    return {number(argc, argv, 0), number(argc, argv, 1), number(argc, argv, 2), number(argc, argv, 3)};
}
Vector vectorOf(Atom obj) {
    return {as3rt_to_number(as3rt_get_prop(obj, "x")), as3rt_to_number(as3rt_get_prop(obj, "y")),
            as3rt_to_number(as3rt_get_prop(obj, "z")), as3rt_to_number(as3rt_get_prop(obj, "w"))};
}
void putVector(Atom obj, Vector v) {
    as3rt_set_prop(obj, "x", as3rt_double(v.x));
    as3rt_set_prop(obj, "y", as3rt_double(v.y));
    as3rt_set_prop(obj, "z", as3rt_double(v.z));
    as3rt_set_prop(obj, "w", as3rt_double(v.w));
}
Atom makeVector(Vector v) {
    return as3rt_instance_new(as3rt_class_get("Vector3D"),
        {as3rt_double(v.x), as3rt_double(v.y), as3rt_double(v.z), as3rt_double(v.w)});
}
Atom vectorCtor(Atom self, int argc, Atom* argv) {
    putVector(self, coordinates(argc, argv));
    return as3rt_undefined();
}

enum class VectorOp {
    Clone, Length, LengthSquared, String, Normalize, Negate, Scale, SetTo, Project,
    Add, Subtract, Cross, Dot, Increment, Decrement, Copy, Equal, Near, Distance, Angle
};

template<VectorOp op>
Atom vectorMethod(Atom self, int argc, Atom* argv) {
    constexpr bool isStatic = op == VectorOp::Distance || op == VectorOp::Angle;
    constexpr bool usesVector = op >= VectorOp::Add;
    if constexpr (usesVector) {
        if (!argc || absent(argv[0]) || (isStatic && (argc < 2 || absent(argv[1]))))
            return fail("TypeError", "Error #1009");
    }
    const Vector v = vectorOf(isStatic ? argv[0] : self);
    if constexpr (op == VectorOp::Clone) return makeVector(v);
    if constexpr (op == VectorOp::Length) return as3rt_double(length(v));
    if constexpr (op == VectorOp::LengthSquared) return as3rt_double(dot(v, v));
    if constexpr (op == VectorOp::String) {
        auto str = [](double n) { return as3rt_to_string(as3rt_double(n)); };
        return as3rt_make_string("Vector3D(" + str(v.x) + ", " + str(v.y) + ", " + str(v.z) + ")");
    }
    Vector result;
    if constexpr (usesVector) {
        const Vector b = vectorOf(argv[isStatic ? 1 : 0]);
        if constexpr (op == VectorOp::Distance) return as3rt_double(length(v-b));
        if constexpr (op == VectorOp::Angle)
            return as3rt_double(std::acos(std::clamp(dot(v,b) / (length(v)*length(b)), -1.0, 1.0)));
        if constexpr (op == VectorOp::Dot) return as3rt_double(dot(v,b));
        if constexpr (op == VectorOp::Cross) {
            result = cross(v,b);
            result.w = 1;
            return makeVector(result);
        }
        if constexpr (op == VectorOp::Equal) {
            bool all = argc > 1 && as3rt_to_bool(argv[1]);
            return as3rt_boolv(v.x == b.x && v.y == b.y && v.z == b.z && (!all || v.w == b.w));
        }
        if constexpr (op == VectorOp::Near) {
            bool all = argc > 2 && as3rt_to_bool(argv[2]);
            double tol = number(argc, argv, 1);
            bool equal = std::abs(v.x-b.x) < tol && std::abs(v.y-b.y) < tol && std::abs(v.z-b.z) < tol;
            // The AIR implementation assigns the fourth component before testing
            // its absolute value, but only after xyz all pass the short circuit.
            if (all && equal) {
                as3rt_set_prop(self, "w", as3rt_double(b.w));
                equal = std::abs(b.w) < tol;
            }
            return as3rt_boolv(equal);
        }
        if constexpr (op == VectorOp::Copy) result = b;
        if constexpr (op == VectorOp::Increment || op == VectorOp::Add) result = v + b;
        if constexpr (op == VectorOp::Decrement || op == VectorOp::Subtract) result = v - b;
        if constexpr (op == VectorOp::Add || op == VectorOp::Subtract) return makeVector(result);
    }
    if constexpr (op == VectorOp::Normalize) result = unit(v);
    if constexpr (op == VectorOp::Negate) result = v * -1;
    if constexpr (op == VectorOp::Scale) result = v * number(argc, argv, 0);
    if constexpr (op == VectorOp::SetTo) result = coordinates(argc, argv);
    if constexpr (op == VectorOp::Project) result = v * (1 / v.w);
    // In-place xyz operations (including copyFrom) preserve the receiver's w.
    result.w = v.w;
    putVector(self, result);
    if constexpr (op == VectorOp::Normalize) return as3rt_double(length(v));
    return as3rt_undefined();
}

int count(Atom values) {
    return as3rt_tag_of(values) == 9 ? static_cast<int>(as3rt_to_number(as3rt_get_prop(values, "length"))) : 0;
}
Atom at(Atom values, int i) {
    return bvnrt_get_property_dyn(values, as3rt_int(i));
}
void put(Atom values, int i, double n) {
    bvnrt_set_property_dyn(values, as3rt_int(i), as3rt_double(n));
}
Matrix readRaw(Atom values, int start = 0) {
    Matrix m;
    for (int i = 0; i < 16; ++i) m[i] = as3rt_to_number(at(values, start+i));
    return m;
}

// Keep the backing vector on the instance so it follows the AVM2 lifetime.
// Flash stores single-precision components, even for a Vector.<Number> input.
constexpr char storage[] = "\x01matrix3D";
Matrix matrixOf(Atom obj) {
    Atom values = as3rt_get_own_prop(obj, storage);
    return as3rt_tag_of(values) == 9 ? readRaw(values) : identity;
}
Atom rawCopy(const Matrix& m) {
    Atom values = as3rt_new_array();
    for (double n : m) as3rt_array_push(values, as3rt_double(static_cast<float>(n)));
    return values;
}
Atom storeMatrix(Atom obj, const Matrix& m) {
    Atom values = as3rt_get_own_prop(obj, storage);
    if (as3rt_tag_of(values) != 9) as3rt_set_prop(obj, storage, rawCopy(m));
    else {
        for (int i = 0; i < 16; ++i) put(values, i, static_cast<float>(m[i]));
        flashUpdateAttachedMatrix3D(obj,m);
    }
    return as3rt_undefined();
}
Atom makeMatrix(const Matrix& m) {
    Atom obj = as3rt_instance_new(as3rt_class_get("Matrix3D"), {});
    storeMatrix(obj, m);
    return obj;
}
Atom matrixCtor(Atom self, int argc, Atom* argv) {
    return storeMatrix(self, argc && count(argv[0]) == 16 ? readRaw(argv[0]) : identity);
}

// All matrix operands and results are column-major, including perspective.
Vector column(const Matrix& m, int c) {
    return {m[4*c], m[4*c+1], m[4*c+2], m[4*c+3]};
}
void setColumn(Matrix& m, int c, Vector v) {
    m[4*c] = v.x; m[4*c+1] = v.y; m[4*c+2] = v.z; m[4*c+3] = v.w;
}
Vector transform(const Matrix& m, Vector v) {
    auto row = [&](int i) { return m[i]*v.x + m[4+i]*v.y + m[8+i]*v.z + m[12+i]*v.w; };
    return {row(0), row(1), row(2), row(3)};
}
Matrix multiply(const Matrix& a, const Matrix& b) {
    Matrix result;
    for (int j = 0; j < 4; ++j) setColumn(result, j, transform(a, column(b,j)));
    return result;
}
Matrix transpose(Matrix m) {
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < i; ++j) std::swap(m[4*i+j], m[4*j+i]);
    return m;
}
Matrix rotation(Vector axis, double angle) {
    const Vector u = unit(axis);
    double x = u.x, y = u.y, z = u.z;
    double c = std::cos(angle), s = std::sin(angle), k = 1-c;
    return {c+x*x*k, y*x*k+z*s, z*x*k-y*s, 0,
            x*y*k-z*s, c+y*y*k, z*y*k+x*s, 0,
            x*z*k+y*s, y*z*k-x*s, c+z*z*k, 0,
            0,0,0,1};
}

// A full adjugate handles the non-affine fourth row. Avoid an absolute
// determinant epsilon: AIR can invert a lone scale as small as 1e-30.
double cofactor(const Matrix& m, int row, int col) {
    double a[9];
    int pos = 0;
    for (int j = 0; j < 4; ++j) if (j != col)
        for (int i = 0; i < 4; ++i) if (i != row) a[pos++] = m[4*j+i];
    double d = a[0]*(a[4]*a[8]-a[7]*a[5])
             - a[3]*(a[1]*a[8]-a[7]*a[2])
             + a[6]*(a[1]*a[5]-a[4]*a[2]);
    return ((row + col) & 1) ? -d : d;
}
double determinant(const Matrix& m) {
    double d = 0;
    for (int j = 0; j < 4; ++j) d += m[4*j]*cofactor(m, 0, j);
    return d;
}
Atom invert(Atom self, int, Atom*) {
    Matrix m = matrixOf(self), result;
    double d = determinant(m);
    if (d == 0) return as3rt_boolv(false);
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) result[4*c+r] = cofactor(m,c,r) / d;
    storeMatrix(self, result);
    return as3rt_boolv(true);
}

enum class Operation { Matrix, Scale, Translate, Rotate };
template<Operation op, bool append>
Atom concatenate(Atom self, int argc, Atom* argv) {
    Matrix m = matrixOf(self), other = identity;
    if constexpr (op == Operation::Matrix) {
        if (!argc || absent(argv[0])) return missing();
        other = matrixOf(argv[0]);
    }
    if constexpr (op == Operation::Translate) {
        Vector v = coordinates(argc, argv);
        if constexpr (append) {
            // appendTranslation changes xyz directly even on a perspective matrix.
            m[12] += v.x; m[13] += v.y; m[14] += v.z;
            return storeMatrix(self, m);
        }
        setColumn(other, 3, {v.x, v.y, v.z, 1});
    }
    if constexpr (op == Operation::Scale) {
        Vector v = coordinates(argc, argv);
        if (!v.x || !v.y || !v.z) return fail("ArgumentError", "Error #2183");
        other[0] = v.x; other[5] = v.y; other[10] = v.z;
    }
    if constexpr (op == Operation::Rotate) {
        if (argc < 2 || absent(argv[1])) return missing();
        other = rotation(vectorOf(argv[1]), number(argc, argv, 0)*radians);
        if (argc >= 3 && !absent(argv[2])) {
            Vector pivot = vectorOf(argv[2]);
            Vector diff = pivot - transform(other, pivot);
            setColumn(other, 3, {diff.x, diff.y, diff.z, 1});
        }
    }
    // Appending makes the new transform act last on a column vector.
    return storeMatrix(self, append ? multiply(other,m) : multiply(m,other));
}

template<bool delta>
Atom transformVector(Atom self, int argc, Atom* argv) {
    if (!argc || absent(argv[0])) return missing();
    Vector v = vectorOf(argv[0]);
    v.w = delta ? 0 : 1;
    return makeVector(transform(matrixOf(self), v));
}
Atom transformVectors(Atom self, int argc, Atom* argv) {
    if (argc < 2 || absent(argv[0]) || absent(argv[1])) return missing();
    Atom src = argv[0], dst = argv[1];
    Matrix m = matrixOf(self);
    int n = count(src);
    for (int i = 0; i <= n-3; i += 3) {
        Vector v{as3rt_to_number(at(src,i)), as3rt_to_number(at(src,i+1)), as3rt_to_number(at(src,i+2)), 1};
        Vector t = transform(m, v);
        put(dst, i, static_cast<float>(t.x));
        put(dst, i+1, static_cast<float>(t.y));
        put(dst, i+2, static_cast<float>(t.z));
    }
    return as3rt_undefined();
}

int indexOf(Atom arg) {
    double n = as3rt_to_number(arg);
    if (!std::isfinite(n)) return 0;
    if (n < 0 || n > std::numeric_limits<int>::max()-16) return -1;
    return static_cast<int>(n);
}
template<bool from>
Atom copyRaw(Atom self, int argc, Atom* argv) {
    if (!argc || absent(argv[0])) return missing();
    Atom data = argv[0];
    int index = argc > 1 ? indexOf(argv[1]) : 0;
    int size = count(data);
    bool transposed = argc > 2 && as3rt_to_bool(argv[2]);
    if (index < 0) return invalid();
    if constexpr (from) {
        if (size < index+16) return invalid();
        Matrix m = readRaw(data, index);
        return storeMatrix(self, transposed ? transpose(m) : m);
    }
    Matrix m = matrixOf(self);
    if (transposed) m = transpose(m);
    // Vector.<Number> initializes newly allocated entries to zero.
    if (index - size > (1 << 24)) return fail("RangeError", "Error #1125");
    for (int i = size; i < index; ++i) as3rt_array_push(data, as3rt_double(0));
    for (int i = 0; i < 16; ++i) put(data, index+i, m[i]);
    return as3rt_undefined();
}
template<bool row, bool from>
Atom copyLine(Atom self, int argc, Atom* argv) {
    if (argc < 2 || absent(argv[1])) return missing();
    int index = indexOf(argv[0]);
    if (index < 0 || index >= 4) return invalid();
    Matrix m = matrixOf(self);
    if constexpr (row) m = transpose(m);
    if constexpr (from) {
        setColumn(m, index, vectorOf(argv[1]));
        return storeMatrix(self, row ? transpose(m) : m);
    }
    putVector(argv[1], column(m,index));
    return as3rt_undefined();
}

// Extract an orthonormal rotation before calculating angles. The second
// column can contain XY shear. A reflection is carried by the Z scale.
struct Parts { Vector position, scale; Matrix basis; };
Parts split(const Matrix& m) {
    Vector a = column(m,0), b = column(m,1), c = column(m,2);
    Vector x = unit(a);
    b = b - x*dot(x,b);
    Vector y = unit(b), z = unit(cross(x,y));
    Matrix basis = identity;
    setColumn(basis, 0, x);
    setColumn(basis, 1, y);
    setColumn(basis, 2, z);
    return {{m[12],m[13],m[14]}, {length(a),length(b),dot(z,c)}, basis};
}
Vector quaternion(const Matrix& m) {
    const double trace = m[0]+m[5]+m[10];
    Vector q;
    if (trace > 0) {
        double s = 2*std::sqrt(1+trace);
        q = {(m[6]-m[9])/s, (m[8]-m[2])/s, (m[1]-m[4])/s, s/4};
    } else if (m[0] > m[5] && m[0] > m[10]) {
        double s = 2*std::sqrt(1+m[0]-m[5]-m[10]);
        q = {s/4, (m[4]+m[1])/s, (m[8]+m[2])/s, (m[6]-m[9])/s};
    } else if (m[5] > m[10]) {
        double s = 2*std::sqrt(1+m[5]-m[0]-m[10]);
        q = {(m[4]+m[1])/s, s/4, (m[9]+m[6])/s, (m[8]-m[2])/s};
    } else {
        double s = 2*std::sqrt(1+m[10]-m[0]-m[5]);
        q = {(m[8]+m[2])/s, (m[9]+m[6])/s, s/4, (m[1]-m[4])/s};
    }
    return q;
}
Matrix rotationFromQuaternion(Vector q) {
    double x = q.x, y = q.y, z = q.z, w = q.w;
    return {1-2*(y*y+z*z), 2*(x*y+w*z), 2*(x*z-w*y), 0,
            2*(x*y-w*z), 1-2*(x*x+z*z), 2*(y*z+w*x), 0,
            2*(x*z+w*y), 2*(y*z-w*x), 1-2*(x*x+y*y), 0,
            0,0,0,1};
}
enum class Style { Euler, AxisAngle, Quaternion, Invalid };
Style style(int argc, Atom* argv, int i) {
    if (argc <= i) return Style::Euler;
    auto str = as3rt_to_string(argv[i]);
    if (str == "eulerAngles") return Style::Euler;
    if (str == "axisAngle") return Style::AxisAngle;
    if (str == "quaternion") return Style::Quaternion;
    return Style::Invalid;
}
Atom decompose(Atom self, int argc, Atom* argv) {
    auto kind = style(argc, argv, 0);
    if (kind == Style::Invalid) return fail("Error", "Error #2187");
    auto parts = split(matrixOf(self));
    const auto& r = parts.basis;
    Vector angles;
    if (kind == Style::Euler) {
        angles = {std::atan2(r[6],r[10]), std::atan2(-r[2], std::hypot(r[0],r[1])), std::atan2(r[1],r[0])};
    } else {
        angles = quaternion(r);
        if (kind == Style::AxisAngle) {
            double theta = 2*std::acos(std::clamp(angles.w, -1.0, 1.0));
            angles = unit(angles);
            angles.w = theta;
        }
    }
    Atom result = as3rt_new_array();
    for (Vector v : {parts.position, angles, parts.scale})
        as3rt_array_push(result, makeVector({float(v.x),float(v.y),float(v.z),float(v.w)}));
    return result;
}
Atom recompose(Atom self, int argc, Atom* argv) {
    if (!argc || absent(argv[0])) return missing();
    auto kind = style(argc, argv, 1);
    if (kind == Style::Invalid) return fail("Error", "Error #2187");
    Atom parts = argv[0];
    if (count(parts) < 3) return as3rt_boolv(false);
    for (int i = 0; i < 3; ++i) if (absent(at(parts,i))) return as3rt_boolv(false);
    Vector p = vectorOf(at(parts,0)), a = vectorOf(at(parts,1)), s = vectorOf(at(parts,2));
    Matrix m;
    if (kind == Style::Euler) {
        m = multiply(rotation({0,0,1},a.z), multiply(rotation({0,1,0},a.y), rotation({1,0,0},a.x)));
    } else if (kind == Style::AxisAngle) {
        double n = length(a);
        m = n == 0 ? identity : rotation(a, a.w/n);
    } else {
        if (std::abs(dot(a,a)+a.w*a.w-1) > 1e-5) return invalid();
        m = rotationFromQuaternion(a);
    }
    setColumn(m, 0, column(m,0)*s.x);
    setColumn(m, 1, column(m,1)*s.y);
    setColumn(m, 2, column(m,2)*s.z);
    setColumn(m, 3, {p.x,p.y,p.z,1});
    storeMatrix(self, m);
    return as3rt_boolv(true);
}

Matrix frame(Vector forward, Vector up) {
    Matrix m = identity;
    Vector f = unit(forward), right = unit(cross(f,up));
    setColumn(m, 0, right);
    setColumn(m, 1, cross(right,f));
    setColumn(m, 2, f);
    return m;
}
Atom pointAt(Atom self, int argc, Atom* argv) {
    if (!argc || absent(argv[0])) return missing();
    auto parts = split(matrixOf(self));
    auto pos = parts.position;
    Vector forward = vectorOf(argv[0])-pos;
    Vector at = argc > 1 && !absent(argv[1]) ? vectorOf(argv[1]) : Vector{0,1,0};
    Vector up = argc > 2 && !absent(argv[2]) ? vectorOf(argv[2]) : Vector{0,0,1};
    Matrix world = frame(forward, {0,-1,0}), local = frame(at,up);
    if (!length(column(world,0)) || !length(column(local,0))) return as3rt_undefined();
    // The authored local at/up axes are aligned with the scaled world frame.
    setColumn(world, 0, column(world,0)*parts.scale.x);
    setColumn(world, 1, column(world,1)*parts.scale.y);
    setColumn(world, 2, column(world,2)*parts.scale.z);
    setColumn(world, 3, {pos.x,pos.y,pos.z,1});
    return storeMatrix(self, multiply(world,transpose(local)));
}

Matrix interpolate(const Matrix& a, const Matrix& b, double percent) {
    Parts start = split(a), end = split(b);
    Vector q = quaternion(start.basis), r = quaternion(end.basis);
    double t = std::clamp(percent, 0.0, 1.0);
    double cosine = dot(q,r) + q.w*r.w;
    // Slerp takes the shortest arc. AIR interpolates the rotation and
    // translation only, even at the two endpoints of a scaled matrix.
    double angle = std::acos(std::min(1.0,std::abs(cosine)));
    double u = 1-t, v = t;
    if (angle > 1e-8) {
        u = std::sin((1-t)*angle)/std::sin(angle);
        v = std::sin(t*angle)/std::sin(angle);
    }
    if (cosine < 0) v = -v;
    Vector qr = q*u + r*v;
    qr.w = q.w*u + r.w*v;
    Matrix m = rotationFromQuaternion(qr);
    Vector p = start.position*(1-t) + end.position*t;
    setColumn(m, 3, {p.x,p.y,p.z,1});
    return m;
}

Atom define(Atom global, const std::string& name, Method ctor = nullptr) {
    Atom cls = as3rt_class_get(name);
    if (as3rt_tag_of(cls) != 10) cls = as3rt_define_class(name, "Object", {});
    if (ctor) as3rt_class_set_ctor(cls, as3rt_make_host_function(name, ctor));
    as3rt_set_prop(global, name, cls);
    as3rt_set_prop(global, "flash.geom:" + name, cls);
    as3rt_set_package_class("flash.geom." + name, cls);
    return cls;
}
void method(Atom cls, const char* name, Method fn) {
    as3rt_class_add_method(cls, name, as3rt_make_host_function(name,fn));
}
void property(Atom cls, const char* name, Method get, Method set = nullptr) {
    as3rt_class_add_getter(cls, name, as3rt_make_host_function(name,get));
    if (set) as3rt_class_add_setter(cls, name, as3rt_make_host_function(name,set));
}
void staticMethod(Atom cls, const char* name, Method fn) {
    as3rt_set_prop(cls, name, as3rt_make_host_function(name,fn));
}

} // namespace

void flashStoreMatrix3D(uint64_t obj,const Matrix& m) {
    auto values=as3rt_get_own_prop(obj,storage);
    if (as3rt_tag_of(values)!=9) as3rt_set_prop(obj,storage,rawCopy(m));
    else for (int i=0;i<16;++i) put(values,i,float(m[i]));
}
std::array<double,16> flashReadMatrix3D(uint64_t obj) { return matrixOf(obj); }

std::array<double,6> flashSpatialAxes(const Matrix& values) {
    auto parts=split(values);
    const auto& r=parts.basis;
    constexpr double degrees=180./3.14159265358979323846;
    return {parts.scale.x,parts.scale.y,parts.scale.z,
            std::atan2(r[6],r[10])*degrees,std::atan2(-r[2],std::hypot(r[0],r[1]))*degrees,
            std::atan2(r[1],r[0])*degrees};
}

void flashApiInstallMatrix3D(uint64_t globalObj) {
    Atom orientation = define(globalObj, "Orientation3D");
    as3rt_set_prop(orientation, "EULER_ANGLES", as3rt_make_string("eulerAngles"));
    as3rt_set_prop(orientation, "AXIS_ANGLE", as3rt_make_string("axisAngle"));
    as3rt_set_prop(orientation, "QUATERNION", as3rt_make_string("quaternion"));

    Atom v = define(globalObj, "Vector3D", vectorCtor);
    for (auto field : {"x","y","z","w"}) as3rt_set_numeric_slot(v, field, "Number");
    as3rt_set_public_vars(v, {"x","y","z","w"});
    property(v, "length", vectorMethod<VectorOp::Length>);
    property(v, "lengthSquared", vectorMethod<VectorOp::LengthSquared>);
    method(v, "clone", vectorMethod<VectorOp::Clone>);
    method(v, "toString", vectorMethod<VectorOp::String>);
    method(v, "normalize", vectorMethod<VectorOp::Normalize>);
    method(v, "negate", vectorMethod<VectorOp::Negate>);
    method(v, "scaleBy", vectorMethod<VectorOp::Scale>);
    method(v, "setTo", vectorMethod<VectorOp::SetTo>);
    method(v, "project", vectorMethod<VectorOp::Project>);
    method(v, "add", vectorMethod<VectorOp::Add>);
    method(v, "subtract", vectorMethod<VectorOp::Subtract>);
    method(v, "crossProduct", vectorMethod<VectorOp::Cross>);
    method(v, "dotProduct", vectorMethod<VectorOp::Dot>);
    method(v, "incrementBy", vectorMethod<VectorOp::Increment>);
    method(v, "decrementBy", vectorMethod<VectorOp::Decrement>);
    method(v, "copyFrom", vectorMethod<VectorOp::Copy>);
    method(v, "equals", vectorMethod<VectorOp::Equal>);
    method(v, "nearEquals", vectorMethod<VectorOp::Near>);
    staticMethod(v, "angleBetween", vectorMethod<VectorOp::Angle>);
    staticMethod(v, "distance", vectorMethod<VectorOp::Distance>);
    as3rt_set_prop(v, "X_AXIS", makeVector({1,0,0}));
    as3rt_set_prop(v, "Y_AXIS", makeVector({0,1,0}));
    as3rt_set_prop(v, "Z_AXIS", makeVector({0,0,1}));

    Atom m = define(globalObj, "Matrix3D", matrixCtor);
    property(m, "rawData",
        [](Atom self, int, Atom*) { return rawCopy(matrixOf(self)); },
        [](Atom self, int argc, Atom* argv) {
            if (argc && count(argv[0]) == 16) storeMatrix(self, readRaw(argv[0]));
            return as3rt_undefined();
        });
    property(m, "position",
        [](Atom self, int, Atom*) {
            Matrix a = matrixOf(self);
            return makeVector({a[12],a[13],a[14]});
        },
        [](Atom self, int argc, Atom* argv) {
            if (!argc || absent(argv[0])) return as3rt_undefined();
            Matrix a = matrixOf(self);
            Vector p = vectorOf(argv[0]);
            setColumn(a, 3, {p.x,p.y,p.z,a[15]});
            return storeMatrix(self,a);
        });
    property(m, "determinant", [](Atom self, int, Atom*) {
        return as3rt_double(float(determinant(matrixOf(self))));
    });
    method(m, "identity", [](Atom self, int, Atom*) { return storeMatrix(self, identity); });
    method(m, "clone", [](Atom self, int, Atom*) { return makeMatrix(matrixOf(self)); });
    method(m, "transpose", [](Atom self, int, Atom*) { return storeMatrix(self, transpose(matrixOf(self))); });
    method(m, "copyFrom", [](Atom self, int argc, Atom* argv) {
        if (!argc || absent(argv[0])) return missing();
        return storeMatrix(self, matrixOf(argv[0]));
    });
    method(m, "copyToMatrix3D", [](Atom self, int argc, Atom* argv) {
        if (!argc || absent(argv[0])) return missing();
        return storeMatrix(argv[0], matrixOf(self));
    });
    method(m, "copyRawDataFrom", copyRaw<true>);
    method(m, "copyRawDataTo", copyRaw<false>);
    method(m, "copyRowFrom", copyLine<true,true>);
    method(m, "copyRowTo", copyLine<true,false>);
    method(m, "copyColumnFrom", copyLine<false,true>);
    method(m, "copyColumnTo", copyLine<false,false>);
    method(m, "append", concatenate<Operation::Matrix,true>);
    method(m, "prepend", concatenate<Operation::Matrix,false>);
    method(m, "appendScale", concatenate<Operation::Scale,true>);
    method(m, "prependScale", concatenate<Operation::Scale,false>);
    method(m, "appendRotation", concatenate<Operation::Rotate,true>);
    method(m, "prependRotation", concatenate<Operation::Rotate,false>);
    method(m, "appendTranslation", concatenate<Operation::Translate,true>);
    method(m, "prependTranslation", concatenate<Operation::Translate,false>);
    method(m, "invert", invert);
    method(m, "transformVector", transformVector<false>);
    method(m, "deltaTransformVector", transformVector<true>);
    method(m, "transformVectors", transformVectors);
    method(m, "pointAt", pointAt);
    method(m, "decompose", decompose);
    method(m, "recompose", recompose);
    method(m, "interpolateTo", [](Atom self, int argc, Atom* argv) {
        if (!argc || absent(argv[0])) return missing();
        return storeMatrix(self, interpolate(matrixOf(self), matrixOf(argv[0]), number(argc,argv,1)));
    });
    staticMethod(m, "interpolate", [](Atom, int argc, Atom* argv) {
        if (argc < 2 || absent(argv[0]) || absent(argv[1])) return missing();
        return makeMatrix(interpolate(matrixOf(argv[0]), matrixOf(argv[1]), number(argc,argv,2)));
    });
}

} // namespace bvn
