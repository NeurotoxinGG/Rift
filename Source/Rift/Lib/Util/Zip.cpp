#include "Rift/Lib/Core/Abi.h"
#include "Rift/Lib/Core/Tables.h"
#include "Rift/Lib/Kernels/Checksum.h"

using namespace Rift;
using namespace Rift::Lib;
namespace K = Rift::Lib::Kernels;

// The JDK checks the ranges in Java before calling these.
extern "C" {

i32 RiftCrc32Update(i32 crc, i32 b) {
    u8 v = u8(b);
    return i32(K::Crc32(u32(crc), &v, 1));
}

i32 RiftCrc32UpdateBytes(i32 crc, Array* b, i32 off, i32 len) {
    return i32(K::Crc32(u32(crc), Data<u8>(b) + off, usize(len)));
}

i32 RiftCrc32UpdateAddress(i32 crc, i64 addr, i32 off, i32 len) {
    return i32(K::Crc32(u32(crc), reinterpret_cast<const u8*>(addr) + off, usize(len)));
}

i32 RiftCrc32cUpdateBytes(i32 crc, Array* b, i32 off, i32 end) {
    return i32(K::Crc32cRaw(u32(crc), Data<u8>(b) + off, usize(end - off)));
}

i32 RiftCrc32cUpdateAddress(i32 crc, i64 addr, i32 off, i32 end) {
    return i32(K::Crc32cRaw(u32(crc), reinterpret_cast<const u8*>(addr) + off, usize(end - off)));
}

i32 RiftAdler32Update(i32 adler, i32 b) {
    u8 v = u8(b);
    return i32(K::Adler32(u32(adler), &v, 1));
}

i32 RiftAdler32UpdateBytes(i32 adler, Array* b, i32 off, i32 len) {
    return i32(K::Adler32(u32(adler), Data<u8>(b) + off, usize(len)));
}

i32 RiftAdler32UpdateAddress(i32 adler, i64 addr, i32 off, i32 len) {
    return i32(K::Adler32(u32(adler), reinterpret_cast<const u8*>(addr) + off, usize(len)));
}

} // extern "C"

namespace Rift::Lib {

std::span<const LibIntrinsic> ZipIntrinsics() {
    static const LibIntrinsic table[] = {
        Entry<RiftCrc32Update>("java/util/zip/CRC32", "update", "(II)I", PureLeaf | Inlinable),
        Entry<RiftCrc32UpdateBytes>("java/util/zip/CRC32", "updateBytes0", "(I[BII)I", ArrayLeaf),
        Entry<RiftCrc32UpdateAddress>("java/util/zip/CRC32", "updateByteBuffer0", "(IJII)I", Leaf),
        Entry<RiftCrc32cUpdateBytes>("java/util/zip/CRC32C", "updateBytes", "(I[BII)I", ArrayLeaf),
        Entry<RiftCrc32cUpdateAddress>("java/util/zip/CRC32C", "updateDirectByteBuffer", "(IJII)I", Leaf),
        Entry<RiftAdler32Update>("java/util/zip/Adler32", "update", "(II)I", PureLeaf | Inlinable),
        Entry<RiftAdler32UpdateBytes>("java/util/zip/Adler32", "updateBytes", "(I[BII)I", ArrayLeaf),
        Entry<RiftAdler32UpdateAddress>("java/util/zip/Adler32", "updateByteBuffer", "(IJII)I", Leaf),
    };
    return table;
}

} // namespace Rift::Lib
