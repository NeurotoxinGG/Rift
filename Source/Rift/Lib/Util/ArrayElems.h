#pragma once

// Element semantics of Java primitive arrays: Java equality and Java hash codes per element type.

#include "Rift/Lib/Kernels/Hash.h"
#include "Rift/Lib/Kernels/Search.h"

#include <bit>
#include <cstring>
#include <type_traits>

namespace Rift::Lib {

// floatToIntBits / doubleToLongBits: raw bits with every NaN collapsed to the canonical one.
RIFT_INLINE u32 FloatBits(f32 v) { return v != v ? 0x7fc00000u : std::bit_cast<u32>(v); }
RIFT_INLINE u64 DoubleBits(f64 v) { return v != v ? 0x7ff8000000000000ull : std::bit_cast<u64>(v); }

template <typename S> RIFT_INLINE i32 ElemHash(S v) {
    if constexpr (std::is_same_v<S, bool>)
        return v ? 1231 : 1237;
    else if constexpr (std::is_same_v<S, i64>)
        return i32(v ^ i64(u64(v) >> 32));
    else if constexpr (std::is_same_v<S, f32>)
        return i32(FloatBits(v));
    else if constexpr (std::is_same_v<S, f64>) {
        u64 b = DoubleBits(v);
        return i32(b ^ (b >> 32));
    } else
        return i32(v);
}

// Java polynomial hash of n elements starting from init.
template <typename S> i32 ArrayHash(i32 init, const S* p, usize n) {
    if constexpr (std::is_same_v<S, i8>)
        return Kernels::Hash31I8(init, p, n);
    else if constexpr (std::is_same_v<S, u16>)
        return Kernels::Hash31U16(init, p, n);
    else if constexpr (std::is_same_v<S, i16>)
        return Kernels::Hash31I16(init, p, n);
    else if constexpr (std::is_same_v<S, i32>)
        return Kernels::Hash31I32(init, p, n);
    else {
        u32 h = u32(init);
        for (usize i = 0; i < n; ++i)
            h = 31u * h + u32(ElemHash(p[i]));
        return i32(h);
    }
}

// First index where the elements differ under Java's array equality (floatToIntBits for floating point), or n.
template <typename S> usize ArrayMismatch(const S* a, const S* b, usize n) {
    usize i = Kernels::MismatchBytes(a, b, n * sizeof(S)) / sizeof(S);
    if constexpr (std::is_floating_point_v<S>) {
        while (i < n) {
            if (!(a[i] != a[i] && b[i] != b[i]))
                return i;
            ++i;
            i += Kernels::MismatchBytes(a + i, b + i, (n - i) * sizeof(S)) / sizeof(S);
        }
    }
    return i;
}

} // namespace Rift::Lib
