#include "Rift/Support/Arena.h"

#include <cstdlib>

namespace Rift {

Arena::~Arena() {
    for (Chunk* c = m_chunks; c;) {
        Chunk* next = c->next;
        std::free(c);
        c = next;
    }
}

void* Arena::AllocateSlow(usize size, usize align) {
    usize need = size + align + sizeof(Chunk);
    usize chunk = need > m_chunkSize ? need : m_chunkSize;
    auto* c = static_cast<Chunk*>(std::malloc(chunk));
    if (!c)
        throw std::bad_alloc();
    c->next = m_chunks;
    m_chunks = c;
    m_total += chunk;
    m_cursor = reinterpret_cast<u8*>(c + 1);
    m_end = reinterpret_cast<u8*>(c) + chunk;
    if (m_chunkSize < (16u << 20))
        m_chunkSize *= 2;
    return Allocate(size, align);
}

} // namespace Rift
