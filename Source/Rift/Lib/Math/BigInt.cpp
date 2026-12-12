#include "Rift/Lib/Core/Abi.h"
#include "Rift/Lib/Core/Tables.h"

#include <memory>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

using namespace Rift;
using namespace Rift::Lib;

// BigInteger's schoolbook kernels. Magnitudes are big-endian int arrays; the products are computed on
// little-endian 64-bit limbs.

namespace {

RIFT_INLINE u64 MulAdd(u64 a, u64 b, u64 add, u64 carry, u64& hi) {
#if defined(_MSC_VER) && defined(_M_X64)
    u64 h;
    u64 lo = _umul128(a, b, &h);
    unsigned char c = _addcarry_u64(0, lo, add, &lo);
    h += c;
    c = _addcarry_u64(0, lo, carry, &lo);
    hi = h + c;
    return lo;
#else
    unsigned __int128 p = (unsigned __int128)a * b + add + carry;
    hi = u64(p >> 64);
    return u64(p);
#endif
}

// Big-endian ints to little-endian limbs; an odd top int becomes the high limb's low half.
void ToLimbs(const i32* be, i32 n, u64* out) {
    i32 limbs = (n + 1) / 2;
    for (i32 i = 0; i < limbs; ++i) {
        i32 lo = n - 1 - 2 * i, hi = lo - 1;
        out[i] = u64(u32(be[lo])) | (hi >= 0 ? u64(u32(be[hi])) << 32 : 0);
    }
}

// Writes the low `n` ints of the little-endian limbs to big-endian `be`.
void FromLimbs(const u64* limbs, i32* be, i32 n) {
    for (i32 k = 0; k < n; ++k) {
        u64 l = limbs[k / 2];
        be[n - 1 - k] = i32(u32(k & 1 ? l >> 32 : l));
    }
}

void Multiply(const i32* x, i32 xlen, const i32* y, i32 ylen, i32* z, i32 zlen) {
    i32 xl = (xlen + 1) / 2, yl = (ylen + 1) / 2, total = xl + yl;
    u64 stack[3 * 128];
    std::unique_ptr<u64[]> heap;
    u64* buf = stack;
    if (total * 2 > i32(std::size(stack))) {
        heap.reset(new u64[usize(total) * 2]);
        buf = heap.get();
    }
    u64 *a = buf, *b = buf + xl, *r = buf + total;
    ToLimbs(x, xlen, a);
    ToLimbs(y, ylen, b);
    for (i32 i = 0; i < total; ++i)
        r[i] = 0;
    for (i32 i = 0; i < xl; ++i) {
        u64 carry = 0, ai = a[i];
        for (i32 j = 0; j < yl; ++j)
            r[i + j] = MulAdd(ai, b[j], r[i + j], carry, carry);
        r[i + yl] = carry;
    }
    FromLimbs(r, z, zlen);
}

// BigInteger.montReduce, word for word: the result must match the JDK's array contents exactly.
void MontReduce(i32* n, i32 nlen, const i32* mod, i32 mlen, i32 inv) {
    i32 c = 0;
    for (i32 offset = 0, len = mlen; len > 0; ++offset, --len) {
        i32 nEnd = n[nlen - 1 - offset];
        u64 kk = u32(inv) * u32(nEnd), carry = 0;
        i32 pos = nlen - offset - 1;
        for (i32 j = mlen - 1; j >= 0; --j, --pos) {
            u64 product = u32(mod[j]) * kk + u32(n[pos]) + carry;
            n[pos] = i32(u32(product));
            carry = product >> 32;
        }
        // addOne(n, offset, mlen, carry)
        i32 o = nlen - 1 - mlen - offset;
        u64 t = u64(u32(n[o])) + u32(carry);
        n[o] = i32(u32(t));
        if (t >> 32) {
            i32 m = mlen, add = 1;
            while (--m >= 0) {
                if (--o < 0)
                    break;
                if (++n[o] != 0) {
                    add = 0;
                    break;
                }
            }
            c += add;
        }
    }
    auto subN = [&] {
        i64 sum = 0;
        for (i32 len = mlen; --len >= 0;) {
            sum = i64(u32(n[len])) - i64(u32(mod[len])) + (sum >> 32);
            n[len] = i32(sum);
        }
        return i32(sum >> 32);
    };
    while (c > 0)
        c += subN();
    for (;;) {
        i32 cmp = 0;
        for (i32 i = 0; i < mlen && !cmp; ++i)
            cmp = u32(n[i]) < u32(mod[i]) ? -1 : u32(n[i]) > u32(mod[i]) ? 1 : 0;
        if (cmp < 0)
            break;
        subN();
    }
}

Array* Montgomery(VmThread* t, Array* a, Array* b, Array* n, i32 len, i64 inv, Array* product) {
    if (!product || Len(product) < 2 * len) {
        product = NewPrimitiveArray(*t, BasicType::Int, 2 * len);
        if (!product)
            return nullptr;
    }
    i32* z = Data<i32>(product);
    Multiply(Data<i32>(a), len, Data<i32>(b), len, z, 2 * len);
    MontReduce(z, Len(product), Data<i32>(n), len, i32(inv));
    return product;
}

Array* MontgomeryMultiply(VmThread* t, Array* a, Array* b, Array* n, i32 len, i64 inv, Array* product) {
    return Montgomery(t, a, b, n, len, inv, product);
}

Array* MontgomerySquare(VmThread* t, Array* a, Array* n, i32 len, i64 inv, Array* product) {
    return Montgomery(t, a, a, n, len, inv, product);
}

} // namespace

