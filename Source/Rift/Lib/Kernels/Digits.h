#pragma once

// Integer to decimal text, two digits per step.

#include "Rift/Support/Types.h"

#include <bit>
#include <cstring>

namespace Rift::Lib::Kernels {

inline constexpr char DigitPairs[201] = "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
                                        "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
                                        "8081828384858687888990919293949596979899";

RIFT_INLINE u32 DecimalLength(u64 v) {
    static constexpr u64 Pow10[] = {1ull,
                                    10ull,
                                    100ull,
                                    1000ull,
                                    10000ull,
                                    100000ull,
                                    1000000ull,
                                    10000000ull,
                                    100000000ull,
                                    1000000000ull,
                                    10000000000ull,
                                    100000000000ull,
                                    1000000000000ull,
                                    10000000000000ull,
                                    100000000000000ull,
                                    1000000000000000ull,
                                    10000000000000000ull,
                                    100000000000000000ull,
                                    1000000000000000000ull,
                                    10000000000000000000ull};
    u32 bits = 64 - u32(std::countl_zero(v | 1));
    u32 guess = (bits * 1233) >> 12;
    return guess + ((v | 1) >= Pow10[guess] ? 1 : 0);
}

// Writes the decimal digits of v ending just before end; returns the first written position.
template <typename C> RIFT_INLINE C* WriteDecimal(C* end, u64 v) {
    while (v >= 100) {
        u32 r = u32(v % 100);
        v /= 100;
        *--end = C(DigitPairs[r * 2 + 1]);
        *--end = C(DigitPairs[r * 2]);
    }
    if (v >= 10) {
        *--end = C(DigitPairs[v * 2 + 1]);
        *--end = C(DigitPairs[v * 2]);
    } else {
        *--end = C('0' + v);
    }
    return end;
}

// Formats a signed value at out (room for 20 units); returns the length.
template <typename C> RIFT_INLINE u32 FormatSigned(C* out, i64 v) {
    u64 m = v < 0 ? 0 - u64(v) : u64(v);
    u32 n = DecimalLength(m) + (v < 0 ? 1 : 0);
    WriteDecimal(out + n, m);
    if (v < 0)
        out[0] = C('-');
    return n;
}

template <typename C> RIFT_INLINE u32 FormatUnsigned(C* out, u64 v) {
    u32 n = DecimalLength(v);
    WriteDecimal(out + n, v);
    return n;
}

// Digits of v in radix 2^shift, lowercase.
template <typename C> RIFT_INLINE u32 FormatPow2(C* out, u64 v, u32 shift) {
    u32 bits = 64 - u32(std::countl_zero(v | 1));
    u32 n = (bits + shift - 1) / shift;
    u64 mask = (u64(1) << shift) - 1;
    for (u32 i = n; i-- > 0; v >>= shift)
        out[i] = C("0123456789abcdefghijklmnopqrstuvwxyz"[v & mask]);
    return n;
}

} // namespace Rift::Lib::Kernels
