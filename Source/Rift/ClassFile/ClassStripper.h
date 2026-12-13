#pragma once

#include "Rift/Support/Types.h"

#include <span>
#include <vector>

namespace Rift {

// The class file without what only running its bytecode needs: each method body becomes a single athrow, with no
// exception table, stack map or local variable tables, keeping its line numbers for stack traces. For executables,
// whose code is all compiled ahead of time. Returns false when the bytes are not a class file it understands.
bool StripClassFile(std::span<const u8> in, std::vector<u8>& out);

} // namespace Rift
