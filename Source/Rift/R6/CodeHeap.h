#pragma once

#include "Rift/Support/Types.h"

#include <mutex>
#include <span>
#include <vector>

namespace Rift::R6 {

using Entry = u64 (*)(void* thread, const u64* args);

// Executable memory for generated code. Allocations are permanent and 16-byte aligned.
class CodeHeap {
public:
    ~CodeHeap();
    void* Install(std::span<const u8> code);
    usize Used() const { return m_used; }

private:
    std::mutex m_mutex;
    std::vector<std::pair<u8*, usize>> m_chunks;
    u8* m_cursor = nullptr;
    u8* m_limit = nullptr;
    usize m_used = 0;
};

} // namespace Rift::R6
