#include "Rift/Runtime/Heap.h"

#include "Rift/Runtime/Vm.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace Rift::Runtime {

namespace {

constexpr usize ChunkSize = usize(8) << 20;
constexpr usize StartWords = ChunkSize / 8 / 64;
constexpr usize LargeObject = Heap::LargeObjectSize;
usize MinCollection = usize(64) << 20;

} // namespace

void CaptureThreadState(VmThread& t) {
    CONTEXT ctx;
    RtlCaptureContext(&ctx);
    const u64 regs[] = {ctx.Rax, ctx.Rbx, ctx.Rcx, ctx.Rdx, ctx.Rsi, ctx.Rdi, ctx.Rbp, ctx.R8,
                        ctx.R9,  ctx.R10, ctx.R11, ctx.R12, ctx.R13, ctx.R14, ctx.R15};
    std::memcpy(t.savedRegs, regs, sizeof(regs));
    t.savedRsp = ctx.Rsp;
}

void CaptureCurrentThread() {
    if (VmThread* t = CurrentThread)
        CaptureThreadState(*t);
}

void InitThreadStack(VmThread& t) {
    ULONG_PTR low, high;
    GetCurrentThreadStackLimits(&low, &high);
    t.stackHigh = high;
}

Heap::Heap(Vm& vm) : m_vm(vm) {
    usize mb = 3072;
    if (const char* env = std::getenv("RIFT_HEAP_MB"))
        mb = std::max<usize>(std::strtoull(env, nullptr, 10), 64);
    m_limit = mb << 20;
    if (const char* env = std::getenv("RIFT_GC_MIN_KB"))
        MinCollection = std::max<usize>(std::strtoull(env, nullptr, 10), 64) << 10;
    m_nextCollection = MinCollection;
}

Heap::~Heap() {
    for (Chunk* c : m_chunks) {
        VirtualFree(c->base, 0, MEM_RELEASE);
        std::free(c->starts);
        delete c;
    }
    for (Large& l : m_large)
        VirtualFree(l.base, 0, MEM_RELEASE);
}

