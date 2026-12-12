#include "Rift/Lib/Kernels/FloatFormat.h"

#include "Rift/Lib/Kernels/Digits.h"

#include <atomic>
#include <bit>
#include <cstring>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace Rift::Lib::Kernels {

namespace {

RIFT_INLINE i64 MulHigh(i64 a, i64 b) {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64))
    return __mulh(a, b);
#else
    return i64((__int128(a) * b) >> 64);
#endif
}

constexpr i32 GeMin = -342, GeMax = 324;

RIFT_INLINE i32 Flog10Pow2(i32 q) { return i32((i64(q) * 661971961083LL) >> 41); }
RIFT_INLINE i32 Flog10ThreeQuartersPow2(i32 q) { return i32((i64(q) * 661971961083LL - 274743187321LL) >> 41); }
RIFT_INLINE i32 Flog2Pow10(i32 e) { return i32((i64(e) * 913124641741LL) >> 38); }

constexpr u64 Pow10[] = {1ull,
                         10ull,
                         100ull,
                         1000ull,
                         10000ull,
                         100000ull,
                         1000000ull,
                         10000000ull,
                         100000000ull,
                         1000000000ull,
                         10000000000ull,
                         100000000000ull,
                         1000000000000ull,
                         10000000000000ull,
                         100000000000000ull,
                         1000000000000000ull,
                         10000000000000000ull,
                         100000000000000000ull,
                         1000000000000000000ull,
                         10000000000000000000ull};

// g = floor(10^e 2^-r) + 1 with r = flog2pow10(e) - 125, split as g1 2^63 + g0. Computed on first use of each e
// with a small bignum instead of shipping the 10 KB table.
struct G {
    u64 g1, g0;
};
G g_table[GeMax - GeMin + 1];
std::atomic<u8> g_ready[GeMax - GeMin + 1];

void ComputeG(i32 e, G& out) {
    std::vector<u32> b;
    i32 r = Flog2Pow10(e) - 125;
    auto shiftLeft = [&](u32 s) {
        std::vector<u32> x(b.size() + s / 32 + 1, 0);
        for (usize i = 0; i < b.size(); ++i) {
            u64 v = u64(b[i]) << (s % 32);
            x[i + s / 32] |= u32(v);
            x[i + s / 32 + 1] |= u32(v >> 32);
        }
        b.swap(x);
    };
    if (e >= 0) {
        b.push_back(1);
        for (i32 i = 0; i < e; ++i) {
            u64 carry = 0;
            for (u32& limb : b) {
                u64 v = u64(limb) * 10 + carry;
                limb = u32(v);
                carry = v >> 32;
            }
            if (carry)
                b.push_back(u32(carry));
        }
        if (r < 0) {
            shiftLeft(u32(-r));
        } else if (r > 0) {
            u32 s = u32(r);
            std::vector<u32> x(b.size(), 0);
            for (usize i = s / 32; i < b.size(); ++i) {
                u64 v = u64(b[i]) >> (s % 32);
                if (i + 1 < b.size() && s % 32)
                    v |= u64(b[i + 1]) << (32 - s % 32);
                x[i - s / 32] = u32(v);
            }
            b.swap(x);
        }
    } else {
        u32 s = u32(-r);
        b.assign(s / 32 + 1, 0);
        b[s / 32] = 1u << (s % 32);
        for (i32 i = 0; i < -e; ++i) {
            u64 rem = 0;
            for (usize j = b.size(); j-- > 0;) {
                u64 v = (rem << 32) | b[j];
                b[j] = u32(v / 10);
                rem = v % 10;
            }
        }
    }
    b.resize(std::max<usize>(b.size(), 4), 0);
    u64 lo = u64(b[0]) | u64(b[1]) << 32;
    u64 hi = u64(b[2]) | u64(b[3]) << 32;
    lo += 1;
    hi += lo == 0 ? 1 : 0;
    out.g1 = (hi << 1) | (lo >> 63);
    out.g0 = lo & ~(u64(1) << 63);
}

const G& Gtab(i32 e) {
    u32 i = u32(e - GeMin);
    if (!g_ready[i].load(std::memory_order_acquire)) {
        ComputeG(e, g_table[i]);
        g_ready[i].store(1, std::memory_order_release);
    }
    return g_table[i];
}

