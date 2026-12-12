#pragma once

#include "Rift/HIR/Graph.h"

namespace Rift::Opt {

struct LicmStats {
    u32 hoisted = 0;
    u32 promoted = 0;
};

// Hoists loop-invariant values and loads into preheaders and keeps fields of invariant objects in registers
// across loops that neither call nor throw.
LicmStats OptimizeLoops(HIR::Graph& g);

} // namespace Rift::Opt
