#pragma once

#include "Rift/Support/Types.h"

namespace Rift::HIR {
class Graph;
}

namespace Rift::Opt {

struct ScalarReplaceStats {
    u32 allocations = 0;
    u32 loads = 0;
    u32 stores = 0;
};

// Escape analysis with scalar replacement: an allocation whose references are only read from, written to and
// null-checked within the method disappears, its fields becoming SSA values.
ScalarReplaceStats ScalarReplace(HIR::Graph& g);

} // namespace Rift::Opt
