#pragma once

#include "Rift/MIR/Mir.h"

#include <string>
#include <vector>

namespace Rift::R6 {

// A 64-bit absolute address at offset in the code that refers to MIR::Function::symbols[sym].
struct Reloc {
    u32 offset;
    u32 sym;
};

struct CodeStats {
    u32 spills = 0;
    u32 frameSize = 0;
    std::vector<Reloc> relocs;
};

// Compiles a MIR function to x64 code with the entry signature u64(void* thread, const u64* args) under the
// Windows x64 calling convention. Absolute addresses are embedded, so the code is position independent apart
// from them and may be copied anywhere.
bool Generate(const MIR::Function& f, std::vector<u8>& code, std::string& error, CodeStats* stats = nullptr);

} // namespace Rift::R6
