#include "Rift/Runtime/Heap.h"

#include "Rift/Runtime/VirtualMemory.h"
#include "Rift/Runtime/Interpreter.h"
#include "Rift/Runtime/Vm.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace Rift::Runtime {

namespace VM = VirtualMemory;

namespace {

constexpr usize WordsPerRegion = Heap::RegionSize / 8 / 64;
constexpr usize BitmapBytesPerRegion = WordsPerRegion * 8;
constexpr usize ZeroChunk = usize(64) << 10;
constexpr usize MediumObject = usize(16) << 10;
constexpr usize MinOldTrigger = usize(64) << 20;
const u8* const HighestAddress = reinterpret_cast<const u8*>(~uintptr_t(0));

usize EnvSize(const char* name, usize fallback) {
    const char* v = std::getenv(name);
    return v ? std::strtoull(v, nullptr, 10) : fallback;
}

double Millis(std::chrono::steady_clock::time_point since) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - since).count();
}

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
    m_limit = std::max<usize>(EnvSize("RIFT_HEAP_MB", 3072), 64) << 20;
    m_nursery = std::max<usize>(EnvSize("RIFT_NURSERY_MB", 32), 1) << 20;
    if (std::getenv("RIFT_GC_MIN_KB"))
        m_nursery = std::max<usize>(EnvSize("RIFT_GC_MIN_KB", 0), 64) << 10;
    m_growth = u32(std::max<usize>(EnvSize("RIFT_GC_GROWTH", 150), 110));
    m_stress = std::getenv("RIFT_GC_STRESS") != nullptr;
    m_trace = std::getenv("RIFT_GC_TRACE") != nullptr;
    m_verify = std::getenv("RIFT_GC_VERIFY") != nullptr;
    m_oldTrigger = m_stress ? m_nursery * 4 : MinOldTrigger;
    m_nextCollection = m_nursery;

    m_reserved = ((m_limit * 2 + (usize(256) << 20)) + RegionSize - 1) & ~(RegionSize - 1);
    m_base = VM::Reserve(m_reserved, true, m_watched);
    bool unused;
    m_starts = reinterpret_cast<u64*>(VM::Reserve(m_reserved / 64, false, unused));
    if (!m_base || !m_starts) {
        std::fprintf(stderr, "rift: cannot reserve %zu MB for the heap\n", m_reserved >> 20);
        std::exit(1);
    }
    m_regions.resize(m_reserved >> RegionShift);
    for (usize i = 0; i < m_regions.size(); ++i) {
        m_regions[i].base = m_base + (i << RegionShift);
        m_regions[i].starts = m_starts + i * WordsPerRegion;
    }
}

Heap::~Heap() {
    VM::Release(m_base);
    VM::Release(reinterpret_cast<u8*>(m_starts));
}

usize Heap::SizeOf(Object* o) const { return m_vm.ObjectSize(o); }

bool Heap::CommitRegion(Region& r) {
    if (!VM::Commit(r.base, RegionSize))
        return false;
    if (!VM::Commit(reinterpret_cast<u8*>(r.starts), BitmapBytesPerRegion)) {
        VM::Decommit(r.base, RegionSize);
        return false;
    }
    r.committed = true;
    r.zeroed = true;
    m_committed += RegionSize;
    m_highWater = std::max(m_highWater, u32(&r - m_regions.data()) + 1);
    return true;
}

void Heap::DecommitRegion(Region& r) {
    VM::Decommit(r.base, RegionSize);
    VM::Decommit(reinterpret_cast<u8*>(r.starts), BitmapBytesPerRegion);
    r.committed = false;
    r.zeroed = true;
    m_committed -= RegionSize;
}

Heap::Region* Heap::TakeRegion(Kind kind) {
    Region* r = nullptr;
    while (!m_freeCommitted.empty() && !r) {
        Region& c = m_regions[m_freeCommitted.back()];
        m_freeCommitted.pop_back();
        if (c.kind == Kind::Free && c.committed)
            r = &c;
    }
    if (!r) {
        for (Region& c : m_regions)
            if (c.kind == Kind::Free && !c.committed) {
                if (!CommitRegion(c))
                    return nullptr;
                r = &c;
                break;
            }
        if (!r)
            return nullptr;
    }
    r->kind = kind;
    r->free.clear();
    r->nextFree = 0;
    r->span = 0;
    r->pinned = false;
    return r;
}