extern "C" {

Array* RiftBigMultiplyToLen(Array* x, i32 xlen, Array* y, i32 ylen, Array* z) {
    Multiply(Data<i32>(x), xlen, Data<i32>(y), ylen, Data<i32>(z), xlen + ylen);
    return z;
}

Array* RiftBigSquareToLen(Array* x, i32 len, Array* z, i32 zlen) {
    const i32* p = Data<i32>(x);
    Multiply(p, len, p, len, Data<i32>(z), zlen);
    return z;
}

i32 RiftBigMulAdd(Array* out, Array* in, i32 offset, i32 len, i32 k) {
    i32* o = Data<i32>(out);
    const i32* s = Data<i32>(in);
    u64 kk = u32(k), carry = 0;
    i32 pos = Len(out) - offset - 1;
    for (i32 j = len - 1; j >= 0; --j, --pos) {
        u64 product = u32(s[j]) * kk + u32(o[pos]) + carry;
        o[pos] = i32(u32(product));
        carry = product >> 32;
    }
    return i32(carry);
}

} // extern "C"

namespace Rift::Lib {

// The Java callers validate lengths and allocate z before calling these.
std::span<const LibIntrinsic> BigIntIntrinsics() {
    constexpr const char* B = "java/math/BigInteger";
    static const LibIntrinsic table[] = {
        Entry<RiftBigMultiplyToLen>(B, "implMultiplyToLen", "([II[II[I)[I", Leaf | WritesArgs),
        Entry<RiftBigSquareToLen>(B, "implSquareToLen", "([II[II)[I", Leaf | WritesArgs),
        Entry<RiftBigMulAdd>(B, "implMulAdd", "([I[IIII)I", Leaf | WritesArgs),
        Entry<MontgomeryMultiply>(B, "implMontgomeryMultiply", "([I[I[IIJ[I)[I", WritesArgs | MayThrowOther,
                                  "java/lang/OutOfMemoryError"),
        Entry<MontgomerySquare>(B, "implMontgomerySquare", "([I[IIJ[I)[I", WritesArgs | MayThrowOther,
                                "java/lang/OutOfMemoryError"),
    };
    return table;
}

} // namespace Rift::Lib
