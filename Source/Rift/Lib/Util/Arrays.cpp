#include "Rift/Lib/Core/Abi.h"
#include "Rift/Lib/Core/Tables.h"
#include "Rift/Lib/Kernels/Sort.h"
#include "Rift/Lib/Util/ArrayElems.h"
#include "Rift/Lib/Util/ArrayOps.h"

#include <algorithm>
#include <format>

using namespace Rift;
using namespace Rift::Lib;

namespace {

constexpr std::string_view Oob = "java/lang/ArrayIndexOutOfBoundsException";

// Arrays.rangeCheck; true when the range is valid.
bool RangeCheck(VmThread* t, i32 length, i32 from, i32 to) {
    if (from > to)
        return Throw(*t, "java/lang/IllegalArgumentException", std::format("fromIndex({}) > toIndex({})", from, to)),
               false;
    if (from < 0)
        return Throw(*t, Oob, std::format("Array index out of range: {}", from)), false;
    if (to > length)
        return Throw(*t, Oob, std::format("Array index out of range: {}", to)), false;
    return true;
}

bool NotNull(VmThread* t, Array* a, std::string_view local) {
    if (a) [[likely]]
        return true;
    ThrowNpe(*t, "Cannot read the array length because \"" + std::string(local) + "\" is null");
    return false;
}

template <typename S> void SortAll(VmThread* t, Array* a) {
    if (NotNull(t, a, "a"))
        Kernels::Sort(Data<S>(a), usize(Len(a)));
}

template <typename S> void SortRange(VmThread* t, Array* a, i32 from, i32 to) {
    if (NotNull(t, a, "a") && RangeCheck(t, Len(a), from, to))
        Kernels::Sort(Data<S>(a) + from, usize(to - from));
}

template <typename S> bool Equals(Array* a, Array* b) {
    if (a == b)
        return true;
    if (!a || !b || Len(a) != Len(b))
        return false;
    usize n = usize(Len(a));
    return ArrayMismatch(Data<S>(a), Data<S>(b), n) == n;
}

template <typename S>
bool EqualsRange(VmThread* t, Array* a, i32 af, i32 at, Array* b, i32 bf, i32 bt) {
    if (!NotNull(t, a, "a") || !RangeCheck(t, Len(a), af, at) || !NotNull(t, b, "b") || !RangeCheck(t, Len(b), bf, bt))
        return false;
    usize n = usize(at - af);
    if (n != usize(bt - bf))
        return false;
    return ArrayMismatch(Data<S>(a) + af, Data<S>(b) + bf, n) == n;
}

template <typename S> i32 MismatchArrays(VmThread* t, Array* a, Array* b) {
    if (!NotNull(t, a, "a") || !NotNull(t, b, "b"))
        return 0;
    i32 n = std::min(Len(a), Len(b));
    if (a == b)
        return -1;
    usize i = ArrayMismatch(Data<S>(a), Data<S>(b), usize(n));
    return i < usize(n) ? i32(i) : Len(a) != Len(b) ? n : -1;
}

template <typename S> RIFT_INLINE i32 CompareElem(S x, S y) {
    if constexpr (std::is_same_v<S, bool>)
        return x == y ? 0 : x ? 1 : -1;
    else if constexpr (sizeof(S) <= 2 && std::is_integral_v<S>)
        return i32(x) - i32(y);
    else if constexpr (std::is_floating_point_v<S>) {
        if (x < y)
            return -1;
        if (x > y)
            return 1;
        auto bits = [](S v) {
            if constexpr (sizeof(S) == 4)
                return i64(i32(FloatBits(v)));
            else
                return i64(DoubleBits(v));
        };
        i64 bx = bits(x), by = bits(y);
        return bx == by ? 0 : bx < by ? -1 : 1;
    } else
        return x == y ? 0 : x < y ? -1 : 1;
}

template <typename S, bool Unsigned> i32 CompareArrays(Array* a, Array* b) {
    if (a == b)
        return 0;
    if (!a || !b)
        return a ? 1 : -1;
    usize n = usize(std::min(Len(a), Len(b)));
    usize i = ArrayMismatch(Data<S>(a), Data<S>(b), n);
    if (i < n) {
        if constexpr (Unsigned) {
            using U = std::make_unsigned_t<S>;
            U x = U(Data<S>(a)[i]), y = U(Data<S>(b)[i]);
            if constexpr (sizeof(S) <= 2)
                return i32(x) - i32(y);
            else
                return CompareElem(x, y);
        } else {
            return CompareElem(Data<S>(a)[i], Data<S>(b)[i]);
        }
    }
    return Len(a) - Len(b);
}

template <typename S> i32 HashCode(Array* a) {
    return a ? ArrayHash(1, Data<S>(a), usize(Len(a))) : 0;
}

template <typename S> RIFT_INLINE void FillRaw(S* p, usize n, S v) {
    Kernels::FillPattern(p, n, &v, sizeof(S));
}

template <typename S> void Fill(VmThread* t, Array* a, S v) {
    if (NotNull(t, a, "a"))
        FillRaw(Data<S>(a), usize(Len(a)), v);
}

template <typename S> void FillRange(VmThread* t, Array* a, i32 from, i32 to, S v) {
    if (NotNull(t, a, "a") && RangeCheck(t, Len(a), from, to))
        FillRaw(Data<S>(a) + from, usize(to - from), v);
}

bool StoreCheck(VmThread* t, Array* a, Object* v) {
    if (!v || IsAssignable(*t, v->klass, a->klass->component))
        return true;
    Throw(*t, "java/lang/ArrayStoreException", ExternalName(v->klass));
    return false;
}

void FillRefs(VmThread* t, Array* a, Object* v) {
    if (NotNull(t, a, "a") && (Len(a) == 0 || StoreCheck(t, a, v)))
        FillElems(a, 0, Len(a), v);
}

void FillRefsRange(VmThread* t, Array* a, i32 from, i32 to, Object* v) {
    if (NotNull(t, a, "a") && RangeCheck(t, Len(a), from, to) && (from == to || StoreCheck(t, a, v)))
        FillElems(a, from, to, v);
}

Array* CopyOf(VmThread* t, Array* a, i32 n) {
    if (!NotNull(t, a, "original"))
        return nullptr;
    if (n == Len(a))
        return static_cast<Array*>(t->vm->Clone(*t, a));
    Array* r = t->vm->NewArray(*t, a->klass, n);
    if (r) {
        u32 shift = a->klass->elemShift;
        std::memcpy(Bytes(r), Bytes(a), usize(std::min(n, Len(a))) << shift);
    }
    return r;
}

Array* CopyOfRange(VmThread* t, Array* a, i32 from, i32 to) {
    if (!NotNull(t, a, "original"))
        return nullptr;
    if (from == 0 && to == Len(a))
        return static_cast<Array*>(t->vm->Clone(*t, a));
    i32 n = to - from;
    if (n < 0)
        return Throw(*t, "java/lang/IllegalArgumentException", std::format("{} > {}", from, to)), nullptr;
    Array* r = t->vm->NewArray(*t, a->klass, n);
    if (r)
        ArrayCopy(t, a, from, r, 0, std::min(Len(a) - from, n));
    return t->exception ? nullptr : r;
}

} // namespace

