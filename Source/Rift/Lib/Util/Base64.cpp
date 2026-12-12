#include "Rift/Lib/Core/Abi.h"
#include "Rift/Lib/Core/Tables.h"

#include <array>

using namespace Rift;
using namespace Rift::Lib;

// Base64.Encoder.encodeBlock and Base64.Decoder.decodeBlock: two output chars per encode lookup, and per-position
// pre-shifted decode tables whose sign bit flags a non-alphabet byte.

namespace {

constexpr char Std[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
constexpr char Url[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

struct EncodeTable {
    u16 pair[4096];
    constexpr explicit EncodeTable(const char* a) : pair{} {
        for (u32 i = 0; i < 4096; ++i)
            pair[i] = u16(u8(a[i >> 6]) | u16(u8(a[i & 63]) << 8));
    }
};

struct DecodeTable {
    u32 at[4][256];
    constexpr explicit DecodeTable(const char* a) : at{} {
        for (u32 p = 0; p < 4; ++p)
            for (u32 b = 0; b < 256; ++b)
                at[p][b] = 0x80000000u;
        for (u32 v = 0; v < 64; ++v) {
            u8 b = u8(a[v]);
            at[0][b] = v << 18;
            at[1][b] = v << 12;
            at[2][b] = v << 6;
            at[3][b] = v;
        }
    }
};

constexpr EncodeTable EncStd(Std), EncUrl(Url);
constexpr DecodeTable DecStd(Std), DecUrl(Url);

} // namespace

extern "C" {

void RiftBase64EncodeBlock(Object*, Array* src, i32 sp, i32 sl, Array* dst, i32 dp, bool url) {
    const u16* t = (url ? EncUrl : EncStd).pair;
    const u8* s = Data<u8>(src) + sp;
    const u8* e = Data<u8>(src) + sl;
    u8* d = Data<u8>(dst) + dp;
    for (; s < e; s += 3, d += 4) {
        u32 bits = u32(s[0]) << 16 | u32(s[1]) << 8 | s[2];
        u16 hi = t[bits >> 12], lo = t[bits & 0xfff];
        d[0] = u8(hi);
        d[1] = u8(hi >> 8);
        d[2] = u8(lo);
        d[3] = u8(lo >> 8);
    }
}

i32 RiftBase64DecodeBlock(Object*, Array* src, i32 sp, i32 sl, Array* dst, i32 dp, bool url, bool) {
    const DecodeTable& t = url ? DecUrl : DecStd;
    const u8* s = Data<u8>(src) + sp;
    const u8* e = s + ((sl - sp) & ~3);
    u8* d0 = Data<u8>(dst) + dp;
    u8* d = d0;
    for (; s < e; s += 4, d += 3) {
        u32 bits = t.at[0][s[0]] | t.at[1][s[1]] | t.at[2][s[2]] | t.at[3][s[3]];
        if (bits & 0x80000000u)
            break;
        d[0] = u8(bits >> 16);
        d[1] = u8(bits >> 8);
        d[2] = u8(bits);
    }
    return i32(d - d0);
}

} // extern "C"

namespace Rift::Lib {

std::span<const LibIntrinsic> Base64Intrinsics() {
    static const LibIntrinsic table[] = {
        Entry<RiftBase64EncodeBlock>("java/util/Base64$Encoder", "encodeBlock", "([BII[BIZ)V", Leaf | WritesArgs),
        Entry<RiftBase64DecodeBlock>("java/util/Base64$Decoder", "decodeBlock", "([BII[BIZZ)I", Leaf | WritesArgs),
    };
    return table;
}

} // namespace Rift::Lib
