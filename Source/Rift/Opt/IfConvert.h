#pragma once

#include "Rift/HIR/Graph.h"

namespace Rift::Opt {

struct IfConvertStats {
    u32 converted = 0;
};

// Turns small branch diamonds and triangles that only pick between cheap pure values into selects (cmov).
IfConvertStats IfConvert(HIR::Graph& g);

} // namespace Rift::Opt