namespace Rift::Lib {

#define RIFT_ARRAYS(S, D)                                                                                            \
    Entry<Equals<S>>(A, "equals", "([" D "[" D ")Z", ArrayLeaf),                                                    \
        Entry<EqualsRange<S>>(A, "equals", "([" D "II[" D "II)Z", NoAlloc | ReadsArrayOnly | MayThrowNpe |        \
                                                                       MayThrowAioobe | MayThrowOther,           \
                              RangeErrors),                                                                       \
        Entry<HashCode<S>>(A, "hashCode", "([" D ")I", ArrayLeaf),                                                  \
        Entry<Fill<S>>(A, "fill", "([" D D ")V", NoAlloc | WritesArgs | MayThrowNpe, Npe),                          \
        Entry<FillRange<S>>(A, "fill", "([" D "II" D ")V",                                                          \
                            NoAlloc | WritesArgs | MayThrowNpe | MayThrowAioobe | MayThrowOther, RangeErrors),      \
        Entry<CopyOf>(A, "copyOf", "([" D "I)[" D, MayThrowNpe | MayThrowOther,                                     \
                      "java/lang/NullPointerException,java/lang/NegativeArraySizeException"),                     \
        Entry<CopyOfRange>(A, "copyOfRange", "([" D "II)[" D, MayThrowNpe | MayThrowAioobe | MayThrowOther,         \
                           "java/lang/NullPointerException,java/lang/IllegalArgumentException,"                    \
                           "java/lang/ArrayIndexOutOfBoundsException"),                                       \
        Entry<MismatchArrays<S>>(A, "mismatch", "([" D "[" D ")I", NoAlloc | ReadsArrayOnly | MayThrowNpe, Npe),    \
        Entry<CompareArrays<S, false>>(A, "compare", "([" D "[" D ")I", ArrayLeaf)

#define RIFT_ARRAYS_SORT(S, D)                                                                                       \
    Entry<SortAll<S>>(A, "sort", "([" D ")V", NoAlloc | WritesArgs | MayThrowNpe, Npe),                              \
        Entry<SortRange<S>>(A, "sort", "([" D "II)V",                                                                \
                            NoAlloc | WritesArgs | MayThrowNpe | MayThrowAioobe | MayThrowOther, RangeErrors)

#define RIFT_ARRAYS_UNSIGNED(S, D)                                                                                   \
    Entry<CompareArrays<S, true>>(A, "compareUnsigned", "([" D "[" D ")I", ArrayLeaf)

std::span<const LibIntrinsic> ArraysIntrinsics() {
    constexpr const char* A = "java/util/Arrays";
    constexpr const char* RangeErrors = "java/lang/NullPointerException,java/lang/IllegalArgumentException,"
                                        "java/lang/ArrayIndexOutOfBoundsException";
    static const LibIntrinsic table[] = {
        RIFT_ARRAYS(bool, "Z"),
        RIFT_ARRAYS(i8, "B"),
        RIFT_ARRAYS(u16, "C"),
        RIFT_ARRAYS(i16, "S"),
        RIFT_ARRAYS(i32, "I"),
        RIFT_ARRAYS(i64, "J"),
        RIFT_ARRAYS(f32, "F"),
        RIFT_ARRAYS(f64, "D"),
        RIFT_ARRAYS_SORT(i8, "B"),
        RIFT_ARRAYS_SORT(u16, "C"),
        RIFT_ARRAYS_SORT(i16, "S"),
        RIFT_ARRAYS_SORT(i32, "I"),
        RIFT_ARRAYS_SORT(i64, "J"),
        RIFT_ARRAYS_SORT(f32, "F"),
        RIFT_ARRAYS_SORT(f64, "D"),
        RIFT_ARRAYS_UNSIGNED(i8, "B"),
        RIFT_ARRAYS_UNSIGNED(i16, "S"),
        RIFT_ARRAYS_UNSIGNED(i32, "I"),
        RIFT_ARRAYS_UNSIGNED(i64, "J"),
        Entry<FillRefs>(A, "fill", "([Ljava/lang/Object;Ljava/lang/Object;)V", NoAlloc | WritesArgs | MayThrowNpe |
                        MayThrowOther, "java/lang/NullPointerException,java/lang/ArrayStoreException"),
        Entry<FillRefsRange>(A, "fill", "([Ljava/lang/Object;IILjava/lang/Object;)V",
                             NoAlloc | WritesArgs | MayThrowNpe | MayThrowAioobe | MayThrowOther,
                             "java/lang/NullPointerException,java/lang/IllegalArgumentException,"
                             "java/lang/ArrayIndexOutOfBoundsException,java/lang/ArrayStoreException"),
    };
    return table;
}

#undef RIFT_ARRAYS
#undef RIFT_ARRAYS_UNSIGNED
#undef RIFT_ARRAYS_SORT

} // namespace Rift::Lib
