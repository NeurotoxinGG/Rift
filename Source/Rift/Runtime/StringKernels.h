#pragma once

#include "Rift/Support/Types.h"

namespace Rift::Runtime {

// The kernels behind Opt::Kernel, called by compiled code with raw array pointers. They neither allocate nor
// reach a safepoint, so the arrays stay put while they run. Arguments follow the Java methods, one u64 each.
u64 KHashCode(u64 array, u64 from, u64 length, u64 initial, u64 basicType);
u64 KMismatch(u64 a, u64 aOffset, u64 b, u64 bOffset, u64 length, u64 log2Scale);
u64 KLatin1IndexOfChar(u64 value, u64 ch, u64 from, u64 max);
u64 KLatin1IndexOf(u64 value, u64 valueTo, u64 str, u64 strTo, u64 from);
u64 KLatin1IndexOfAll(u64 value, u64 str);
u64 KLatin1Equals(u64 a, u64 b);
u64 KLatin1CompareTo(u64 a, u64 b);
u64 KUtf16IndexOfChar(u64 value, u64 ch, u64 from, u64 max);
u64 KUtf16IndexOf(u64 value, u64 valueTo, u64 str, u64 strTo, u64 from);
u64 KUtf16IndexOfAll(u64 value, u64 str);
u64 KUtf16IndexOfLatin1(u64 value, u64 valueTo, u64 str, u64 strTo, u64 from);
u64 KUtf16IndexOfLatin1All(u64 value, u64 str);
u64 KCountPositives(u64 bytes, u64 offset, u64 length);
u64 KInflate(u64 src, u64 srcOffset, u64 dst, u64 dstOffset, u64 length);
u64 KCompress(u64 src, u64 srcOffset, u64 dst, u64 dstOffset, u64 length);

} // namespace Rift::Runtime
