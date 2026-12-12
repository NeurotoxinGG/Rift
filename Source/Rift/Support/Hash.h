#pragma once

#include "Rift/Support/Types.h"

#include <cstring>
#include <string_view>

namespace Rift {

RIFT_INLINE u64 HashMix(u64 x) {
    x ^= x >> 32;
    x *= 0xd6e8feb86659fd93ull;
    x ^= x >> 32;
    x *= 0xd6e8feb86659fd93ull;
    x ^= x >> 32;
    return x;
}

RIFT_INLINE u64 HashCombine(u64 a, u64 b) { return HashMix(a ^ (b + 0x9e3779b97f4a7c15ull + (a << 6) + (a >> 2))); }

inline u64 HashBytes(const void* data, usize n) {
    auto* p = static_cast<const u8*>(data);
    u64 h = 0xcbf29ce484222325ull ^ n;
    while (n >= 8) {
        u64 w;
        std::memcpy(&w, p, 8);
        h = (h ^ HashMix(w)) * 0x100000001b3ull;
        p += 8;
        n -= 8;
    }
    u64 tail = 0;
    for (usize i = 0; i < n; ++i)
        tail |= u64(p[i]) << (i * 8);
    return HashMix(h ^ tail);
}

RIFT_INLINE u64 HashString(std::string_view s) { return HashBytes(s.data(), s.size()); }

} // namespace Rift