void Heap::FreeRegion(Region& r) {
    std::memset(r.starts, 0, BitmapBytesPerRegion);
    r.kind = Kind::Free;
    r.free.clear();
    r.free.shrink_to_fit();
    r.nextFree = 0;
    r.span = 0;
    r.pinned = false;
    r.zeroed = false;
    m_freeCommitted.push_back(u32(&r - m_regions.data()));
}

void Heap::TrimFreeRegions(usize keep) {
    usize kept = 0;
    std::vector<u32> list;
    for (u32 i = 0; i < m_highWater; ++i) {
        Region& r = m_regions[i];
        if (r.kind != Kind::Free || !r.committed)
            continue;
        if (kept + RegionSize <= keep) {
            kept += RegionSize;
            list.push_back(i);
        } else {
            DecommitRegion(r);
        }
    }
    m_freeCommitted = std::move(list);
    while (m_highWater && m_regions[m_highWater - 1].kind == Kind::Free && !m_regions[m_highWater - 1].committed)
        --m_highWater;
}

u8* Heap::StartBefore(const Region& r, const u8* p) const {
    usize bit = Bit(p);
    usize low = Bit(r.base);
    usize w = bit >> 6;
    u64 word = m_starts[w] & ((bit & 63) == 63 ? ~u64(0) : (u64(2) << (bit & 63)) - 1);
    while (true) {
        if (word) {
            usize b = w * 64 + 63 - usize(std::countl_zero(word));
            return b < low ? nullptr : m_base + (b << 3);
        }
        if (w * 64 <= low)
            return nullptr;
        word = m_starts[--w];
    }
}

Object* Heap::ObjectContaining(const void* p, bool youngOnly) const {
    u32 i = IndexOf(p);
    if (i >= m_highWater)
        return nullptr;
    Kind kind = m_regions[i].kind;
    if (youngOnly ? kind != Kind::Young : kind == Kind::Free)
        return nullptr;
    if (kind == Kind::LargeTail || kind == Kind::Large) {
        while (m_regions[i].kind == Kind::LargeTail)
            --i;
        auto* o = reinterpret_cast<Object*>(m_regions[i].base);
        return o->klass ? o : nullptr;
    }
    u8* s = StartBefore(m_regions[i], static_cast<const u8*>(p));
    if (!s)
        return nullptr;
    auto* o = reinterpret_cast<Object*>(s);
    if (!o->klass || (o->flags & ForwardedBit))
        return nullptr;
    return static_cast<const u8*>(p) < s + SizeOf(o) ? o : nullptr;
}

bool Heap::IsObject(const void* p) const {
    u32 i = IndexOf(p);
    if (i >= m_highWater || (reinterpret_cast<uintptr_t>(p) & 7))
        return false;
    Kind kind = m_regions[i].kind;
    return kind != Kind::Free && kind != Kind::LargeTail && IsStart(static_cast<const u8*>(p));
}

bool Heap::NewYoungRegion() {
    Region* r = TakeRegion(Kind::Young);
    if (!r)
        return false;
    m_young.push_back(u32(r - m_regions.data()));
    m_current = r;
    m_top = r->base;
    m_youngLimit = r->base + RegionSize;
    m_end = r->zeroed ? m_youngLimit : m_top;
    r->zeroed = false;
    return true;
}

void Heap::ExtendYoung(usize bytes) {
    u8* end = std::min(m_youngLimit, std::max(m_top + bytes, m_end + ZeroChunk));
    std::memset(m_end, 0, usize(end - m_end));
    m_end = end;
}

