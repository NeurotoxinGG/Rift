#pragma once

#include "Rift/HIR/Type.h"
#include "Rift/Support/Types.h"

namespace Rift {
class Universe;
struct JClass;
struct JField;
struct JMethod;
} // namespace Rift

namespace Rift::HIR {
class Graph;
}

namespace Rift::Opt {

// A valueOf method that boxes a primitive: values in [low, high] come from a cache array, others are new objects.
struct BoxMethod {
    JClass* box = nullptr;
    JField* value = nullptr;  // the box's field holding the primitive
    JClass* cache = nullptr;  // the class whose static field cache holds the cached boxes
    JField* cacheArray = nullptr;
    JField* cacheHigh = nullptr; // when set, high is this static field rather than the constant
    i32 low = 0;
    i32 high = 0;
};

bool FindBox(Universe& u, const JMethod* m, BoxMethod& out);

// Gives each use of a box that lets it escape its own copy, made right there, when those uses lie on paths apart and
// no comparison follows them: the box itself then only has its value read and its identity compared, which fold.
u32 SinkBoxes(HIR::Graph& g);

} // namespace Rift::Opt
