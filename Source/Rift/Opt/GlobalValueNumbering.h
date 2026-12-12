#pragma once

#include "Rift/Support/Types.h"

namespace Rift::HIR {
class Graph;
}

namespace Rift::Opt {

struct GvnStats {
    u32 valuesNumbered = 0;
    u32 guardsEliminated = 0;
    u32 classInitsEliminated = 0;
    u32 conditionsFolded = 0;
};

// Dominator-scoped value numbering combined with conditional elimination of guards.
GvnStats GlobalValueNumbering(HIR::Graph& g);

} // namespace Rift::Opt
