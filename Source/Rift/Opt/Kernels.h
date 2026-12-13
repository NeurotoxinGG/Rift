#pragma once

#include "Rift/Support/Types.h"

#include <string_view>

namespace Rift {
struct JMethod;
class Universe;
} // namespace Rift

namespace Rift::Opt {

// JDK methods that compiled code calls as native kernels instead of inlining their Java loops.
enum class Kernel : u8 {
    HashCode,        // ArraysSupport.vectorizedHashCode
    Mismatch,        // ArraysSupport.vectorizedMismatch
    Latin1IndexOfChar,
    Latin1IndexOf,   // the five-argument form
    Latin1IndexOfAll, // the two-argument form
    Latin1Equals,
    Latin1CompareTo,
    Utf16IndexOfChar,
    Utf16IndexOf,         // UTF-16 in UTF-16, five arguments
    Utf16IndexOfAll,      // two arguments
    Utf16IndexOfLatin1,   // Latin-1 in UTF-16, five arguments
    Utf16IndexOfLatin1All,
    CountPositives,
    Inflate,         // Latin-1 bytes to UTF-16 units, into byte[] or char[]
    Compress,        // UTF-16 units, from byte[] or char[], to Latin-1 bytes while they fit
    Count
};

// The kernel m is, if any; kernels other than Inflate and Compress only read memory.
bool FindKernel(Universe& u, const JMethod* m, Kernel& out);
inline bool KernelWritesElements(Kernel k) { return k == Kernel::Inflate || k == Kernel::Compress; }

} // namespace Rift::Opt
