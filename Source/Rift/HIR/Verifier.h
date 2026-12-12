#pragma once

#include <string>
#include <vector>

namespace Rift::HIR {

class Graph;

bool Verify(const Graph& g, std::vector<std::string>& errors);

} // namespace Rift::HIR
