#pragma once

#include "Rift/Support/Types.h"

namespace Rift::Lib::Kernels {

// Index of the first (or last) occurrence in [0, n), or -1.
i64 FindU8(const u8* p, usize n, u8 c);
i64 FindU16(const u16* p, usize n, u16 c);
i64 FindLastU8(const u8* p, usize n, u8 c);
i64 FindLastU16(const u16* p, usize n, u16 c);

// First occurrence of needle[0, m) in hay[0, n) with m >= 1, or -1.
i64 Search8(const u8* hay, usize n, const u8* needle, usize m);
i64 Search16(const u16* hay, usize n, const u16* needle, usize m);
// UTF-16 haystack, Latin-1 needle.
i64 Search16x8(const u16* hay, usize n, const u8* needle, usize m);

// Index of the first byte where a and b differ, or n.
usize MismatchBytes(const void* a, const void* b, usize n);

// Index of the first byte with its high bit set, or n.
usize CountPositives(const u8* p, usize n);
// Index of the first code unit above 0xff (or above 0x7f for the ASCII form), or n.
usize FirstNonLatin1(const u16* p, usize n);
usize FirstNonAscii16(const u16* p, usize n);

// Repeats the size-byte element (size 1, 2, 4 or 8) n times.
void FillPattern(void* dst, usize n, const void* elem, usize size);

// Latin-1 to UTF-16 and back. Compress stops at the first unit above 0xff and returns how many it narrowed.
void Inflate(const u8* src, u16* dst, usize n);
usize Compress(const u16* src, u8* dst, usize n);

} // namespace Rift::Lib::Kernels
