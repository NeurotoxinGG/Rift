#pragma once

#include "Rift/Support/Types.h"

namespace Rift {

// The allocator behind operator new: blocks up to 2 KB come from per-thread free lists of size classes carved from
// 64 KB spans, larger ones from malloc. Memory freed on another thread joins that thread's lists.
void* SmallAllocate(usize n);
void SmallFree(void* p);

} // namespace Rift
