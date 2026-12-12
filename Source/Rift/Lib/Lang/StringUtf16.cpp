#include "Rift/Lib/Core/Abi.h"
#include "Rift/Lib/Core/Tables.h"
#include "Rift/Lib/Kernels/Hash.h"
#include "Rift/Lib/Kernels/Search.h"
#include "Rift/Lib/Lang/StringData.h"

#include <algorithm>

using namespace Rift;
using namespace Rift::Lib;
namespace K = Rift::Lib::Kernels;

extern "C" {

i32 RiftUtf16CompareTo(Array* a, Array* b) {
    i32 n1 = Units16(a), n2 = Units16(b), lim = std::min(n1, n2);
    usize k = K::MismatchBytes(U16(a), U16(b), usize(lim) * 2) / 2;
    return k < usize(lim) ? i32(U16(a)[k]) - i32(U16(b)[k]) : n1 - n2;
}

i32 RiftUtf16CompareToLatin1(Array* a, Array* b) {
    i32 n1 = Units16(a), n2 = Len(b), lim = std::min(n1, n2);
    const u16* x = U16(a);
    const u8* y = L1(b);
    for (i32 k = 0; k < lim; ++k)
        if (x[k] != y[k])
            return i32(x[k]) - i32(y[k]);
    return n1 - n2;
}

i32 RiftUtf16IndexOfChar(Array* a, i32 ch, i32 from, i32 max) {
    if (from >= max || u32(ch) > 0xffff)
        return -1;
    i64 r = K::FindU16(U16(a) + from, usize(max - from), u16(ch));
    return r < 0 ? -1 : from + i32(r);
}

i32 RiftUtf16IndexOfRange(Array* v, i32 vTo, Array* s, i32 sTo, i32 vFrom) {
    if (sTo == 0)
        return 0;
    if (vTo - vFrom < sTo)
        return -1;
    i64 r = K::Search16(U16(v) + vFrom, usize(vTo - vFrom), U16(s), usize(sTo));
    return r < 0 ? -1 : vFrom + i32(r);
}

i32 RiftUtf16IndexOf(Array* v, Array* s) {
    if (Len(s) == 0)
        return 0;
    if (Len(v) < Len(s))
        return -1;
    return RiftUtf16IndexOfRange(v, Units16(v), s, Units16(s), 0);
}

i32 RiftUtf16IndexOfLatin1Range(Array* v, i32 vTo, Array* s, i32 sTo, i32 vFrom) {
    if (sTo == 0)
        return 0;
    if (vTo - vFrom < sTo)
        return -1;
    i64 r = K::Search16x8(U16(v) + vFrom, usize(vTo - vFrom), L1(s), usize(sTo));
    return r < 0 ? -1 : vFrom + i32(r);
}

i32 RiftUtf16IndexOfLatin1(Array* v, Array* s) {
    if (Len(s) == 0)
        return 0;
    if (Units16(v) < Len(s))
        return -1;
    return RiftUtf16IndexOfLatin1Range(v, Units16(v), s, Len(s), 0);
}

i32 RiftUtf16CompressChars(Array* src, i32 so, Array* dst, i32 dOff, i32 n) {
    return i32(K::Compress(Data<u16>(src) + so, L1(dst) + dOff, usize(n)));
}

i32 RiftUtf16CompressBytes(Array* src, i32 so, Array* dst, i32 dOff, i32 n) {
    return i32(K::Compress(U16(src) + so, L1(dst) + dOff, usize(n)));
}

void RiftUtf16GetChars(Array* v, i32 begin, i32 end, Array* dst, i32 dOff) {
    if (end > begin)
        std::memcpy(Data<u16>(dst) + dOff, U16(v) + begin, usize(end - begin) * 2);
}

i32 RiftUtf16HashCode(Array* v) { return K::Hash31U16(0, U16(v), usize(Units16(v))); }

} // extern "C"

namespace {

// StringUTF16.toBytes0 allocates its result.
Array* ToBytes(VmThread* t, Array* chars, i32 off, i32 n) {
    if (n >= (0x7fffffff >> 1))
        return Throw(*t, "java/lang/OutOfMemoryError", "UTF16 String size is " + std::to_string(n) +
                                                           ", should be less than " + std::to_string(0x7fffffff >> 1)),
               nullptr;
    Array* r = NewPrimitiveArray(*t, BasicType::Byte, n * 2);
    if (r)
        std::memcpy(U16(r), Data<u16>(chars) + off, usize(n) * 2);
    return r;
}

} // namespace

namespace Rift::Lib {

std::span<const LibIntrinsic> StringUtf16Intrinsics() {
    constexpr const char* U = "java/lang/StringUTF16";
    static const LibIntrinsic table[] = {
        Entry<RiftUtf16CompareTo>(U, "compareTo0", "([B[B)I", ArrayLeaf),
        Entry<RiftUtf16CompareToLatin1>(U, "compareToLatin1_0", "([B[B)I", ArrayLeaf),
        Entry<RiftUtf16IndexOfChar>(U, "indexOfChar0", "([BIII)I", ArrayLeaf),
        Entry<RiftUtf16IndexOf>(U, "indexOf0", "([B[B)I", ArrayLeaf),
        Entry<RiftUtf16IndexOfRange>(U, "indexOf0", "([BI[BII)I", ArrayLeaf),
        Entry<RiftUtf16IndexOfLatin1>(U, "indexOfLatin1_0", "([B[B)I", ArrayLeaf),
        Entry<RiftUtf16IndexOfLatin1Range>(U, "indexOfLatin1_0", "([BI[BII)I", ArrayLeaf),
        Entry<RiftUtf16CompressChars>(U, "compress0", "([CI[BII)I", Leaf | WritesArgs),
        Entry<RiftUtf16CompressBytes>(U, "compress0", "([BI[BII)I", Leaf | WritesArgs),
        Entry<RiftUtf16GetChars>(U, "getChars0", "([BII[CI)V", Leaf | WritesArgs),
        Entry<RiftUtf16HashCode>(U, "hashCode", "([B)I", ArrayLeaf),
        Entry<ToBytes>(U, "toBytes0", "([CII)[B", MayThrowOther, "java/lang/OutOfMemoryError"),
    };
    return table;
}

} // namespace Rift::Lib
