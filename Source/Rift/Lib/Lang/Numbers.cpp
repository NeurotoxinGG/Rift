#include "Rift/Lib/Core/Abi.h"
#include "Rift/Lib/Core/Tables.h"
#include "Rift/Lib/Kernels/Digits.h"
#include "Rift/Lib/Kernels/FloatFormat.h"
#include "Rift/Lib/Lang/CharProps.h"
#include "Rift/Lib/Lang/StringData.h"

#include <format>

using namespace Rift;
using namespace Rift::Lib;
namespace K = Rift::Lib::Kernels;

namespace {

Object* Ascii(VmThread* t, const char* p, u32 n) { return NewLatin1(*t, reinterpret_cast<const u8*>(p), i32(n)); }

Object* IntToString(VmThread* t, i32 v) {
    char buf[24];
    return Ascii(t, buf, K::FormatSigned(buf, v));
}

Object* LongToString(VmThread* t, i64 v) {
    char buf[24];
    return Ascii(t, buf, K::FormatSigned(buf, v));
}

Object* UnsignedToString(VmThread* t, u64 v) {
    char buf[24];
    return Ascii(t, buf, K::FormatUnsigned(buf, v));
}

Object* RadixToString(VmThread* t, i64 v, i32 radix) {
    if (radix < 2 || radix > 36)
        radix = 10;
    if (radix == 10)
        return LongToString(t, v);
    char buf[72];
    char* end = buf + sizeof(buf);
    char* p = end;
    u64 m = v < 0 ? 0 - u64(v) : u64(v);
    do {
        *--p = "0123456789abcdefghijklmnopqrstuvwxyz"[m % u32(radix)];
        m /= u32(radix);
    } while (m);
    if (v < 0)
        *--p = '-';
    return Ascii(t, p, u32(end - p));
}

Object* UnsignedRadixToString(VmThread* t, u64 v, i32 radix) {
    if (radix < 2 || radix > 36)
        radix = 10;
    if (std::has_single_bit(u32(radix))) {
        char buf[72];
        return Ascii(t, buf, K::FormatPow2(buf, v, u32(std::countr_zero(u32(radix)))));
    }
    if (radix == 10)
        return UnsignedToString(t, v);
    char buf[72];
    char* end = buf + sizeof(buf);
    char* p = end;
    do {
        *--p = "0123456789abcdefghijklmnopqrstuvwxyz"[v % u32(radix)];
        v /= u32(radix);
    } while (v);
    return Ascii(t, p, u32(end - p));
}

Object* DoubleToString(VmThread* t, f64 v) {
    char buf[32];
    return Ascii(t, buf, K::FormatDouble(v, buf));
}

Object* FloatToString(VmThread* t, f32 v) {
    char buf[32];
    return Ascii(t, buf, K::FormatFloat(v, buf));
}

Object* IntToStringRadix(VmThread* t, i32 v, i32 radix) { return RadixToString(t, v, radix); }
Object* LongToStringRadix(VmThread* t, i64 v, i32 radix) { return RadixToString(t, v, radix); }

template <u32 Shift> Object* IntPow2(VmThread* t, i32 v) {
    char buf[40];
    return Ascii(t, buf, K::FormatPow2(buf, u64(u32(v)), Shift));
}

template <u32 Shift> Object* LongPow2(VmThread* t, i64 v) {
    char buf[72];
    return Ascii(t, buf, K::FormatPow2(buf, u64(v), Shift));
}

Object* IntUnsigned(VmThread* t, i32 v) { return UnsignedToString(t, u32(v)); }
Object* LongUnsigned(VmThread* t, i64 v) { return UnsignedToString(t, u64(v)); }
Object* IntUnsignedRadix(VmThread* t, i32 v, i32 radix) { return UnsignedRadixToString(t, u32(v), radix); }
Object* LongUnsignedRadix(VmThread* t, i64 v, i32 radix) { return UnsignedRadixToString(t, u64(v), radix); }

// Integer.parseInt / Long.parseLong over a String, with the JDK's accumulation and messages.
template <typename T> bool Parse(VmThread* t, Object* s, i32 radix, T& out) {
    constexpr std::string_view Nfe = "java/lang/NumberFormatException";
    if (!s)
        return Throw(*t, Nfe, "Cannot parse null string"), false;
    if (radix < 2)
        return Throw(*t, Nfe, std::format("radix {} less than Character.MIN_RADIX", radix)), false;
    if (radix > 36)
        return Throw(*t, Nfe, std::format("radix {} greater than Character.MAX_RADIX", radix)), false;
    Array* v = StrValue(s);
    u8 coder = StrCoder(s);
    i32 len = Len(v) >> coder;
    auto at = [&](i32 i) -> u32 { return coder == Latin1 ? L1(v)[i] : U16(v)[i]; };
    auto fail = [&] {
        std::string msg = "For input string: \"" + t->vm->StringUtf8(s) + "\"";
        if (radix != 10)
            msg += " under radix " + std::to_string(radix);
        Throw(*t, Nfe, msg);
        return false;
    };
    if (len == 0)
        return fail();
    i32 digit = ~0xff;
    i32 i = 0;
    u32 first = at(i++);
    if (first != '-' && first != '+')
        digit = CharDigit(first, radix);
    if (digit >= 0 || (digit == ~0xff && len > 1)) {
        using U = std::make_unsigned_t<T>;
        T limit = first != '-' ? std::numeric_limits<T>::min() + 1 : std::numeric_limits<T>::min();
        T multmin = limit / radix;
        T result = -(digit & 0xff);
        bool inRange = true;
        while (i < len && (digit = CharDigit(at(i++), radix)) >= 0 &&
               (inRange = result > multmin || (result == multmin && digit <= i32(T(U(radix) * U(multmin) - U(limit)))))) {
            result = T(U(radix) * U(result) - U(digit));
        }
        if (inRange && i == len && digit >= 0) {
            out = first != '-' ? T(0 - U(result)) : result;
            return true;
        }
    }
    return fail();
}

i32 ParseInt(VmThread* t, Object* s) {
    i32 r = 0;
    return Parse(t, s, 10, r) ? r : 0;
}

i32 ParseIntRadix(VmThread* t, Object* s, i32 radix) {
    i32 r = 0;
    return Parse(t, s, radix, r) ? r : 0;
}

i64 ParseLong(VmThread* t, Object* s) {
    i64 r = 0;
    return Parse(t, s, 10, r) ? r : 0;
}

i64 ParseLongRadix(VmThread* t, Object* s, i32 radix) {
    i64 r = 0;
    return Parse(t, s, radix, r) ? r : 0;
}

} // namespace

