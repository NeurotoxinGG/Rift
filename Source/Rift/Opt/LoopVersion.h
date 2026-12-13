#pragma once

#include "Rift/HIR/Graph.h"

namespace Rift::Opt {

struct VersionStats {
    u32 loops = 0;
    u32 checks = 0;
};

// Speculation without deoptimization: an inner loop whose code tests the class of values fixed before it, or of
// final fields read from them, gets a copy in which those tests hold. The tests run once ahead of the copy, and
// the original loop runs whenever one fails. Versions at most one loop per call: the analyses go stale.
VersionStats VersionLoops(HIR::Graph& g);

} // namespace Rift::Opt
