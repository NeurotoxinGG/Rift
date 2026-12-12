#include "Rift/Lib/Core/Abi.h"
#include "Rift/Lib/Core/Tables.h"

#include <cstring>

using namespace Rift;
using namespace Rift::Lib;

// Unsafe's raw memory primitives (base object plus byte offset, or a null base and an absolute address). The
// runtime already registers these natives; the leaves are exported so compiled code can call or inline them.

namespace {

u8* At(Object* base, i64 offset) { return reinterpret_cast<u8*>(base) + offset; }

} // namespace

extern "C" {

void RiftUnsafeCopyMemory(Object*, Object* src, i64 srcOff, Object* dst, i64 dstOff, i64 bytes) {
    std::memmove(At(dst, dstOff), At(src, srcOff), usize(bytes));
}

void RiftUnsafeSetMemory(Object*, Object* base, i64 offset, i64 bytes, i8 value) {
    std::memset(At(base, offset), u8(value), usize(bytes));
}

} // extern "C"

namespace Rift::Lib {

std::span<const LibIntrinsic> UnsafeIntrinsics() {
    constexpr const char* U = "jdk/internal/misc/Unsafe";
    static const LibIntrinsic table[] = {
        Entry<RiftUnsafeCopyMemory>(U, "copyMemory0", "(Ljava/lang/Object;JLjava/lang/Object;JJ)V",
                                    Leaf | WritesArgs | TableOnly),
        Entry<RiftUnsafeSetMemory>(U, "setMemory0", "(Ljava/lang/Object;JJB)V", Leaf | WritesArgs | TableOnly),
    };
    return table;
}

} // namespace Rift::Lib
