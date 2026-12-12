#include "Rift/Archive/Inflate.h"
#include "Rift/Runtime/NativeSupport.h"

namespace Rift::Runtime {

namespace {

struct InflaterState {
    bool nowrap;
    bool done = false;
    std::vector<u8> in;
    std::vector<u8> out;
    usize outPos = 0;
};

u32 CrcTable[256];

void InitCrc() {
    for (u32 i = 0; i < 256; ++i) {
        u32 c = i;
        for (int k = 0; k < 8; ++k)
            c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
        CrcTable[i] = c;
    }
}

u32 Crc(u32 crc, const u8* p, usize n) {
    crc = ~crc;
    while (n--)
        crc = CrcTable[(crc ^ *p++) & 0xff] ^ (crc >> 8);
    return ~crc;
}

u32 Adler(u32 adler, const u8* p, usize n) {
    u32 a = adler & 0xffff, b = adler >> 16;
    while (n) {
        usize chunk = std::min<usize>(n, 5552);
        n -= chunk;
        while (chunk--) {
            a += *p++;
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    return b << 16 | a;
}

u64 Noop(VmThread&, const u64*) { return 0; }

u64 CrcUpdate(VmThread&, const u64* a) {
    u8 b = u8(a[1]);
    return RetInt(i32(Crc(u32(a[0]), &b, 1)));
}
u64 CrcUpdateBytes(VmThread&, const u64* a) {
    auto* arr = static_cast<Array*>(ArgRef(a, 1));
    return RetInt(i32(Crc(u32(a[0]), arr->Data() + ArgInt(a, 2), usize(ArgInt(a, 3)))));
}
u64 CrcUpdateBuffer(VmThread&, const u64* a) {
    return RetInt(i32(Crc(u32(a[0]), reinterpret_cast<const u8*>(a[1]) + ArgInt(a, 2), usize(ArgInt(a, 3)))));
}
u64 AdlerUpdate(VmThread&, const u64* a) {
    u8 b = u8(a[1]);
    return RetInt(i32(Adler(u32(a[0]), &b, 1)));
}
u64 AdlerUpdateBytes(VmThread&, const u64* a) {
    auto* arr = static_cast<Array*>(ArgRef(a, 1));
    return RetInt(i32(Adler(u32(a[0]), arr->Data() + ArgInt(a, 2), usize(ArgInt(a, 3)))));
}
u64 AdlerUpdateBuffer(VmThread&, const u64* a) {
    return RetInt(i32(Adler(u32(a[0]), reinterpret_cast<const u8*>(a[1]) + ArgInt(a, 2), usize(ArgInt(a, 3)))));
}

u64 InflaterInit(VmThread&, const u64* a) { return Ret(new InflaterState{a[0] & 1 ? true : false}); }

u64 InflaterReset(VmThread&, const u64* a) {
    auto* s = reinterpret_cast<InflaterState*>(a[0]);
    bool nowrap = s->nowrap;
    *s = InflaterState{nowrap};
    return 0;
}

u64 InflaterEnd(VmThread&, const u64* a) {
    delete reinterpret_cast<InflaterState*>(a[0]);
    return 0;
}

u64 Inflate(VmThread& t, InflaterState* s, const u8* input, i32 inputLen, u8* output, i32 outputLen) {
    u64 inputUsed = 0;
    if (!s->done && inputLen > 0) {
        usize before = s->in.size();
        s->in.insert(s->in.end(), input, input + inputLen);
        inputUsed = u64(inputLen);
        std::span<const u8> data(s->in);
        usize header = 0;
        if (!s->nowrap) {
            if (data.size() < 2)
                goto copy;
            if ((data[0] & 0x0f) != 8 || ((data[0] << 8) | data[1]) % 31) {
                Throw(t, "java/util/zip/DataFormatException", "incorrect header check");
                return 0;
            }
            header = 2;
        }
        {
            usize consumed = 0;
            InflateResult r = Rift::Inflate(data.subspan(header), s->out, consumed);
            if (r == InflateResult::Ok) {
                s->done = true;
                usize end = header + consumed + (s->nowrap ? 0 : 4);
                usize leftover = s->in.size() > end ? s->in.size() - end : 0;
                usize fromThisCall = s->in.size() - before;
                inputUsed = leftover >= fromThisCall ? 0 : fromThisCall - leftover;
                s->in.clear();
                s->in.shrink_to_fit();
            } else if (r == InflateResult::BadData) {
                Throw(t, "java/util/zip/DataFormatException", "invalid stored block lengths");
                return 0;
            } else {
                s->out.clear();
            }
        }
    }
copy:
    usize avail = s->done ? s->out.size() - s->outPos : 0;
    usize n = std::min<usize>(avail, usize(outputLen));
    if (n)
        std::memcpy(output, s->out.data() + s->outPos, n);
    s->outPos += n;
    bool finished = s->done && s->outPos == s->out.size();
    if (finished) {
        s->out.clear();
        s->out.shrink_to_fit();
        s->outPos = 0;
    }
    return inputUsed | (u64(n) << 31) | (u64(finished) << 62);
}

u64 InflateBytesBytes(VmThread& t, const u64* a) {
    auto* in = static_cast<Array*>(ArgRef(a, 2));
    auto* out = static_cast<Array*>(ArgRef(a, 5));
    return Inflate(t, reinterpret_cast<InflaterState*>(a[1]), in->Data() + ArgInt(a, 3), ArgInt(a, 4),
                   out->Data() + ArgInt(a, 6), ArgInt(a, 7));
}

u64 InflateBytesBuffer(VmThread& t, const u64* a) {
    auto* in = static_cast<Array*>(ArgRef(a, 2));
    return Inflate(t, reinterpret_cast<InflaterState*>(a[1]), in->Data() + ArgInt(a, 3), ArgInt(a, 4),
                   reinterpret_cast<u8*>(a[5]), ArgInt(a, 6));
}

u64 InflateBufferBytes(VmThread& t, const u64* a) {
    auto* out = static_cast<Array*>(ArgRef(a, 4));
    return Inflate(t, reinterpret_cast<InflaterState*>(a[1]), reinterpret_cast<const u8*>(a[2]), ArgInt(a, 3),
                   out->Data() + ArgInt(a, 5), ArgInt(a, 6));
}

u64 InflateBufferBuffer(VmThread& t, const u64* a) {
    return Inflate(t, reinterpret_cast<InflaterState*>(a[1]), reinterpret_cast<const u8*>(a[2]), ArgInt(a, 3),
                   reinterpret_cast<u8*>(a[4]), ArgInt(a, 5));
}

u64 GetAdler(VmThread&, const u64*) { return RetInt(1); }

} // namespace

void RegisterZipNatives(Natives& n) {
    InitCrc();
    n.Register("java/util/zip/CRC32", "update", "(II)I", CrcUpdate);
    n.Register("java/util/zip/CRC32", "updateBytes0", "(I[BII)I", CrcUpdateBytes);
    n.Register("java/util/zip/CRC32", "updateByteBuffer0", "(IJII)I", CrcUpdateBuffer);
    n.Register("java/util/zip/Adler32", "update", "(II)I", AdlerUpdate);
    n.Register("java/util/zip/Adler32", "updateBytes", "(I[BII)I", AdlerUpdateBytes);
    n.Register("java/util/zip/Adler32", "updateByteBuffer", "(IJII)I", AdlerUpdateBuffer);
    constexpr std::string_view I = "java/util/zip/Inflater";
    n.Register(I, "initIDs", "()V", Noop);
    n.Register(I, "init", "(Z)J", InflaterInit);
    n.Register(I, "reset", "(J)V", InflaterReset);
    n.Register(I, "end", "(J)V", InflaterEnd);
    n.Register(I, "getAdler", "(J)I", GetAdler);
    n.Register(I, "inflateBytesBytes", "(J[BII[BII)J", InflateBytesBytes);
    n.Register(I, "inflateBytesBuffer", "(J[BIIJI)J", InflateBytesBuffer);
    n.Register(I, "inflateBufferBytes", "(JJI[BII)J", InflateBufferBytes);
    n.Register(I, "inflateBufferBuffer", "(JJIJI)J", InflateBufferBuffer);
}

} // namespace Rift::Runtime
