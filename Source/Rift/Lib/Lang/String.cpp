#include "Rift/Lib/Core/Abi.h"
#include "Rift/Lib/Core/Checks.h"
#include "Rift/Lib/Core/Tables.h"
#include "Rift/Lib/Kernels/Hash.h"
#include "Rift/Lib/Kernels/Search.h"
#include "Rift/Lib/Lang/StringData.h"

#include <algorithm>

using namespace Rift;
using namespace Rift::Lib;
namespace K = Rift::Lib::Kernels;

namespace {

i32 FindCodePoint(Array* v, u8 coder, i32 ch, i32 from, i32 to) {
    if (from >= to)
        return -1;
    if (coder == Latin1) {
        if (u32(ch) > 0xff)
            return -1;
        i64 r = K::FindU8(L1(v) + from, usize(to - from), u8(ch));
        return r < 0 ? -1 : from + i32(r);
    }
    if (ch < 0x10000) {
        if (ch < 0)
            return -1;
        i64 r = K::FindU16(U16(v) + from, usize(to - from), u16(ch));
        return r < 0 ? -1 : from + i32(r);
    }
    if (ch > 0x10ffff)
        return -1;
    u16 hi = u16((ch >> 10) + (0xd800 - (0x10000 >> 10))), lo = u16((ch & 0x3ff) + 0xdc00);
    const u16* p = U16(v);
    for (i32 i = from; i < to - 1; ++i)
        if (p[i] == hi && p[i + 1] == lo)
            return i;
    return -1;
}

i32 FindLastCodePoint(Array* v, u8 coder, i32 ch, i32 from) {
    if (coder == Latin1) {
        if (u32(ch) > 0xff)
            return -1;
        i32 last = std::min(from, Len(v) - 1);
        return last < 0 ? -1 : i32(K::FindLastU8(L1(v), usize(last) + 1, u8(ch)));
    }
    if (ch < 0x10000) {
        i32 last = std::min(from, Units16(v) - 1);
        if (last < 0 || ch < 0)
            return -1;
        return i32(K::FindLastU16(U16(v), usize(last) + 1, u16(ch)));
    }
    if (ch > 0x10ffff)
        return -1;
    u16 hi = u16((ch >> 10) + (0xd800 - (0x10000 >> 10))), lo = u16((ch & 0x3ff) + 0xdc00);
    const u16* p = U16(v);
    for (i32 i = std::min(from, Units16(v) - 2); i >= 0; --i)
        if (p[i] == hi && p[i + 1] == lo)
            return i;
    return -1;
}

// String.indexOf(byte[], byte, int, String, int) with fromIndex already clamped by the caller's rules.
i32 FindString(Array* src, u8 srcCoder, i32 srcCount, Object* tgtStr, i32 from) {
    from = std::clamp(from, 0, srcCount);
    Array* tgt = StrValue(tgtStr);
    u8 tgtCoder = StrCoder(tgtStr);
    i32 tgtCount = Len(tgt) >> tgtCoder;
    if (tgtCount > srcCount - from)
        return -1;
    if (tgtCount == 0)
        return from;
    i64 r;
    if (srcCoder == tgtCoder)
        r = srcCoder == Latin1 ? K::Search8(L1(src) + from, usize(srcCount - from), L1(tgt), usize(tgtCount))
                               : K::Search16(U16(src) + from, usize(srcCount - from), U16(tgt), usize(tgtCount));
    else if (srcCoder == Latin1)
        return -1;
    else
        r = K::Search16x8(U16(src) + from, usize(srcCount - from), L1(tgt), usize(tgtCount));
    return r < 0 ? -1 : from + i32(r);
}

template <typename S, typename T> i32 LastMatch(const S* s, const T* t, i32 tgtCount, i32 from) {
    i32 min = tgtCount - 1;
    S lastChar = S(t[min]);
    for (i32 i = min + from; i >= min; --i) {
        if (s[i] != lastChar)
            continue;
        i32 start = i - min;
        bool same = true;
        for (i32 k = 0; k < min; ++k)
            if (s[start + k] != S(t[k])) {
                same = false;
                break;
            }
        if (same)
            return start;
    }
    return -1;
}

i32 FindLastString(Array* src, u8 srcCoder, i32 srcCount, Object* tgtStr, i32 from) {
    Array* tgt = StrValue(tgtStr);
    u8 tgtCoder = StrCoder(tgtStr);
    i32 tgtCount = Len(tgt) >> tgtCoder;
    i32 right = srcCount - tgtCount;
    if (from > right)
        from = right;
    if (from < 0)
        return -1;
    if (tgtCount == 0)
        return from;
    if (srcCoder == tgtCoder)
        return srcCoder == Latin1 ? LastMatch(L1(src), L1(tgt), tgtCount, from)
                                  : LastMatch(U16(src), U16(tgt), tgtCount, from);
    if (srcCoder == Latin1)
        return -1;
    return LastMatch(U16(src), L1(tgt), tgtCount, from);
}

// Compares len units of a at ao with b at bo, both offsets and lengths in characters.
bool RegionEquals(Array* a, u8 ac, i32 ao, Array* b, u8 bc, i32 bo, i32 len) {
    if (ac == bc)
        return K::MismatchBytes(Bytes(a) + (usize(ao) << ac), Bytes(b) + (usize(bo) << bc), usize(len) << ac) ==
               usize(len) << ac;
    if (ac == Latin1) {
        const u8* x = L1(a) + ao;
        const u16* y = U16(b) + bo;
        for (i32 i = 0; i < len; ++i)
            if (x[i] != y[i])
                return false;
        return true;
    }
    return RegionEquals(b, bc, bo, a, ac, ao, len);
}

} // namespace

