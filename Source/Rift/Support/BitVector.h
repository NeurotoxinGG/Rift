#pragma once

#include "Rift/Support/Types.h"

#include <algorithm>
#include <bit>
#include <vector>

namespace Rift {

class BitVector {
public:
    BitVector() = default;
    explicit BitVector(u32 bits) : m_words((bits + 63) / 64, 0), m_bits(bits) {}

    void Resize(u32 bits) {
        m_words.resize((bits + 63) / 64, 0);
        m_bits = bits;
    }
    u32 Size() const { return m_bits; }
    bool Get(u32 i) const { return (m_words[i >> 6] >> (i & 63)) & 1; }
    void Set(u32 i) { m_words[i >> 6] |= 1ull << (i & 63); }
    void Clear(u32 i) { m_words[i >> 6] &= ~(1ull << (i & 63)); }
    bool TestAndSet(u32 i) {
        u64& w = m_words[i >> 6];
        u64 bit = 1ull << (i & 63);
        bool was = w & bit;
        w |= bit;
        return was;
    }
    void ClearAll() { std::fill(m_words.begin(), m_words.end(), 0); }

    bool Merge(const BitVector& o) {
        u64 changed = 0;
        for (usize i = 0; i < m_words.size(); ++i) {
            u64 n = m_words[i] | o.m_words[i];
            changed |= n ^ m_words[i];
            m_words[i] = n;
        }
        return changed != 0;
    }
    void Subtract(const BitVector& o) {
        for (usize i = 0; i < m_words.size(); ++i)
            m_words[i] &= ~o.m_words[i];
    }
    bool operator==(const BitVector& o) const { return m_words == o.m_words; }

    template <typename F> void ForEach(F&& f) const {
        for (usize w = 0; w < m_words.size(); ++w)
            for (u64 bits = m_words[w]; bits; bits &= bits - 1)
                f(u32(w * 64 + std::countr_zero(bits)));
    }

private:
    std::vector<u64> m_words;
    u32 m_bits = 0;
};

} // namespace Rift
