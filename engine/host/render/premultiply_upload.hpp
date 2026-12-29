#pragma once
#include <cstddef>
#include <cstdint>
#if defined(__SSE2__) || (defined(_M_X64) && !defined(_M_ARM64EC))
#include <emmintrin.h>
#endif

namespace bvn {
// Keep the immutable CPU image in straight RGBA. D3D interpolates this
// premultiplied copy. The integer division must agree for every alpha byte.
inline void premultiplyUpload(const uint8_t* src,uint8_t* dst,size_t count) {
#if defined(__SSE2__) || (defined(_M_X64) && !defined(_M_ARM64EC))
    const auto zero=_mm_setzero_si128();
    const auto alpha=_mm_set1_epi32(int(0xff000000u));
    auto two=[](__m128i v) {
        auto a=_mm_shufflelo_epi16(v,_MM_SHUFFLE(3,3,3,3));
        a=_mm_shufflehi_epi16(a,_MM_SHUFFLE(3,3,3,3));
        // floor((x+127)/255) for 0 <= x <= 65025, with no overflow.
        auto n=_mm_add_epi16(_mm_mullo_epi16(v,a),_mm_set1_epi16(128));
        return _mm_srli_epi16(_mm_add_epi16(n,_mm_srli_epi16(n,8)),8);
    };
    for (;count>=4;count-=4,src+=16,dst+=16) {
        auto rgba=_mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
        auto lo=two(_mm_unpacklo_epi8(rgba,zero));
        auto hi=two(_mm_unpackhi_epi8(rgba,zero));
        auto colors=_mm_andnot_si128(alpha,_mm_packus_epi16(lo,hi));
        auto result=_mm_or_si128(colors,_mm_and_si128(rgba,alpha));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst),result);
    }
#endif
    for (;count;--count,src+=4,dst+=4) {
        unsigned a=src[3];
        for (int c=0;c<3;++c) dst[c]=uint8_t((src[c]*a+127)/255);
        dst[3]=uint8_t(a);
    }
}
} // namespace bvn
