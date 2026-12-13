#include "Rift/Runtime/StringKernels.h"

#include "Rift/R6/Cpu.h"
#include "Rift/Runtime/Object.h"

#include <array>
#include <bit>
#include <cstring>
#include <immintrin.h>

#if defined(_MSC_VER) && !defined(__clang__)
#define RIFT_AVX2
#else
#define RIFT_AVX2 __attribute__((target("avx2,bmi")))
#endif

namespace Rift::Runtime {

namespace {

const bool g_avx2 = R6::HostCpu().avx2;

template <typename T = u8> T* Elements(u64 array) {
    return reinterpret_cast<T*>(reinterpret_cast<u8*>(array) + ArrayHeaderSize);
}
u32 Length(u64 array) { return reinterpret_cast<const Array*>(array)->length; }
u64 Index(i64 i) { return u64(i32(i)) & 0xffffffffu; }

// Element kinds of ArraysSupport.vectorizedHashCode.
constexpr u32 TBoolean = 4, TChar = 5, TByte = 8, TShort = 9, TInt = 10;

constexpr std::array<u32, 33> Powers = [] {
    std::array<u32, 33> p{};
    p[0] = 1;
    for (usize i = 1; i < p.size(); ++i)
        p[i] = p[i - 1] * 31u;
    return p;
}();

template <typename T> u32 ScalarHash(u32 h, const T* a, u32 n) {
    for (u32 i = 0; i < n; ++i)
        h = 31u * h + u32(i32(a[i]));
    return h;
}

// Four chains of eight lanes take 32 elements a step; lane l of chain j ends weighted by 31^(31 - 8j - l).
template <u32 Kind> RIFT_AVX2 u32 VectorHash(u32 h, const u8* base, u32 n) {
    constexpr u32 size = Kind == TInt ? 4 : Kind == TChar || Kind == TShort ? 2 : 1;
    u32 blocks = n / 32;
    if (blocks == 0)
        return h;
    auto load = [&](u32 i) -> __m256i {
        const u8* p = base + usize(i) * size;
        if constexpr (Kind == TInt)
            return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
        else if constexpr (Kind == TChar)
            return _mm256_cvtepu16_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)));
        else if constexpr (Kind == TShort)
            return _mm256_cvtepi16_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)));
        else if constexpr (Kind == TBoolean)
            return _mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p)));
        else
            return _mm256_cvtepi8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p)));
    };
    __m256i step = _mm256_set1_epi32(i32(Powers[32]));
    __m256i acc[4] = {_mm256_setzero_si256(), _mm256_setzero_si256(), _mm256_setzero_si256(), _mm256_setzero_si256()};
    for (u32 b = 0; b < blocks; ++b)
        for (u32 j = 0; j < 4; ++j)
            acc[j] = _mm256_add_epi32(_mm256_mullo_epi32(acc[j], step), load(b * 32 + j * 8));
    u32 m = blocks * 32;
    // h * 31^m, by squaring.
    u32 scale = 1, base31 = 31;
    for (u32 e = m; e; e >>= 1, base31 *= base31)
        if (e & 1)
            scale *= base31;
    u32 sum = h * scale;
    for (u32 j = 0; j < 4; ++j) {
        alignas(32) u32 lanes[8];
        _mm256_store_si256(reinterpret_cast<__m256i*>(lanes), acc[j]);
        for (u32 l = 0; l < 8; ++l)
            sum += lanes[l] * Powers[31 - 8 * j - l];
    }
    return sum;
}

// Eight elements a step: h * 31^8 plus their dot product with 31^7 .. 31^0, which stays off h's chain.
template <u32 Kind> RIFT_AVX2 u32 VectorHash8(u32 h, const u8* base, u32 n) {
    constexpr u32 size = Kind == TInt ? 4 : Kind == TChar || Kind == TShort ? 2 : 1;
    const __m256i weights = _mm256_setr_epi32(i32(Powers[7]), i32(Powers[6]), i32(Powers[5]), i32(Powers[4]),
                                              i32(Powers[3]), i32(Powers[2]), i32(Powers[1]), i32(Powers[0]));
    for (u32 i = 0; i + 8 <= n; i += 8) {
        const u8* p = base + usize(i) * size;
        __m256i v;
        if constexpr (Kind == TInt)
            v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
        else if constexpr (Kind == TChar)
            v = _mm256_cvtepu16_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)));
        else if constexpr (Kind == TShort)
            v = _mm256_cvtepi16_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)));
        else if constexpr (Kind == TBoolean)
            v = _mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p)));
        else
            v = _mm256_cvtepi8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p)));
        __m256i prod = _mm256_mullo_epi32(v, weights);
        __m128i s = _mm_add_epi32(_mm256_castsi256_si128(prod), _mm256_extracti128_si256(prod, 1));
        s = _mm_add_epi32(s, _mm_shuffle_epi32(s, 0x4e));
        s = _mm_add_epi32(s, _mm_shuffle_epi32(s, 0xb1));
        h = h * Powers[8] + u32(_mm_cvtsi128_si32(s));
    }
    return h;
}

