#pragma once

#include "Rift/Support/Types.h"

namespace Rift::HIR {
class Graph;
}

namespace Rift::Opt {

struct MemoryStats {
    u32 boundsChecksRemoved = 0;
    u32 loadsForwarded = 0;
};

// Removes bounds checks on induction variables that a dominating loop condition keeps within the array, then
// forwards stored and loaded values to later loads of the same location within a block.
MemoryStats OptimizeMemory(HIR::Graph& g);

} // namespace Rift::Opt
