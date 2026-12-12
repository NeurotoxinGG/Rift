#include "Rift/Lib/Kernels/Search.h"

#include "Rift/Lib/Kernels/SearchAvx2.h"
#include "Rift/Lib/Platform/Simd.h"

#include <cstring>

namespace Rift::Lib::Kernels {

using namespace Simd;

namespace {

#if defined(RIFT_X64)
const bool HasAvx2 = Cpu().avx2;
#define RIFT_WIDE(n, bytes) ((n) >= (bytes) && HasAvx2)
#else
#define RIFT_WIDE(n, bytes) false
#endif

} // namespace

i64 FindU8(const u8* p, usize n, u8 c) {
#if defined(RIFT_X64)
    if (RIFT_WIDE(n, 64))
        return Avx2::FindU8(p, n, c);
#endif
    if (n < 16) {
        for (usize i = 0; i < n; ++i)
            if (p[i] == c)
                return i64(i);
        return -1;
    }
    V k = Splat8(c);
    usize i = 0;
    for (; i + 32 <= n; i += 32) {
        Mask a = EqMask8(Load(p + i), k), b = EqMask8(Load(p + i + 16), k);
        if (a | b)
            return i64(a ? i + FirstByte(a) : i + 16 + FirstByte(b));
    }
    for (; i + 16 <= n; i += 16)
        if (Mask m = EqMask8(Load(p + i), k))
            return i64(i + FirstByte(m));
    if (i < n)
        if (Mask m = EqMask8(Load(p + n - 16), k))
            return i64(n - 16 + FirstByte(m));
    return -1;
}

i64 FindU16(const u16* p, usize n, u16 c) {
#if defined(RIFT_X64)
    if (RIFT_WIDE(n, 32))
        return Avx2::FindU16(p, n, c);
#endif
    if (n < 8) {
        for (usize i = 0; i < n; ++i)
            if (p[i] == c)
                return i64(i);
        return -1;
    }
    V k = Splat16(c);
    usize i = 0;
    for (; i + 16 <= n; i += 16) {
        Mask a = EqMask16(Load(p + i), k), b = EqMask16(Load(p + i + 8), k);
        if (a | b)
            return i64(a ? i + FirstByte(a) / 2 : i + 8 + FirstByte(b) / 2);
    }
    for (; i + 8 <= n; i += 8)
        if (Mask m = EqMask16(Load(p + i), k))
            return i64(i + FirstByte(m) / 2);
    if (i < n)
        if (Mask m = EqMask16(Load(p + n - 8), k))
            return i64(n - 8 + FirstByte(m) / 2);
    return -1;
}

i64 FindLastU8(const u8* p, usize n, u8 c) {
    usize i = n;
    if (n >= 16) {
        V k = Splat8(c);
        for (; i >= 16; i -= 16)
            if (Mask m = EqMask8(Load(p + i - 16), k))
                return i64(i - 16 + LastByte(m));
    }
    while (i > 0)
        if (p[--i] == c)
            return i64(i);
    return -1;
}

i64 FindLastU16(const u16* p, usize n, u16 c) {
    usize i = n;
    if (n >= 8) {
        V k = Splat16(c);
        for (; i >= 8; i -= 8)
            if (Mask m = EqMask16(Load(p + i - 8), k))
                return i64(i - 8 + LastByte(m) / 2);
    }
    while (i > 0)
        if (p[--i] == c)
            return i64(i);
    return -1;
}

namespace {

template <typename H, typename N> RIFT_INLINE bool Same(const H* h, const N* n, usize m) {
    if constexpr (sizeof(H) == sizeof(N)) {
        return std::memcmp(h, n, m * sizeof(H)) == 0;
    } else {
        for (usize i = 0; i < m; ++i)
            if (h[i] != n[i])
                return false;
        return true;
    }
}

template <typename H, typename N> i64 SearchScalar(const H* hay, usize from, usize n, const N* needle, usize m) {
    H first = H(needle[0]);
    for (usize i = from; i + m <= n; ++i)
        if (hay[i] == first && Same(hay + i + 1, needle + 1, m - 1))
            return i64(i);
    return -1;
}

} // namespace

// Candidates must match both the first and the last needle unit; only those are compared in full.
i64 Search8(const u8* hay, usize n, const u8* needle, usize m) {
    if (m > n)
        return -1;
    if (m == 1)
        return FindU8(hay, n, needle[0]);
    V first = Splat8(needle[0]), last = Splat8(needle[m - 1]);
    usize i = 0;
    for (; i + m - 1 + 16 <= n; i += 16) {
        Mask c = EqMask8(Load(hay + i), first) & EqMask8(Load(hay + i + m - 1), last);
        while (c) {
            usize k = i + FirstByte(c);
            if (Same(hay + k + 1, needle + 1, m - 2))
                return i64(k);
            c = ClearFirst(c);
        }
    }
    return SearchScalar(hay, i, n, needle, m);
}

i64 Search16(const u16* hay, usize n, const u16* needle, usize m) {
    if (m > n)
        return -1;
    if (m == 1)
        return FindU16(hay, n, needle[0]);
    V first = Splat16(needle[0]), last = Splat16(needle[m - 1]);
    usize i = 0;
    for (; i + m - 1 + 8 <= n; i += 8) {
        Mask c = EvenLanes(EqMask16(Load(hay + i), first) & EqMask16(Load(hay + i + m - 1), last));
        while (c) {
            usize k = i + FirstByte(c) / 2;
            if (Same(hay + k + 1, needle + 1, m - 2))
                return i64(k);
            c = ClearFirst(c);
        }
    }
    return SearchScalar(hay, i, n, needle, m);
}

i64 Search16x8(const u16* hay, usize n, const u8* needle, usize m) {
    if (m > n)
        return -1;
    if (m == 1)
        return FindU16(hay, n, needle[0]);
    V first = Splat16(needle[0]), last = Splat16(needle[m - 1]);
    usize i = 0;
    for (; i + m - 1 + 8 <= n; i += 8) {
        Mask c = EvenLanes(EqMask16(Load(hay + i), first) & EqMask16(Load(hay + i + m - 1), last));
        while (c) {
            usize k = i + FirstByte(c) / 2;
            if (Same(hay + k + 1, needle + 1, m - 2))
                return i64(k);
            c = ClearFirst(c);
        }
    }
    return SearchScalar(hay, i, n, needle, m);
}

usize MismatchBytes(const void* av, const void* bv, usize n) {
    auto* a = static_cast<const u8*>(av);
    auto* b = static_cast<const u8*>(bv);
#if defined(RIFT_X64)
    if (RIFT_WIDE(n, 64))
        return Avx2::MismatchBytes(a, b, n);
#endif
    if (n >= 16) {
        usize i = 0;
        for (; i + 32 <= n; i += 32) {
            Mask x = EqMask8(Load(a + i), Load(b + i)) ^ FullMask();
            Mask y = EqMask8(Load(a + i + 16), Load(b + i + 16)) ^ FullMask();
            if (x | y)
                return x ? i + FirstByte(x) : i + 16 + FirstByte(y);
        }
        for (; i + 16 <= n; i += 16)
            if (Mask x = EqMask8(Load(a + i), Load(b + i)) ^ FullMask())
                return i + FirstByte(x);
        if (i < n)
            if (Mask x = EqMask8(Load(a + n - 16), Load(b + n - 16)) ^ FullMask())
                return n - 16 + FirstByte(x);
        return n;
    }
    usize i = 0;
    if (n >= 8) {
        u64 x, y;
        std::memcpy(&x, a, 8);
        std::memcpy(&y, b, 8);
        if (x != y)
            return usize(std::countr_zero(x ^ y)) >> 3;
        std::memcpy(&x, a + n - 8, 8);
        std::memcpy(&y, b + n - 8, 8);
        return x == y ? n : n - 8 + (usize(std::countr_zero(x ^ y)) >> 3);
    }
    if (n >= 4) {
        u32 x, y;
        std::memcpy(&x, a, 4);
        std::memcpy(&y, b, 4);
        if (x != y)
            return usize(std::countr_zero(x ^ y)) >> 3;
        i = 4;
    }
    for (; i < n; ++i)
        if (a[i] != b[i])
            return i;
    return n;
}

usize CountPositives(const u8* p, usize n) {
    usize i = 0;
    for (; i + 32 <= n; i += 32) {
        V a = Load(p + i), b = Load(p + i + 16);
        if (SignMask8(Or(a, b))) {
            if (Mask m = SignMask8(a))
                return i + FirstByte(m);
            return i + 16 + FirstByte(SignMask8(b));
        }
    }
    for (; i + 16 <= n; i += 16)
        if (Mask m = SignMask8(Load(p + i)))
            return i + FirstByte(m);
    for (; i < n; ++i)
        if (p[i] & 0x80)
            return i;
    return n;
}

usize FirstNonLatin1(const u16* p, usize n) {
    usize i = 0;
    for (; i + 8 <= n; i += 8)
        if (Mask m = Above255(Load(p + i)))
            return i + FirstByte(m) / 2;
    for (; i < n; ++i)
        if (p[i] > 0xff)
            return i;
    return n;
}

usize FirstNonAscii16(const u16* p, usize n) {
    usize i = 0;
    for (; i + 8 <= n; i += 8) {
        u64 x, y;
        std::memcpy(&x, p + i, 8);
        std::memcpy(&y, p + i + 4, 8);
        if ((x | y) & 0xff80ff80ff80ff80ull)
            break;
    }
    for (; i < n; ++i)
        if (p[i] > 0x7f)
            return i;
    return n;
}

void FillPattern(void* dst, usize n, const void* elem, usize size) {
    auto* d = static_cast<u8*>(dst);
    usize bytes = n * size;
    if (size == 1) {
        std::memset(d, *static_cast<const u8*>(elem), bytes);
        return;
    }
    if (bytes >= 16) {
        u8 pattern[16];
        for (usize i = 0; i < 16; i += size)
            std::memcpy(pattern + i, elem, size);
        V v = Load(pattern);
        usize i = 0;
        for (; i + 64 <= bytes; i += 64) {
            Store(d + i, v);
            Store(d + i + 16, v);
            Store(d + i + 32, v);
            Store(d + i + 48, v);
        }
        for (; i + 16 <= bytes; i += 16)
            Store(d + i, v);
        if (i < bytes)
            Store(d + bytes - 16, v);
        return;
    }
    for (usize i = 0; i < bytes; i += size)
        std::memcpy(d + i, elem, size);
}

void Inflate(const u8* src, u16* dst, usize n) {
    usize i = 0;
    for (; i + 16 <= n; i += 16) {
        V a = Load(src + i);
        Store(dst + i, WidenLo(a));
        Store(dst + i + 8, WidenHi(a));
    }
    for (; i < n; ++i)
        dst[i] = src[i];
}

usize Compress(const u16* src, u8* dst, usize n) {
    usize i = 0;
    for (; i + 16 <= n; i += 16) {
        V lo = Load(src + i), hi = Load(src + i + 8);
        if (Above255(Or(lo, hi)))
            break;
        Store(dst + i, Narrow(lo, hi));
    }
    for (; i < n; ++i) {
        if (src[i] > 0xff)
            return i;
        dst[i] = u8(src[i]);
    }
    return n;
}

} // namespace Rift::Lib::Kernels
