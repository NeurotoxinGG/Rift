#pragma once

#include "Rift/ClassFile/ClassFile.h"

#include <string>

namespace Rift {

class Arena;

bool HasSubroutines(const Code& code);

// Rewrites code so that every jsr/ret subroutine is duplicated per call site. Returns nullptr on malformed code.
const Code* InlineSubroutines(const Code& code, Arena& arena, std::string& error);

} // namespace Rift
