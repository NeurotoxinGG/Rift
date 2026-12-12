#pragma once

#include "Rift/HIR/Graph.h"

namespace Rift::Opt {

struct UnrollStats {
    u32 loops = 0;
};

// Unrolls counted innermost loops (i < n, i += c) into a main loop that runs several iterations per test and a
// remainder loop that finishes the last few.
UnrollStats UnrollLoops(HIR::Graph& g);

} // namespace Rift::Opt