Heap::Chunk* Heap::NewChunk() {
    auto* base = static_cast<u8*>(VirtualAlloc(nullptr, ChunkSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!base)
        return nullptr;
    auto* c = new Chunk{base, static_cast<u64*>(std::calloc(StartWords, 8)), {{base, base + ChunkSize}}, 0};
    m_chunks.insert(std::upper_bound(m_chunks.begin(), m_chunks.end(), c,
                                     [](const Chunk* a, const Chunk* b) { return a->base < b->base; }),
                    c);
    m_committed += ChunkSize;
    return c;
}

Heap::Chunk* Heap::ChunkOf(const void* p) const {
    auto it = std::upper_bound(m_chunks.begin(), m_chunks.end(), static_cast<const u8*>(p),
                               [](const u8* v, const Chunk* c) { return v < c->base; });
    if (it == m_chunks.begin())
        return nullptr;
    Chunk* c = *(it - 1);
    return static_cast<const u8*>(p) < c->base + ChunkSize ? c : nullptr;
}

static_assert(sizeof(void*) == 8);

void Heap::SetStart(Chunk& c, const u8* p) const {
    static_assert(offsetof(Chunk, base) == ChunkBaseOffset && offsetof(Chunk, starts) == ChunkStartsOffset);
    usize bit = usize(p - c.base) >> 3;
    c.starts[bit >> 6] |= u64(1) << (bit & 63);
}

bool Heap::IsStart(const Chunk& c, const u8* p) const {
    usize bit = usize(p - c.base) >> 3;
    return c.starts[bit >> 6] >> (bit & 63) & 1;
}

bool Heap::IsObject(const void* p) const {
    if (!p || (reinterpret_cast<uintptr_t>(p) & 7))
        return false;
    if (const Chunk* c = ChunkOf(p))
        return IsStart(*c, static_cast<const u8*>(p));
    auto it = std::lower_bound(m_large.begin(), m_large.end(), static_cast<const u8*>(p),
                               [](const Large& l, const u8* v) { return l.base < v; });
    return it != m_large.end() && it->base == p;
}

bool Heap::Refill(usize bytes) {
    for (u32 i = m_sweepCursor; i < m_chunks.size(); ++i) {
        Chunk& c = *m_chunks[i];
        while (c.nextFree < c.free.size()) {
            Range r = c.free[c.nextFree++];
            if (usize(r.end - r.begin) >= bytes) {
                m_current = &c;
                m_top = r.begin;
                m_end = r.end;
                m_sweepCursor = i;
                return true;
            }
        }
    }
    Chunk* c = NewChunk();
    if (!c)
        return false;
    c->nextFree = 1;
    m_current = c;
    m_top = c->base;
    m_end = c->base + ChunkSize;
    m_sweepCursor = u32(m_chunks.size());
    return true;
}

void* Heap::AllocateSmall(usize bytes) {
    if (usize(m_end - m_top) < bytes && !Refill(bytes))
        return nullptr;
    u8* p = m_top;
    m_top += bytes;
    SetStart(*m_current, p);
    return p;
}

void* Heap::Allocate(usize bytes) {
    bytes = (bytes + 7) & ~usize(7);
    if (m_used + bytes >= m_nextCollection && !m_collecting)
        Collect();
    if (m_used + bytes > m_limit) {
        static bool emergency = false;
        if (!emergency) {
            emergency = true;
            return nullptr;
        }
        if (m_used + bytes > m_limit + (usize(64) << 20))
            return nullptr;
    }
    void* p;
    if (bytes >= LargeObject) {
        p = VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (p) {
            Large l{static_cast<u8*>(p), bytes};
            m_large.insert(std::upper_bound(m_large.begin(), m_large.end(), l,
                                            [](const Large& a, const Large& b) { return a.base < b.base; }),
                           l);
            m_committed += bytes;
        }
    } else {
        p = AllocateSmall(bytes);
    }
    if (p)
        m_used += bytes;
    return p;
}

void Heap::Mark(Object* o) {
    if (!o || (o->flags & MarkBit))
        return;
    o->flags |= MarkBit;
    m_markStack.push_back(o);
}

void Heap::Drain() {
    while (!m_markStack.empty()) {
        Object* o = m_markStack.back();
        m_markStack.pop_back();
        RClass* k = o->klass;
        if (!k)
            continue;
        if (k->isArray) {
            if (k->elemType == BasicType::Object) {
                auto* a = static_cast<Array*>(o);
                Object** e = a->Elements<Object*>();
                for (i32 i = 0; i < a->length; ++i)
                    Mark(e[i]);
            }
            continue;
        }
        for (u32 off : k->refOffsets)
            Mark(o->At<Object*>(off));
    }
}

void Heap::ScanConservative(const u8* begin, const u8* end) {
    for (const u8* p = begin; p + 8 <= end; p += 8) {
        void* candidate = *reinterpret_cast<void* const*>(p);
        if (IsObject(candidate))
            Mark(static_cast<Object*>(candidate));
    }
}

void Heap::Collect() {
    if (m_collecting)
        return;
    m_collecting = true;
    ++m_collections;
    if (VmThread* self = CurrentThread)
        CaptureThreadState(*self);
    m_vm.ForEachRoot([&](Object*& o) { Mark(o); });
    m_vm.ForEachThread([&](VmThread& t) {
        if (!t.stackHigh || !t.savedRsp)
            return;
        ScanConservative(reinterpret_cast<const u8*>(t.savedRegs), reinterpret_cast<const u8*>(t.savedRegs + 15));
        ScanConservative(reinterpret_cast<const u8*>(t.savedRsp), reinterpret_cast<const u8*>(t.stackHigh));
    });
    Drain();
    m_vm.AfterMark([](Object* o) { return (o->flags & MarkBit) != 0; });
    Sweep();
    static const bool stress = std::getenv("RIFT_GC_STRESS") != nullptr;
    m_nextCollection = stress ? m_live + MinCollection : std::max(MinCollection, m_live * 2);
    if (m_nextCollection > m_limit)
        m_nextCollection = m_limit;
    static const bool gcTrace = std::getenv("RIFT_GC_TRACE") != nullptr;
    if (m_vm.Tracing() || gcTrace)
        std::fprintf(stderr, "[rift] gc #%u: live %.1f MB, committed %.1f MB\n", m_collections,
                     double(m_live) / (1 << 20), double(m_committed) / (1 << 20));
    m_collecting = false;
}

void Heap::Sweep() {
    usize live = 0;
    for (Chunk* c : m_chunks) {
        c->free.clear();
        c->nextFree = 0;
        u8* cursor = c->base;
        for (usize w = 0; w < StartWords; ++w) {
            u64 bits = c->starts[w];
            while (bits) {
                u32 b = u32(std::countr_zero(bits));
                bits &= bits - 1;
                u8* p = c->base + ((w * 64 + b) << 3);
                auto* o = reinterpret_cast<Object*>(p);
                if (o->klass && (o->flags & MarkBit)) {
                    o->flags &= ~MarkBit;
                    if (p > cursor) {
                        std::memset(cursor, 0, usize(p - cursor));
                        c->free.push_back({cursor, p});
                    }
                    usize size = m_vm.ObjectSize(o);
                    live += size;
                    cursor = p + size;
                } else {
                    c->starts[w] &= ~(u64(1) << b);
                }
            }
        }
        u8* end = c->base + ChunkSize;
        if (cursor < end) {
            std::memset(cursor, 0, usize(end - cursor));
            c->free.push_back({cursor, end});
        }
    }
    std::erase_if(m_large, [&](Large& l) {
        auto* o = reinterpret_cast<Object*>(l.base);
        if (o->flags & MarkBit) {
            o->flags &= ~MarkBit;
            live += l.size;
            return false;
        }
        VirtualFree(l.base, 0, MEM_RELEASE);
        m_committed -= l.size;
        return true;
    });
    m_live = live;
    m_used = live;
    m_current = nullptr;
    m_top = m_end = nullptr;
    m_sweepCursor = 0;
}

} // namespace Rift::Runtime
