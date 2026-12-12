#pragma once

#include "Rift/HIR/Graph.h"

namespace Rift::Opt {

// Rewrites integer division and remainder by constants into shifts and high multiplies.
u32 ReduceConstantDivision(HIR::Graph& g);

} // namespace Rift::Opt
