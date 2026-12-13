#pragma once

// Bounds checks with the messages of jdk.internal.util.Preconditions.

#include "Rift/Lib/Core/Access.h"

#include <format>

namespace Rift::Lib {

inline constexpr std::string_view SioobeClass = "java/lang/StringIndexOutOfBoundsException";
inline constexpr std::string_view AioobeClass = "java/lang/ArrayIndexOutOfBoundsException";
inline constexpr std::string_view IoobeClass = "java/lang/IndexOutOfBoundsException";

RIFT_NOINLINE inline u64 ThrowIndex(VmThread& t, std::string_view cls, i64 index, i64 length) {
    return Throw(t, cls, std::format("Index {} out of bounds for length {}", index, length));
}

RIFT_NOINLINE inline u64 ThrowFromTo(VmThread& t, std::string_view cls, i64 from, i64 to, i64 length) {
    return Throw(t, cls, std::format("Range [{}, {}) out of bounds for length {}", from, to, length));
}

RIFT_NOINLINE inline u64 ThrowFromSize(VmThread& t, std::string_view cls, i64 from, i64 size, i64 length) {
    return Throw(t, cls, std::format("Range [{}, {} + {}) out of bounds for length {}", from, from, size, length));
}

// True when the check passed; otherwise the exception is pending.
RIFT_INLINE bool CheckIndex(VmThread& t, std::string_view cls, i32 index, i32 length) {
    if (u32(index) < u32(length)) [[likely]]
        return true;
    ThrowIndex(t, cls, index, length);
    return false;
}

RIFT_INLINE bool CheckFromTo(VmThread& t, std::string_view cls, i32 from, i32 to, i32 length) {
    if (from >= 0 && from <= to && to <= length) [[likely]]
        return true;
    ThrowFromTo(t, cls, from, to, length);
    return false;
}

RIFT_INLINE bool CheckFromSize(VmThread& t, std::string_view cls, i32 from, i32 size, i32 length) {
    if ((length | from | size) >= 0 && size <= length - from) [[likely]]
        return true;
    ThrowFromSize(t, cls, from, size, length);
    return false;
}

RIFT_INLINE bool CheckNotNull(VmThread& t, const void* p) {
    if (p) [[likely]]
        return true;
    ThrowNpe(t);
    return false;
}

} // namespace Rift::Lib
