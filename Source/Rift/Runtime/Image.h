#pragma once

#include "Rift/R6/CodeGen.h"
#include "Rift/Support/Types.h"

#include <span>
#include <string>
#include <vector>

namespace Rift::Runtime {

// One method compiled ahead of time: code whose absolute addresses are relocations against named runtime
// entities, resolved when the image is loaded.
struct ImageMethod {
    std::string key; // owner.name+descriptor
    std::vector<u8> code;
    std::vector<std::string> symbols;
    std::vector<R6::Reloc> relocs;
    std::vector<u32> siteBcis;                       // bytecode index of each call site the frame pc names
    std::vector<std::pair<std::string, u64>> checks; // layout facts the code relies on
};

struct Image {
    std::vector<ImageMethod> methods;

    std::vector<u8> Serialize() const;
    bool Deserialize(std::span<const u8> bytes, std::string& error);
};

} // namespace Rift::Runtime
