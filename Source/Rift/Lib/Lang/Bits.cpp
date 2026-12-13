#include "Rift/Lib/Core/Abi.h"
#include "Rift/Lib/Core/Tables.h"
#include "Rift/Lib/Platform/Cpu.h"

#include <bit>

#if defined(RIFT_X64)
#include <immintrin.h>
#endif

using namespace Rift;
using namespace Rift::Lib;

// Integer, Long, Short, Character and Math scalar helpers. All are a few instructions: the JIT inlines the Java
// versions already, so these are exported for the compiler's own lowering and not registered as natives.

namespace {

template <typename U> U Compress(U x, U m) {
#if defined(RIFT_X64)
    if (Cpu().bmi2) {
        if constexpr (sizeof(U) == 8)
            return U(_pext_u64(x, m));
        else
            return U(_pext_u32(x, m));
    }
#endif
    U r = 0;
    for (U bit = 1; m; m &= m - 1, bit <<= 1)
        if (x & m & (~m + 1))
            r |= bit;
    return r;
}

template <typename U> U Expand(U x, U m) {
#if defined(RIFT_X64)
    if (Cpu().bmi2) {
        if constexpr (sizeof(U) == 8)
            return U(_pdep_u64(x, m));
        else
            return U(_pdep_u32(x, m));
    }
#endif
    U r = 0;
    for (U bit = 1; m; m &= m - 1, bit <<= 1)
        if (x & bit)
            r |= m & (~m + 1);
    return r;
}

template <typename U> U Reverse(U x) {
    U r = 0;
    for (unsigned i = 0; i < sizeof(U) * 8; ++i, x >>= 1)
        r = (r << 1) | (x & 1);
    return r;
}

u64 DivZero(VmThread* t) { return Throw(*t, "java/lang/ArithmeticException", "/ by zero"); }

} // namespace

extern "C" {

i32 RiftIntBitCount(i32 x) { return std::popcount(u32(x)); }
i32 RiftIntNlz(i32 x) { return std::countl_zero(u32(x)); }
i32 RiftIntNtz(i32 x) { return std::countr_zero(u32(x)); }
i32 RiftIntReverse(i32 x) { return i32(Reverse(u32(x))); }
i32 RiftIntReverseBytes(i32 x) { return i32(std::byteswap(u32(x))); }
i32 RiftIntRotl(i32 x, i32 d) { return i32(std::rotl(u32(x), d & 31)); }
i32 RiftIntRotr(i32 x, i32 d) { return i32(std::rotr(u32(x), d & 31)); }
i32 RiftIntHighestOneBit(i32 x) { return x ? i32(u32(1) << (31 - std::countl_zero(u32(x)))) : 0; }
i32 RiftIntLowestOneBit(i32 x) { return i32(u32(x) & (0u - u32(x))); }
i32 RiftIntSignum(i32 x) { return (x > 0) - (x < 0); }
i32 RiftIntCompare(i32 a, i32 b) { return (a > b) - (a < b); }
i32 RiftIntCompareUnsigned(i32 a, i32 b) { return (u32(a) > u32(b)) - (u32(a) < u32(b)); }
i32 RiftIntCompress(i32 x, i32 m) { return i32(Compress(u32(x), u32(m))); }
i32 RiftIntExpand(i32 x, i32 m) { return i32(Expand(u32(x), u32(m))); }

i32 RiftLongBitCount(i64 x) { return std::popcount(u64(x)); }
i32 RiftLongNlz(i64 x) { return std::countl_zero(u64(x)); }
i32 RiftLongNtz(i64 x) { return std::countr_zero(u64(x)); }
i64 RiftLongReverse(i64 x) { return i64(Reverse(u64(x))); }
i64 RiftLongReverseBytes(i64 x) { return i64(std::byteswap(u64(x))); }
i64 RiftLongRotl(i64 x, i32 d) { return i64(std::rotl(u64(x), d & 63)); }
i64 RiftLongRotr(i64 x, i32 d) { return i64(std::rotr(u64(x), d & 63)); }
i64 RiftLongHighestOneBit(i64 x) { return x ? i64(u64(1) << (63 - std::countl_zero(u64(x)))) : 0; }
i64 RiftLongLowestOneBit(i64 x) { return i64(u64(x) & (0ull - u64(x))); }
i32 RiftLongSignum(i64 x) { return (x > 0) - (x < 0); }
i32 RiftLongCompare(i64 a, i64 b) { return (a > b) - (a < b); }
i32 RiftLongCompareUnsigned(i64 a, i64 b) { return (u64(a) > u64(b)) - (u64(a) < u64(b)); }
i64 RiftLongCompress(i64 x, i64 m) { return i64(Compress(u64(x), u64(m))); }
i64 RiftLongExpand(i64 x, i64 m) { return i64(Expand(u64(x), u64(m))); }

i16 RiftShortReverseBytes(i16 x) { return i16(std::byteswap(u16(x))); }
u16 RiftCharReverseBytes(u16 x) { return std::byteswap(x); }

i32 RiftIntDivideUnsigned(VmThread* t, i32 a, i32 b) { return b ? i32(u32(a) / u32(b)) : i32(DivZero(t)); }
i32 RiftIntRemainderUnsigned(VmThread* t, i32 a, i32 b) { return b ? i32(u32(a) % u32(b)) : i32(DivZero(t)); }
i64 RiftLongDivideUnsigned(VmThread* t, i64 a, i64 b) { return b ? i64(u64(a) / u64(b)) : i64(DivZero(t)); }
i64 RiftLongRemainderUnsigned(VmThread* t, i64 a, i64 b) { return b ? i64(u64(a) % u64(b)) : i64(DivZero(t)); }

i32 RiftIntFloorDiv(VmThread* t, i32 a, i32 b) {
    if (!b)
        return i32(DivZero(t));
    if (b == -1)
        return i32(0u - u32(a));
    i32 q = a / b;
    return (a % b != 0 && ((a ^ b) < 0)) ? q - 1 : q;
}
i32 RiftIntFloorMod(VmThread* t, i32 a, i32 b) {
    if (!b)
        return i32(DivZero(t));
    if (b == -1)
        return 0;
    i32 m = a % b;
    return (m != 0 && ((m ^ b) < 0)) ? m + b : m;
}
i64 RiftLongFloorDiv(VmThread* t, i64 a, i64 b) {
    if (!b)
        return i64(DivZero(t));
    if (b == -1)
        return i64(0ull - u64(a));
    i64 q = a / b;
    return (a % b != 0 && ((a ^ b) < 0)) ? q - 1 : q;
}
i64 RiftLongFloorMod(VmThread* t, i64 a, i64 b) {
    if (!b)
        return i64(DivZero(t));
    if (b == -1)
        return 0;
    i64 m = a % b;
    return (m != 0 && ((m ^ b) < 0)) ? m + b : m;
}

} // extern "C"