// Reversed powers: Falling[j] = 31^(63 - j), then zeros, so the 8 weights of elements i.. of an n-element hash start at
// 64 - n + i and are 0 past the end.
alignas(32) constexpr std::array<u32, 72> Falling = [] {
    std::array<u32, 72> f{};
    u32 p = 1;
    for (usize j = 64; j-- > 0;) {
        f[j] = p;
        p *= 31u;
    }
    return f;
}();

// Whether 32 bytes from p stay within its page, so a load may run past the data without faulting.
bool PageSafe(const void* p) { return (reinterpret_cast<uintptr_t>(p) & 4095) <= 4096 - 32; }

// All ones from lane 8 on: loaded from Tail + r, lanes 8 - r and up.
alignas(32) constexpr std::array<i32, 16> Tail = {0, 0, 0, 0, 0, 0, 0, 0, -1, -1, -1, -1, -1, -1, -1, -1};

template <u32 Kind> RIFT_AVX2 __m256i Load8(const u8* p) {
    if constexpr (Kind == TInt)
        return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
    else if constexpr (Kind == TChar)
        return _mm256_cvtepu16_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)));
    else if constexpr (Kind == TShort)
        return _mm256_cvtepi16_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)));
    else if constexpr (Kind == TBoolean)
        return _mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p)));
    else
        return _mm256_cvtepi8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p)));
}

// Fewer than 64 elements: h * 31^n plus independent dot products of 8 elements with their weights, so no step waits
// on the one before. From 8 elements on, the rest is the last 8, with the lanes already counted weighing 0: a copy
// that just wrote the array ends with a store of that range, so the load is served from it. Below 8 the load runs
// past the end, within the page, and those lanes weigh 0.
template <u32 Kind> RIFT_AVX2 u32 ShortHash(u32 h, const u8* base, u32 n) {
    constexpr u32 size = Kind == TInt ? 4 : Kind == TChar || Kind == TShort ? 2 : 1;
    __m256i acc = _mm256_setzero_si256();
    u32 i = 0;
    for (; i + 8 <= n; i += 8) {
        __m256i w = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(Falling.data() + 64 - n + i));
        acc = _mm256_add_epi32(acc, _mm256_mullo_epi32(Load8<Kind>(base + usize(i) * size), w));
    }
    if (u32 rest = n - i; rest && n >= 8) {
        __m256i w = _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(Falling.data() + 56)),
                                     _mm256_loadu_si256(reinterpret_cast<const __m256i*>(Tail.data() + rest)));
        acc = _mm256_add_epi32(acc, _mm256_mullo_epi32(Load8<Kind>(base + usize(n - 8) * size), w));
    } else if (rest) {
        __m256i w = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(Falling.data() + 64 - n + i));
        acc = _mm256_add_epi32(acc, _mm256_mullo_epi32(Load8<Kind>(base + usize(i) * size), w));
    }
    __m128i s = _mm_add_epi32(_mm256_castsi256_si128(acc), _mm256_extracti128_si256(acc, 1));
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, 0x4e));
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, 0xb1));
    u32 scale = n ? Falling[64 - n] * 31u : 1u; // 31^n
    return h * scale + u32(_mm_cvtsi128_si32(s));
}

template <u32 Kind, typename T> u32 Hash(u32 h, const T* a, u32 n) {
    u32 done = 0;
    if (g_avx2 && n < 64 && n > 1) {
        // Below 8 elements the load reads 8 from the start, at most 32 bytes.
        if (n >= 8 || PageSafe(a))
            return ShortHash<Kind>(h, reinterpret_cast<const u8*>(a), n);
    }
    if (g_avx2) {
        if (n >= 64) {
            h = VectorHash<Kind>(h, reinterpret_cast<const u8*>(a), n);
            done = n / 32 * 32;
        }
        if (n - done >= 8) {
            h = VectorHash8<Kind>(h, reinterpret_cast<const u8*>(a + done), n - done);
            done += (n - done) / 8 * 8;
        }
    }
    return ScalarHash(h, a + done, n - done);
}

