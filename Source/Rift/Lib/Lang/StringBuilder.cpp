#include "Rift/Lib/Core/Abi.h"
#include "Rift/Lib/Core/Tables.h"
#include "Rift/Lib/Kernels/Digits.h"
#include "Rift/Lib/Kernels/FloatFormat.h"
#include "Rift/Lib/Kernels/Search.h"
#include "Rift/Lib/Lang/StringData.h"
#include "Rift/Lib/Util/ArrayOps.h"

#include <algorithm>
#include <format>

using namespace Rift;
using namespace Rift::Lib;
namespace K = Rift::Lib::Kernels;

// java.lang.AbstractStringBuilder paths of StringBuilder (StringBuffer synchronizes, so it keeps its Java code).
namespace {

RIFT_INLINE Array* SbValue(Object* sb) { return static_cast<Array*>(LoadRef(sb, L().asbValue)); }
RIFT_INLINE u8 SbCoder(Object* sb) { return Field<u8>(sb, L().asbCoder); }
RIFT_INLINE i32& SbCount(Object* sb) { return Field<i32>(sb, L().asbCount); }
RIFT_INLINE void SetValue(Object* sb, Array* v) { StoreRef(sb, L().asbValue, v); }

constexpr i32 SoftMaxArrayLength = 0x7fffffff - 8;

// AbstractStringBuilder.newCapacity; -1 with OutOfMemoryError pending on failure.
i32 NewCapacity(VmThread* t, i32 oldLength, u8 coder, i32 minCapacity) {
    i32 newLength = i32(u32(minCapacity) << coder);
    i32 growth = i32(u32(newLength) - u32(oldLength));
    i32 pref = i32(u32(oldLength) + u32(std::max(growth, oldLength + (2 << coder))));
    i32 length;
    if (0 < pref && pref <= SoftMaxArrayLength) {
        length = pref;
    } else {
        i32 minLength = i32(u32(oldLength) + u32(growth));
        if (minLength < 0) {
            Throw(*t, "java/lang/OutOfMemoryError",
                  std::format("Required array length {} + {} is too large", oldLength, growth));
            return -1;
        }
        length = minLength <= SoftMaxArrayLength ? SoftMaxArrayLength : minLength;
    }
    if (length == 0x7fffffff) {
        Throw(*t, "java/lang/OutOfMemoryError", "Required length exceeds implementation limit");
        return -1;
    }
    return length >> coder;
}

Array* NewUtf16Bytes(VmThread* t, i32 chars) {
    if (chars < 0)
        return Throw(*t, "java/lang/NegativeArraySizeException"), nullptr;
    if (chars >= (0x7fffffff >> 1))
        return Throw(*t, "java/lang/OutOfMemoryError", std::format("UTF16 String size is {}, should be less than {}",
                                                                   chars, 0x7fffffff >> 1)),
               nullptr;
    return NewPrimitiveArray(*t, BasicType::Byte, chars * 2);
}

// ensureCapacitySameCoder; installs and returns the value array, null with an exception pending.
Array* EnsureSame(VmThread* t, Object* sb, i32 minCapacity) {
    Array* value = SbValue(sb);
    u8 coder = SbCoder(sb);
    i32 oldCapacity = Len(value) >> coder;
    if (minCapacity - oldCapacity <= 0)
        return value;
    i32 cap = NewCapacity(t, Len(value), coder, minCapacity);
    if (cap < 0)
        return nullptr;
    Array* grown = NewPrimitiveArray(*t, BasicType::Byte, cap << coder);
    if (!grown)
        return nullptr;
    value = SbValue(sb);
    std::memcpy(Bytes(grown), Bytes(value), usize(std::min(Len(value), Len(grown))));
    SetValue(sb, grown);
    return grown;
}

// needsNewBuffer + ensureCapacityNewCoder: the value array able to hold minCapacity chars in newCoder.
Array* EnsureCoder(VmThread* t, Object* sb, i32 minCapacity, u8 newCoder) {
    Array* value = SbValue(sb);
    u8 coder = SbCoder(sb);
    i64 newLength = i64(minCapacity) << newCoder;
    if (coder == newCoder && newLength <= Len(value) && newLength >= 0)
        return value;
    i32 count = SbCount(sb);
    i32 oldCapacity = Len(value) >> coder;
    i32 cap = minCapacity - oldCapacity <= 0 ? oldCapacity : NewCapacity(t, Len(value), newCoder, minCapacity);
    if (cap < 0)
        return nullptr;
    if (coder == newCoder) {
        if (cap <= oldCapacity)
            return value;
        Array* grown = NewPrimitiveArray(*t, BasicType::Byte, cap << newCoder);
        if (!grown)
            return nullptr;
        value = SbValue(sb);
        std::memcpy(Bytes(grown), Bytes(value), usize(std::min(Len(value), Len(grown))));
        SetValue(sb, grown);
        return grown;
    }
    Array* inflated = NewUtf16Bytes(t, cap);
    if (!inflated)
        return nullptr;
    K::Inflate(L1(SbValue(sb)), U16(inflated), usize(count));
    SetValue(sb, inflated);
    Field<u8>(sb, L().asbCoder) = newCoder;
    return inflated;
}

// Copies n chars of a string into the value array at index at; the coders allow it (Latin-1 into either).
void PutString(Array* value, u8 coder, i32 at, Array* src, u8 srcCoder, i32 n) {
    if (coder == srcCoder)
        std::memcpy(Bytes(value) + (usize(at) << coder), Bytes(src), usize(n) << coder);
    else
        K::Inflate(L1(src), U16(value) + at, usize(n));
}

template <typename C> RIFT_INLINE void PutAscii(Array* value, i32 at, const char* s, i32 n) {
    C* p = reinterpret_cast<C*>(Bytes(value)) + at;
    for (i32 i = 0; i < n; ++i)
        p[i] = C(u8(s[i]));
}

Object* AppendAscii(VmThread* t, Object* sb, const char* s, i32 n) {
    i32 count = SbCount(sb);
    Array* value = EnsureSame(t, sb, count + n);
    if (!value)
        return nullptr;
    if (SbCoder(sb) == Latin1)
        PutAscii<u8>(value, count, s, n);
    else
        PutAscii<u16>(value, count, s, n);
    SbCount(sb) = count + n;
    return sb;
}

Object* AppendNull(VmThread* t, Object* sb) { return AppendAscii(t, sb, "null", 4); }

Object* AppendString(VmThread* t, Object* sb, Object* str) {
    if (!str)
        return AppendNull(t, sb);
    i32 count = SbCount(sb);
    Array* sv = StrValue(str);
    u8 sc = StrCoder(str);
    i32 len = Len(sv) >> sc;
    u8 newCoder = SbCoder(sb) | sc;
    Array* value = EnsureCoder(t, sb, count + len, newCoder);
    if (!value)
        return nullptr;
    if (i64(count + len) << newCoder > Len(value) || count + len < 0) {
        ArrayCopy(t, sv, 0, value, count << newCoder, Len(sv));
        return nullptr;
    }
    PutString(value, newCoder, count, StrValue(str), sc, len);
    SbCount(sb) = count + len;
    return sb;
}

Object* AppendChar(VmThread* t, Object* sb, u16 c) {
    i32 count = SbCount(sb);
    u8 newCoder = SbCoder(sb) | (c > 0xff ? 1 : 0);
    Array* value = EnsureCoder(t, sb, count + 1, newCoder);
    if (!value)
        return nullptr;
    if (SbCoder(sb) == Latin1)
        L1(value)[count] = u8(c);
    else
        U16(value)[count] = c;
    SbCount(sb) = count + 1;
    return sb;
}

template <typename T> Object* AppendInteger(VmThread* t, Object* sb, T v) {
    char buf[24];
    u32 n = K::FormatSigned(buf, i64(v));
    return AppendAscii(t, sb, buf, i32(n));
}

// append(double) and append(float) reserve the longest rendering before writing.
template <typename T> Object* AppendFloating(VmThread* t, Object* sb, T v) {
    char buf[32];
    u32 n;
    i32 reserve;
    if constexpr (sizeof(T) == 8) {
        n = K::FormatDouble(v, buf);
        reserve = i32(K::MaxDoubleChars);
    } else {
        n = K::FormatFloat(v, buf);
        reserve = i32(K::MaxFloatChars);
    }
    i32 count = SbCount(sb);
    Array* value = EnsureSame(t, sb, count + reserve);
    if (!value)
        return nullptr;
    if (SbCoder(sb) == Latin1)
        PutAscii<u8>(value, count, buf, i32(n));
    else
        PutAscii<u16>(value, count, buf, i32(n));
    SbCount(sb) = count + i32(n);
    return sb;
}

Object* AppendBool(VmThread* t, Object* sb, bool b) {
    return b ? AppendAscii(t, sb, "true", 4) : AppendAscii(t, sb, "false", 5);
}

Object* AppendChars(VmThread* t, Object* sb, Array* chars) {
    if (!chars)
        return ThrowNpe(*t, "Cannot read the array length because \"str\" is null"), nullptr;
    i32 len = Len(chars);
    i32 count = SbCount(sb);
    Array* value = EnsureSame(t, sb, count + len);
    if (!value)
        return nullptr;
    if (SbCoder(sb) == Utf16) {
        std::memcpy(U16(value) + count, Data<u16>(chars), usize(len) * 2);
    } else {
        usize done = K::Compress(Data<u16>(chars), L1(value) + count, usize(len));
        if (done < usize(len)) {
            // inflateToUTF16 keeps the capacity in chars.
            Array* inflated = NewUtf16Bytes(t, Len(SbValue(sb)));
            if (!inflated)
                return nullptr;
            K::Inflate(L1(SbValue(sb)), U16(inflated), usize(count) + done);
            std::memcpy(U16(inflated) + count + done, Data<u16>(chars) + done, (usize(len) - done) * 2);
            SetValue(sb, inflated);
            Field<u8>(sb, L().asbCoder) = Utf16;
        }
    }
    SbCount(sb) = count + len;
    return sb;
}

Object* EmptyString(VmThread* t) {
    Object* s = NewLatin1(*t, reinterpret_cast<const u8*>(""), 0);
    return s ? t->vm->Intern(*t, s) : nullptr;
}

Object* ToString(VmThread* t, Object* sb) {
    i32 count = SbCount(sb);
    if (count == 0)
        return EmptyString(t);
    u8 coder = SbCoder(sb);
    if (coder == Latin1) {
        Array* v = NewPrimitiveArray(*t, BasicType::Byte, count);
        if (!v)
            return nullptr;
        std::memcpy(Bytes(v), Bytes(SbValue(sb)), usize(count));
        return NewString(*t, v, Latin1);
    }
    if (Field<u8>(sb, L().asbMaybeLatin1)) {
        usize latin = K::FirstNonLatin1(U16(SbValue(sb)), usize(count));
        if (latin == usize(count)) {
            Array* v = NewPrimitiveArray(*t, BasicType::Byte, count);
            if (!v)
                return nullptr;
            K::Compress(U16(SbValue(sb)), L1(v), usize(count));
            return NewString(*t, v, Latin1);
        }
    }
    Array* v = NewPrimitiveArray(*t, BasicType::Byte, count * 2);
    if (!v)
        return nullptr;
    std::memcpy(Bytes(v), Bytes(SbValue(sb)), usize(count) * 2);
    return NewString(*t, v, Utf16);
}

} // namespace

