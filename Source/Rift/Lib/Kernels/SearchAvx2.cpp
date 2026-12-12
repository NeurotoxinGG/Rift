#include "Rift/Lib/Kernels/SearchAvx2.h"

#if defined(RIFT_X64)

#include <bit>
#include <immintrin.h>

namespace Rift::Lib::Kernels::Avx2 {

namespace {

RIFT_AVX2 RIFT_INLINE __m256i Load(const void* p) { return _mm256_loadu_si256(static_cast<const __m256i*>(p)); }
RIFT_AVX2 RIFT_INLINE u32 Bits(__m256i v) { return u32(_mm256_movemask_epi8(v)); }

} // namespace

RIFT_AVX2 usize MismatchBytes(const u8* a, const u8* b, usize n) {
    usize i = 0, r = n;
    for (; i + 64 <= n; i += 64) {
        u32 x = ~Bits(_mm256_cmpeq_epi8(Load(a + i), Load(b + i)));
        u32 y = ~Bits(_mm256_cmpeq_epi8(Load(a + i + 32), Load(b + i + 32)));
        if (x | y) {
            r = x ? i + std::countr_zero(x) : i + 32 + std::countr_zero(y);
            goto done;
        }
    }
    for (; i + 32 <= n; i += 32)
        if (u32 x = ~Bits(_mm256_cmpeq_epi8(Load(a + i), Load(b + i)))) {
            r = i + std::countr_zero(x);
            goto done;
        }
    if (i < n)
        if (u32 x = ~Bits(_mm256_cmpeq_epi8(Load(a + n - 32), Load(b + n - 32))))
            r = n - 32 + std::countr_zero(x);
done:
    _mm256_zeroupper();
    return r;
}

RIFT_AVX2 i64 FindU8(const u8* p, usize n, u8 c) {
    __m256i k = _mm256_set1_epi8(char(c));
    usize i = 0;
    i64 r = -1;
    for (; i + 64 <= n; i += 64) {
        u32 x = Bits(_mm256_cmpeq_epi8(Load(p + i), k)), y = Bits(_mm256_cmpeq_epi8(Load(p + i + 32), k));
        if (x | y) {
            r = i64(x ? i + std::countr_zero(x) : i + 32 + std::countr_zero(y));
            goto done;
        }
    }
    for (; i + 32 <= n; i += 32)
        if (u32 x = Bits(_mm256_cmpeq_epi8(Load(p + i), k))) {
            r = i64(i + std::countr_zero(x));
            goto done;
        }
    if (i < n)
        if (u32 x = Bits(_mm256_cmpeq_epi8(Load(p + n - 32), k)))
            r = i64(n - 32 + std::countr_zero(x));
done:
    _mm256_zeroupper();
    return r;
}

RIFT_AVX2 i64 FindU16(const u16* p, usize n, u16 c) {
    __m256i k = _mm256_set1_epi16(short(c));
    usize i = 0;
    i64 r = -1;
    for (; i + 32 <= n; i += 32) {
        u32 x = Bits(_mm256_cmpeq_epi16(Load(p + i), k)), y = Bits(_mm256_cmpeq_epi16(Load(p + i + 16), k));
        if (x | y) {
            r = i64(x ? i + std::countr_zero(x) / 2 : i + 16 + std::countr_zero(y) / 2);
            goto done;
        }
    }
    for (; i + 16 <= n; i += 16)
        if (u32 x = Bits(_mm256_cmpeq_epi16(Load(p + i), k))) {
            r = i64(i + std::countr_zero(x) / 2);
            goto done;
        }
    if (i < n)
        if (u32 x = Bits(_mm256_cmpeq_epi16(Load(p + n - 16), k)))
            r = i64(n - 16 + std::countr_zero(x) / 2);
done:
    _mm256_zeroupper();
    return r;
}

} // namespace Rift::Lib::Kernels::Avx2

#endif