// The first index in [from, to) whose byte equals c, or -1.
RIFT_AVX2 i64 FindByteAvx2(const u8* p, u8 c, u64 from, u64 to) {
    __m256i needle = _mm256_set1_epi8(char(c));
    u64 i = from;
    for (; i + 32 <= to; i += 32) {
        u32 m = u32(_mm256_movemask_epi8(
            _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i)), needle)));
        if (m)
            return i64(i + std::countr_zero(m));
    }
    if (i < to && PageSafe(p + i)) {
        u32 m = u32(_mm256_movemask_epi8(
            _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i)), needle)));
        m &= u32((u64(1) << (to - i)) - 1);
        return m ? i64(i + std::countr_zero(m)) : -1;
    }
    for (; i < to; ++i)
        if (p[i] == c)
            return i64(i);
    return -1;
}

i64 FindByte(const u8* p, u8 c, u64 from, u64 to) {
    if (from >= to)
        return -1;
    if (g_avx2)
        return FindByteAvx2(p, c, from, to);
    const void* hit = std::memchr(p + from, c, to - from);
    return hit ? i64(static_cast<const u8*>(hit) - p) : -1;
}

RIFT_AVX2 i64 FindUnitAvx2(const u16* p, u16 c, u64 from, u64 to) {
    __m256i needle = _mm256_set1_epi16(i16(c));
    u64 i = from;
    for (; i + 16 <= to; i += 16) {
        u32 m = u32(_mm256_movemask_epi8(
            _mm256_cmpeq_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i)), needle)));
        if (m)
            return i64(i + std::countr_zero(m) / 2);
    }
    if (i < to && PageSafe(p + i)) {
        u32 m = u32(_mm256_movemask_epi8(
            _mm256_cmpeq_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i)), needle)));
        m &= u32((u64(1) << (2 * (to - i))) - 1);
        return m ? i64(i + std::countr_zero(m) / 2) : -1;
    }
    for (; i < to; ++i)
        if (p[i] == c)
            return i64(i);
    return -1;
}

// The first byte offset below n where a and b differ, or n.
RIFT_AVX2 u64 MismatchAvx2(const u8* a, const u8* b, u64 n) {
    u64 i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i));
        __m256i y = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i));
        u32 m = ~u32(_mm256_movemask_epi8(_mm256_cmpeq_epi8(x, y)));
        if (m)
            return i + std::countr_zero(m);
    }
    for (; i + 8 <= n; i += 8) {
        u64 x, y;
        std::memcpy(&x, a + i, 8);
        std::memcpy(&y, b + i, 8);
        if (x != y)
            return i + std::countr_zero(x ^ y) / 8;
    }
    for (; i < n; ++i)
        if (a[i] != b[i])
            return i;
    return n;
}

u64 MismatchBytes(const u8* a, const u8* b, u64 n) {
    if (g_avx2)
        return MismatchAvx2(a, b, n);
    u64 i = 0;
    for (; i + 8 <= n; i += 8) {
        u64 x, y;
        std::memcpy(&x, a + i, 8);
        std::memcpy(&y, b + i, 8);
        if (x != y)
            return i + std::countr_zero(x ^ y) / 8;
    }
    for (; i < n; ++i)
        if (a[i] != b[i])
            return i;
    return n;
}

// The first index in [from, to) of a negative byte, or to.
RIFT_AVX2 u64 FirstNegativeAvx2(const i8* p, u64 from, u64 to) {
    u64 i = from;
    for (; i + 32 <= to; i += 32) {
        u32 m = u32(_mm256_movemask_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i))));
        if (m)
            return i + std::countr_zero(m);
    }
    for (; i < to; ++i)
        if (p[i] < 0)
            return i;
    return to;
}

RIFT_AVX2 void InflateAvx2(const u8* src, u16* dst, u64 n) {
    u64 i = 0;
    for (; i + 16 <= n; i += 16)
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i),
                            _mm256_cvtepu8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i))));
    for (; i < n; ++i)
        dst[i] = src[i];
}

// Narrows units while they fit a byte; returns how many did.
RIFT_AVX2 u64 CompressAvx2(const u16* src, u8* dst, u64 n) {
    u64 i = 0;
    __m256i high = _mm256_set1_epi16(i16(0xff00));
    for (; i + 16 <= n; i += 16) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
        if (!_mm256_testz_si256(v, high))
            break;
        __m128i packed = _mm_packus_epi16(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), packed);
    }
    for (; i < n; ++i) {
        if (src[i] > 0xff)
            return i;
        dst[i] = u8(src[i]);
    }
    return n;
}

} // namespace

