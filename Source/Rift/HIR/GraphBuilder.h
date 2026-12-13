#pragma once

#include "Rift/HIR/Graph.h"

#include <memory>
#include <string>
#include <vector>

namespace Rift::HIR {

// The Java locals live at a loop header, which on-stack replacement carries from interpreted into compiled code.
struct OsrLocals {
    u32 bci;
    u32 count;
    u16 locals[1]; // count of them, ascending
};

struct BuildOptions {
    // Interpreter code: every loop header starts with an OsrPoint whose operands are its live locals.
    bool osrPoints = false;
    // Compiled code entered at the loop header at osrBci, taking the locals osrLocals names, typed osrTypes.
    u32 osrBci = NoIndex;
    std::vector<u16> osrLocals;
    std::vector<Type> osrTypes;
    // Exact classes of the parameters (receiver first; null where unknown) that every caller of this copy passes.
    std::vector<JClass*> paramExact;
};

std::unique_ptr<Graph> BuildGraph(Universe& universe, JMethod* method, const BuildOptions& options, std::string& error);

} // namespace Rift::HIR
