#pragma once

#include "Rift/Support/Types.h"

#include <vector>

namespace Rift::Runtime::VirtualMemory {

// Reserves address space. With watch, the OS records which pages are written, which the heap uses in place of a
// write barrier; watched reports whether that is available.
u8* Reserve(usize bytes, bool watch, bool& watched);
void Release(u8* base);
bool Commit(u8* p, usize bytes);
void Decommit(u8* p, usize bytes);

// Appends the pages in [p, p + bytes) written since the last reset; everything when the range is not watched.
// Pages written since the last reset, which this also does.
void WrittenPages(u8* p, usize bytes, bool watched, std::vector<u8*>& out);
void ResetWritten(u8* p, usize bytes, bool watched);

constexpr usize PageSize = 4096;

} // namespace Rift::Runtime::VirtualMemory