void* Heap::Allocate(usize bytes) {
    bytes = (bytes + 7) & ~usize(7);
    if (bytes >= LargeObjectSize)
        return AllocateLarge(bytes);
    if (m_used + bytes >= m_nextCollection && !m_collecting)
        CollectYoung();
    if (Used() + bytes > m_limit && !m_collecting) {
        CollectFull();
        if (Used() + bytes > m_limit) {
            static bool emergency = false;
            if (!emergency) {
                emergency = true;
                return nullptr;
            }
            if (Used() + bytes > m_limit + (usize(64) << 20))
                return nullptr;
        }
    }
    if (usize(m_end - m_top) < bytes) {
        usize left = m_current ? usize(m_youngLimit - m_top) : 0;
        if (left >= bytes)
            ExtendYoung(bytes);
        else if (bytes > MediumObject && left >= MediumObject)
            return AllocateOld(bytes, true);
        else if (!NewYoungRegion())
            return nullptr;
        if (usize(m_end - m_top) < bytes)
            ExtendYoung(bytes);
    }
    u8* p = m_top;
    m_top += bytes;
    SetStart(p);
    m_used += bytes;
    return p;
}

void* Heap::AllocateTenured(usize bytes) {
    bytes = (bytes + 7) & ~usize(7);
    if (bytes >= LargeObjectSize)
        return AllocateLarge(bytes);
    if (m_oldUsed + bytes >= m_oldTrigger && !m_collecting)
        CollectFull();
    return AllocateOld(bytes, true);
}

void Heap::ResetOldAllocator() {
    m_oldRegion = nullptr;
    m_oldTop = m_oldEnd = nullptr;
    m_oldCursor = 0;
}

bool Heap::RefillOld(usize bytes) {
    for (; m_oldCursor < m_old.size(); ++m_oldCursor) {
        Region& r = m_regions[m_old[m_oldCursor]];
        if (r.kind != Kind::Old)
            continue;
        while (r.nextFree < r.free.size()) {
            Range g = r.free[r.nextFree++];
            if (usize(g.end - g.begin) >= bytes) {
                m_oldRegion = &r;
                m_oldTop = g.begin;
                m_oldEnd = g.end;
                return true;
            }
        }
    }
    Region* r = TakeRegion(Kind::Old);
    if (!r)
        return false;
    m_old.push_back(u32(r - m_regions.data()));
    m_oldCursor = u32(m_old.size() - 1);
    r->zeroed = false;
    m_oldRegion = r;
    m_oldTop = r->base;
    m_oldEnd = r->base + RegionSize;
    return true;
}

void* Heap::AllocateOld(usize bytes, bool zero) {
    if (usize(m_oldEnd - m_oldTop) < bytes && !RefillOld(bytes))
        return nullptr;
    u8* p = m_oldTop;
    m_oldTop += bytes;
    SetStart(p);
    m_oldUsed += bytes;
    if (zero)
        std::memset(p, 0, bytes);
    return p;
}

void* Heap::AllocateLarge(usize bytes) {
    if (!m_collecting && (m_oldUsed + bytes >= m_oldTrigger || Used() + bytes > m_limit))
        CollectFull();
    if (Used() + bytes > m_limit + (usize(64) << 20))
        return nullptr;
    u32 span = u32((bytes + RegionSize - 1) >> RegionShift);
    u32 run = 0, first = 0;
    for (u32 i = 0; i < m_regions.size() && run < span; ++i) {
        if (m_regions[i].kind != Kind::Free) {
            run = 0;
            continue;
        }
        if (run++ == 0)
            first = i;
    }
    if (run < span)
        return nullptr;
    for (u32 i = first; i < first + span; ++i) {
        Region& r = m_regions[i];
        if (!r.committed && !CommitRegion(r)) {
            for (u32 j = first; j < i; ++j)
                m_regions[j].kind = Kind::Free;
            return nullptr;
        }
        if (!r.zeroed)
            std::memset(r.base, 0, std::min(RegionSize, bytes - (usize(i - first) << RegionShift)));
        r.zeroed = false;
        r.kind = i == first ? Kind::Large : Kind::LargeTail;
        r.span = i == first ? span : 0;
    }
    u8* p = m_regions[first].base;
    SetStart(p);
    m_oldUsed += usize(span) << RegionShift;
    return p;
}

