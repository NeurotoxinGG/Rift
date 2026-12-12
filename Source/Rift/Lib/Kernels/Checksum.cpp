#include "Rift/Lib/Kernels/Checksum.h"

#include "Rift/Lib/Platform/Cpu.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

#if defined(RIFT_X64)
#include <immintrin.h>
#endif

namespace Rift::Lib::Kernels {

namespace {

// Slicing-by-8 tables for a reflected polynomial.
struct Slice8 {
    u32 t[8][256];
    constexpr explicit Slice8(u32 poly) : t{} {
        for (u32 i = 0; i < 256; ++i) {
            u32 c = i;
            for (int k = 0; k < 8; ++k)
                c = c & 1 ? poly ^ (c >> 1) : c >> 1;
            t[0][i] = c;
        }
        for (u32 i = 0; i < 256; ++i)
            for (int s = 1; s < 8; ++s)
                t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 0xff];
    }
};

constexpr Slice8 CrcTab(0xedb88320u);
constexpr Slice8 CrccTab(0x82f63b78u);

u32 Slice(const Slice8& s, u32 c, const u8* p, usize n) {
    for (; n >= 8; p += 8, n -= 8) {
        u32 a, b;
        std::memcpy(&a, p, 4);
        std::memcpy(&b, p + 4, 4);
        a ^= c;
        c = s.t[7][a & 0xff] ^ s.t[6][(a >> 8) & 0xff] ^ s.t[5][(a >> 16) & 0xff] ^ s.t[4][a >> 24] ^
            s.t[3][b & 0xff] ^ s.t[2][(b >> 8) & 0xff] ^ s.t[1][(b >> 16) & 0xff] ^ s.t[0][b >> 24];
    }
    while (n--)
        c = s.t[0][(c ^ *p++) & 0xff] ^ (c >> 8);
    return c;
}

#if defined(RIFT_X64)

// Carry-less multiply folding (Intel's "Fast CRC Computation Using PCLMULQDQ"), on the un-inverted register.
// n is a multiple of 16 and at least 64.
RIFT_CLMUL u32 FoldCrc32(u32 crc, const u8* p, usize n) {
    alignas(16) static const u64 K1K2[] = {0x0154442bd4, 0x01c6e41596};
    alignas(16) static const u64 K3K4[] = {0x01751997d0, 0x00ccaa009e};
    alignas(16) static const u64 K5K0[] = {0x0163cd6124, 0};
    alignas(16) static const u64 Poly[] = {0x01db710641, 0x01f7011641};
    auto load = [](const u8* q) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(q)); };
    __m128i x1 = _mm_xor_si128(load(p), _mm_cvtsi32_si128(i32(crc)));
    __m128i x2 = load(p + 16), x3 = load(p + 32), x4 = load(p + 48);
    __m128i k = _mm_load_si128(reinterpret_cast<const __m128i*>(K1K2));
    p += 64;
    n -= 64;
    auto fold = [](__m128i x, __m128i kk, __m128i y) {
        return _mm_xor_si128(_mm_xor_si128(_mm_clmulepi64_si128(x, kk, 0x00), _mm_clmulepi64_si128(x, kk, 0x11)), y);
    };
    for (; n >= 64; p += 64, n -= 64) {
        x1 = fold(x1, k, load(p));
        x2 = fold(x2, k, load(p + 16));
        x3 = fold(x3, k, load(p + 32));
        x4 = fold(x4, k, load(p + 48));
    }
    k = _mm_load_si128(reinterpret_cast<const __m128i*>(K3K4));
    x1 = fold(x1, k, x2);
    x1 = fold(x1, k, x3);
    x1 = fold(x1, k, x4);
    for (; n >= 16; p += 16, n -= 16)
        x1 = fold(x1, k, load(p));
    __m128i mask = _mm_setr_epi32(-1, 0, -1, 0);
    x2 = _mm_clmulepi64_si128(x1, k, 0x10);
    x1 = _mm_xor_si128(_mm_srli_si128(x1, 8), x2);
    k = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(K5K0));
    x2 = _mm_srli_si128(x1, 4);
    x1 = _mm_xor_si128(_mm_clmulepi64_si128(_mm_and_si128(x1, mask), k, 0x00), x2);
    k = _mm_load_si128(reinterpret_cast<const __m128i*>(Poly));
    x2 = _mm_clmulepi64_si128(_mm_and_si128(x1, mask), k, 0x10);
    x2 = _mm_clmulepi64_si128(_mm_and_si128(x2, mask), k, 0x00);
    return u32(_mm_extract_epi32(_mm_xor_si128(x1, x2), 1));
}

