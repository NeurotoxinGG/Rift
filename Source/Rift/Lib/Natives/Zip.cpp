#include "Rift/Archive/Deflate.h"
#include "Rift/Archive/Inflate.h"
#include "Rift/Lib/Natives/Support.h"

namespace Rift::Runtime {

namespace {

struct InflaterState {
    InflateStream stream;
    bool failed = false;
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

u64 InflaterInit(VmThread&, const u64* a) { return Ret(new InflaterState{InflateStream(!(a[0] & 1))}); }

u64 InflaterReset(VmThread&, const u64* a) {
    auto* s = reinterpret_cast<InflaterState*>(a[0]);
    std::destroy_at(&s->stream);
    std::construct_at(&s->stream, s->stream.zlibMode);
    return 0;
}

u64 InflaterEnd(VmThread&, const u64* a) {
    delete reinterpret_cast<InflaterState*>(a[0]);
    return 0;
}

// Result packing as Inflater expects: input read in bits 0-30, output written in 31-61, finished in 62 and a
// needed dictionary in 63.
u64 Inflate(VmThread& t, InflaterState* s, const u8* input, i32 inputLen, u8* output, i32 outputLen) {
    u64 read = 0;
    usize written = 0;
    bool needDict = false;
    for (;;) {
        auto pending = s->stream.Pending();
        usize n = std::min<usize>(pending.size(), usize(outputLen) - written);
        std::memcpy(output + written, pending.data(), n);
        s->stream.Take(n);
        written += n;
        if (written == usize(outputLen) || s->stream.Finished())
            break;
        InflateStream::Status status;
        usize used = s->stream.Feed({input + read, usize(inputLen) - read}, status);
        read += used;
        if (status == InflateStream::Status::Error) {
            Throw(t, "java/util/zip/DataFormatException", "invalid deflate stream");
            return 0;
        }
        if (status == InflateStream::Status::NeedDictionary) {
            needDict = true;
            break;
        }
        if (!used && s->stream.Pending().empty())
            break;
    }
    return read | (u64(written) << 31) | (u64(s->stream.Finished()) << 62) | (u64(needDict) << 63);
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

u64 GetAdler(VmThread&, const u64* a) { return RetInt(i32(reinterpret_cast<InflaterState*>(a[0])->stream.Adler())); }

u64 InflaterDictionary(VmThread& t, InflaterState* s, const u8* p, i32 n) {
    if (!s->stream.SetDictionary({p, usize(n)}))
        return Throw(t, "java/lang/IllegalArgumentException", "incorrect dictionary");
    return 0;
}

u64 InflaterSetDictionary(VmThread& t, const u64* a) {
    auto* arr = static_cast<Array*>(ArgRef(a, 1));
    return InflaterDictionary(t, reinterpret_cast<InflaterState*>(a[0]), arr->Data() + ArgInt(a, 2), ArgInt(a, 3));
}

u64 InflaterSetDictionaryBuffer(VmThread& t, const u64* a) {
    return InflaterDictionary(t, reinterpret_cast<InflaterState*>(a[0]), reinterpret_cast<const u8*>(a[1]),
                              ArgInt(a, 2));
}

// java.util.zip.Deflater: compressed bytes are buffered until the Java side has room for them.
struct DeflaterState {
    DeflateEncoder enc;
    bool nowrap;
    bool headerDone = false;
    bool finishing = false;
    bool dirty = false;
    u32 adler = 1;
    u32 dictId = 0;
    bool hasDict = false;
    int level;
    std::vector<u8> pending;
    usize pendingPos = 0;
};

constexpr int FlushSync = 2, FlushFull = 3, FlushFinish = 4;

u64 DeflaterInit(VmThread&, const u64* a) {
    auto* s = new DeflaterState{DeflateEncoder(ArgInt(a, 0), ArgInt(a, 1)), (a[2] & 1) != 0};
    s->level = ArgInt(a, 0);
    return u64(s);
}

void SetDictionary(DeflaterState* s, const u8* p, i32 n) {
    s->enc.SetDictionary({p, usize(n)});
    s->adler = s->dictId = Adler(1, p, usize(n));
    s->hasDict = true;
}

u64 DeflaterSetDictionary(VmThread&, const u64* a) {
    auto* arr = static_cast<Array*>(ArgRef(a, 1));
    SetDictionary(reinterpret_cast<DeflaterState*>(a[0]), arr->Data() + ArgInt(a, 2), ArgInt(a, 3));
    return 0;
}

u64 DeflaterSetDictionaryBuffer(VmThread&, const u64* a) {
    SetDictionary(reinterpret_cast<DeflaterState*>(a[0]), reinterpret_cast<const u8*>(a[1]), ArgInt(a, 2));
    return 0;
}

u64 DeflaterGetAdler(VmThread&, const u64* a) { return RetInt(i32(reinterpret_cast<DeflaterState*>(a[0])->adler)); }

u64 DeflaterReset(VmThread&, const u64* a) {
    auto* s = reinterpret_cast<DeflaterState*>(a[0]);
    s->enc.Reset();
    s->headerDone = s->finishing = s->dirty = s->hasDict = false;
    s->adler = 1;
    s->pending.clear();
    s->pendingPos = 0;
    return 0;
}

u64 DeflaterEnd(VmThread&, const u64* a) {
    delete reinterpret_cast<DeflaterState*>(a[0]);
    return 0;
}

u64 Deflate(DeflaterState* s, const u8* in, i32 inLen, u8* out, i32 outLen, int flush, int params) {
    if (params & 1) {
        s->level = params >> 3;
        s->enc.SetParams(s->level, (params >> 1) & 3);
    }
    if (s->pendingPos == s->pending.size()) {
        s->pending.clear();
        s->pendingPos = 0;
    }
    if (!s->nowrap && !s->headerDone) {
        int lv = s->level < 0 ? 6 : s->level;
        u32 header = 0x7800 | u32(lv < 2 ? 0 : lv < 6 ? 1 : lv == 6 ? 2 : 3) << 6 | (s->hasDict ? 0x20 : 0);
        header += 31 - header % 31;
        s->pending.push_back(u8(header >> 8));
        s->pending.push_back(u8(header));
        if (s->hasDict)
            for (int i = 3; i >= 0; --i)
                s->pending.push_back(u8(s->dictId >> (8 * i)));
    }
    s->headerDone = true;
    i32 read = 0;
    if (!s->finishing) {
        if (inLen > 0) {
            s->enc.Write({in, usize(inLen)}, s->pending);
            s->adler = Adler(s->adler, in, usize(inLen));
            s->dirty = true;
            read = inLen;
        }
        if (flush == FlushFinish) {
            s->enc.Finish(s->pending);
            if (!s->nowrap)
                for (int i = 3; i >= 0; --i)
                    s->pending.push_back(u8(s->adler >> (8 * i)));
            s->finishing = true;
        } else if ((flush == FlushSync || flush == FlushFull) && s->dirty) {
            s->enc.Flush(flush == FlushFull, s->pending);
            s->dirty = false;
        }
    }
    usize n = std::min<usize>(usize(outLen), s->pending.size() - s->pendingPos);
    std::memcpy(out, s->pending.data() + s->pendingPos, n);
    s->pendingPos += n;
    bool finished = s->finishing && s->pendingPos == s->pending.size();
    return u64(read) | (u64(n) << 31) | (u64(finished) << 62);
}

u64 DeflateBytesBytes(VmThread&, const u64* a) {
    auto* in = static_cast<Array*>(ArgRef(a, 2));
    auto* out = static_cast<Array*>(ArgRef(a, 5));
    return Deflate(reinterpret_cast<DeflaterState*>(a[1]), in->Data() + ArgInt(a, 3), ArgInt(a, 4),
                   out->Data() + ArgInt(a, 6), ArgInt(a, 7), ArgInt(a, 8), ArgInt(a, 9));
}

u64 DeflateBytesBuffer(VmThread&, const u64* a) {
    auto* in = static_cast<Array*>(ArgRef(a, 2));
    return Deflate(reinterpret_cast<DeflaterState*>(a[1]), in->Data() + ArgInt(a, 3), ArgInt(a, 4),
                   reinterpret_cast<u8*>(a[5]), ArgInt(a, 6), ArgInt(a, 7), ArgInt(a, 8));
}

u64 DeflateBufferBytes(VmThread&, const u64* a) {
    auto* out = static_cast<Array*>(ArgRef(a, 4));
    return Deflate(reinterpret_cast<DeflaterState*>(a[1]), reinterpret_cast<const u8*>(a[2]), ArgInt(a, 3),
                   out->Data() + ArgInt(a, 5), ArgInt(a, 6), ArgInt(a, 7), ArgInt(a, 8));
}

u64 DeflateBufferBuffer(VmThread&, const u64* a) {
    return Deflate(reinterpret_cast<DeflaterState*>(a[1]), reinterpret_cast<const u8*>(a[2]), ArgInt(a, 3),
                   reinterpret_cast<u8*>(a[4]), ArgInt(a, 5), ArgInt(a, 6), ArgInt(a, 7));
}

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
    n.Register(I, "setDictionary", "(J[BII)V", InflaterSetDictionary);
    n.Register(I, "setDictionaryBuffer", "(JJI)V", InflaterSetDictionaryBuffer);
    n.Register(I, "inflateBytesBytes", "(J[BII[BII)J", InflateBytesBytes);
    n.Register(I, "inflateBytesBuffer", "(J[BIIJI)J", InflateBytesBuffer);
    n.Register(I, "inflateBufferBytes", "(JJI[BII)J", InflateBufferBytes);
    n.Register(I, "inflateBufferBuffer", "(JJIJI)J", InflateBufferBuffer);
    constexpr std::string_view D = "java/util/zip/Deflater";
    n.Register(D, "init", "(IIZ)J", DeflaterInit);
    n.Register(D, "setDictionary", "(J[BII)V", DeflaterSetDictionary);
    n.Register(D, "setDictionaryBuffer", "(JJI)V", DeflaterSetDictionaryBuffer);
    n.Register(D, "getAdler", "(J)I", DeflaterGetAdler);
    n.Register(D, "reset", "(J)V", DeflaterReset);
    n.Register(D, "end", "(J)V", DeflaterEnd);
    n.Register(D, "deflateBytesBytes", "(J[BII[BIIII)J", DeflateBytesBytes);
    n.Register(D, "deflateBytesBuffer", "(J[BIIJIII)J", DeflateBytesBuffer);
    n.Register(D, "deflateBufferBytes", "(JJI[BIIII)J", DeflateBufferBytes);
    n.Register(D, "deflateBufferBuffer", "(JJIJIII)J", DeflateBufferBuffer);
}

} // namespace Rift::Runtime