void Heap::PinForever(Object* o) {
    if (IsYoung(o))
        m_foreverYoung.push_back(o);
}

void Heap::Pin(Object* o) {
    if (o)
        ++m_pins[o];
}

void Heap::Unpin(Object* o) {
    auto it = m_pins.find(o);
    if (it != m_pins.end() && --it->second == 0)
        m_pins.erase(it);
}

void Heap::ScanThreads(const std::function<void(const void*)>& f) {
    if (VmThread* self = CurrentThread)
        CaptureThreadState(*self);
    const u8* low = m_base;
    const u8* high = m_base + (usize(m_highWater) << RegionShift);
    auto scan = [&](const u8* begin, const u8* end) {
        for (const u8* p = begin; p + 8 <= end; p += 8) {
            auto* candidate = *reinterpret_cast<const u8* const*>(p);
            if (candidate >= low && candidate < high)
                f(candidate);
        }
    };
    m_vm.ForEachThread([&](VmThread& t) {
        if (!t.stackHigh || !t.savedRsp)
            return;
        scan(reinterpret_cast<const u8*>(t.savedRegs), reinterpret_cast<const u8*>(t.savedRegs + 15));
        scan(reinterpret_cast<const u8*>(t.savedRsp), reinterpret_cast<const u8*>(t.stackHigh));
    });
}

template <typename F> void Heap::ForEachSlot(Object* o, const u8* lo, const u8* hi, F&& f) {
    RClass* k = o->klass;
    if (k->isArray) {
        if (k->elemType != BasicType::Object)
            return;
        auto* a = static_cast<Array*>(o);
        Object** e = a->Elements<Object*>();
        const u8* first = reinterpret_cast<const u8*>(e);
        usize from = 0, to = usize(a->length);
        if (lo > first)
            from = usize(lo - first + 7) >> 3;
        if (hi < first + (to << 3))
            to = hi <= first ? 0 : usize(hi - first + 7) >> 3;
        for (usize i = from; i < to; ++i)
            f(e[i]);
        return;
    }
    for (u32 off : k->refOffsets) {
        u8* s = reinterpret_cast<u8*>(o) + off;
        if (s >= lo && s < hi)
            f(*reinterpret_cast<Object**>(s));
    }
}

void Heap::PinYoung(Object* o) {
    if (o->flags & PinnedBit)
        return;
    o->flags |= PinnedBit;
    m_pinnedNow.push_back(o);
    m_regions[IndexOf(o)].pinned = true;
}

void Heap::Evacuate(Object*& slot) {
    Object* o = slot;
    if (!IsYoung(o))
        return;
    if (o->flags & ForwardedBit) {
        slot = reinterpret_cast<Object*>(o->klass);
        if (m_verify && IndexOf(slot) >= m_highWater)
            std::fprintf(stderr, "[rift] bogus forward of %p (flags %u, start %d) to %p from slot %p\n",
                         static_cast<void*>(o), o->flags, IsStart(reinterpret_cast<u8*>(o)), static_cast<void*>(slot),
                         static_cast<void*>(&slot));
        return;
    }
    if (o->flags & PinnedBit)
        return;
    usize size = SizeOf(o);
    auto* n = static_cast<Object*>(AllocateOld(size, false));
    if (!n) {
        std::fprintf(stderr, "rift: out of memory while promoting %zu bytes\n", size);
        std::abort();
    }
    std::memcpy(n, o, size);
    o->klass = reinterpret_cast<RClass*>(n);
    o->flags |= ForwardedBit;
    slot = n;
    m_promoted += size;
    m_queue.push_back(n);
}

