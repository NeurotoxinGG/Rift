#include "Rift/Runtime/Heap.h"

#include <cstdlib>

namespace Rift::Runtime {

namespace {
constexpr usize ChunkSize = usize(8) << 20;
constexpr usize LargeObject = usize(256) << 10;
} // namespace

Heap::~Heap() {
    for (Chunk& c : m_chunks)
        std::free(c.base);
    for (auto& [p, n] : m_large)
        std::free(p);
}

void* Heap::Allocate(usize bytes) {
    bytes = (bytes + 7) & ~usize(7);
    m_used += bytes;
    if (bytes >= LargeObject) {
        void* p = std::calloc(1, bytes);
        if (p) {
            m_large.push_back({static_cast<u8*>(p), bytes});
            m_committed += bytes;
        }
        return p;
    }
    if (m_chunks.empty() || m_chunks.back().top + bytes > m_chunks.back().size) {
        u8* base = static_cast<u8*>(std::calloc(1, ChunkSize));
        if (!base)
            return nullptr;
        m_chunks.push_back({base, ChunkSize, 0});
        m_committed += ChunkSize;
    }
    Chunk& c = m_chunks.back();
    void* p = c.base + c.top;
    c.top += bytes;
    return p;
}

void Heap::Collect() {
    ++m_collections;
    m_nextCollection = m_used + (usize(512) << 20);
}

} // namespace Rift::Runtime