namespace Rift::Lib {

std::span<const LibIntrinsic> BitsIntrinsics() {
    constexpr u32 F = PureLeaf | Inlinable | TableOnly;
    constexpr u32 D = Pure | NoAlloc | NoSafepoint | Inlinable | TableOnly | MayThrowOther;
    constexpr const char* Ae = "java/lang/ArithmeticException";
    constexpr const char* I = "java/lang/Integer";
    constexpr const char* J = "java/lang/Long";
    constexpr const char* M = "java/lang/Math";
    static const LibIntrinsic table[] = {
        Entry<RiftIntBitCount>(I, "bitCount", "(I)I", F),
        Entry<RiftIntNlz>(I, "numberOfLeadingZeros", "(I)I", F),
        Entry<RiftIntNtz>(I, "numberOfTrailingZeros", "(I)I", F),
        Entry<RiftIntReverse>(I, "reverse", "(I)I", F),
        Entry<RiftIntReverseBytes>(I, "reverseBytes", "(I)I", F),
        Entry<RiftIntRotl>(I, "rotateLeft", "(II)I", F),
        Entry<RiftIntRotr>(I, "rotateRight", "(II)I", F),
        Entry<RiftIntHighestOneBit>(I, "highestOneBit", "(I)I", F),
        Entry<RiftIntLowestOneBit>(I, "lowestOneBit", "(I)I", F),
        Entry<RiftIntSignum>(I, "signum", "(I)I", F),
        Entry<RiftIntCompare>(I, "compare", "(II)I", F),
        Entry<RiftIntCompareUnsigned>(I, "compareUnsigned", "(II)I", F),
        Entry<RiftIntCompress>(I, "compress", "(II)I", F),
        Entry<RiftIntExpand>(I, "expand", "(II)I", F),
        Entry<RiftIntDivideUnsigned>(I, "divideUnsigned", "(II)I", D, Ae),
        Entry<RiftIntRemainderUnsigned>(I, "remainderUnsigned", "(II)I", D, Ae),
        Entry<RiftLongBitCount>(J, "bitCount", "(J)I", F),
        Entry<RiftLongNlz>(J, "numberOfLeadingZeros", "(J)I", F),
        Entry<RiftLongNtz>(J, "numberOfTrailingZeros", "(J)I", F),
        Entry<RiftLongReverse>(J, "reverse", "(J)J", F),
        Entry<RiftLongReverseBytes>(J, "reverseBytes", "(J)J", F),
        Entry<RiftLongRotl>(J, "rotateLeft", "(JI)J", F),
        Entry<RiftLongRotr>(J, "rotateRight", "(JI)J", F),
        Entry<RiftLongHighestOneBit>(J, "highestOneBit", "(J)J", F),
        Entry<RiftLongLowestOneBit>(J, "lowestOneBit", "(J)J", F),
        Entry<RiftLongSignum>(J, "signum", "(J)I", F),
        Entry<RiftLongCompare>(J, "compare", "(JJ)I", F),
        Entry<RiftLongCompareUnsigned>(J, "compareUnsigned", "(JJ)I", F),
        Entry<RiftLongCompress>(J, "compress", "(JJ)J", F),
        Entry<RiftLongExpand>(J, "expand", "(JJ)J", F),
        Entry<RiftLongDivideUnsigned>(J, "divideUnsigned", "(JJ)J", D, Ae),
        Entry<RiftLongRemainderUnsigned>(J, "remainderUnsigned", "(JJ)J", D, Ae),
        Entry<RiftShortReverseBytes>("java/lang/Short", "reverseBytes", "(S)S", F),
        Entry<RiftCharReverseBytes>("java/lang/Character", "reverseBytes", "(C)C", F),
        Entry<RiftIntFloorDiv>(M, "floorDiv", "(II)I", D, Ae),
        Entry<RiftIntFloorMod>(M, "floorMod", "(II)I", D, Ae),
        Entry<RiftLongFloorDiv>(M, "floorDiv", "(JJ)J", D, Ae),
        Entry<RiftLongFloorMod>(M, "floorMod", "(JJ)J", D, Ae),
    };
    return table;
}

} // namespace Rift::Lib
