#include "Rift/Lib/Core/Abi.h"
#include "Rift/Lib/Core/Tables.h"
#include "Rift/Lib/Kernels/Hash.h"
#include "Rift/Lib/Kernels/Search.h"
#include "Rift/Lib/Lang/CharProps.h"
#include "Rift/Lib/Lang/StringData.h"

#include <algorithm>

using namespace Rift;
using namespace Rift::Lib;
namespace K = Rift::Lib::Kernels;

extern "C" {

bool RiftLatin1Equals(Array* a, Array* b) {
    i32 n = Len(a);
    return n == Len(b) && K::MismatchBytes(L1(a), L1(b), usize(n)) == usize(n);
}

i32 RiftLatin1CompareTo(Array* a, Array* b) {
    i32 n1 = Len(a), n2 = Len(b), lim = std::min(n1, n2);
    usize k = K::MismatchBytes(L1(a), L1(b), usize(lim));
    return k < usize(lim) ? i32(L1(a)[k]) - i32(L1(b)[k]) : n1 - n2;
}

i32 RiftLatin1CompareToUtf16(Array* a, Array* b) {
    i32 n1 = Len(a), n2 = Units16(b), lim = std::min(n1, n2);
    const u8* x = L1(a);
    const u16* y = U16(b);
    for (i32 k = 0; k < lim; ++k)
        if (x[k] != y[k])
            return i32(x[k]) - i32(y[k]);
    return n1 - n2;
}

i32 RiftLatin1IndexOfChar(Array* a, i32 ch, i32 from, i32 max) {
    if (from >= max)
        return -1;
    i64 r = K::FindU8(L1(a) + from, usize(max - from), u8(ch));
    return r < 0 ? -1 : from + i32(r);
}

i32 RiftLatin1IndexOfRange(Array* v, i32 vTo, Array* s, i32 sTo, i32 vFrom) {
    if (sTo == 0)
        return 0;
    if (vTo - vFrom < sTo)
        return -1;
    i64 r = K::Search8(L1(v) + vFrom, usize(vTo - vFrom), L1(s), usize(sTo));
    return r < 0 ? -1 : vFrom + i32(r);
}

i32 RiftLatin1IndexOf(Array* v, Array* s) { return RiftLatin1IndexOfRange(v, Len(v), s, Len(s), 0); }

void RiftLatin1InflateChars(Array* src, i32 so, Array* dst, i32 dOff, i32 n) {
    K::Inflate(L1(src) + so, Data<u16>(dst) + dOff, usize(n));
}

void RiftLatin1InflateBytes(Array* src, i32 so, Array* dst, i32 dOff, i32 n) {
    K::Inflate(L1(src) + so, U16(dst) + dOff, usize(n));
}

i32 RiftLatin1HashCode(Array* v) { return K::Hash31U8(0, L1(v), usize(Len(v))); }

i32 RiftLatin1LastIndexOfChar(Array* v, i32 ch, i32 from) {
    if (ch < 0 || ch > 0xff)
        return -1;
    i32 last = std::min(from, Len(v) - 1);
    if (last < 0)
        return -1;
    i64 r = K::FindLastU8(L1(v), usize(last) + 1, u8(ch));
    return i32(r);
}

i32 RiftLatin1LastIndexOf(Array* src, i32 srcCount, Array* tgt, i32 tgtCount, i32 from) {
    const u8* s = L1(src);
    const u8* t = L1(tgt);
    i32 min = tgtCount - 1;
    u8 lastChar = t[min];
    for (i32 i = min + from; i >= min; --i) {
        if (s[i] != lastChar)
            continue;
        i32 start = i - min;
        if (std::equal(t, t + min, s + start))
            return start;
    }
    (void)srcCount;
    return -1;
}

} // extern "C"

