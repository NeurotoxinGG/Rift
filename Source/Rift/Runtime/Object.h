#pragma once

#include "Rift/ClassFile/Descriptor.h"
#include "Rift/Support/Types.h"

#include <cstring>

namespace Rift::Runtime {

struct RClass;

// The header is the class and one word of collector bits and identity hash: 12 bytes, so an object's first 4-byte
// field, or an array's length, fills the rest of the first 16.
struct Object {
    RClass* klass;
    u32 flags;
    i32 length; // arrays only; other objects keep a field here

    template <typename T> T& At(u32 offset) { return *reinterpret_cast<T*>(reinterpret_cast<u8*>(this) + offset); }
};

struct Array : Object {
    u8* Data() { return reinterpret_cast<u8*>(this) + sizeof(Array); }
    template <typename T> T* Elements() { return reinterpret_cast<T*>(Data()); }
};

static_assert(sizeof(Object) == 16 && sizeof(Array) == 16);

inline constexpr u32 ObjectHeaderSize = 12;
inline constexpr u32 ArrayHeaderSize = sizeof(Array);

// Object flag bits, owned by the collector.
inline constexpr u32 MarkBit = 1;
inline constexpr u32 ForwardedBit = 2; // evacuated: the klass word holds the new address
inline constexpr u32 PinnedBit = 4;
inline constexpr u32 TenuredBit = 8;     // old, though it sits in a nursery region where it was pinned
inline constexpr u32 PermanentBit = 16;  // never moves: compiled code embeds its address
inline constexpr u32 AgeShift = 5;       // scavenges survived
inline constexpr u32 AgeMask = 0xfu << AgeShift;
inline constexpr u32 HashShift = 9;      // the identity hash, 0 until asked for, takes the bits from here up
inline constexpr u32 HashMask = ~0u << HashShift;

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
