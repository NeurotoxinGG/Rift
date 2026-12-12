#pragma once

#include "Rift/ClassFile/Descriptor.h"
#include "Rift/Support/Types.h"

#include <cstring>

namespace Rift::Runtime {

struct RClass;

struct Object {
    RClass* klass;
    u32 hash;
    u32 flags;

    template <typename T> T& At(u32 offset) { return *reinterpret_cast<T*>(reinterpret_cast<u8*>(this) + offset); }
};

struct Array : Object {
    i32 length;
    u32 reserved;

    u8* Data() { return reinterpret_cast<u8*>(this) + sizeof(Array); }
    template <typename T> T* Elements() { return reinterpret_cast<T*>(Data()); }
};

static_assert(sizeof(Object) == 16 && sizeof(Array) == 24);

inline constexpr u32 ObjectHeaderSize = sizeof(Object);
inline constexpr u32 ArrayHeaderSize = sizeof(Array);

// Object flag bits, owned by the collector.
inline constexpr u32 MarkBit = 1;
inline constexpr u32 ForwardedBit = 2; // evacuated: the klass word holds the new address
inline constexpr u32 PinnedBit = 4;
inline constexpr u32 TenuredBit = 8;     // old, though it sits in a nursery region where it was pinned
inline constexpr u32 PermanentBit = 16;  // never moves: compiled code embeds its address
inline constexpr u32 AgeShift = 8;       // scavenges survived
inline constexpr u32 AgeMask = 0xfu << AgeShift;

inline u32 ElementShift(BasicType t) {
    switch (t) {
    case BasicType::Boolean:
    case BasicType::Byte:
        return 0;
    case BasicType::Char:
    case BasicType::Short:
        return 1;
    case BasicType::Int:
    case BasicType::Float:
        return 2;
    default:
        return 3;
    }
}

} // namespace Rift::Runtime
