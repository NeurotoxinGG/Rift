#include "Rift/Lib/Kernels/Hash.h"

#include "Rift/Lib/Platform/Cpu.h"

#include <array>
#include <type_traits>

#if defined(RIFT_X64)
#include <immintrin.h>
#endif

namespace Rift::Lib::Kernels {

namespace {

constexpr std::array<u32, 33> Powers = [] {
    std::array<u32, 33> p{};
    p[0] = 1;
    for (usize i = 1; i < p.size(); ++i)
        p[i] = p[i - 1] * 31u;
    return p;
}();

constexpr u32 Pow31(usize n) {
    u32 r = 1, b = 31;
    for (; n; n >>= 1, b *= b)
        if (n & 1)
            r *= b;
    return r;
}

template <typename T> RIFT_INLINE u32 Scalar(u32 h, const T* p, usize n) {
    usize i = 0;
    for (; i + 4 <= n; i += 4)
        h = h * Powers[4] + u32(i32(p[i])) * Powers[3] + u32(i32(p[i + 1])) * Powers[2] +
            u32(i32(p[i + 2])) * 31u + u32(i32(p[i + 3]));
    for (; i < n; ++i)
        h = 31u * h + u32(i32(p[i]));
    return h;
}

#if defined(RIFT_X64)
template <typename T> RIFT_AVX2 RIFT_INLINE __m256i Widen(const T* p) {
    if constexpr (std::is_same_v<T, u8>)
        return _mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p)));
    else if constexpr (std::is_same_v<T, i8>)
        return _mm256_cvtepi8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p)));
    else if constexpr (std::is_same_v<T, u16>)
        return _mm256_cvtepu16_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)));
    else if constexpr (std::is_same_v<T, i16>)
        return _mm256_cvtepi16_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)));
    else
        return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
}

// Four accumulators of eight lanes; lane l of accumulator k holds the elements at 32b + 8k + l, scaled so the
// weighted sum over all lanes equals the polynomial hash of the processed prefix.
template <typename T> RIFT_AVX2 u32 Avx2(u32 h, const T* p, usize n) {
    usize blocks = n / 32, len = blocks * 32;
    __m256i a0 = _mm256_setzero_si256(), a1 = a0, a2 = a0, a3 = a0;
    __m256i step = _mm256_set1_epi32(i32(Powers[32]));
    for (usize b = 0; b < blocks; ++b) {
        const T* q = p + b * 32;
        a0 = _mm256_add_epi32(_mm256_mullo_epi32(a0, step), Widen(q));
        a1 = _mm256_add_epi32(_mm256_mullo_epi32(a1, step), Widen(q + 8));
        a2 = _mm256_add_epi32(_mm256_mullo_epi32(a2, step), Widen(q + 16));
        a3 = _mm256_add_epi32(_mm256_mullo_epi32(a3, step), Widen(q + 24));
    }
    auto weights = [](int k) {
        return _mm256_setr_epi32(i32(Powers[31 - 8 * k]), i32(Powers[30 - 8 * k]), i32(Powers[29 - 8 * k]),
                                 i32(Powers[28 - 8 * k]), i32(Powers[27 - 8 * k]), i32(Powers[26 - 8 * k]),
                                 i32(Powers[25 - 8 * k]), i32(Powers[24 - 8 * k]));
    };
    __m256i s = _mm256_add_epi32(
        _mm256_add_epi32(_mm256_mullo_epi32(a0, weights(0)), _mm256_mullo_epi32(a1, weights(1))),
        _mm256_add_epi32(_mm256_mullo_epi32(a2, weights(2)), _mm256_mullo_epi32(a3, weights(3))));
    __m128i x = _mm_add_epi32(_mm256_castsi256_si128(s), _mm256_extracti128_si256(s, 1));
    x = _mm_add_epi32(x, _mm_shuffle_epi32(x, 0x4e));
    x = _mm_add_epi32(x, _mm_shuffle_epi32(x, 0xb1));
    h = h * Pow31(len) + u32(_mm_cvtsi128_si32(x));
    return Scalar(h, p + len, n - len);
}
#endif

template <typename T> RIFT_INLINE i32 Hash(i32 init, const T* p, usize n) {
#if defined(RIFT_X64)
    if (n >= 64 && Cpu().avx2)
        return i32(Avx2(u32(init), p, n));
#endif
    return i32(Scalar(u32(init), p, n));
}

} // namespace

i32 Hash31U8(i32 init, const u8* p, usize n) { return Hash(init, p, n); }
i32 Hash31I8(i32 init, const i8* p, usize n) { return Hash(init, p, n); }
i32 Hash31U16(i32 init, const u16* p, usize n) { return Hash(init, p, n); }
i32 Hash31I16(i32 init, const i16* p, usize n) { return Hash(init, p, n); }
i32 Hash31I32(i32 init, const i32* p, usize n) { return Hash(init, p, n); }

} // namespace Rift::Lib::Kernels
