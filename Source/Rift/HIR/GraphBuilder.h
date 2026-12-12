#pragma once

#include "Rift/HIR/Graph.h"

#include <memory>
#include <string>

namespace Rift::HIR {

struct BuildOptions {
    bool frameStates = false;
};

std::unique_ptr<Graph> BuildGraph(Universe& universe, JMethod* method, const BuildOptions& options, std::string& error);

} // namespace Rift::HIR