namespace Rift::Lib {

std::span<const LibIntrinsic> StringBuilderIntrinsics() {
    constexpr const char* B = "java/lang/StringBuilder";
    constexpr u32 F = ReadsHeap | WritesHeap | MayThrowOther;
    constexpr const char* Oom = "java/lang/OutOfMemoryError";
    static const LibIntrinsic table[] = {
        Entry<AppendString>(B, "append", "(Ljava/lang/String;)Ljava/lang/StringBuilder;", F, Oom),
        Entry<AppendChar>(B, "append", "(C)Ljava/lang/StringBuilder;", F | TableOnly, Oom),
        Entry<AppendInteger<i32>>(B, "append", "(I)Ljava/lang/StringBuilder;", F, Oom),
        Entry<AppendInteger<i64>>(B, "append", "(J)Ljava/lang/StringBuilder;", F, Oom),
        Entry<AppendFloating<f64>>(B, "append", "(D)Ljava/lang/StringBuilder;", F, Oom),
        Entry<AppendFloating<f32>>(B, "append", "(F)Ljava/lang/StringBuilder;", F, Oom),
        Entry<AppendBool>(B, "append", "(Z)Ljava/lang/StringBuilder;", F | TableOnly, Oom),
        Entry<AppendChars>(B, "append", "([C)Ljava/lang/StringBuilder;", F | MayThrowNpe,
                           "java/lang/NullPointerException,java/lang/OutOfMemoryError"),
        Entry<ToString>(B, "toString", "()Ljava/lang/String;", ReadsHeap | MayThrowOther, Oom),
    };
    return table;
}

} // namespace Rift::Lib
