#include "Rift/Support/Symbol.h"

#include <cstring>
#include <string>

namespace Rift {

SymbolTable::SymbolTable() {
    m_strings.push_back({});
    m_hashes.push_back(0);
    m_slots.assign(4096, 0);
}

u32 SymbolTable::FindFrozen(std::string_view s, u32 h) const {
    for (u32 i = h & m_frozen.mask;; i = (i + 1) & m_frozen.mask) {
        u32 id = m_frozen.slots[i];
        if (!id)
            return 0;
        if (m_frozen.hashes[id] == h && Str({id}) == s)
            return id;
    }
}

// Ids at or above the frozen count live in the growing table, at id - count (index 0 is unused without one).
Symbol SymbolTable::Find(std::string_view s) const {
    u32 h = u32(HashString(s));
    if (m_frozen.count)
        if (u32 id = FindFrozen(s, h))
            return {id};
    u32 mask = u32(m_slots.size() - 1);
    for (u32 i = h & mask;; i = (i + 1) & mask) {
        u32 id = m_slots[i];
        if (!id)
            return {};
        if (m_hashes[id - m_frozen.count] == h && m_strings[id - m_frozen.count] == s)
            return {id};
    }
}

Symbol SymbolTable::Intern(std::string_view s) {
    u32 h = u32(HashString(s));
    if (m_frozen.count)
        if (u32 id = FindFrozen(s, h))
            return {id};
    u32 mask = u32(m_slots.size() - 1);
    for (u32 i = h & mask;; i = (i + 1) & mask) {
        u32 id = m_slots[i];
        if (!id) {
            id = m_frozen.count + u32(m_strings.size());
            m_strings.push_back(m_arena.Copy(s));
            m_hashes.push_back(h);
            m_slots[i] = id;
            if (m_strings.size() * 2 > m_slots.size())
                Grow();
            return {id};
        }
        if (m_hashes[id - m_frozen.count] == h && m_strings[id - m_frozen.count] == s)
            return {id};
    }
}

void SymbolTable::Grow() {
    std::vector<u32> slots(m_slots.size() * 2, 0);
    u32 mask = u32(slots.size() - 1);
    for (u32 k = m_frozen.count ? 0 : 1; k < m_strings.size(); ++k) {
        u32 i = m_hashes[k] & mask;
        while (slots[i])
            i = (i + 1) & mask;
        slots[i] = m_frozen.count + k;
    }
    m_slots.swap(slots);
}

// Layout: count, slot count, offsets[count + 1], hashes[count], slots[slot count], characters.
std::vector<u8> SymbolTable::Freeze() const {
    u32 count = Size();
    u32 slotCount = 16;
    while (slotCount < count * 2)
        slotCount *= 2;
    std::vector<u32> offsets(count + 1), hashes(count), slots(slotCount);
    std::string chars;
    for (u32 id = 0; id < count; ++id) {
        offsets[id] = u32(chars.size());
        std::string_view s = Str({id});
        chars += s;
        if (!id)
            continue;
        hashes[id] = u32(HashString(s));
        u32 i = hashes[id] & (slotCount - 1);
        while (slots[i])
            i = (i + 1) & (slotCount - 1);
        slots[i] = id;
    }
    offsets[count] = u32(chars.size());
    std::vector<u8> out(8 + 4 * (usize(count) * 2 + 1 + slotCount) + chars.size());
    u8* p = out.data();
    auto put = [&](const void* src, usize n) {
        std::memcpy(p, src, n);
        p += n;
    };
    put(&count, 4);
    put(&slotCount, 4);
    put(offsets.data(), offsets.size() * 4);
    put(hashes.data(), hashes.size() * 4);
    put(slots.data(), slots.size() * 4);
    put(chars.data(), chars.size());
    return out;
}

bool SymbolTable::Adopt(std::span<const u8> bytes) {
    if (bytes.size() < 8 || m_strings.size() != 1 || m_frozen.count)
        return false;
    u32 count, slotCount;
    std::memcpy(&count, bytes.data(), 4);
    std::memcpy(&slotCount, bytes.data() + 4, 4);
    usize tables = 8 + 4 * (usize(count) * 2 + 1 + usize(slotCount));
    if (!count || (slotCount & (slotCount - 1)) || bytes.size() < tables ||
        reinterpret_cast<uintptr_t>(bytes.data()) % 4)
        return false;
    auto* words = reinterpret_cast<const u32*>(bytes.data() + 8);
    m_frozen.offsets = words;
    m_frozen.hashes = words + count + 1;
    m_frozen.slots = words + count * 2 + 1;
    m_frozen.chars = reinterpret_cast<const char*>(bytes.data() + tables);
    if (tables + m_frozen.offsets[count] > bytes.size())
        return false;
    m_frozen.mask = slotCount - 1;
    m_frozen.count = count;
    // The growing table holds only symbols made from now on.
    m_strings.clear();
    m_hashes.clear();
    return true;
}

} // namespace Rift
