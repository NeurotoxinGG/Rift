#pragma once

#include "Rift/Support/Types.h"

namespace Rift::HIR {
class Graph;
}

namespace Rift::Opt {

struct CanonicalizeStats {
    u32 folded = 0;
    u32 simplified = 0;
    u32 guardsRemoved = 0;
    u32 branchesFolded = 0;
    u32 paramsRemoved = 0;
    u32 deadRemoved = 0;
    u32 blocksMerged = 0;
};

CanonicalizeStats Canonicalize(HIR::Graph& g);

} // namespace Rift::Opt
