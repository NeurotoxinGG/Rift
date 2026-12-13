#include "Rift/Lib/Core/Abi.h"
#include "Rift/Lib/Core/Tables.h"
#include "Rift/Lib/Kernels/Search.h"
#include "Rift/Lib/Lang/StringData.h"

#include <string>

using namespace Rift;
using namespace Rift::Lib;
namespace K = Rift::Lib::Kernels;

// String's UTF-8 paths with replacement, as String.utf8 and String.encodeUTF8 do them. Each runs a counting pass,
// allocates the exact result, then a writing pass that re-reads the source through its (pinned) array.

namespace {

constexpr u16 Repl = 0xfffd;
constexpr i32 MaxUtf16 = 0x7fffffff >> 1;

bool NotCont(i32 b) { return (b & 0xc0) != 0x80; }
bool Malformed3(i32 b1, i32 b2, i32 b3) {
    return (b1 == -32 && (b2 & 0xe0) == 0x80) || (b2 & 0xc0) != 0x80 || (b3 & 0xc0) != 0x80;
}
bool Malformed3_2(i32 b1, i32 b2) { return (b1 == -32 && (b2 & 0xe0) == 0x80) || (b2 & 0xc0) != 0x80; }
bool Malformed4(i32 b2, i32 b3, i32 b4) { return (b2 & 0xc0) != 0x80 || (b3 & 0xc0) != 0x80 || (b4 & 0xc0) != 0x80; }
bool Malformed4_2(i32 b1, i32 b2) {
    return (b1 == 0xf0 && (b2 < 0x90 || b2 > 0xbf)) || (b1 == 0xf4 && (b2 & 0xf0) != 0x80) || (b2 & 0xc0) != 0x80;
}
i32 Skip3(const i8* s, i32 sp) {
    i32 b1 = s[sp], b2 = s[sp + 1];
    return ((b1 == -32 && (b2 & 0xe0) == 0x80) || NotCont(b2)) ? 1 : 2;
}
i32 Skip4(const i8* s, i32 sp) {
    i32 b1 = s[sp] & 0xff, b2 = s[sp + 1] & 0xff;
    if (b1 > 0xf4 || (b1 == 0xf0 && (b2 < 0x90 || b2 > 0xbf)) || (b1 == 0xf4 && (b2 & 0xf0) != 0x80) || NotCont(b2))
        return 1;
    return NotCont(s[sp + 2]) ? 2 : 3;
}
u16 Decode2(i32 b1, i32 b2) { return u16(((b1 << 6) ^ b2) ^ ((-64 << 6) ^ -128)); }
u16 Decode3(i32 b1, i32 b2, i32 b3) {
    return u16((b1 << 12) ^ (b2 << 6) ^ (b3 ^ ((-32 << 12) ^ (-128 << 6) ^ -128)));
}
i32 Decode4(i32 b1, i32 b2, i32 b3, i32 b4) {
    return (b1 << 18) ^ (b2 << 12) ^ (b3 << 6) ^ (b4 ^ ((-16 << 18) ^ (-128 << 12) ^ (-128 << 6) ^ -128));
}

// String.decodeUTF8_UTF16 with exClass == null. With Write false it only counts the units.
template <bool Write> i32 DecodeUtf16(const i8* s, i32 sp, i32 sl, u16* dst, i32 dp) {
    auto put = [&]([[maybe_unused]] u16 c) {
        if constexpr (Write)
            dst[dp] = c;
        ++dp;
    };
    while (sp < sl) {
        i32 b1 = s[sp++];
        if (b1 >= 0) {
            put(u16(b1));
        } else if ((b1 >> 5) == -2 && (b1 & 0x1e) != 0) {
            if (sp < sl) {
                i32 b2 = s[sp++];
                if (NotCont(b2)) {
                    put(Repl);
                    sp--;
                } else {
                    put(Decode2(b1, b2));
                }
                continue;
            }
            put(Repl);
            break;
        } else if ((b1 >> 4) == -2) {
            if (sp + 1 < sl) {
                i32 b2 = s[sp++], b3 = s[sp++];
                if (Malformed3(b1, b2, b3)) {
                    put(Repl);
                    sp -= 3;
                    sp += Skip3(s, sp);
                } else {
                    u16 c = Decode3(b1, b2, b3);
                    put(c >= 0xd800 && c <= 0xdfff ? Repl : c);
                }
                continue;
            }
            if (sp < sl && Malformed3_2(b1, s[sp])) {
                put(Repl);
                continue;
            }
            put(Repl);
            break;
        } else if ((b1 >> 3) == -2) {
            if (sp + 2 < sl) {
                i32 b2 = s[sp++], b3 = s[sp++], b4 = s[sp++];
                i32 uc = Decode4(b1, b2, b3, b4);
                if (Malformed4(b2, b3, b4) || !(uc >= 0x10000 && uc < 0x110000)) {
                    put(Repl);
                    sp -= 4;
                    sp += Skip4(s, sp);
                } else {
                    put(u16((uc >> 10) + (0xd800 - (0x10000 >> 10))));
                    put(u16((uc & 0x3ff) + 0xdc00));
                }
                continue;
            }
            b1 &= 0xff;
            if (b1 > 0xf4 || (sp < sl && Malformed4_2(b1, s[sp] & 0xff))) {
                put(Repl);
                continue;
            }
            sp++;
            put(Repl);
            if (sp < sl && NotCont(s[sp]))
                continue;
            break;
        } else {
            put(Repl);
        }
    }
    return dp;
}

const i8* Src(Array* a, i32 off) { return Data<i8>(a) + off; }

Object* OomUtf16(VmThread* t, i32 n) {
    return Throw(*t, "java/lang/OutOfMemoryError",
                 "UTF16 String size is " + std::to_string(n) + ", should be less than " + std::to_string(MaxUtf16)),
           nullptr;
}

// String.utf8(byte[], int, int).
Object* DecodeUtf8(VmThread* t, Array* bytes, i32 off, i32 len) {
    const i8* s = Src(bytes, off);
    i32 pos = i32(K::CountPositives(reinterpret_cast<const u8*>(s), usize(len)));
    if (pos == len) {
        Array* v = NewPrimitiveArray(*t, BasicType::Byte, len);
        if (!v)
            return nullptr;
        std::memcpy(Bytes(v), Src(bytes, off), usize(len));
        return NewString(*t, v, Latin1);
    }
    // Latin-1 if every non-ASCII byte is a well-formed 0xc2/0xc3 pair.
    i32 sp = pos, dp = pos;
    while (sp < len) {
        i32 b1 = s[sp++];
        if (b1 >= 0) {
            dp++;
            continue;
        }
        if ((b1 & 0xfe) == 0xc2 && sp < len && s[sp] < -64) {
            sp++;
            dp++;
            continue;
        }
        sp--;
        break;
    }
    if (sp == len) {
        Array* v = NewPrimitiveArray(*t, BasicType::Byte, dp);
        if (!v)
            return nullptr;
        s = Src(bytes, off);
        u8* d = Bytes(v);
        std::memcpy(d, s, usize(pos));
        for (i32 i = pos, j = pos; i < len;) {
            i32 b1 = s[i++];
            d[j++] = b1 >= 0 ? u8(b1) : u8(Decode2(b1, s[i++]));
        }
        return NewString(*t, v, Latin1);
    }
    if (len >= MaxUtf16)
        return OomUtf16(t, len);
    i32 latin = dp, stop = sp;
    i32 n = DecodeUtf16<false>(s, stop, len, nullptr, latin);
    Array* v = NewPrimitiveArray(*t, BasicType::Byte, n * 2);
    if (!v)
        return nullptr;
    s = Src(bytes, off);
    u16* d = U16(v);
    for (i32 i = 0, j = 0; j < latin;) {
        i32 b1 = s[i++];
        d[j++] = b1 >= 0 ? u16(b1) : Decode2(b1, s[i++]);
    }
    DecodeUtf16<true>(s, stop, len, d, latin);
    return NewString(*t, v, Utf16);
}

template <bool Write> i64 EncodeUtf16(const u16* s, i32 n, u8* d) {
    i64 dp = 0;
    auto put = [&]([[maybe_unused]] u32 b) {
        if constexpr (Write)
            d[dp] = u8(b);
        ++dp;
    };
    for (i32 sp = 0; sp < n;) {
        u32 c = s[sp++];
        if (c < 0x80) {
            put(c);
        } else if (c < 0x800) {
            put(0xc0 | (c >> 6));
            put(0x80 | (c & 0x3f));
        } else if (c >= 0xd800 && c <= 0xdfff) {
            if (c < 0xdc00 && sp < n && s[sp] >= 0xdc00 && s[sp] <= 0xdfff) {
                u32 uc = ((c - 0xd800) << 10) + (s[sp++] - 0xdc00) + 0x10000;
                put(0xf0 | (uc >> 18));
                put(0x80 | ((uc >> 12) & 0x3f));
                put(0x80 | ((uc >> 6) & 0x3f));
                put(0x80 | (uc & 0x3f));
            } else {
                put('?');
            }
        } else {
            put(0xe0 | (c >> 12));
            put(0x80 | ((c >> 6) & 0x3f));
            put(0x80 | (c & 0x3f));
        }
    }
    return dp;
}

// String.encodeUTF8(byte coder, byte[] val).
Array* EncodeUtf8(VmThread* t, i32 coder, Array* val) {
    i32 n = Len(val);
    if (coder == Latin1) {
        usize pos = K::CountPositives(Bytes(val), usize(n));
        i64 size = n;
        if (pos != usize(n)) {
            if (n >= MaxUtf16)
                return static_cast<Array*>(OomUtf16(t, n));
            for (i32 i = i32(pos); i < n; ++i)
                size += Bytes(val)[i] >> 7;
        }
        Array* r = NewPrimitiveArray(*t, BasicType::Byte, i32(size));
        if (!r)
            return nullptr;
        const u8* s = Bytes(val);
        u8* d = Bytes(r);
        std::memcpy(d, s, pos);
        for (usize i = pos, j = pos; i < usize(n); ++i) {
            u8 c = s[i];
            if (c < 0x80) {
                d[j++] = c;
            } else {
                d[j++] = u8(0xc0 | (c >> 6));
                d[j++] = u8(0x80 | (c & 0x3f));
            }
        }
        return r;
    }
    i32 units = n >> 1;
    i64 size = EncodeUtf16<false>(U16(val), units, nullptr);
    if (size > 0x7fffffff)
        return static_cast<Array*>(Throw(*t, "java/lang/OutOfMemoryError", "Requested array size exceeds VM limit"),
                                   nullptr);
    Array* r = NewPrimitiveArray(*t, BasicType::Byte, i32(size));
    if (r)
        EncodeUtf16<true>(U16(val), units, Bytes(r));
    return r;
}

} // namespace

