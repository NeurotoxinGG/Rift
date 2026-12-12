#pragma once

#include "Rift/HIR/Graph.h"

namespace Rift::Opt {

struct VectorizeStats {
    u32 loops = 0;
};

// Runs counted int loops over int and long arrays eight iterations at a time with AVX2, ahead of the original loop,
// which finishes the remaining iterations. Loop-carried values must be reductions by +, &, | or ^.
VectorizeStats Vectorize(HIR::Graph& g);

} // namespace Rift::Opt
