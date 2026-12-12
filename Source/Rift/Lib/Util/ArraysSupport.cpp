#include "Rift/Lib/Core/Abi.h"
#include "Rift/Lib/Core/Tables.h"
#include "Rift/Lib/Lang/StringData.h"
#include "Rift/Lib/Util/ArrayElems.h"

#include <format>

using namespace Rift;
using namespace Rift::Lib;

namespace {

// jdk.internal.util.ArraysSupport: trusted callers pass valid arrays and ranges.

template <typename S> i32 Mismatch(Array* a, Array* b, i32 n) {
    usize i = ArrayMismatch(Data<S>(a), Data<S>(b), usize(n));
    return i < usize(n) ? i32(i) : -1;
}

template <typename S> i32 MismatchRange(Array* a, i32 af, Array* b, i32 bf, i32 n) {
    usize i = ArrayMismatch(Data<S>(a) + af, Data<S>(b) + bf, usize(n));
    return i < usize(n) ? i32(i) : -1;
}

template <typename S> i32 HashRange(Array* a, i32 from, i32 n, i32 init) {
    return n == 0 ? init : ArrayHash(init, Data<S>(a) + from, usize(n));
}

i32 HashUnsigned(Array* a, i32 from, i32 n, i32 init) {
    return n == 0 ? init : Kernels::Hash31U8(init, Bytes(a) + from, usize(n));
}

i32 HashUtf16(Array* a, i32 from, i32 n, i32 init) {
    return n == 0 ? init : Kernels::Hash31U16(init, U16(a) + from, usize(n));
}

// Addresses are object plus offset, or absolute when the object is null. Returns the index of the first
// mismatching element, or ~0 when all elements match so callers find no tail left to compare.
i32 VectorizedMismatch(Object* a, i64 ao, Object* b, i64 bo, i32 n, i32 log2Scale) {
    auto* pa = reinterpret_cast<const u8*>(a) + ao;
    auto* pb = reinterpret_cast<const u8*>(b) + bo;
    usize bytes = usize(n) << log2Scale;
    usize i = Kernels::MismatchBytes(pa, pb, bytes);
    return i < bytes ? i32(i >> log2Scale) : ~0;
}

enum : i32 { TBoolean = 4, TChar = 5, TByte = 8, TShort = 9, TInt = 10 };

i32 VectorizedHashCode(VmThread* t, Object* array, i32 from, i32 n, i32 init, i32 type) {
    auto* a = static_cast<Array*>(array);
    switch (type) {
    case TBoolean:
        return Kernels::Hash31U8(init, Bytes(a) + from, usize(n));
    case TChar:
        return Kernels::Hash31U16(init, reinterpret_cast<const u16*>(Bytes(a)) + from, usize(n));
    case TByte:
        return Kernels::Hash31I8(init, Data<i8>(a) + from, usize(n));
    case TShort:
        return Kernels::Hash31I16(init, Data<i16>(a) + from, usize(n));
    case TInt:
        return Kernels::Hash31I32(init, Data<i32>(a) + from, usize(n));
    default:
        Throw(*t, "java/lang/IllegalArgumentException", std::format("unrecognized basic type: {}", type));
        return 0;
    }
}

} // namespace

namespace Rift::Lib {

#define RIFT_MISMATCH(S, D)                                                                                          \
    Entry<Mismatch<S>>(A, "mismatch", "([" D "[" D "I)I", ArrayLeaf),                                               \
        Entry<MismatchRange<S>>(A, "mismatch", "([" D "I[" D "II)I", ArrayLeaf)

std::span<const LibIntrinsic> ArraysSupportIntrinsics() {
    constexpr const char* A = "jdk/internal/util/ArraysSupport";
    static const LibIntrinsic table[] = {
        RIFT_MISMATCH(bool, "Z"),
        RIFT_MISMATCH(i8, "B"),
        RIFT_MISMATCH(u16, "C"),
        RIFT_MISMATCH(i16, "S"),
        RIFT_MISMATCH(i32, "I"),
        RIFT_MISMATCH(i64, "J"),
        RIFT_MISMATCH(f32, "F"),
        RIFT_MISMATCH(f64, "D"),
        Entry<HashRange<i32>>(A, "hashCode", "([IIII)I", ArrayLeaf),
        Entry<HashRange<i16>>(A, "hashCode", "([SIII)I", ArrayLeaf),
        Entry<HashRange<u16>>(A, "hashCode", "([CIII)I", ArrayLeaf),
        Entry<HashRange<i8>>(A, "hashCode", "([BIII)I", ArrayLeaf),
        Entry<HashUnsigned>(A, "hashCodeOfUnsigned", "([BIII)I", ArrayLeaf),
        Entry<HashUtf16>(A, "hashCodeOfUTF16", "([BIII)I", ArrayLeaf),
        Entry<VectorizedMismatch>(A, "vectorizedMismatch", "(Ljava/lang/Object;JLjava/lang/Object;JII)I", Leaf),
        Entry<VectorizedHashCode>(A, "vectorizedHashCode", "(Ljava/lang/Object;IIII)I", NoAlloc | ReadsArrayOnly |
                                  MayThrowOther, "java/lang/IllegalArgumentException"),
    };
    return table;
}

#undef RIFT_MISMATCH

} // namespace Rift::Lib