namespace {

// Per-byte keys: CharacterDataLatin1.equalsIgnoreCase(a, b) holds iff Fold[a] == Fold[b]; compareToCI orders by
// Lower(Upper(c)) when the uppercase forms differ.
struct CaseTables {
    u16 fold[256];
    u16 upper[256];
    u16 lowerUpper[256];
    CaseTables() {
        for (u32 b = 0; b < 256; ++b) {
            u32 up = b & 0xdf;
            bool letter = (up >= 'A' && up <= 'Z') || (up >= 0xc0 && up <= 0xde && up != 0xd7);
            fold[b] = u16(letter ? up : 0x100 | b);
            upper[b] = u16(CharToUpper(i32(b)));
            lowerUpper[b] = u16(CharToLower(upper[b]));
        }
    }
};

const CaseTables& Case() {
    static const CaseTables t;
    return t;
}

} // namespace

extern "C" {

bool RiftLatin1RegionMatchesCI(Array* value, i32 toff, Array* other, i32 ooff, i32 len) {
    const u8* a = L1(value) + toff;
    const u8* b = L1(other) + ooff;
    const u16* fold = Case().fold;
    for (i32 i = 0; i < len; ++i)
        if (a[i] != b[i] && fold[a[i]] != fold[b[i]])
            return false;
    return true;
}

i32 RiftLatin1CompareToCI(Array* value, Array* other) {
    i32 n1 = Len(value), n2 = Len(other), lim = std::min(n1, n2);
    const u8* a = L1(value);
    const u8* b = L1(other);
    const CaseTables& t = Case();
    for (i32 k = 0; k < lim; ++k)
        if (a[k] != b[k] && t.upper[a[k]] != t.upper[b[k]] && t.lowerUpper[a[k]] != t.lowerUpper[b[k]])
            return i32(t.lowerUpper[a[k]]) - i32(t.lowerUpper[b[k]]);
    return n1 - n2;
}

} // extern "C"

namespace Rift::Lib {

std::span<const LibIntrinsic> StringLatin1Intrinsics() {
    static const LibIntrinsic table[] = {
        Entry<RiftLatin1Equals>("java/lang/StringLatin1", "equals0", "([B[B)Z", ArrayLeaf),
        Entry<RiftLatin1CompareTo>("java/lang/StringLatin1", "compareTo0", "([B[B)I", ArrayLeaf),
        Entry<RiftLatin1CompareToUtf16>("java/lang/StringLatin1", "compareToUTF16_0", "([B[B)I", ArrayLeaf),
        Entry<RiftLatin1IndexOfChar>("java/lang/StringLatin1", "indexOfChar0", "([BIII)I", ArrayLeaf),
        Entry<RiftLatin1IndexOf>("java/lang/StringLatin1", "indexOf0", "([B[B)I", ArrayLeaf),
        Entry<RiftLatin1IndexOfRange>("java/lang/StringLatin1", "indexOf0", "([BI[BII)I", ArrayLeaf),
        Entry<RiftLatin1InflateChars>("java/lang/StringLatin1", "inflate0", "([BI[CII)V", Leaf | WritesArgs),
        Entry<RiftLatin1InflateBytes>("java/lang/StringLatin1", "inflate0", "([BI[BII)V", Leaf | WritesArgs),
        Entry<RiftLatin1HashCode>("java/lang/StringLatin1", "hashCode", "([B)I", ArrayLeaf),
        Entry<RiftLatin1LastIndexOfChar>("java/lang/StringLatin1", "lastIndexOf", "([BII)I", ArrayLeaf),
        Entry<RiftLatin1LastIndexOf>("java/lang/StringLatin1", "lastIndexOf", "([BI[BII)I", ArrayLeaf),
        Entry<RiftLatin1RegionMatchesCI>("java/lang/StringLatin1", "regionMatchesCI", "([BI[BII)Z", ArrayLeaf),
        Entry<RiftLatin1CompareToCI>("java/lang/StringLatin1", "compareToCI", "([B[B)I", ArrayLeaf),
    };
    return table;
}

} // namespace Rift::Lib
