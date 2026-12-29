#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#if defined(_MSC_VER) && defined(_M_X64)
#include <intrin.h>
#include <immintrin.h>
#endif

namespace bvn::as3math {

// The legacy desktop player rounds the addition first. In particular this
// yields positive zero throughout [-0.5, 0] and rounds a half-ulp tie at 1.
inline double round(double x) {
    return std::floor(x+0.5);
}

inline double asin(double x) { return std::atan2(x,std::sqrt(1.-x*x)); }
inline double acos(double x) {
    const double y=std::sqrt(1.-x*x);
    if (std::fabs(x)>=0.125*y || !std::isfinite(y)) return std::atan2(y,x);
    // Near the vertical axis, form pi/2 - atan(x/y) with a compensated
    // subtraction. Rounding pi/2 first can change the last bit of the angle.
    constexpr double halfPi=1.5707963267948966,tail=6.123233995736766e-17;
    const double delta=std::atan(x/y);
    const double angle=halfPi-delta;
    return angle+(((halfPi-angle)-delta)+tail);
}

#if defined(_MSC_VER) && defined(_M_X64)
inline bool hasFma() {
    static const bool supported=[] {
        int info[4]{};
        __cpuid(info,1);
        constexpr int mask=(1<<27)|(1<<28)|(1<<12); // OSXSAVE, AVX, FMA
        return (info[2]&mask)==mask && (_xgetbv(0)&6)==6;
    }();
    return supported;
}
#endif

template<bool hardware> inline double fused(double x,double y,double z) {
#if defined(_MSC_VER) && defined(_M_X64)
    if constexpr (hardware)
        return _mm_cvtsd_f64(_mm_fmadd_sd(_mm_set_sd(x),_mm_set_sd(y),_mm_set_sd(z)));
#endif
    return std::fma(x,y,z);
}

// Approximate 2^f-1 for -1/2 <= f <= 1/2. The subtraction is part of the
// operation in the player and must be rounded before adding 1 back. Using
// exp2(f)-1 loses small residuals, and replacing pow(x, .5) with sqrt(x)
// also changes the last bit. Coefficients are ln(2)^i/i!, rounded to double.
// The low words keep roundoff in the final three Horner steps out of f.
template<bool hardware> inline double exp2MinusOne(double f) {
    static constexpr double c[]={
        0., 0.6931471805599453, 0.24022650695910072, 0.05550410866482158,
        0.009618129107628477, 0.0013333558146428443, 0.0001540353039338161,
        1.5252733804059841e-5, 1.321548679014431e-6, 1.01780860092397e-7,
        7.054911620801123e-9, 4.4455382718708116e-10, 2.5678435993488206e-11,
        1.3691488853904128e-12, 6.778726354822545e-14, 3.1324367070884287e-15,
        1.3570247948755148e-16
    };
    static constexpr double tail[]={
        0.,2.3190468138462996e-17,-9.493931253182876e-18,-3.1658222903912804e-18
    };
    // Evaluate the smaller terms in independent groups.
    const double f2=f*f, f4=f2*f2;
    auto group=[&](int i) {
        return (c[i]+f*c[i+1])+f2*(c[i+2]+f*c[i+3]);
    };
    double hi=(group(4)+f4*group(8))+(f4*f4)*(group(12)+f4*c[16]),lo=0;
    for (int i=3;i>=1;--i) {
        const double p=hi*f;
        const double sum=c[i]+p;
        lo=((c[i]-sum)+p)+((fused<hardware>(hi,f,-p)+lo*f)+tail[i]);
        hi=sum;
    }
    const double product=hi*f;
    return product+(fused<hardware>(hi,f,-product)+lo*f);
}

inline double pow(double base,double exponent) {
    if (exponent==2.) return base*base;
    if (exponent==1.) return base;
    if (exponent==0.) return 1.;
    if (std::isnan(exponent)) return NAN;
    if (std::isinf(exponent)) {
        const double a=std::fabs(base);
        if (a==1.) return NAN;
        // On this AIR runtime NaN follows the !(a<1) branch.
        return ((exponent<0.)==(a<1.)) ? INFINITY : 0.;
    }
    if (std::isnan(base)) return NAN;
    const double magnitude=std::fabs(exponent);
    if (magnitude<=2147483647. && magnitude==std::trunc(magnitude)) {
        // Divide at each selected bit for negative integer powers. A single
        // reciprocal of the positive power does not round the same way.
        auto n=static_cast<uint32_t>(magnitude);
        double result=1.;
        for (;;) {
            if (n&1u) result=exponent<0 ? result/base : result*base;
            n>>=1;
            if (!n) return result;
            base*=base;
        }
    }
    if (!(base>0.) || !std::isfinite(base) || magnitude==std::trunc(magnitude))
        return std::pow(base,exponent);
    const double power=std::log2(base)*exponent;
    if (power>=1024.) return INFINITY;
    if (power<=-1075.) return 0.;
#if defined(_MSC_VER) && defined(_M_X64)
    const int scale=_mm_cvtsd_si32(_mm_set_sd(power));
    const double fraction=power-scale;
    const double mantissa=1.+(hasFma() ? exp2MinusOne<true>(fraction) : exp2MinusOne<false>(fraction));
#else
    const int scale=static_cast<int>(std::nearbyint(power));
    const double mantissa=1.+exp2MinusOne<false>(power-scale);
#endif
    if (scale < -1022 || scale > 1023) return std::ldexp(mantissa,scale);
    const uint64_t bits=uint64_t(scale+1023)<<52;
    double factor;
    std::memcpy(&factor,&bits,sizeof(factor));
    return mantissa*factor;
}
} // namespace bvn::as3math
