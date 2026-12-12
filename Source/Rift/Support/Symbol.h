#pragma once

#include "Rift/Support/Arena.h"
#include "Rift/Support/Hash.h"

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
    std::string_view Str(Symbol s) const { return m_strings[s.id]; }
    u32 Size() const { return u32(m_strings.size()); }

private:
    void Grow();

    Arena m_arena{256 * 1024};
    std::vector<std::string_view> m_strings;
    std::vector<u32> m_slots;
    std::vector<u32> m_hashes;
};

} // namespace Rift
