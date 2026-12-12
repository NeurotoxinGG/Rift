#include "Rift/Support/Symbol.h"

namespace Rift {

SymbolTable::SymbolTable() {
    m_strings.push_back({});
    m_hashes.push_back(0);
    m_slots.assign(4096, 0);
}

Symbol SymbolTable::Find(std::string_view s) const {
    u32 h = u32(HashString(s));
    u32 mask = u32(m_slots.size() - 1);
    for (u32 i = h & mask;; i = (i + 1) & mask) {
        u32 id = m_slots[i];
        if (!id)
            return {};
        if (m_hashes[id] == h && m_strings[id] == s)
            return {id};
    }
}

Symbol SymbolTable::Intern(std::string_view s) {
    u32 h = u32(HashString(s));
    u32 mask = u32(m_slots.size() - 1);
    for (u32 i = h & mask;; i = (i + 1) & mask) {
        u32 id = m_slots[i];
        if (!id) {
            id = u32(m_strings.size());
            m_strings.push_back(m_arena.Copy(s));
            m_hashes.push_back(h);
            m_slots[i] = id;
            if (m_strings.size() * 2 > m_slots.size())
                Grow();
            return {id};
        }
        if (m_hashes[id] == h && m_strings[id] == s)
            return {id};
    }
}

void SymbolTable::Grow() {
    std::vector<u32> slots(m_slots.size() * 2, 0);
    u32 mask = u32(slots.size() - 1);
    for (u32 id = 1; id < m_strings.size(); ++id) {
        u32 i = m_hashes[id] & mask;
        while (slots[i])
            i = (i + 1) & mask;
        slots[i] = id;
    }
    m_slots.swap(slots);
}

} // namespace Rift