u64 KHashCode(u64 array, u64 from, u64 length, u64 initial, u64 basicType) {
    u32 h = u32(initial), n = u32(length);
    u64 f = Index(i64(from));
    switch (u32(basicType)) {
    case TBoolean:
        return Hash<TBoolean>(h, Elements<u8>(array) + f, n);
    case TByte:
        return Hash<TByte>(h, Elements<i8>(array) + f, n);
    case TChar:
        return Hash<TChar>(h, Elements<u16>(array) + f, n);
    case TShort:
        return Hash<TShort>(h, Elements<i16>(array) + f, n);
    default:
        return Hash<TInt>(h, Elements<i32>(array) + f, n);
    }
}

u64 KMismatch(u64 a, u64 aOffset, u64 b, u64 bOffset, u64 length, u64 log2Scale) {
    const u8* pa = reinterpret_cast<const u8*>(a + aOffset);
    const u8* pb = reinterpret_cast<const u8*>(b + bOffset);
    u32 shift = u32(log2Scale);
    u64 bytes = u64(u32(length)) << shift;
    u64 at = MismatchBytes(pa, pb, bytes);
    // Everything matched: the complement of no elements left to check.
    return at == bytes ? u64(u32(-1)) : u64(u32(at >> shift));
}

u64 KLatin1IndexOfChar(u64 value, u64 ch, u64 from, u64 max) {
    i64 f = i32(from), m = i32(max);
    if (f >= m)
        return u64(u32(-1));
    return u64(u32(i32(FindByte(Elements(value), u8(ch), u64(f), u64(m)))));
}

// The first start in [from, max] where s (st > 1 bytes) occurs in v, or -1: 32 starts a step, kept where both its
// first and last byte match, so few are compared in full.
RIFT_AVX2 i64 FindBytesAvx2(const u8* v, i64 from, i64 max, i64 vt, const u8* s, i64 st) {
    __m256i first = _mm256_set1_epi8(char(s[0])), last = _mm256_set1_epi8(char(s[st - 1]));
    i64 i = from;
    for (; i <= max; i += 32) {
        const u8* p = v + i;
        // Past the data only within the page; the lanes beyond max are dropped.
        if (i + 32 + st - 1 > vt && (!PageSafe(p) || !PageSafe(p + st - 1)))
            break;
        u32 m = u32(_mm256_movemask_epi8(
            _mm256_and_si256(_mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p)), first),
                             _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + st - 1)), last))));
        if (max - i < 31)
            m &= u32((u64(1) << (max - i + 1)) - 1);
        for (; m; m &= m - 1) {
            i64 k = std::countr_zero(m);
            i64 j = 1;
            while (j < st - 1 && p[k + j] == s[j])
                ++j;
            if (j >= st - 1)
                return i + k;
        }
    }
    for (; i <= max; ++i) {
        i64 j = 0;
        while (j < st && v[i + j] == s[j])
            ++j;
        if (j == st)
            return i;
    }
    return -1;
}

u64 KLatin1IndexOf(u64 value, u64 valueTo, u64 str, u64 strTo, u64 from) {
    i64 vt = i32(valueTo), st = i32(strTo), f = i32(from);
    if (st == 0)
        return 0;
    if (vt - f < st)
        return u64(u32(-1));
    const u8* v = Elements(value);
    const u8* s = Elements(str);
    u8 first = s[0];
    i64 max = vt - st;
    if (g_avx2 && st > 1)
        return u64(u32(i32(FindBytesAvx2(v, f, max, vt, s, st))));
    for (i64 i = f; i <= max;) {
        i64 hit = FindByte(v, first, u64(i), u64(max + 1));
        if (hit < 0)
            break;
        i64 k = 1;
        while (k < st && v[hit + k] == s[k])
            ++k;
        if (k == st)
            return u64(u32(i32(hit)));
        i = hit + 1;
    }
    return u64(u32(-1));
}

u64 KLatin1IndexOfAll(u64 value, u64 str) { return KLatin1IndexOf(value, Length(value), str, Length(str), 0); }

u64 KLatin1Equals(u64 a, u64 b) {
    u32 n = Length(a);
    return n == Length(b) && MismatchBytes(Elements(a), Elements(b), n) == n;
}

