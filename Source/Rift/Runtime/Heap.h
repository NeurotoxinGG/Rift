#pragma once

#include "Rift/Runtime/Object.h"

#include <vector>

namespace Rift::Runtime {

class Vm;

// Non-moving heap: objects are bump-allocated from chunks and never relocated.
class Heap {
public:
    explicit Heap(Vm& vm) : m_vm(vm) {}
    ~Heap();

    void* Allocate(usize bytes);
    usize Used() const { return m_used; }
    usize Committed() const { return m_committed; }
    bool ShouldCollect() const { return m_used >= m_nextCollection; }
    void Collect();
    u32 Collections() const { return m_collections; }

private:
    struct Chunk {
        u8* base;
        usize size;
        usize top;
    };

    Vm& m_vm;
    std::vector<Chunk> m_chunks;
    std::vector<std::pair<u8*, usize>> m_large;
    usize m_used = 0;
    usize m_committed = 0;
    usize m_nextCollection = usize(512) << 20;
    u32 m_collections = 0;
};

} // namespace Rift::Runtime
