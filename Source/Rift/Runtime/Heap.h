#pragma once

#include "Rift/Runtime/Object.h"

#include <functional>
#include <vector>

namespace Rift::Runtime {

class Vm;
struct VmThread;

// Records the registers and stack pointer of the current thread before it releases the VM lock,
// so the collector can scan its native stack conservatively.
void CaptureThreadState(VmThread& t);
void InitThreadStack(VmThread& t);

// Non-moving mark-sweep heap. Small objects are bump-allocated from free ranges inside chunks;
// an object-start bitmap per chunk lets the collector walk chunks and validate conservative roots.
class Heap {
public:
    static constexpr usize LargeObjectSize = usize(256) << 10;

    // Addresses of the bump-allocation state, for compiled code that allocates inline. Memory between top and end
    // is zeroed; an allocation must stay below the next collection, set its start bit and add to used.
    struct InlineState {
        u8** top;
        u8** end;
        usize* used;
        const usize* nextCollection;
        void** current; // Chunk*: base pointer at ChunkBaseOffset, start bitmap pointer at ChunkStartsOffset
    };
    static constexpr usize ChunkBaseOffset = 0;
    static constexpr usize ChunkStartsOffset = 8;
    InlineState Inline() {
        return {&m_top, &m_end, &m_used, &m_nextCollection, reinterpret_cast<void**>(&m_current)};
    }

    explicit Heap(Vm& vm);
    ~Heap();

    void* Allocate(usize bytes);
    usize Used() const { return m_used; }
    usize Committed() const { return m_committed; }
    usize Limit() const { return m_limit; }
    bool ShouldCollect() const { return m_used >= m_nextCollection; }
    void Collect();
    u32 Collections() const { return m_collections; }
    bool IsObject(const void* p) const;

private:
    struct Range {
        u8* begin;
        u8* end;
    };
    struct Chunk {
        u8* base;
        u64* starts;
        std::vector<Range> free;
        u32 nextFree;
    };
    struct Large {
        u8* base;
        usize size;
    };

    void* AllocateSmall(usize bytes);
    bool Refill(usize bytes);
    Chunk* NewChunk();
    Chunk* ChunkOf(const void* p) const;
    void SetStart(Chunk& c, const u8* p) const;
    bool IsStart(const Chunk& c, const u8* p) const;
    void Mark(Object* o);
    void Drain();
    void ScanConservative(const u8* begin, const u8* end);
    void Sweep();

    Vm& m_vm;
    std::vector<Chunk*> m_chunks;
    std::vector<Large> m_large;
    Chunk* m_current = nullptr;
    u8* m_top = nullptr;
    u8* m_end = nullptr;
    u32 m_sweepCursor = 0;
    std::vector<Object*> m_markStack;
    usize m_used = 0;
    usize m_committed = 0;
    usize m_live = 0;
    usize m_nextCollection;
    usize m_limit;
    u32 m_collections = 0;
    bool m_collecting = false;
};

} // namespace Rift::Runtime