// The digits f (without leading zeros) of value f 10^e, rendered as Double.toString renders them.
u32 Render(char* out, u64 f, i32 e) {
    char digits[20];
    u32 len = FormatUnsigned(digits, f);
    i32 dexp = e + i32(len);
    while (len > 1 && digits[len - 1] == '0')
        --len;
    char* p = out;
    if (dexp > 0 && dexp <= 7) {
        u32 whole = u32(dexp);
        for (u32 i = 0; i < whole; ++i)
            *p++ = i < len ? digits[i] : '0';
        *p++ = '.';
        if (len > whole)
            for (u32 i = whole; i < len; ++i)
                *p++ = digits[i];
        else
            *p++ = '0';
    } else if (dexp > -3 && dexp <= 0) {
        *p++ = '0';
        *p++ = '.';
        for (i32 i = dexp; i < 0; ++i)
            *p++ = '0';
        for (u32 i = 0; i < len; ++i)
            *p++ = digits[i];
    } else {
        *p++ = digits[0];
        *p++ = '.';
        if (len > 1)
            for (u32 i = 1; i < len; ++i)
                *p++ = digits[i];
        else
            *p++ = '0';
        *p++ = 'E';
        i32 x = dexp - 1;
        if (x < 0) {
            *p++ = '-';
            x = -x;
        }
        p += FormatUnsigned(p, u64(x));
    }
    return u32(p - out);
}

RIFT_INLINE i64 RopDouble(u64 g1, u64 g0, i64 cp) {
    constexpr i64 Mask63 = 0x7fffffffffffffffLL;
    i64 x1 = MulHigh(i64(g0), cp);
    i64 y0 = i64(g1) * cp;
    i64 y1 = MulHigh(i64(g1), cp);
    i64 z = i64(u64(y0) >> 1) + x1;
    i64 vbp = y1 + i64(u64(z) >> 63);
    return vbp | i64(u64((z & Mask63) + Mask63) >> 63);
}

u32 DoubleDecimal(char* out, i32 q, i64 c, i32 dk) {
    constexpr i32 QMin = -1074;
    constexpr i64 CMin = i64(1) << 52;
    i32 outBit = i32(c & 1);
    i64 cb = c << 2;
    i64 cbr = cb + 2;
    i64 cbl;
    i32 k;
    if (c != CMin || q == QMin) {
        cbl = cb - 2;
        k = Flog10Pow2(q);
    } else {
        cbl = cb - 1;
        k = Flog10ThreeQuartersPow2(q);
    }
    i32 h = q + Flog2Pow10(-k) + 2;
    const G& g = Gtab(-k);
    i64 vb = RopDouble(g.g1, g.g0, cb << h);
    i64 vbl = RopDouble(g.g1, g.g0, cbl << h);
    i64 vbr = RopDouble(g.g1, g.g0, cbr << h);
    i64 s = vb >> 2;
    if (s >= 100) {
        i64 sp10 = 10 * MulHigh(s, i64(115292150460684698LL) << 4);
        i64 tp10 = sp10 + 10;
        bool upin = vbl + outBit <= sp10 << 2;
        bool wpin = (tp10 << 2) + outBit <= vbr;
        if (upin != wpin)
            return Render(out, u64(upin ? sp10 : tp10), k);
    }
    i64 t = s + 1;
    bool uin = vbl + outBit <= s << 2;
    bool win = (t << 2) + outBit <= vbr;
    if (uin != win)
        return Render(out, u64(uin ? s : t), k + dk);
    i64 cmp = vb - ((s + t) << 1);
    bool away = cmp > 0 || (cmp == 0 && (s & 1) != 0);
    return Render(out, u64(away ? t : s), k + dk);
}

RIFT_INLINE i32 RopFloat(i64 g, i64 cp) {
    constexpr i64 Mask32 = (i64(1) << 32) - 1;
    i64 x1 = MulHigh(g, cp);
    i64 vbp = i64(u64(x1) >> 31);
    return i32(vbp | i64(u64((x1 & Mask32) + Mask32) >> 32));
}

