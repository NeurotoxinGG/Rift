#pragma once

#include "Rift/HIR/Graph.h"

namespace Rift::Opt {

struct ReassociateStats {
    u32 trees = 0;
};

// Rebalances chains of an associative integer operation into trees, with block parameters (loop-carried values)
// combined last so the critical path through a loop shrinks to one operation.
ReassociateStats Reassociate(HIR::Graph& g);

} // namespace Rift::Opt
