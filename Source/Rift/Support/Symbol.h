#pragma once

#include "Rift/Support/Arena.h"
#include "Rift/Support/Hash.h"

#include <span>
#include <string_view>
#include <vector>

namespace Rift {

struct Symbol {
    u32 id = 0;

    constexpr bool operator==(const Symbol&) const = default;
    constexpr explicit operator bool() const { return id != 0; }
};

class SymbolTable {
public:
    SymbolTable();

    Symbol Intern(std::string_view s);
    Symbol Find(std::string_view s) const;
    std::string_view Str(Symbol s) const {
        if (s.id < m_frozen.count) [[unlikely]]
            return {m_frozen.chars + m_frozen.offsets[s.id], m_frozen.offsets[s.id + 1] - m_frozen.offsets[s.id]};
        return m_strings[s.id - m_frozen.count];
    }
    u32 Size() const { return m_frozen.count + u32(m_strings.size()); }

    // The table as bytes Adopt can use in place, so symbol ids stay the same in another process.
    std::vector<u8> Freeze() const;
    // Takes a frozen table's symbols, ids included, before anything is interned; bytes must outlive the table.
    bool Adopt(std::span<const u8> bytes);

private:
    void Grow();
    u32 FindFrozen(std::string_view s, u32 h) const;

    // Symbols adopted from a frozen table: ids below count, read in place.
    struct Frozen {
        u32 count = 0;
        u32 mask = 0;
        const u32* offsets = nullptr;
        const u32* hashes = nullptr;
        const u32* slots = nullptr;
        const char* chars = nullptr;
    } m_frozen;

    Arena m_arena{256 * 1024};
    std::vector<std::string_view> m_strings;
    std::vector<u32> m_slots;
    std::vector<u32> m_hashes;
};

} // namespace Rift
