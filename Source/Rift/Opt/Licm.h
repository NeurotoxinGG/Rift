#pragma once

#include "Rift/HIR/Graph.h"

namespace Rift::Opt {

struct LicmStats {
    u32 hoisted = 0;
    u32 promoted = 0;
};

// Hoists loop-invariant values and loads into preheaders and keeps fields of invariant objects in registers
// across loops that neither call nor throw. With hoistOnly, only values every iteration computes move: loads
// behind class tests stay where loop versioning can test them.
LicmStats OptimizeLoops(HIR::Graph& g, bool hoistOnly = false);

} // namespace Rift::Opt
