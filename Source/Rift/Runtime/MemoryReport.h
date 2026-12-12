#pragma once

#include "Rift/Support/Types.h"

#include <functional>

namespace Rift::Runtime {

// RIFT_MEM_REPORT=<seconds>: prints where the process's committed memory is, every so many seconds.
void StartMemoryReport();
// Adds a named size the report prints with the rest.
void AddMemorySource(const char* name, std::function<usize()> bytes);

} // namespace Rift::Runtime
