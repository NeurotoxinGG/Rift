#pragma once

#include "Rift/ClassFile/ClassFile.h"
#include "Rift/Support/Arena.h"
#include "Rift/Support/Symbol.h"

#include <deque>
#include <unordered_set>
#include <vector>

namespace Rift {

// Parsed class files written as a table a program reads in place: an executable's classes load from it with no
// parsing, and their symbols keep the ids the table gave them.
class ClassFreezer {
public:
    ClassFreezer();

    // Adds a class file unless one of the same name came first; false if it does not parse.
    bool Add(std::vector<u8> bytes, bool library);
    std::vector<u8> Finish();
    u32 Count() const { return u32(m_classes.size()); }

private:
    struct Entry {
        const ClassFile* file;
        bool library;
    };

    Arena m_arena{1 << 20};
    SymbolTable m_symbols;
    std::deque<std::vector<u8>> m_bytes;
    std::vector<Entry> m_classes;
    std::unordered_set<u32> m_names;
};

class FrozenClasses {
public:
    // Adopts the table's symbols into symbols, which must be fresh; bytes must outlive both.
    bool Open(std::span<const u8> bytes, SymbolTable& symbols);
    // The class, built in arena from the table, or null when the table does not have it.
    const ClassFile* Load(Symbol name, Arena& arena, bool& library) const;
    u32 Count() const { return m_count; }

private:
    struct IndexEntry {
        u32 name;
        u32 record;
        u32 library;
    };

    std::span<const u8> m_bytes;
    const IndexEntry* m_index = nullptr;
    u32 m_count = 0;
};

} // namespace Rift
