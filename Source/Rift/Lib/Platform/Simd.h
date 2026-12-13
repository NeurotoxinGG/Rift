#pragma once

// 16-byte vectors over the baseline of each target: SSE2 on x86-64, NEON on AArch64, scalar elsewhere.
// Comparison masks carry one bit per byte lane in SSE2 form; on NEON four bits per lane, so lane positions are
// recovered through FirstLane/LastLane.

#include "Rift/Lib/Platform/Cpu.h"

#include <bit>
#include <cstring>

#if defined(RIFT_X64)
#include <immintrin.h>
#elif defined(RIFT_ARM64)
#include <arm_neon.h>
#endif

namespace Rift::Lib::Simd {

#if defined(RIFT_X64)

struct V {
    __m128i v;
};
using Mask = u32;
inline constexpr u32 LaneBits = 1;

RIFT_INLINE V Load(const void* p) { return {_mm_loadu_si128(static_cast<const __m128i*>(p))}; }
RIFT_INLINE void Store(void* p, V a) { _mm_storeu_si128(static_cast<__m128i*>(p), a.v); }
RIFT_INLINE V Splat8(u8 x) { return {_mm_set1_epi8(char(x))}; }
RIFT_INLINE V Splat16(u16 x) { return {_mm_set1_epi16(short(x))}; }
RIFT_INLINE V Or(V a, V b) { return {_mm_or_si128(a.v, b.v)}; }
RIFT_INLINE V Xor(V a, V b) { return {_mm_xor_si128(a.v, b.v)}; }
RIFT_INLINE V Eq8(V a, V b) { return {_mm_cmpeq_epi8(a.v, b.v)}; }
RIFT_INLINE V Eq16(V a, V b) { return {_mm_cmpeq_epi16(a.v, b.v)}; }
// Byte mask of a lane-wise comparison result or of the sign bits of each byte.
RIFT_INLINE Mask Bits(V a) { return u32(_mm_movemask_epi8(a.v)); }
RIFT_INLINE Mask EqMask8(V a, V b) { return Bits(Eq8(a, b)); }
RIFT_INLINE Mask EqMask16(V a, V b) { return Bits(Eq16(a, b)); }
RIFT_INLINE Mask SignMask8(V a) { return Bits(a); }
RIFT_INLINE constexpr Mask FullMask() { return 0xffff; }
RIFT_INLINE u32 FirstByte(Mask m) { return u32(std::countr_zero(m)); }
RIFT_INLINE u32 LastByte(Mask m) { return 31u - u32(std::countl_zero(m)); }
RIFT_INLINE Mask ClearFirst(Mask m) { return m & (m - 1); }
// Keeps one mask bit per 16-bit lane.
RIFT_INLINE Mask EvenLanes(Mask m) { return m & 0x5555; }
// Latin-1 bytes widened to UTF-16 code units: low 8 bytes and high 8 bytes.
RIFT_INLINE V WidenLo(V a) { return {_mm_unpacklo_epi8(a.v, _mm_setzero_si128())}; }
RIFT_INLINE V WidenHi(V a) { return {_mm_unpackhi_epi8(a.v, _mm_setzero_si128())}; }
// Narrows two vectors of code units known to be below 256 into one of bytes.
RIFT_INLINE V Narrow(V lo, V hi) { return {_mm_packus_epi16(lo.v, hi.v)}; }
// Mask of code units above 0xff.
RIFT_INLINE Mask Above255(V a) {
    return Bits({_mm_cmpeq_epi8(_mm_and_si128(a.v, _mm_set1_epi16(-256)), _mm_setzero_si128())}) ^ 0xffff;
}

#elif defined(RIFT_ARM64)

struct V {
    uint8x16_t v;
};
using Mask = u64;
inline constexpr u32 LaneBits = 4;

RIFT_INLINE V Load(const void* p) { return {vld1q_u8(static_cast<const u8*>(p))}; }
RIFT_INLINE void Store(void* p, V a) { vst1q_u8(static_cast<u8*>(p), a.v); }
RIFT_INLINE V Splat8(u8 x) { return {vdupq_n_u8(x)}; }
RIFT_INLINE V Splat16(u16 x) { return {vreinterpretq_u8_u16(vdupq_n_u16(x))}; }
RIFT_INLINE V Or(V a, V b) { return {vorrq_u8(a.v, b.v)}; }
RIFT_INLINE V Xor(V a, V b) { return {veorq_u8(a.v, b.v)}; }
RIFT_INLINE V Eq8(V a, V b) { return {vceqq_u8(a.v, b.v)}; }
RIFT_INLINE V Eq16(V a, V b) { return {vreinterpretq_u8_u16(vceqq_u16(vreinterpretq_u16_u8(a.v), vreinterpretq_u16_u8(b.v)))}; }
RIFT_INLINE Mask Bits(V a) {
    return vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(a.v), 4)), 0);
}
RIFT_INLINE Mask EqMask8(V a, V b) { return Bits(Eq8(a, b)); }
RIFT_INLINE Mask EqMask16(V a, V b) { return Bits(Eq16(a, b)); }
RIFT_INLINE Mask SignMask8(V a) { return Bits({vreinterpretq_u8_s8(vshrq_n_s8(vreinterpretq_s8_u8(a.v), 7))}); }
RIFT_INLINE constexpr Mask FullMask() { return ~u64(0); }
RIFT_INLINE u32 FirstByte(Mask m) { return u32(std::countr_zero(m)) >> 2; }
RIFT_INLINE u32 LastByte(Mask m) { return (63u - u32(std::countl_zero(m))) >> 2; }
RIFT_INLINE Mask ClearFirst(Mask m) { return m & ~(u64(0xf) << (std::countr_zero(m) & ~3)); }
RIFT_INLINE Mask EvenLanes(Mask m) { return m & 0x0f0f0f0f0f0f0f0full; }
RIFT_INLINE V WidenLo(V a) { return {vreinterpretq_u8_u16(vmovl_u8(vget_low_u8(a.v)))}; }
RIFT_INLINE V WidenHi(V a) { return {vreinterpretq_u8_u16(vmovl_high_u8(a.v))}; }
RIFT_INLINE V Narrow(V lo, V hi) {
    return {vcombine_u8(vmovn_u16(vreinterpretq_u16_u8(lo.v)), vmovn_u16(vreinterpretq_u16_u8(hi.v)))};
}
RIFT_INLINE Mask Above255(V a) { return Bits({vreinterpretq_u8_u16(vcgtq_u16(vreinterpretq_u16_u8(a.v), vdupq_n_u16(0xff)))}); }

