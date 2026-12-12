#pragma once

#include "Rift/Support/Types.h"

#include <functional>

namespace Rift {
struct JClass;
struct JMethod;
} // namespace Rift

namespace Rift::HIR {
class Graph;
}

namespace Rift::Opt {

struct InlineOptions {
    u32 maxCalleeSize = 60; // live values of the optimized callee
    u32 maxGrowth = 3000;   // values the caller may grow by in total
    u32 rounds = 3;         // inlining depth
    // False for callees that must keep their own frame or whose code the runtime replaces.
    std::function<bool(JMethod*)> allow;
    // The method a virtual call on an exact receiver class runs, or nullptr.
    std::function<JMethod*(JClass* receiver, JMethod* resolved)> dispatch;
};

struct InlineStats {
    u32 inlined = 0;
    u32 devirtualized = 0;
};

// Replaces calls with known targets outside exception handlers by copies of the callee's optimized graph.
InlineStats Inline(HIR::Graph& g, const InlineOptions& options);

} // namespace Rift::Opt
