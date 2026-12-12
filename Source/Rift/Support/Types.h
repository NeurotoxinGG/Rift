#pragma once

#include <cstddef>
#include <cstdint>

namespace Rift {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i8 = std::int8_t;
using i16 = std::int16_t;
using i32 = std::int32_t;
using i64 = std::int64_t;
using f32 = float;
using f64 = double;
using usize = std::size_t;

inline constexpr u32 NoIndex = ~0u;

#if defined(_MSC_VER)
#define RIFT_INLINE __forceinline
#define RIFT_NOINLINE __declspec(noinline)
#define RIFT_UNREACHABLE() __assume(0)
#else
#define RIFT_INLINE inline __attribute__((always_inline))
#define RIFT_NOINLINE __attribute__((noinline))
#define RIFT_UNREACHABLE() __builtin_unreachable()
#endif

} // namespace Rift
