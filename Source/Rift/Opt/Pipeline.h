#pragma once

#include "Rift/Opt/Canonicalize.h"
#include "Rift/Opt/GlobalValueNumbering.h"

namespace Rift::HIR {
class Graph;
}

namespace Rift::Opt {

struct PipelineStats {
    CanonicalizeStats canon;
    GvnStats gvn;
};

void Optimize(HIR::Graph& g, PipelineStats& stats);

} // namespace Rift::Opt