void Heap::ScanWrittenPage(u8* page) {
    u32 i = IndexOf(page);
    if (i >= m_highWater)
        return;
    const u8* lo = page;
    const u8* hi = page + VM::PageSize;
    auto visit = [this](Object*& s) { Evacuate(s); };
    if (m_regions[i].kind == Kind::LargeTail)
        while (m_regions[i].kind == Kind::LargeTail)
            --i;
    Region& r = m_regions[i];
    if (r.kind == Kind::Large) {
        auto* o = reinterpret_cast<Object*>(r.base);
        if (o->klass)
            ForEachSlot(o, lo, hi, visit);
        return;
    }
    if (r.kind != Kind::Old)
        return;
    if (lo > r.base)
        if (u8* s = StartBefore(r, lo - 8)) {
            auto* o = reinterpret_cast<Object*>(s);
            if (o->klass && s + SizeOf(o) > lo)
                ForEachSlot(o, lo, hi, visit);
        }
    for (usize w = Bit(lo) >> 6, end = Bit(hi) >> 6; w < end; ++w)
        for (u64 bits = m_starts[w]; bits; bits &= bits - 1) {
            auto* o = reinterpret_cast<Object*>(m_base + ((w * 64 + usize(std::countr_zero(bits))) << 3));
            if (o->klass)
                ForEachSlot(o, lo, hi, visit);
        }
}

void Heap::PromoteInPlace(Region& r) {
    r.kind = Kind::Old;
    r.pinned = false;
    r.free.clear();
    r.nextFree = 0;
    u8* cursor = r.base;
    usize live = 0;
    for (usize w = 0; w < WordsPerRegion; ++w)
        for (u64 bits = r.starts[w]; bits; bits &= bits - 1) {
            u32 b = u32(std::countr_zero(bits));
            u8* p = r.base + ((w * 64 + b) << 3);
            auto* o = reinterpret_cast<Object*>(p);
            if (!(o->flags & PinnedBit)) {
                r.starts[w] &= ~(u64(1) << b);
                continue;
            }
            if (p > cursor)
                r.free.push_back({cursor, p});
            usize size = SizeOf(o);
            live += size;
            cursor = p + size;
        }
    if (cursor < r.base + RegionSize)
        r.free.push_back({cursor, r.base + RegionSize});
    m_oldUsed += live;
    m_old.push_back(u32(&r - m_regions.data()));
}

void Heap::Scavenge() {
    auto start = std::chrono::steady_clock::now();
    ++m_youngCollections;
    m_promoted = 0;
    usize nursery = m_used;

    ScanThreads([this](const void* p) {
        if (Object* o = ObjectContaining(p, true))
            PinYoung(o);
    });
    for (auto& [o, n] : m_pins)
        if (IsYoung(o))
            PinYoung(o);
    m_vm.ForEachNativeHeld([this](Object* o) {
        if (IsYoung(o))
            PinYoung(o);
    });
    for (Object* o : m_foreverYoung)
        if (IsYoung(o))
            PinYoung(o);
    m_foreverYoung.clear();

    m_pages.clear();
    for (u32 i = 0; i < m_highWater;) {
        auto oldKind = [&](u32 j) {
            Kind k = m_regions[j].kind;
            return k == Kind::Old || k == Kind::Large || k == Kind::LargeTail;
        };
        if (!oldKind(i)) {
            ++i;
            continue;
        }
        u32 j = i;
        while (j < m_highWater && oldKind(j))
            ++j;
        VM::WrittenPages(m_regions[i].base, usize(j - i) << RegionShift, m_watched, m_pages);
        i = j;
    }
    usize pages = m_pages.size();

    m_queue.assign(m_pinnedNow.begin(), m_pinnedNow.end());
    m_vm.ForEachRoot([this](Object*& o) { Evacuate(o); });
    for (u8* page : m_pages)
        ScanWrittenPage(page);
    auto visit = [this](Object*& s) { Evacuate(s); };
    while (!m_queue.empty()) {
        Object* o = m_queue.back();
        m_queue.pop_back();
        ForEachSlot(o, nullptr, HighestAddress, visit);
    }
    m_vm.ProcessWeak([this](Object* o) -> Object* {
        if (!IsYoung(o))
            return o;
        if (o->flags & ForwardedBit)
            return reinterpret_cast<Object*>(o->klass);
        return (o->flags & PinnedBit) ? o : nullptr;
    });

    u32 promotedRegions = 0;
    for (u32 i : m_young) {
        Region& r = m_regions[i];
        if (r.pinned) {
            PromoteInPlace(r);
            ++promotedRegions;
        } else {
            FreeRegion(r);
        }
    }
    for (Object* o : m_pinnedNow)
        o->flags &= ~PinnedBit;
    usize pinned = m_pinnedNow.size();
    m_pinnedNow.clear();
    m_young.clear();
    m_current = nullptr;
    m_top = m_end = m_youngLimit = nullptr;
    m_used = 0;
    m_nextCollection = m_nursery;
    VM::ResetWritten(m_base, usize(m_highWater) << RegionShift, m_watched);
    if (m_verify)
        Verify("young");
    if (m_trace)
        std::fprintf(stderr,
                     "[rift] young gc #%u: %.1f MB nursery, %.1f MB promoted, %zu pinned in %u regions, %zu pages, "
                     "old %.1f MB, committed %.1f MB, %.2f ms\n",
                     m_youngCollections, double(nursery) / (1 << 20), double(m_promoted) / (1 << 20), pinned,
                     promotedRegions, pages, double(m_oldUsed) / (1 << 20), double(m_committed) / (1 << 20),
                     Millis(start));
}

