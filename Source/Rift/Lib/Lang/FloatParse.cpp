#include "Rift/Lib/Core/Abi.h"
#include "Rift/Lib/Core/Tables.h"
#include "Rift/Lib/Lang/StringData.h"

#include <charconv>
#include <limits>
#include <string>

using namespace Rift;
using namespace Rift::Lib;

// Double.parseDouble and Float.parseFloat: FloatingDecimal.readJavaFormatString's grammar and messages, with the
// correctly rounded conversion done by std::from_chars on the normalized significant digits.

namespace {

constexpr std::string_view Nfe = "java/lang/NumberFormatException";

struct Syntax {};

template <typename C> struct Scanner {
    const C* s;
    i32 len;

    u32 At(i32 i) const { return s[i]; }
    i32 SkipWs(i32 i) const {
        while (i < len && At(i) <= ' ')
            ++i;
        return i;
    }
    static u32 Lower(u32 c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
    static bool Digit(u32 c, bool dec) {
        return (c >= '0' && c <= '9') || (!dec && Lower(c) >= 'a' && Lower(c) <= 'f');
    }
    void Check(bool ok) const {
        if (!ok)
            throw Syntax{};
    }
    void Symbolic(i32 i, std::string_view sub) const {
        i32 high = i + i32(sub.size());
        bool ok = high <= len;
        for (i32 k = 0; ok && k < i32(sub.size()); ++k)
            ok = At(i + k) == u8(sub[usize(k)]);
        Check(ok && SkipWs(high) == len);
    }
};

enum class Kind { Value, PlusInf, MinusInf, NaN, PlusZero, MinusZero };

// Significant digits, then e<exp> or p<exp>; short inputs stay on the stack.
struct Text {
    char small[64];
    std::string big;
    u32 n = 0;

    void Push(char c) {
        if (n < sizeof(small)) {
            small[n++] = c;
            return;
        }
        if (big.empty())
            big.assign(small, n);
        big.push_back(c);
        ++n;
    }
    const char* Data() const { return n <= sizeof(small) ? small : big.data(); }
};

struct Parsed {
    Kind kind = Kind::Value;
    bool negative = false;
    bool dec = true;
    u64 mantissa = 0; // the significant digits when there are at most 19
    i32 digits = 0;
    i64 exp = 0;
    Text text;
};

// Returns false after "multiple points"; throws Syntax for the generic message.
template <typename C> bool Scan(const Scanner<C>& in, Parsed& out) {
    i32 len = in.len;
    i32 i = in.SkipWs(0);
    in.Check(i != len); // replaced by the "empty String" check in the caller
    u32 ch = in.At(i);
    u32 ssign = ' ';
    if (ch == '-' || ch == '+') {
        ssign = ch;
        ++i;
    }
    out.negative = ssign == '-';
    if (i < len) {
        ch = in.At(i);
        if (ch == 'I') {
            in.Symbolic(i, "Infinity");
            out.kind = out.negative ? Kind::MinusInf : Kind::PlusInf;
            return true;
        }
        if (ch == 'N') {
            in.Symbolic(i, "NaN");
            out.kind = Kind::NaN;
            return true;
        }
        if (ch == '0' && i + 1 < len && in.Lower(in.At(i + 1)) == 'x') {
            out.dec = false;
            i += 2;
        }
    }
    bool dec = out.dec;
    i32 pt = 0, start = i;
    while (i < len && ((ch = in.At(i)) == '0' || ch == '.')) {
        ++i;
        if (ch == '.') {
            if (pt)
                return false;
            pt = i;
        }
    }
    i32 lz = i, tnz = 0;
    while (i < len && (in.Digit(ch = in.At(i), dec) || ch == '.')) {
        i++;
        if (ch == '.') {
            if (pt)
                return false;
            pt = i;
        } else if (ch != '0') {
            tnz = i;
        }
    }
    in.Check(i - start > (pt != 0 ? 1 : 0));
    i32 stop = i;
    i64 ep = 0;
    bool hasExp = false;
    if (i < len && (((ch = in.Lower(in.At(i))) == 'e' && dec) || (ch == 'p' && !dec))) {
        ++i;
        u32 esign = ' ';
        if (i < len && ((ch = in.At(i)) == '-' || ch == '+')) {
            esign = ch;
            ++i;
        }
        while (i < len && in.Digit(ch = in.At(i), true)) {
            ++i;
            ep = ep < 1000000000LL ? ep * 10 + (ch - '0') : 10000000000LL;
        }
        in.Check(i - stop >= 3 || (i - stop == 2 && esign == ' '));
        if (esign == '-')
            ep = -ep;
        hasExp = true;
    }
    in.Check(dec || hasExp);
    if (i < len && ((ch = in.Lower(in.At(i))) == 'f' || ch == 'd'))
        ++i;
    in.Check(in.SkipWs(i) == len);
    if (tnz == 0) {
        out.kind = out.negative ? Kind::MinusZero : Kind::PlusZero;
        return true;
    }
    i64 emult = dec ? 1 : 4;
    if (pt == 0) {
        ep += emult * (stop - tnz);
    } else {
        ep += emult * (pt - tnz);
        if (pt > tnz)
            ep -= emult;
    }
    for (i32 k = lz; k < tnz; ++k)
        if (u32 c = in.At(k); c != '.') {
            out.text.Push(char(c));
            if (dec && ++out.digits <= 19)
                out.mantissa = out.mantissa * 10 + (c - '0');
        }
    // Beyond these bounds every input is zero or infinite; keep from_chars' exponent parsing in range.
    i64 n = i64(out.text.n);
    i64 lim = dec ? 100000 : 400000;
    if (ep + n > lim)
        ep = lim - n;
    if (ep + n < -lim)
        ep = -lim - n;
    out.exp = ep;
    out.text.Push(dec ? 'e' : 'p');
    char buf[24];
    auto r = std::to_chars(buf, buf + sizeof(buf), ep);
    for (const char* c = buf; c < r.ptr; ++c)
        out.text.Push(*c);
    return true;
}

template <typename F> F Convert(const Parsed& p) {
    constexpr F Inf = std::numeric_limits<F>::infinity();
    switch (p.kind) {
    case Kind::PlusInf:
        return Inf;
    case Kind::MinusInf:
        return -Inf;
    case Kind::NaN:
        return std::numeric_limits<F>::quiet_NaN();
    case Kind::PlusZero:
        return F(0);
    case Kind::MinusZero:
        return -F(0);
    default:
        break;
    }
    // Clinger's fast path: an exactly representable mantissa times an exact power of ten rounds once.
    constexpr u64 MaxExact = u64(1) << std::numeric_limits<F>::digits;
    constexpr i64 MaxPow = sizeof(F) == 8 ? 22 : 10;
    if (p.dec && p.digits <= 19 && p.mantissa <= MaxExact && p.exp >= -MaxPow && p.exp <= MaxPow) {
        static constexpr f64 Pow10[] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
                                        1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
        F m = F(p.mantissa);
        F scale = F(Pow10[p.exp < 0 ? -p.exp : p.exp]);
        F v = p.exp < 0 ? m / scale : m * scale;
        return p.negative ? -v : v;
    }
    F v{};
    const char* b = p.text.Data();
    auto r = std::from_chars(b, b + p.text.n, v, p.dec ? std::chars_format::scientific : std::chars_format::hex);
    if (r.ec == std::errc::result_out_of_range) {
        // Too large or too small to represent: the exponent's sign tells which.
        i64 digits = 0;
        while (b[digits] != 'e' && b[digits] != 'p')
            ++digits;
        v = p.exp + digits * (p.dec ? 1 : 4) > 0 ? Inf : F(0);
    }
    return p.negative ? -v : v;
}

template <typename F> F ParseFloating(VmThread* t, Object* s) {
    if (!s)
        return ThrowNpe(*t, NpeCall("String.length()", "in")), F(0);
    Array* v = StrValue(s);
    u8 coder = StrCoder(s);
    i32 len = Len(v) >> coder;
    Parsed p;
    bool ok;
    try {
        if (coder == Latin1) {
            Scanner<u8> in{L1(v), len};
            if (in.SkipWs(0) == len)
                return Throw(*t, Nfe, "empty String"), F(0);
            ok = Scan(in, p);
        } else {
            Scanner<u16> in{U16(v), len};
            if (in.SkipWs(0) == len)
                return Throw(*t, Nfe, "empty String"), F(0);
            ok = Scan(in, p);
        }
    } catch (Syntax) {
        std::string text = t->vm->StringUtf8(s);
        if (len > 1000) {
            // FloatingDecimal.check keeps 497 chars, " ... " and the last 498 (in UTF-16 units).
            std::u16string u(usize(len), u'\0');
            for (i32 k = 0; k < len; ++k)
                u[usize(k)] = coder == Latin1 ? L1(v)[k] : U16(v)[k];
            std::u16string cut = u.substr(0, 497) + u" ... " + u.substr(usize(len - 498));
            Object* tmp = NewUtf16(*t, cut.data(), i32(cut.size()));
            if (!tmp)
                return F(0);
            text = t->vm->StringUtf8(tmp);
        }
        return Throw(*t, Nfe, "For input string: \"" + text + "\""), F(0);
    }
    if (!ok)
        return Throw(*t, Nfe, "multiple points"), F(0);
    return Convert<F>(p);
}

f64 ParseDouble(VmThread* t, Object* s) { return ParseFloating<f64>(t, s); }
f32 ParseFloat(VmThread* t, Object* s) { return ParseFloating<f32>(t, s); }

} // namespace

namespace Rift::Lib {

std::span<const LibIntrinsic> FloatParseIntrinsics() {
    constexpr u32 F = ReadsHeap | MayThrowNpe | MayThrowOther;
    constexpr const char* E = "java/lang/NullPointerException,java/lang/NumberFormatException";
    static const LibIntrinsic table[] = {
        Entry<ParseDouble>("java/lang/Double", "parseDouble", "(Ljava/lang/String;)D", F, E),
        Entry<ParseFloat>("java/lang/Float", "parseFloat", "(Ljava/lang/String;)F", F, E),
        Entry<ParseDouble>("jdk/internal/math/FloatingDecimal", "parseDouble", "(Ljava/lang/String;)D", F, E),
        Entry<ParseFloat>("jdk/internal/math/FloatingDecimal", "parseFloat", "(Ljava/lang/String;)F", F, E),
    };
    return table;
}

} // namespace Rift::Lib