u64 KLatin1CompareTo(u64 a, u64 b) {
    u32 la = Length(a), lb = Length(b), lim = la < lb ? la : lb;
    u64 k = MismatchBytes(Elements(a), Elements(b), lim);
    i32 r = k == lim ? i32(la) - i32(lb) : i32(Elements(a)[k]) - i32(Elements(b)[k]);
    return u64(u32(r));
}

u64 KUtf16IndexOfChar(u64 value, u64 ch, u64 from, u64 max) {
    i64 f = i32(from), m = i32(max);
    if (f >= m)
        return u64(u32(-1));
    const u16* p = Elements<u16>(value);
    u16 c = u16(ch);
    i64 r = -1;
    if (u32(ch) > 0xffff)
        r = -1;
    else if (g_avx2)
        r = FindUnitAvx2(p, c, u64(f), u64(m));
    else
        for (i64 i = f; i < m; ++i)
            if (p[i] == c) {
                r = i;
                break;
            }
    return u64(u32(i32(r)));
}

namespace {

i64 FindUnit(const u16* p, u16 c, u64 from, u64 to) {
    if (from >= to)
        return -1;
    if (g_avx2)
        return FindUnitAvx2(p, c, from, to);
    for (u64 i = from; i < to; ++i)
        if (p[i] == c)
            return i64(i);
    return -1;
}

// The first match of needle[0, nTo) in UTF-16 hay[from, hTo), in units, or -1.
template <typename N> i64 Utf16Search(const u16* hay, i64 hTo, const N* needle, i64 nTo, i64 from) {
    if (nTo == 0)
        return 0;
    if (hTo - from < nTo)
        return -1;
    u16 first = u16(needle[0]);
    i64 max = hTo - nTo;
    for (i64 i = from; i <= max;) {
        i64 hit = FindUnit(hay, first, u64(i), u64(max + 1));
        if (hit < 0)
            return -1;
        i64 k = 1;
        while (k < nTo && hay[hit + k] == u16(needle[k]))
            ++k;
        if (k == nTo)
            return hit;
        i = hit + 1;
    }
    return -1;
}

u64 Result(i64 r) { return u64(u32(i32(r))); }

} // namespace

u64 KUtf16IndexOf(u64 value, u64 valueTo, u64 str, u64 strTo, u64 from) {
    return Result(Utf16Search(Elements<u16>(value), i32(valueTo), Elements<u16>(str), i32(strTo), i32(from)));
}

u64 KUtf16IndexOfAll(u64 value, u64 str) {
    return Result(Utf16Search(Elements<u16>(value), Length(value) >> 1, Elements<u16>(str), Length(str) >> 1, 0));
}

u64 KUtf16IndexOfLatin1(u64 value, u64 valueTo, u64 str, u64 strTo, u64 from) {
    return Result(Utf16Search(Elements<u16>(value), i32(valueTo), Elements<u8>(str), i32(strTo), i32(from)));
}

u64 KUtf16IndexOfLatin1All(u64 value, u64 str) {
    return Result(Utf16Search(Elements<u16>(value), Length(value) >> 1, Elements<u8>(str), Length(str), 0));
}

u64 KCountPositives(u64 bytes, u64 offset, u64 length) {
    u64 off = Index(i64(offset)), n = u64(u32(length));
    const i8* p = Elements<i8>(bytes);
    u64 at;
    if (g_avx2) {
        at = FirstNegativeAvx2(p, off, off + n);
    } else {
        at = off + n;
        for (u64 i = off; i < off + n; ++i)
            if (p[i] < 0) {
                at = i;
                break;
            }
    }
    return u64(u32(at - off));
}

u64 KInflate(u64 src, u64 srcOffset, u64 dst, u64 dstOffset, u64 length) {
    const u8* s = Elements(src) + Index(i64(srcOffset));
    u16* d = Elements<u16>(dst) + Index(i64(dstOffset));
    u64 n = u64(u32(length));
    if (g_avx2)
        InflateAvx2(s, d, n);
    else
        for (u64 i = 0; i < n; ++i)
            d[i] = s[i];
    return 0;
}

u64 KCompress(u64 src, u64 srcOffset, u64 dst, u64 dstOffset, u64 length) {
    const u16* s = Elements<u16>(src) + Index(i64(srcOffset));
    u8* d = Elements(dst) + Index(i64(dstOffset));
    u64 n = u64(u32(length));
    if (g_avx2)
        return CompressAvx2(s, d, n);
    for (u64 i = 0; i < n; ++i) {
        if (s[i] > 0xff)
            return i;
        d[i] = u8(s[i]);
    }
    return n;
}

} // namespace Rift::Runtime