extern "C" {

i32 RiftCountPositives(Array* a, i32 off, i32 len) {
    return i32(K::CountPositives(Data<u8>(a) + off, usize(len)));
}

i32 RiftEncodeIsoBytes(Array* sa, i32 sp, Array* da, i32 dp, i32 len) {
    return i32(K::Compress(U16(sa) + sp, Data<u8>(da) + dp, usize(len)));
}

i32 RiftEncodeIsoChars(Array* sa, i32 sp, Array* da, i32 dp, i32 len) {
    return i32(K::Compress(Data<u16>(sa) + sp, Data<u8>(da) + dp, usize(len)));
}

i32 RiftEncodeAsciiChars(Array* sa, i32 sp, Array* da, i32 dp, i32 len) {
    const u16* s = Data<u16>(sa) + sp;
    usize n = K::FirstNonAscii16(s, usize(len));
    K::Compress(s, Data<u8>(da) + dp, n);
    return i32(n);
}

} // extern "C"

namespace Rift::Lib {

std::span<const LibIntrinsic> CodingIntrinsics() {
    constexpr const char* C = "java/lang/StringCoding";
    static const LibIntrinsic table[] = {
        Entry<RiftCountPositives>(C, "countPositives0", "([BII)I", ArrayLeaf),
        Entry<RiftEncodeIsoBytes>(C, "encodeISOArray0", "([BI[BII)I", Leaf | WritesArgs),
        Entry<RiftEncodeAsciiChars>(C, "encodeAsciiArray0", "([CI[BII)I", Leaf | WritesArgs),
        Entry<RiftEncodeIsoChars>("sun/nio/cs/ISO_8859_1$Encoder", "encodeISOArray0", "([CI[BII)I", Leaf | WritesArgs),
        Entry<DecodeUtf8>("java/lang/String", "utf8", "([BII)Ljava/lang/String;", MayThrowOther,
                          "java/lang/OutOfMemoryError"),
        Entry<EncodeUtf8>("java/lang/String", "encodeUTF8", "(B[B)[B", MayThrowOther, "java/lang/OutOfMemoryError"),
    };
    return table;
}

} // namespace Rift::Lib
