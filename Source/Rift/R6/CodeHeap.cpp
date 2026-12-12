#include "Rift/R6/CodeHeap.h"

#include <cstdlib>
#include <algorithm>
#include <cstring>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace Rift::R6 {

CodeHeap::~CodeHeap() {
    for (auto [p, n] : m_chunks)
        VirtualFree(p, 0, MEM_RELEASE);
}

void* CodeHeap::Install(std::span<const u8> code) {
    std::lock_guard lock(m_mutex);
    usize size = (code.size() + 15) & ~usize(15);
    if (!m_cursor || usize(m_limit - m_cursor) < size) {
        usize chunk = std::max<usize>(1 << 20, (size + 0xffff) & ~usize(0xffff));
        auto* p = static_cast<u8*>(VirtualAlloc(nullptr, chunk, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
        if (!p)
            return nullptr;
        m_chunks.push_back({p, chunk});
        m_cursor = p;
        m_limit = p + chunk;
    }
    u8* at = m_cursor;
    std::memcpy(at, code.data(), code.size());
    std::memset(at + code.size(), 0xcc, size - code.size());
    m_cursor += size;
    m_used += size;
    FlushInstructionCache(GetCurrentProcess(), at, size);
    return at;
}

} // namespace Rift::R6
