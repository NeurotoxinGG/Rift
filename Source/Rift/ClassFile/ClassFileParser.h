#pragma once

#include "Rift/ClassFile/ClassFile.h"

#include <string>

namespace Rift {

class Arena;
class SymbolTable;

struct ClassFileError {
    std::string message;
};

class ClassFileParser {
public:
    ClassFileParser(Arena& arena, SymbolTable& symbols) : m_arena(arena), m_symbols(symbols) {}

    // Bytes must outlive the returned ClassFile; blobs point into them.
    const ClassFile* Parse(std::span<const u8> bytes, ClassFileError& error);

private:
    Arena& m_arena;
    SymbolTable& m_symbols;
};

} // namespace Rift