extern "C" {

i32 RiftStringHashCode(Object* s) {
    const Layout& l = L();
    i32 h = Field<i32>(s, l.strHash);
    if (h == 0 && !Field<u8>(s, l.strHashIsZero)) {
        Array* v = StrValue(s);
        h = StrCoder(s) == Latin1 ? K::Hash31U8(0, L1(v), usize(Len(v)))
                                  : K::Hash31U16(0, U16(v), usize(Units16(v)));
        if (h == 0)
            Field<u8>(s, l.strHashIsZero) = 1;
        else
            Field<i32>(s, l.strHash) = h;
    }
    return h;
}

bool RiftStringEquals(Object* s, Object* o) {
    if (s == o)
        return true;
    if (!o || o->klass != s->klass || StrCoder(s) != StrCoder(o))
        return false;
    Array* a = StrValue(s);
    Array* b = StrValue(o);
    i32 n = Len(a);
    return n == Len(b) && K::MismatchBytes(Bytes(a), Bytes(b), usize(n)) == usize(n);
}

i32 RiftStringIndexOfChar(Object* s, i32 ch) {
    Array* v = StrValue(s);
    u8 c = StrCoder(s);
    return FindCodePoint(v, c, ch, 0, Len(v) >> c);
}

i32 RiftStringIndexOfCharFrom(Object* s, i32 ch, i32 from) {
    Array* v = StrValue(s);
    u8 c = StrCoder(s);
    i32 n = Len(v) >> c;
    return FindCodePoint(v, c, ch, std::min(std::max(from, 0), n), n);
}

i32 RiftStringLastIndexOfCharFrom(Object* s, i32 ch, i32 from) {
    return FindLastCodePoint(StrValue(s), StrCoder(s), ch, from);
}

i32 RiftStringLastIndexOfChar(Object* s, i32 ch) { return RiftStringLastIndexOfCharFrom(s, ch, StrLength(s) - 1); }

} // extern "C"

namespace {

i32 CompareTo(VmThread* t, Object* s, Object* o) {
    if (!o)
        return i32(ThrowNpe(*t, NpeField("value", "anotherString")));
    Array* a = StrValue(s);
    Array* b = StrValue(o);
    u8 ca = StrCoder(s), cb = StrCoder(o);
    i32 n1 = Len(a) >> ca, n2 = Len(b) >> cb, lim = std::min(n1, n2);
    if (ca == cb) {
        usize k = K::MismatchBytes(Bytes(a), Bytes(b), usize(lim) << ca) >> ca;
        if (k < usize(lim))
            return ca == Latin1 ? i32(L1(a)[k]) - i32(L1(b)[k]) : i32(U16(a)[k]) - i32(U16(b)[k]);
        return n1 - n2;
    }
    for (i32 k = 0; k < lim; ++k) {
        i32 x = ca == Latin1 ? L1(a)[k] : U16(a)[k];
        i32 y = cb == Latin1 ? L1(b)[k] : U16(b)[k];
        if (x != y)
            return x - y;
    }
    return n1 - n2;
}

i32 IndexOfCharRange(VmThread* t, Object* s, i32 ch, i32 begin, i32 end) {
    Array* v = StrValue(s);
    u8 c = StrCoder(s);
    if (!CheckFromTo(*t, SioobeClass, begin, end, Len(v) >> c))
        return 0;
    return FindCodePoint(v, c, ch, begin, end);
}

i32 IndexOfString(VmThread* t, Object* s, Object* str) {
    if (!str)
        return i32(ThrowNpe(*t, NpeCall("String.coder()", "str")));
    Array* v = StrValue(s);
    u8 c = StrCoder(s);
    Array* sv = StrValue(str);
    u8 sc = StrCoder(str);
    if (c == Latin1 && sc == Utf16)
        return -1;
    if (Len(sv) == 0)
        return 0;
    return FindString(v, c, Len(v) >> c, str, 0);
}

i32 IndexOfStringFrom(VmThread* t, Object* s, Object* str, i32 from) {
    if (!str)
        return i32(ThrowNpe(*t, NpeCall("String.length()", "tgtStr")));
    Array* v = StrValue(s);
    u8 c = StrCoder(s);
    return FindString(v, c, Len(v) >> c, str, from);
}

i32 IndexOfStringRange(VmThread* t, Object* s, Object* str, i32 begin, i32 end) {
    if (!str)
        return i32(ThrowNpe(*t, NpeCall("String.length()", "str")));
    if (StrLength(str) == 1) {
        Array* sv = StrValue(str);
        i32 ch = StrCoder(str) == Latin1 ? L1(sv)[0] : U16(sv)[0];
        return IndexOfCharRange(t, s, ch, begin, end);
    }
    Array* v = StrValue(s);
    u8 c = StrCoder(s);
    if (!CheckFromTo(*t, SioobeClass, begin, end, Len(v) >> c))
        return 0;
    return FindString(v, c, end, str, begin);
}

i32 LastIndexOfStringFrom(VmThread* t, Object* s, Object* str, i32 from) {
    if (!str)
        return i32(ThrowNpe(*t, NpeField("value", "tgtStr")));
    Array* v = StrValue(s);
    u8 c = StrCoder(s);
    return FindLastString(v, c, Len(v) >> c, str, from);
}

i32 LastIndexOfString(VmThread* t, Object* s, Object* str) {
    return LastIndexOfStringFrom(t, s, str, StrLength(s));
}

bool StartsWithAt(VmThread* t, Object* s, Object* prefix, i32 off) {
    if (!prefix)
        return ThrowNpe(*t, NpeCall("String.length()", "prefix")), false;
    i32 n = StrLength(s), pn = StrLength(prefix);
    if (off < 0 || off > n - pn)
        return false;
    u8 c = StrCoder(s), pc = StrCoder(prefix);
    if (c == Latin1 && pc == Utf16)
        return false;
    return RegionEquals(StrValue(s), c, off, StrValue(prefix), pc, 0, pn);
}

bool StartsWith(VmThread* t, Object* s, Object* prefix) { return StartsWithAt(t, s, prefix, 0); }

bool EndsWith(VmThread* t, Object* s, Object* suffix) {
    if (!suffix)
        return ThrowNpe(*t, NpeCall("String.length()", "suffix")), false;
    return StartsWithAt(t, s, suffix, StrLength(s) - StrLength(suffix));
}

bool RegionMatches(VmThread* t, Object* s, i32 to, Object* other, i32 oo, i32 len) {
    if (!other)
        return ThrowNpe(*t, NpeCall("String.length()", "other")), false;
    if (oo < 0 || to < 0 || to > i64(StrLength(s)) - len || oo > i64(StrLength(other)) - len)
        return false;
    if (len <= 0)
        return true;
    return RegionEquals(StrValue(s), StrCoder(s), to, StrValue(other), StrCoder(other), oo, len);
}

} // namespace