void Heap::CollectYoung() {
    if (m_collecting)
        return;
    m_collecting = true;
    ++m_collections;
    Scavenge();
    m_collecting = false;
    if (m_oldUsed >= m_oldTrigger || (m_stress && m_youngCollections % 4 == 0))
        CollectFull();
}

void Heap::Collect() { CollectFull(); }

void Heap::Mark(Object* o) {
    if (!o || (o->flags & MarkBit))
        return;
    o->flags |= MarkBit;
    m_queue.push_back(o);
}

void Heap::Drain() {
    auto visit = [this](Object*& s) { Mark(s); };
    while (!m_queue.empty()) {
        Object* o = m_queue.back();
        m_queue.pop_back();
        if (o->klass)
            ForEachSlot(o, nullptr, HighestAddress, visit);
    }
}

void Heap::Sweep() {
    usize live = 0;
    m_old.clear();
    for (u32 i = 0; i < m_highWater; ++i) {
        Region& r = m_regions[i];
        if (r.kind == Kind::Large) {
            auto* o = reinterpret_cast<Object*>(r.base);
            if (o->flags & MarkBit) {
                o->flags &= ~MarkBit;
                live += usize(r.span) << RegionShift;
            } else {
                for (u32 j = i, end = i + r.span; j < end; ++j)
                    FreeRegion(m_regions[j]);
            }
            continue;
        }
        if (r.kind != Kind::Old)
            continue;
        r.free.clear();
        r.nextFree = 0;
        u8* cursor = r.base;
        usize regionLive = 0;
        for (usize w = 0; w < WordsPerRegion; ++w)
            for (u64 bits = r.starts[w]; bits; bits &= bits - 1) {
                u32 b = u32(std::countr_zero(bits));
                u8* p = r.base + ((w * 64 + b) << 3);
                auto* o = reinterpret_cast<Object*>(p);
                if (!o->klass || !(o->flags & MarkBit)) {
                    r.starts[w] &= ~(u64(1) << b);
                    continue;
                }
                o->flags &= ~MarkBit;
                if (p > cursor)
                    r.free.push_back({cursor, p});
                usize size = SizeOf(o);
                regionLive += size;
                cursor = p + size;
            }
        if (regionLive == 0) {
            FreeRegion(r);
            continue;
        }
        if (cursor < r.base + RegionSize)
            r.free.push_back({cursor, r.base + RegionSize});
        live += regionLive;
        m_old.push_back(i);
    }
    m_oldUsed = live;
}

