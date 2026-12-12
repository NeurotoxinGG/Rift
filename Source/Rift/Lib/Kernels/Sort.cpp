#include "Rift/Lib/Kernels/Sort.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <memory>
#include <type_traits>

namespace Rift::Lib::Kernels {

namespace {

template <typename T> void Insertion(T* p, usize n) {
    for (usize i = 1; i < n; ++i) {
        T v = p[i];
        usize j = i;
        for (; j > 0 && v < p[j - 1]; --j)
            p[j] = p[j - 1];
        p[j] = v;
    }
}

// Unsigned keys: introsort for small inputs, LSD radix over bytes (skipping constant digits) for large ones.
template <typename U> void SortKeys(U* p, usize n) {
    if (n <= 32)
        return Insertion(p, n);
    if (n < 2048)
        return std::sort(p, p + n);
    constexpr usize Digits = sizeof(U);
    auto counts = std::make_unique<usize[]>(Digits * 256);
    for (usize i = 0; i < n; ++i) {
        U v = p[i];
        for (usize d = 0; d < Digits; ++d)
            ++counts[d * 256 + ((v >> (d * 8)) & 0xff)];
    }
    std::unique_ptr<U[]> buf(new U[n]);
    U* src = p;
    U* dst = buf.get();
    for (usize d = 0; d < Digits; ++d) {
        usize* c = &counts[d * 256];
        if (c[(p[0] >> (d * 8)) & 0xff] == n)
            continue;
        usize sum = 0;
        for (usize b = 0; b < 256; ++b) {
            usize k = c[b];
            c[b] = sum;
            sum += k;
        }
        for (usize i = 0; i < n; ++i) {
            U v = src[i];
            dst[c[(v >> (d * 8)) & 0xff]++] = v;
        }
        std::swap(src, dst);
    }
    if (src != p)
        std::memcpy(p, src, n * sizeof(U));
}

template <typename S> void SortSigned(S* p, usize n) {
    using U = std::make_unsigned_t<S>;
    constexpr U Sign = U(1) << (sizeof(U) * 8 - 1);
    if (n <= 32)
        return Insertion(p, n);
    U* k = reinterpret_cast<U*>(p);
    for (usize i = 0; i < n; ++i)
        k[i] ^= Sign;
    SortKeys(k, n);
    for (usize i = 0; i < n; ++i)
        k[i] ^= Sign;
}

// Counting sort for 8- and 16-bit values.
template <typename T> void Counting(T* p, usize n) {
    using U = std::make_unsigned_t<T>;
    constexpr usize Range = usize(1) << (sizeof(T) * 8);
    constexpr i64 Min = std::is_signed_v<T> ? -i64(Range / 2) : 0;
    if (n <= 64)
        return Insertion(p, n);
    auto counts = std::make_unique<u32[]>(Range);
    for (usize i = 0; i < n; ++i)
        ++counts[usize(U(p[i] - T(Min)))];
    for (usize v = 0, i = 0; v < Range; ++v)
        for (u32 c = counts[v]; c; --c)
            p[i++] = T(i64(v) + Min);
}

// Arrays.sort's phase 1 moves NaNs to the end with exactly these swaps; the rest sorts by total-order keys.
template <typename F> void SortFloating(F* p, usize n) {
    using U = std::conditional_t<sizeof(F) == 4, u32, u64>;
    constexpr U Sign = U(1) << (sizeof(U) * 8 - 1);
    usize high = n;
    for (usize k = n; k > 0;) {
        F v = p[--k];
        if (v != v) {
            p[k] = p[--high];
            p[high] = v;
        }
    }
    U* k = reinterpret_cast<U*>(p);
    for (usize i = 0; i < high; ++i)
        k[i] ^= (k[i] & Sign) ? ~U(0) : Sign;
    SortKeys(k, high);
    for (usize i = 0; i < high; ++i)
        k[i] ^= (k[i] & Sign) ? Sign : ~U(0);
}

} // namespace

void Sort(i8* p, usize n) { Counting(p, n); }
void Sort(i16* p, usize n) { n > 1024 ? Counting(p, n) : SortSigned(p, n); }
void Sort(u16* p, usize n) { n > 1024 ? Counting(p, n) : (n <= 32 ? Insertion(p, n) : std::sort(p, p + n)); }
void Sort(i32* p, usize n) { SortSigned(p, n); }
void Sort(i64* p, usize n) { SortSigned(p, n); }
void Sort(f32* p, usize n) { SortFloating(p, n); }
void Sort(f64* p, usize n) { SortFloating(p, n); }

} // namespace Rift::Lib::Kernels