RIFT_SSE42 u32 HwCrc32c(u32 c, const u8* p, usize n) {
    for (; n && (reinterpret_cast<uintptr_t>(p) & 7); --n)
        c = _mm_crc32_u8(c, *p++);
    u64 c64 = c;
    for (; n >= 8; p += 8, n -= 8) {
        u64 v;
        std::memcpy(&v, p, 8);
        c64 = _mm_crc32_u64(c64, v);
    }
    c = u32(c64);
    while (n--)
        c = _mm_crc32_u8(c, *p++);
    return c;
}

// Adler-32 over 32-byte steps: s1 via SAD, s2 via weighted byte sums (zlib's adler32_simd).
RIFT_SSE42 u32 SimdAdler(u32 adler, const u8* p, usize n) {
    u32 s1 = adler & 0xffff, s2 = adler >> 16;
    const __m128i tap1 = _mm_setr_epi8(32, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17);
    const __m128i tap2 = _mm_setr_epi8(16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1);
    const __m128i zero = _mm_setzero_si128(), ones = _mm_set1_epi16(1);
    usize blocks = n / 32;
    n -= blocks * 32;
    while (blocks) {
        usize m = std::min<usize>(blocks, 5552 / 32);
        blocks -= m;
        __m128i ps = _mm_set_epi32(0, 0, 0, i32(s1 * u32(m)));
        __m128i v2 = _mm_set_epi32(0, 0, 0, i32(s2));
        __m128i v1 = zero;
        do {
            __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
            __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16));
            ps = _mm_add_epi32(ps, v1);
            v1 = _mm_add_epi32(v1, _mm_add_epi32(_mm_sad_epu8(a, zero), _mm_sad_epu8(b, zero)));
            v2 = _mm_add_epi32(v2, _mm_madd_epi16(_mm_maddubs_epi16(a, tap1), ones));
            v2 = _mm_add_epi32(v2, _mm_madd_epi16(_mm_maddubs_epi16(b, tap2), ones));
            p += 32;
        } while (--m);
        v2 = _mm_add_epi32(v2, _mm_slli_epi32(ps, 5));
        auto hsum = [](__m128i v) {
            v = _mm_add_epi32(v, _mm_shuffle_epi32(v, _MM_SHUFFLE(2, 3, 0, 1)));
            v = _mm_add_epi32(v, _mm_shuffle_epi32(v, _MM_SHUFFLE(1, 0, 3, 2)));
            return u32(_mm_cvtsi128_si32(v));
        };
        s1 = (s1 + hsum(v1)) % 65521;
        s2 = hsum(v2) % 65521;
    }
    while (n--) {
        s1 += *p++;
        s2 += s1;
    }
    return (s2 % 65521) << 16 | (s1 % 65521);
}

#endif

u32 ScalarAdler(u32 adler, const u8* p, usize n) {
    u32 a = adler & 0xffff, b = adler >> 16;
    while (n) {
        usize chunk = std::min<usize>(n, 5552);
        n -= chunk;
        for (; chunk >= 8; chunk -= 8, p += 8)
            for (int i = 0; i < 8; ++i) {
                a += p[i];
                b += a;
            }
        while (chunk--) {
            a += *p++;
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    return b << 16 | a;
}

#if defined(RIFT_X64)
const bool HasClmul = Cpu().pclmul && Cpu().sse42;
const bool HasSse42 = Cpu().sse42;
#endif

} // namespace

u32 Crc32(u32 crc, const u8* p, usize n) {
    u32 c = ~crc;
#if defined(RIFT_X64)
    if (n >= 64 && HasClmul) {
        usize m = n & ~usize(15);
        c = FoldCrc32(c, p, m);
        p += m;
        n -= m;
    }
#endif
    return ~Slice(CrcTab, c, p, n);
}

u32 Crc32cRaw(u32 crc, const u8* p, usize n) {
#if defined(RIFT_X64)
    if (HasSse42)
        return HwCrc32c(crc, p, n);
#endif
    return Slice(CrccTab, crc, p, n);
}

u32 Adler32(u32 adler, const u8* p, usize n) {
#if defined(RIFT_X64)
    if (n >= 64 && HasSse42)
        return SimdAdler(adler, p, n);
#endif
    return ScalarAdler(adler, p, n);
}

} // namespace Rift::Lib::Kernels