u32 FloatDecimal(char* out, i32 q, i32 c, i32 dk) {
    constexpr i32 QMin = -149;
    constexpr i32 CMin = 1 << 23;
    i32 outBit = c & 1;
    i64 cb = i64(c) << 2;
    i64 cbr = cb + 2;
    i64 cbl;
    i32 k;
    if (c != CMin || q == QMin) {
        cbl = cb - 2;
        k = Flog10Pow2(q);
    } else {
        cbl = cb - 1;
        k = Flog10ThreeQuartersPow2(q);
    }
    i32 h = q + Flog2Pow10(-k) + 33;
    i64 g = i64(Gtab(-k).g1) + 1;
    i32 vb = RopFloat(g, cb << h);
    i32 vbl = RopFloat(g, cbl << h);
    i32 vbr = RopFloat(g, cbr << h);
    i32 s = vb >> 2;
    if (s >= 100) {
        i32 sp10 = 10 * i32(u64(i64(s) * 1717986919LL) >> 34);
        i32 tp10 = sp10 + 10;
        bool upin = vbl + outBit <= sp10 << 2;
        bool wpin = (tp10 << 2) + outBit <= vbr;
        if (upin != wpin)
            return Render(out, u64(upin ? sp10 : tp10), k);
    }
    i32 t = s + 1;
    bool uin = vbl + outBit <= s << 2;
    bool win = (t << 2) + outBit <= vbr;
    if (uin != win)
        return Render(out, u64(uin ? s : t), k + dk);
    i32 cmp = vb - ((s + t) << 1);
    bool away = cmp > 0 || (cmp == 0 && (s & 1) != 0);
    return Render(out, u64(away ? t : s), k + dk);
}

u32 Special(char* out, const char* s) {
    u32 n = u32(std::strlen(s));
    std::memcpy(out, s, n);
    return n;
}

} // namespace

u32 FormatDouble(f64 v, char* out) {
    constexpr i32 P = 53, QMin = -1074;
    constexpr i64 TMask = (i64(1) << 52) - 1;
    i64 bits = std::bit_cast<i64>(v);
    i64 t = bits & TMask;
    i32 bq = i32(u64(bits) >> 52) & 0x7ff;
    if (bq == 0x7ff)
        return Special(out, t ? "NaN" : bits > 0 ? "Infinity" : "-Infinity");
    char* p = out;
    if (bits < 0)
        *p++ = '-';
    if (bq != 0) {
        i32 mq = -QMin + 1 - bq;
        i64 c = (i64(1) << 52) | t;
        if (0 < mq && mq < P) {
            i64 f = c >> mq;
            if (f << mq == c)
                return u32(p - out) + Render(p, u64(f), 0);
        }
        return u32(p - out) + DoubleDecimal(p, -mq, c, 0);
    }
    if (t != 0)
        return u32(p - out) + (t < 3 ? DoubleDecimal(p, QMin, 10 * t, -1) : DoubleDecimal(p, QMin, t, 0));
    return u32(p - out) + Special(p, "0.0");
}

u32 FormatFloat(f32 v, char* out) {
    constexpr i32 P = 24, QMin = -149;
    constexpr i32 TMask = (1 << 23) - 1;
    i32 bits = std::bit_cast<i32>(v);
    i32 t = bits & TMask;
    i32 bq = i32(u32(bits) >> 23) & 0xff;
    if (bq == 0xff)
        return Special(out, t ? "NaN" : bits > 0 ? "Infinity" : "-Infinity");
    char* p = out;
    if (bits < 0)
        *p++ = '-';
    if (bq != 0) {
        i32 mq = -QMin + 1 - bq;
        i32 c = (1 << 23) | t;
        if (0 < mq && mq < P) {
            i32 f = c >> mq;
            if (f << mq == c)
                return u32(p - out) + Render(p, u64(f), 0);
        }
        return u32(p - out) + FloatDecimal(p, -mq, c, 0);
    }
    if (t != 0)
        return u32(p - out) + (t < 8 ? FloatDecimal(p, QMin, 10 * t, -1) : FloatDecimal(p, QMin, t, 0));
    return u32(p - out) + Special(p, "0.0");
}

} // namespace Rift::Lib::Kernels
