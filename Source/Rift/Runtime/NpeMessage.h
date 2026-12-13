#pragma once

#include "Rift/Universe/Universe.h"

#include <optional>
#include <string>

namespace Rift::Runtime {

// The helpful message of a NullPointerException the bytecode at bci of m raised, worded as HotSpot words it
// (JEP 358): what failed, and which value was null when the bytecode shows where it came from. None when that
// bytecode cannot raise one, such as the constructor call of an explicitly made exception.
std::optional<std::string> NpeMessage(SymbolTable& sym, const JMethod* m, u32 bci);

} // namespace Rift::Runtime
