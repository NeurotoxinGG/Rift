#include "Rift/Opt/Intrinsics.h"

#include "Rift/Opt/Boxes.h"
#include "Rift/Universe/Universe.h"

#include <bit>
#include <intrin.h>
#include <cmath>
#include <limits>
#include <string>
#include <unordered_map>

namespace Rift::Opt {

using namespace HIR;

namespace {

enum class Kind : u8 { Pure, Guard };

constexpr Kind Kinds[] = {
#define X(id, kind) Kind::kind,
#include "Rift/Opt/Intrinsics.def"
#undef X
};

constexpr const char* Names[] = {
#define X(id, kind) #id,
#include "Rift/Opt/Intrinsics.def"
#undef X
};

struct Entry {
    const char* owner; // "Math" also matches StrictMath unless strictToo is false
    const char* name;
    const char* desc;
    Intrinsic id;
    bool strictToo = true;
};

using enum Intrinsic;

const Entry Table[] = {
    {"java/lang/Math", "abs", "(I)I", AbsI},
    {"java/lang/Math", "abs", "(J)J", AbsL},
    {"java/lang/Math", "abs", "(F)F", AbsF},
    {"java/lang/Math", "abs", "(D)D", AbsD},
    {"java/lang/Math", "min", "(II)I", MinI},
    {"java/lang/Math", "min", "(JJ)J", MinL},
    {"java/lang/Math", "min", "(FF)F", MinF},
    {"java/lang/Math", "min", "(DD)D", MinD},
    {"java/lang/Math", "max", "(II)I", MaxI},
    {"java/lang/Math", "max", "(JJ)J", MaxL},
    {"java/lang/Math", "max", "(FF)F", MaxF},
    {"java/lang/Math", "max", "(DD)D", MaxD},
    {"java/lang/Math", "sqrt", "(D)D", SqrtD},
    {"java/lang/Math", "floor", "(D)D", FloorD},
    {"java/lang/Math", "ceil", "(D)D", CeilD},
    {"java/lang/Math", "rint", "(D)D", RintD},
    {"java/lang/Math", "round", "(F)I", RoundF},
    {"java/lang/Math", "round", "(D)J", RoundD},
    {"java/lang/Math", "fma", "(FFF)F", FmaF},
    {"java/lang/Math", "fma", "(DDD)D", FmaD},
    {"java/lang/Math", "signum", "(F)F", SignumF},
    {"java/lang/Math", "signum", "(D)D", SignumD},
    {"java/lang/Math", "copySign", "(FF)F", CopySignF, false},
    {"java/lang/Math", "copySign", "(DD)D", CopySignD, false},
    {"java/lang/Math", "multiplyHigh", "(JJ)J", MulHighL},
    {"java/lang/Math", "unsignedMultiplyHigh", "(JJ)J", UMulHighL},
    {"java/lang/Math", "addExact", "(II)I", AddExactI},
    {"java/lang/Math", "addExact", "(JJ)J", AddExactL},
    {"java/lang/Math", "subtractExact", "(II)I", SubExactI},
    {"java/lang/Math", "subtractExact", "(JJ)J", SubExactL},
    {"java/lang/Math", "multiplyExact", "(II)I", MulExactI},
    {"java/lang/Math", "multiplyExact", "(JJ)J", MulExactL},
    {"java/lang/Math", "negateExact", "(I)I", NegExactI},
    {"java/lang/Math", "negateExact", "(J)J", NegExactL},
    {"java/lang/Math", "incrementExact", "(I)I", IncExactI},
    {"java/lang/Math", "incrementExact", "(J)J", IncExactL},
    {"java/lang/Math", "decrementExact", "(I)I", DecExactI},
    {"java/lang/Math", "decrementExact", "(J)J", DecExactL},
    {"java/lang/Math", "absExact", "(I)I", AbsExactI},
    {"java/lang/Math", "absExact", "(J)J", AbsExactL},
    {"java/lang/Math", "toIntExact", "(J)I", ToIntExact},
    {"java/lang/Math", "floorDiv", "(II)I", FloorDivI},
    {"java/lang/Math", "floorDiv", "(JJ)J", FloorDivL},
    {"java/lang/Math", "floorMod", "(II)I", FloorModI},
    {"java/lang/Math", "floorMod", "(JJ)J", FloorModL},
    {"java/lang/Integer", "bitCount", "(I)I", BitCountI},
    {"java/lang/Long", "bitCount", "(J)I", BitCountL},
    {"java/lang/Integer", "numberOfLeadingZeros", "(I)I", NlzI},
    {"java/lang/Long", "numberOfLeadingZeros", "(J)I", NlzL},
    {"java/lang/Integer", "numberOfTrailingZeros", "(I)I", NtzI},
    {"java/lang/Long", "numberOfTrailingZeros", "(J)I", NtzL},
    {"java/lang/Integer", "rotateLeft", "(II)I", RotlI},
    {"java/lang/Long", "rotateLeft", "(JI)J", RotlL},
    {"java/lang/Integer", "rotateRight", "(II)I", RotrI},
    {"java/lang/Long", "rotateRight", "(JI)J", RotrL},
    {"java/lang/Integer", "reverseBytes", "(I)I", ReverseBytesI},
    {"java/lang/Long", "reverseBytes", "(J)J", ReverseBytesL},
    {"java/lang/Short", "reverseBytes", "(S)S", ReverseBytesS},
    {"java/lang/Character", "reverseBytes", "(C)C", ReverseBytesC},
    {"java/lang/Integer", "highestOneBit", "(I)I", HighestOneBitI},
    {"java/lang/Long", "highestOneBit", "(J)J", HighestOneBitL},
    {"java/lang/Integer", "lowestOneBit", "(I)I", LowestOneBitI},
    {"java/lang/Long", "lowestOneBit", "(J)J", LowestOneBitL},
    {"java/lang/Integer", "signum", "(I)I", SignumI},
    {"java/lang/Long", "signum", "(J)I", SignumL},
    {"java/lang/Integer", "compare", "(II)I", CompareI},
    {"java/lang/Long", "compare", "(JJ)I", CompareL},
    {"java/lang/Integer", "compareUnsigned", "(II)I", CompareUnsignedI},
    {"java/lang/Long", "compareUnsigned", "(JJ)I", CompareUnsignedL},
    {"java/lang/Integer", "divideUnsigned", "(II)I", DivideUnsignedI},
    {"java/lang/Long", "divideUnsigned", "(JJ)J", DivideUnsignedL},
    {"java/lang/Integer", "remainderUnsigned", "(II)I", RemainderUnsignedI},
    {"java/lang/Long", "remainderUnsigned", "(JJ)J", RemainderUnsignedL},
    {"java/lang/Integer", "toUnsignedLong", "(I)J", ToUnsignedLong},
    {"java/lang/Integer", "min", "(II)I", MinI},
    {"java/lang/Integer", "max", "(II)I", MaxI},
    {"java/lang/Long", "min", "(JJ)J", MinL},
    {"java/lang/Long", "max", "(JJ)J", MaxL},
    {"java/lang/Float", "floatToRawIntBits", "(F)I", FloatToRawBits},
    {"java/lang/Float", "intBitsToFloat", "(I)F", BitsToFloat},
    {"java/lang/Float", "floatToIntBits", "(F)I", FloatToBits},
    {"java/lang/Double", "doubleToRawLongBits", "(D)J", DoubleToRawBits},
    {"java/lang/Double", "longBitsToDouble", "(J)D", BitsToDouble},
    {"java/lang/Double", "doubleToLongBits", "(D)J", DoubleToBits},
    {"java/lang/Float", "isNaN", "(F)Z", IsNaNF},
    {"java/lang/Double", "isNaN", "(D)Z", IsNaND},
    {"java/lang/Float", "isFinite", "(F)Z", IsFiniteF},
    {"java/lang/Double", "isFinite", "(D)Z", IsFiniteD},
    {"java/lang/Float", "isInfinite", "(F)Z", IsInfiniteF},
    {"java/lang/Double", "isInfinite", "(D)Z", IsInfiniteD},
    {"java/lang/Float", "compare", "(FF)I", CompareF},
    {"java/lang/Double", "compare", "(DD)I", CompareD},
    {"java/lang/Float", "min", "(FF)F", MinF},
    {"java/lang/Float", "max", "(FF)F", MaxF},
    {"java/lang/Double", "min", "(DD)D", MinD},
    {"java/lang/Double", "max", "(DD)D", MaxD},
};

const std::unordered_map<std::string, Intrinsic>& Lookup() {
    static const std::unordered_map<std::string, Intrinsic> map = [] {
        std::unordered_map<std::string, Intrinsic> m;
        for (const Entry& e : Table) {
            std::string key = std::string(e.owner) + '.' + e.name + e.desc;
            m.emplace(key, e.id);
            if (e.strictToo && std::string_view(e.owner) == "java/lang/Math")
                m.emplace(std::string("java/lang/StrictMath.") + e.name + e.desc, e.id);
        }
        return m;
    }();
    return map;
}

i32 I(u64 v) { return i32(u32(v)); }
f32 Fv(u64 v) { return std::bit_cast<f32>(u32(v)); }
f64 Dv(u64 v) { return std::bit_cast<f64>(v); }
u64 Fb(f32 f) { return std::bit_cast<u32>(f); }
u64 Db(f64 d) { return std::bit_cast<u64>(d); }
u64 Iv(i64 v) { return u64(v); }

template <typename T> T JavaMin(T a, T b) {
    if (a != a)
        return a;
    if (b != b)
        return b;
    if (a == 0 && b == 0)
        return std::signbit(a) ? a : b;
    return a < b ? a : b;
}

template <typename T> T JavaMax(T a, T b) {
    if (a != a)
        return a;
    if (b != b)
        return b;
    if (a == 0 && b == 0)
        return std::signbit(a) ? b : a;
    return a > b ? a : b;
}

template <typename T> int JavaCompare(T a, T b) {
    if (a < b)
        return -1;
    if (a > b)
        return 1;
    using Bits = std::conditional_t<sizeof(T) == 4, i32, i64>;
    // Canonical NaN bits make NaN the largest value and -0.0 less than +0.0.
    auto key = [](T x) { return x != x ? std::numeric_limits<Bits>::max() : std::bit_cast<Bits>(x); };
    Bits ka = key(a), kb = key(b);
    return ka == kb ? 0 : ka < kb ? -1 : 1;
}

template <typename T> T FloorDiv(T a, T b) {
    T q = T(std::make_unsigned_t<T>(a) == std::make_unsigned_t<T>(std::numeric_limits<T>::min()) && b == -1 ? a : a / b);
    if ((a % b != 0) && ((a ^ b) < 0))
        --q;
    return q;
}

template <typename T> T FloorMod(T a, T b) {
    T r = b == -1 ? 0 : a % b;
    if (r != 0 && ((r ^ b) < 0))
        r += b;
    return r;
}

i64 RoundHalfUp(f64 x) {
    if (x != x)
        return 0;
    f64 f = std::floor(x);
    f64 r = (x - f) >= 0.5 ? f + 1 : f;
    if (r >= 9223372036854775807.0)
        return INT64_MAX;
    if (r <= -9223372036854775808.0)
        return INT64_MIN;
    return i64(r);
}

i32 RoundHalfUpF(f32 x) {
    if (x != x)
        return 0;
    f32 f = std::floor(x);
    f32 r = (x - f) >= 0.5f ? f + 1 : f;
    if (r >= 2147483647.0f)
        return INT32_MAX;
    if (r <= -2147483648.0f)
        return INT32_MIN;
    return i32(r);
}

} // namespace

const char* IntrinsicName(Intrinsic id) { return Names[u32(id)]; }

bool IntrinsicMayThrow(Intrinsic id) { return Kinds[u32(id)] == Kind::Guard; }

std::optional<Intrinsic> FindIntrinsic(Universe& u, const JMethod* m) {
    if (!m || !m->IsStatic())
        return std::nullopt;
    const auto& sym = u.Symbols();
    std::string_view owner = sym.Str(m->owner->name);
    if (!owner.starts_with("java/lang/"))
        return std::nullopt;
    std::string key(owner);
    key += '.';
    key += sym.Str(m->name);
    key += sym.Str(m->desc);
    auto it = Lookup().find(key);
    if (it == Lookup().end())
        return std::nullopt;
    return it->second;
}

std::optional<u64> FoldIntrinsic(Intrinsic id, std::span<const u64> a) {
    auto x = [&](u32 i) { return a[i]; };
    switch (id) {
    case AbsI:
        return Iv(I(x(0)) < 0 ? i32(0u - u32(x(0))) : I(x(0)));
    case AbsL:
        return Iv(i64(x(0)) < 0 ? i64(0 - x(0)) : i64(x(0)));
    case AbsF:
        return x(0) & 0x7fffffffu;
    case AbsD:
        return x(0) & 0x7fffffffffffffffull;
    case MinI:
        return Iv(std::min(I(x(0)), I(x(1))));
    case MaxI:
        return Iv(std::max(I(x(0)), I(x(1))));
    case MinL:
        return Iv(std::min(i64(x(0)), i64(x(1))));
    case MaxL:
        return Iv(std::max(i64(x(0)), i64(x(1))));
    case MinF:
        return Fb(JavaMin(Fv(x(0)), Fv(x(1))));
    case MaxF:
        return Fb(JavaMax(Fv(x(0)), Fv(x(1))));
    case MinD:
        return Db(JavaMin(Dv(x(0)), Dv(x(1))));
    case MaxD:
        return Db(JavaMax(Dv(x(0)), Dv(x(1))));
    case SqrtD:
        return Db(std::sqrt(Dv(x(0))));
    case FloorD:
        return Db(std::floor(Dv(x(0))));
    case CeilD:
        return Db(std::ceil(Dv(x(0))));
    case RintD:
        return Db(std::nearbyint(Dv(x(0))));
    case RoundF:
        return Iv(RoundHalfUpF(Fv(x(0))));
    case RoundD:
        return Iv(RoundHalfUp(Dv(x(0))));
    case FmaF:
        return Fb(std::fma(Fv(x(0)), Fv(x(1)), Fv(x(2))));
    case FmaD:
        return Db(std::fma(Dv(x(0)), Dv(x(1)), Dv(x(2))));
    case SignumF: {
        f32 v = Fv(x(0));
        return v != v || v == 0 ? x(0) : Fb(v > 0 ? 1.0f : -1.0f);
    }
    case SignumD: {
        f64 v = Dv(x(0));
        return v != v || v == 0 ? x(0) : Db(v > 0 ? 1.0 : -1.0);
    }
    case CopySignF:
        return (x(0) & 0x7fffffffu) | (x(1) & 0x80000000u);
    case CopySignD:
        return (x(0) & 0x7fffffffffffffffull) | (x(1) & 0x8000000000000000ull);
    case MulHighL: {
        i64 hi;
        _mul128(i64(x(0)), i64(x(1)), &hi);
        return u64(hi);
    }
    case UMulHighL: {
        u64 hi;
        _umul128(x(0), x(1), &hi);
        return hi;
    }
    case AddExactI:
    case SubExactI:
    case MulExactI: {
        i64 p = id == AddExactI ? i64(I(x(0))) + I(x(1)) : id == SubExactI ? i64(I(x(0))) - I(x(1)) : i64(I(x(0))) * I(x(1));
        if (p != i32(p))
            return std::nullopt;
        return Iv(p);
    }
    case AddExactL:
    case SubExactL:
    case MulExactL: {
        i64 p = i64(x(0)), q = i64(x(1)), r;
        bool ov;
        if (id == AddExactL) {
            r = i64(x(0) + x(1));
            ov = ((p ^ r) & (q ^ r)) < 0;
        } else if (id == SubExactL) {
            r = i64(x(0) - x(1));
            ov = ((p ^ q) & (p ^ r)) < 0;
        } else {
            i64 hi;
            r = _mul128(p, q, &hi);
            ov = hi != (r >> 63);
        }
        if (ov)
            return std::nullopt;
        return Iv(r);
    }
    case NegExactI:
    case AbsExactI:
        if (I(x(0)) == INT32_MIN)
            return std::nullopt;
        return Iv(id == NegExactI || I(x(0)) < 0 ? -I(x(0)) : I(x(0)));
    case NegExactL:
    case AbsExactL:
        if (i64(x(0)) == INT64_MIN)
            return std::nullopt;
        return Iv(id == NegExactL || i64(x(0)) < 0 ? -i64(x(0)) : i64(x(0)));
    case IncExactI:
        if (I(x(0)) == INT32_MAX)
            return std::nullopt;
        return Iv(I(x(0)) + 1);
    case DecExactI:
        if (I(x(0)) == INT32_MIN)
            return std::nullopt;
        return Iv(I(x(0)) - 1);
    case IncExactL:
        if (i64(x(0)) == INT64_MAX)
            return std::nullopt;
        return Iv(i64(x(0)) + 1);
    case DecExactL:
        if (i64(x(0)) == INT64_MIN)
            return std::nullopt;
        return Iv(i64(x(0)) - 1);
    case ToIntExact:
        if (i64(x(0)) != i32(x(0)))
            return std::nullopt;
        return Iv(i32(x(0)));
    case FloorDivI:
        if (I(x(1)) == 0)
            return std::nullopt;
        return Iv(FloorDiv(I(x(0)), I(x(1))));
    case FloorDivL:
        if (x(1) == 0)
            return std::nullopt;
        return Iv(FloorDiv(i64(x(0)), i64(x(1))));
    case FloorModI:
        if (I(x(1)) == 0)
            return std::nullopt;
        return Iv(FloorMod(I(x(0)), I(x(1))));
    case FloorModL:
        if (x(1) == 0)
            return std::nullopt;
        return Iv(FloorMod(i64(x(0)), i64(x(1))));
    case BitCountI:
        return std::popcount(u32(x(0)));
    case BitCountL:
        return std::popcount(x(0));
    case NlzI:
        return std::countl_zero(u32(x(0)));
    case NlzL:
        return std::countl_zero(x(0));
    case NtzI:
        return std::countr_zero(u32(x(0)));
    case NtzL:
        return std::countr_zero(x(0));
    case RotlI:
        return Iv(i32(std::rotl(u32(x(0)), I(x(1)) & 31)));
    case RotrI:
        return Iv(i32(std::rotr(u32(x(0)), I(x(1)) & 31)));
    case RotlL:
        return std::rotl(x(0), I(x(1)) & 63);
    case RotrL:
        return std::rotr(x(0), I(x(1)) & 63);
    case ReverseBytesI:
        return Iv(i32(std::byteswap(u32(x(0)))));
    case ReverseBytesL:
        return std::byteswap(x(0));
    case ReverseBytesS:
        return Iv(i16(std::byteswap(u16(x(0)))));
    case ReverseBytesC:
        return std::byteswap(u16(x(0)));
    case HighestOneBitI:
        return Iv(i32(u32(x(0)) ? 0x80000000u >> std::countl_zero(u32(x(0))) : 0));
    case HighestOneBitL:
        return x(0) ? 0x8000000000000000ull >> std::countl_zero(x(0)) : 0;
    case LowestOneBitI:
        return Iv(i32(u32(x(0)) & (0u - u32(x(0)))));
    case LowestOneBitL:
        return x(0) & (0 - x(0));
    case SignumI:
        return Iv((I(x(0)) > 0) - (I(x(0)) < 0));
    case SignumL:
        return Iv((i64(x(0)) > 0) - (i64(x(0)) < 0));
    case CompareI:
        return Iv((I(x(0)) > I(x(1))) - (I(x(0)) < I(x(1))));
    case CompareL:
        return Iv((i64(x(0)) > i64(x(1))) - (i64(x(0)) < i64(x(1))));
    case CompareUnsignedI:
        return Iv((u32(x(0)) > u32(x(1))) - (u32(x(0)) < u32(x(1))));
    case CompareUnsignedL:
        return Iv((x(0) > x(1)) - (x(0) < x(1)));
    case DivideUnsignedI:
    case RemainderUnsignedI:
        if (u32(x(1)) == 0)
            return std::nullopt;
        return Iv(i32(id == DivideUnsignedI ? u32(x(0)) / u32(x(1)) : u32(x(0)) % u32(x(1))));
    case DivideUnsignedL:
    case RemainderUnsignedL:
        if (x(1) == 0)
            return std::nullopt;
        return id == DivideUnsignedL ? x(0) / x(1) : x(0) % x(1);
    case ToUnsignedLong:
        return u32(x(0));
    case FloatToRawBits:
        return Iv(I(x(0)));
    case BitsToFloat:
        return u32(x(0));
    case FloatToBits:
        return Iv(Fv(x(0)) != Fv(x(0)) ? 0x7fc00000 : I(x(0)));
    case DoubleToRawBits:
    case BitsToDouble:
        return x(0);
    case DoubleToBits:
        return Dv(x(0)) != Dv(x(0)) ? 0x7ff8000000000000ull : x(0);
    case IsNaNF:
        return Fv(x(0)) != Fv(x(0));
    case IsNaND:
        return Dv(x(0)) != Dv(x(0));
    case IsFiniteF:
        return std::isfinite(Fv(x(0)));
    case IsFiniteD:
        return std::isfinite(Dv(x(0)));
    case IsInfiniteF:
        return std::isinf(Fv(x(0)));
    case IsInfiniteD:
        return std::isinf(Dv(x(0)));
    case CompareF:
        return Iv(JavaCompare(Fv(x(0)), Fv(x(1))));
    case CompareD:
        return Iv(JavaCompare(Dv(x(0)), Dv(x(1))));
    default:
        return std::nullopt;
    }
}

namespace {

Type DescType(char c) {
    switch (c) {
    case 'I':
        return Type::I32;
    case 'J':
        return Type::I64;
    case 'B':
        return Type::I8;
    case 'S':
        return Type::I16;
    case 'C':
        return Type::U16;
    case 'Z':
        return Type::Bool;
    case 'F':
        return Type::F32;
    case 'D':
        return Type::F64;
    default:
        return Type::Ref;
    }
}

struct UnsafeAccess {
    Op op;
    Type type;
    bool fence = false;
};

// jdk.internal.misc.Unsafe's plain, volatile, acquire/release, opaque and unaligned accessors and its
// compare-and-set family. Java threads run one at a time under the VM lock, so every ordering is the plain one.
std::optional<UnsafeAccess> MatchUnsafe(Universe& u, const JMethod* m) {
    const auto& sym = u.Symbols();
    if (sym.Str(m->owner->name) != "jdk/internal/misc/Unsafe" || m->IsStatic())
        return std::nullopt;
    std::string_view name = sym.Str(m->name), desc = sym.Str(m->desc);
    static constexpr std::string_view Types[] = {"Int", "Long", "Byte", "Short", "Char", "Boolean", "Float", "Double",
                                                 "Reference"};
    static constexpr char Codes[] = {'I', 'J', 'B', 'S', 'C', 'Z', 'F', 'D', 'L'};
    auto code = [](char c) { return c == 'L' ? std::string("Ljava/lang/Object;") : std::string(1, c); };
    auto split = [&](std::string_view rest, std::initializer_list<std::string_view> suffixes) -> int {
        for (u32 i = 0; i < 9; ++i) {
            if (!rest.starts_with(Types[i]))
                continue;
            std::string_view tail = rest.substr(Types[i].size());
            for (std::string_view s : suffixes)
                if (tail == s)
                    return int(i);
        }
        return -1;
    };
    if (name.starts_with("get")) {
        int i = split(name.substr(3), {"", "Volatile", "Acquire", "Opaque", "Unaligned"});
        if (i >= 0 && desc == "(Ljava/lang/Object;J)" + code(Codes[i]))
            return UnsafeAccess{Op::RawLoad, DescType(Codes[i])};
    } else if (name.starts_with("put")) {
        int i = split(name.substr(3), {"", "Volatile", "Release", "Opaque", "Unaligned"});
        if (i >= 0 && desc == "(Ljava/lang/Object;J" + code(Codes[i]) + ")V")
            return UnsafeAccess{Op::RawStore, DescType(Codes[i]), name.ends_with("Volatile")};
    } else {
        std::string_view rest = name.starts_with("compareAndSet")       ? name.substr(13)
                                : name.starts_with("weakCompareAndSet") ? name.substr(17)
                                                                         : std::string_view{};
        int i = rest.empty() ? -1 : split(rest, {"", "Plain", "Acquire", "Release"});
        if (i >= 0 && (Codes[i] == 'I' || Codes[i] == 'J' || Codes[i] == 'L') &&
            desc == "(Ljava/lang/Object;J" + code(Codes[i]) + code(Codes[i]) + ")Z")
            return UnsafeAccess{Op::RawCas, DescType(Codes[i])};
    }
    return std::nullopt;
}

} // namespace

bool IsUnsafeAccess(Universe& u, const JMethod* m) { return MatchUnsafe(u, m).has_value(); }

IntrinsifyStats Intrinsify(Graph& g) {
    IntrinsifyStats stats;
    Universe& u = g.GetUniverse();
    std::vector<ValueId> calls;
    for (BlockId b = 0; b < g.BlockCount(); ++b) {
        if (g.B(b).dead)
            continue;
        g.ForEachValue(b, [&](ValueId v) {
            Op op = g.V(v).op;
            if (op == Op::InvokeStatic || op == Op::InvokeVirtual || op == Op::InvokeSpecial)
                calls.push_back(v);
        });
    }
    std::vector<ValueId> ops;
    for (ValueId v : calls) {
        if (g.V(v).op != Op::InvokeStatic) {
            auto access = MatchUnsafe(u, g.V(v).Ptr<JMethod>());
            if (!access)
                continue;
            BlockId b = g.V(v).block;
            ops.clear();
            for (u32 i = 1; i < g.OperandCount(v); ++i)
                ops.push_back(g.Operand(v, i));
            Type t = access->op == Op::RawCas ? Type::Bool : access->op == Op::RawStore ? Type::Void : g.V(v).type;
            ValueId r = g.InsertBefore(v, access->op, t, ops, u64(access->type) | (access->fence ? RawFence : 0));
            g.V(r).bci = g.V(v).bci;
            if (t != Type::Void)
                g.ReplaceAllUses(v, r);
            g.Remove(v);
            g.CollapseTryJump(b); // a raw access cannot throw, so a try region around it is gone
            ++stats.unsafe;
            continue;
        }
        if (BoxMethod box; FindBox(u, g.V(v).Ptr<JMethod>(), box)) {
            BlockId b = g.V(v).block;
            ValueId term = g.Terminator(b);
            if (term != NoIndex && g.V(term).op == Op::TryJump)
                continue;
            ValueId arg = g.Operand(v, 0);
            ValueId init = g.InsertBefore(v, Op::ClassInit, Type::Void, {}, u64(box.cache));
            g.V(init).bci = g.V(v).bci;
            ValueId r = g.InsertBefore(v, Op::Box, Type::Ref, std::span<const ValueId>(&arg, 1), g.V(v).aux);
            g.V(r).bci = g.V(v).bci;
            g.StampOf(r) = {box.box, Stamp::NonNull | Stamp::Exact};
            g.ReplaceAllUses(v, r);
            g.Remove(v);
            ++stats.calls;
            ++stats.boxes;
            continue;
        }
        auto id = FindIntrinsic(u, g.V(v).Ptr<JMethod>());
        if (!id)
            continue;
        BlockId b = g.V(v).block;
        ValueId term = g.Terminator(b);
        // A throwing intrinsic inside a try region keeps its call, so the exception edge stays exact.
        if (IntrinsicMayThrow(*id) && term != NoIndex && g.V(term).op == Op::TryJump)
            continue;
        ops.clear();
        for (u32 i = 0; i < g.OperandCount(v); ++i)
            ops.push_back(g.Operand(v, i));
        ValueId r = g.InsertBefore(v, IntrinsicMayThrow(*id) ? Op::IntrinsicGuard : Op::Intrinsic, g.V(v).type, ops,
                                   u64(*id));
        g.V(r).bci = g.V(v).bci;
        g.ReplaceAllUses(v, r);
        g.Remove(v);
        g.CollapseTryJump(b);
        ++stats.calls;
    }
    return stats;
}

} // namespace Rift::Opt