namespace Rift::Lib {

std::span<const LibIntrinsic> NumberIntrinsics() {
    constexpr const char* I = "java/lang/Integer";
    constexpr const char* L = "java/lang/Long";
    constexpr u32 Alloc = MayThrowOther;
    constexpr const char* Oom = "java/lang/OutOfMemoryError";
    constexpr const char* Nfe = "java/lang/NumberFormatException";
    static const LibIntrinsic table[] = {
        Entry<IntToString>(I, "toString", "(I)Ljava/lang/String;", Alloc, Oom),
        Entry<IntToStringRadix>(I, "toString", "(II)Ljava/lang/String;", Alloc, Oom),
        Entry<IntPow2<4>>(I, "toHexString", "(I)Ljava/lang/String;", Alloc | TableOnly, Oom),
        Entry<IntPow2<3>>(I, "toOctalString", "(I)Ljava/lang/String;", Alloc | TableOnly, Oom),
        Entry<IntPow2<1>>(I, "toBinaryString", "(I)Ljava/lang/String;", Alloc | TableOnly, Oom),
        Entry<IntUnsigned>(I, "toUnsignedString", "(I)Ljava/lang/String;", Alloc, Oom),
        Entry<IntUnsignedRadix>(I, "toUnsignedString", "(II)Ljava/lang/String;", Alloc, Oom),
        Entry<ParseInt>(I, "parseInt", "(Ljava/lang/String;)I", NoAlloc | ReadsHeap | MayThrowOther, Nfe),
        Entry<ParseIntRadix>(I, "parseInt", "(Ljava/lang/String;I)I", NoAlloc | ReadsHeap | MayThrowOther, Nfe),
        Entry<LongToString>(L, "toString", "(J)Ljava/lang/String;", Alloc, Oom),
        Entry<LongToStringRadix>(L, "toString", "(JI)Ljava/lang/String;", Alloc, Oom),
        Entry<LongPow2<4>>(L, "toHexString", "(J)Ljava/lang/String;", Alloc | TableOnly, Oom),
        Entry<LongPow2<3>>(L, "toOctalString", "(J)Ljava/lang/String;", Alloc | TableOnly, Oom),
        Entry<LongPow2<1>>(L, "toBinaryString", "(J)Ljava/lang/String;", Alloc | TableOnly, Oom),
        Entry<LongUnsigned>(L, "toUnsignedString", "(J)Ljava/lang/String;", Alloc, Oom),
        Entry<LongUnsignedRadix>(L, "toUnsignedString", "(JI)Ljava/lang/String;", Alloc, Oom),
        Entry<ParseLong>(L, "parseLong", "(Ljava/lang/String;)J", NoAlloc | ReadsHeap | MayThrowOther, Nfe),
        Entry<ParseLongRadix>(L, "parseLong", "(Ljava/lang/String;I)J", NoAlloc | ReadsHeap | MayThrowOther, Nfe),
        Entry<DoubleToString>("java/lang/Double", "toString", "(D)Ljava/lang/String;", Alloc, Oom),
        Entry<FloatToString>("java/lang/Float", "toString", "(F)Ljava/lang/String;", Alloc, Oom),
        Entry<DoubleToString>("java/lang/String", "valueOf", "(D)Ljava/lang/String;", Alloc, Oom),
        Entry<FloatToString>("java/lang/String", "valueOf", "(F)Ljava/lang/String;", Alloc, Oom),
        Entry<IntToString>("java/lang/String", "valueOf", "(I)Ljava/lang/String;", Alloc, Oom),
        Entry<LongToString>("java/lang/String", "valueOf", "(J)Ljava/lang/String;", Alloc, Oom),
    };
    return table;
}

} // namespace Rift::Lib