namespace Rift::Lib {

std::span<const LibIntrinsic> StringIntrinsics() {
    constexpr const char* S = "java/lang/String";
    constexpr u32 Reads = Leaf | ReadsHeap;
    constexpr u32 ReadsNpe = NoAlloc | ReadsHeap | MayThrowNpe;
    static const LibIntrinsic table[] = {
        Entry<RiftStringHashCode>(S, "hashCode", "()I", Leaf | ReadsHeap | WritesHeap | TableOnly),
        Entry<RiftStringEquals>(S, "equals", "(Ljava/lang/Object;)Z", Reads | TableOnly),
        Entry<RiftStringIndexOfChar>(S, "indexOf", "(I)I", Reads),
        Entry<RiftStringIndexOfCharFrom>(S, "indexOf", "(II)I", Reads),
        Entry<RiftStringLastIndexOfChar>(S, "lastIndexOf", "(I)I", Reads),
        Entry<RiftStringLastIndexOfCharFrom>(S, "lastIndexOf", "(II)I", Reads),
        Entry<CompareTo>(S, "compareTo", "(Ljava/lang/String;)I", ReadsNpe, Npe),
        Entry<IndexOfCharRange>(S, "indexOf", "(III)I", NoAlloc | ReadsHeap | MayThrowAioobe, Sioobe),
        Entry<IndexOfString>(S, "indexOf", "(Ljava/lang/String;)I", ReadsNpe, Npe),
        Entry<IndexOfStringFrom>(S, "indexOf", "(Ljava/lang/String;I)I", ReadsNpe, Npe),
        Entry<IndexOfStringRange>(S, "indexOf", "(Ljava/lang/String;II)I", ReadsNpe | MayThrowAioobe,
                                  "java/lang/NullPointerException,java/lang/StringIndexOutOfBoundsException"),
        Entry<LastIndexOfString>(S, "lastIndexOf", "(Ljava/lang/String;)I", ReadsNpe, Npe),
        Entry<LastIndexOfStringFrom>(S, "lastIndexOf", "(Ljava/lang/String;I)I", ReadsNpe, Npe),
        Entry<StartsWith>(S, "startsWith", "(Ljava/lang/String;)Z", ReadsNpe, Npe),
        Entry<StartsWithAt>(S, "startsWith", "(Ljava/lang/String;I)Z", ReadsNpe, Npe),
        Entry<EndsWith>(S, "endsWith", "(Ljava/lang/String;)Z", ReadsNpe, Npe),
        Entry<RegionMatches>(S, "regionMatches", "(ILjava/lang/String;II)Z", ReadsNpe, Npe),
    };
    return table;
}

} // namespace Rift::Lib