#else

struct V {
    u8 b[16];
};
using Mask = u32;
inline constexpr u32 LaneBits = 1;

RIFT_INLINE V Load(const void* p) {
    V r;
    std::memcpy(r.b, p, 16);
    return r;
}
RIFT_INLINE void Store(void* p, V a) { std::memcpy(p, a.b, 16); }
RIFT_INLINE V Splat8(u8 x) {
    V r;
    std::memset(r.b, x, 16);
    return r;
}
RIFT_INLINE V Splat16(u16 x) {
    V r;
    for (int i = 0; i < 16; i += 2)
        std::memcpy(r.b + i, &x, 2);
    return r;
}
RIFT_INLINE V Or(V a, V b) {
    for (int i = 0; i < 16; ++i)
        a.b[i] |= b.b[i];
    return a;
}
RIFT_INLINE V Xor(V a, V b) {
    for (int i = 0; i < 16; ++i)
        a.b[i] ^= b.b[i];
    return a;
}
RIFT_INLINE V Eq8(V a, V b) {
    for (int i = 0; i < 16; ++i)
        a.b[i] = a.b[i] == b.b[i] ? 0xff : 0;
    return a;
}
RIFT_INLINE V Eq16(V a, V b) {
    for (int i = 0; i < 16; i += 2) {
        u8 e = a.b[i] == b.b[i] && a.b[i + 1] == b.b[i + 1] ? 0xff : 0;
        a.b[i] = a.b[i + 1] = e;
    }
    return a;
}
RIFT_INLINE Mask Bits(V a) {
    Mask m = 0;
    for (int i = 0; i < 16; ++i)
        m |= Mask(a.b[i] >> 7) << i;
    return m;
}
RIFT_INLINE Mask EqMask8(V a, V b) { return Bits(Eq8(a, b)); }
RIFT_INLINE Mask EqMask16(V a, V b) { return Bits(Eq16(a, b)); }
RIFT_INLINE Mask SignMask8(V a) { return Bits(a); }
RIFT_INLINE constexpr Mask FullMask() { return 0xffff; }
RIFT_INLINE u32 FirstByte(Mask m) { return u32(std::countr_zero(m)); }
RIFT_INLINE u32 LastByte(Mask m) { return 31u - u32(std::countl_zero(m)); }
RIFT_INLINE Mask ClearFirst(Mask m) { return m & (m - 1); }
RIFT_INLINE Mask EvenLanes(Mask m) { return m & 0x5555; }
RIFT_INLINE V WidenLo(V a) {
    V r;
    for (int i = 0; i < 8; ++i)
        r.b[2 * i] = a.b[i], r.b[2 * i + 1] = 0;
    return r;
}
RIFT_INLINE V WidenHi(V a) {
    V r;
    for (int i = 0; i < 8; ++i)
        r.b[2 * i] = a.b[8 + i], r.b[2 * i + 1] = 0;
    return r;
}
RIFT_INLINE V Narrow(V lo, V hi) {
    V r;
    for (int i = 0; i < 8; ++i)
        r.b[i] = lo.b[2 * i], r.b[8 + i] = hi.b[2 * i];
    return r;
}
RIFT_INLINE Mask Above255(V a) {
    Mask m = 0;
    for (int i = 0; i < 16; i += 2)
        if (a.b[i + 1])
            m |= Mask(3) << i;
    return m;
}

#endif

} // namespace Rift::Lib::Simd