void Heap::CollectFull() {
    if (m_collecting)
        return;
    m_collecting = true;
    ++m_collections;
    if (!m_young.empty())
        Scavenge();
    auto start = std::chrono::steady_clock::now();
    usize before = m_oldUsed;
    ScanThreads([this](const void* p) {
        if (Object* o = ObjectContaining(p, false))
            Mark(o);
    });
    for (auto& [o, n] : m_pins)
        Mark(o);
    m_vm.ForEachRoot([this](Object*& o) { Mark(o); });
    Drain();
    m_vm.ProcessWeak([](Object* o) -> Object* { return (o->flags & MarkBit) ? o : nullptr; });
    Sweep();
    ResetOldAllocator();
    m_oldTrigger = std::max(m_stress ? m_nursery * 4 : MinOldTrigger, m_oldUsed / 100 * m_growth);
    TrimFreeRegions(m_nursery + (usize(8) << RegionShift));
    VM::ResetWritten(m_base, usize(m_highWater) << RegionShift, m_watched);
    if (m_verify)
        Verify("full");
    if (m_trace || m_vm.Tracing())
        std::fprintf(stderr, "[rift] full gc #%u: old %.1f -> %.1f MB, committed %.1f MB, %.2f ms\n", m_collections,
                     double(before) / (1 << 20), double(m_oldUsed) / (1 << 20), double(m_committed) / (1 << 20),
                     Millis(start));
    m_collecting = false;
}

// RIFT_GC_VERIFY: after each collection every reference in roots and old objects must name an object start, and
// the nursery must be empty.
void Heap::Verify(const char* when) {
    usize bad = 0;
    auto check = [&](Object* o, const char* from, const void* holder) {
        if (!o)
            return;
        if (!IsObject(o) || IsYoung(o) || (o->flags & (ForwardedBit | PinnedBit)) || !o->klass) {
            if (++bad <= 10)
                std::fprintf(stderr, "[rift] verify %s: bad ref %p kind %d start %d young %d flags %u from %s %p (%s)\n", when, static_cast<void*>(o),
                             IndexOf(o) < m_highWater ? int(m_regions[IndexOf(o)].kind) : -1, IndexOf(o) < m_highWater && IsStart(reinterpret_cast<u8*>(o)), IsYoung(o), IndexOf(o) < m_highWater ? o->flags : 0,
                             from, holder, holder && IsObject(holder) ? reinterpret_cast<const Object*>(holder)->klass->Name().data() : "");
        }
    };
    m_vm.ForEachRoot([&](Object*& o) {
        static char where[256];
        std::snprintf(where, sizeof(where), "root");
        if (VmThread* t = CurrentThread; t && o && !IsObject(o)) {
            auto* p = reinterpret_cast<u64*>(&o);
            if (!t->roots.empty() && &o >= t->roots.data() && &o < t->roots.data() + t->roots.size())
                std::snprintf(where, sizeof(where), "thread root %zu of %zu", usize(&o - t->roots.data()), t->roots.size());
            for (Frame* fr = t->top; fr; fr = fr->parent)
                if (p >= fr->slots && p < fr->slots + fr->code->slotCount) {
                    std::snprintf(where, sizeof(where), "%s slot %zu pc %u",
                                  fr->code->method ? m_vm.Sym().Str(fr->code->method->name).data() : "?",
                                  usize(p - fr->slots), fr->pc);
                    break;
                }
        }
        const char* what = where;
        check(o, what, &o);
    });
    for (u32 i = 0; i < m_highWater; ++i) {
        Region& r = m_regions[i];
        if (r.kind == Kind::Large) {
            auto* o = reinterpret_cast<Object*>(r.base);
            ForEachSlot(o, nullptr, HighestAddress, [&](Object*& s) { check(s, "large", o); });
        }
        if (r.kind != Kind::Old)
            continue;
        for (usize w = 0; w < WordsPerRegion; ++w)
            for (u64 bits = r.starts[w]; bits; bits &= bits - 1) {
                auto* o = reinterpret_cast<Object*>(r.base + ((w * 64 + usize(std::countr_zero(bits))) << 3));
                if (!o->klass)
                    continue;
                ForEachSlot(o, nullptr, HighestAddress, [&](Object*& s) { check(s, "object", o); });
            }
    }
    if (bad)
        std::fprintf(stderr, "[rift] verify %s: %zu bad references (heap %p, %u regions)\n", when, bad,
                     static_cast<void*>(m_base), m_highWater);
}

} // namespace Rift::Runtime
