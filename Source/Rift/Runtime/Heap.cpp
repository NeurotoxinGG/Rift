#include "Rift/Runtime/Heap.h"

#include "Rift/Runtime/VirtualMemory.h"
#include "Rift/Runtime/Interpreter.h"
#include "Rift/Runtime/Vm.h"

#include <algorithm>
#include <csetjmp>
#include <emmintrin.h>
#include <mutex>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <string>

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
constexpr usize MinHole = 256;
const u8* const HighestAddress = reinterpret_cast<const u8*>(~uintptr_t(0));

u8* AlignUp(u8* p) { return reinterpret_cast<u8*>((uintptr_t(p) + Heap::TlabAlign - 1) & ~uintptr_t(Heap::TlabAlign - 1)); }
u8* AlignDown(u8* p) { return reinterpret_cast<u8*>(uintptr_t(p) & ~uintptr_t(Heap::TlabAlign - 1)); }

usize EnvSize(const char* name, usize fallback) {
    const char* v = std::getenv(name);
    return v ? std::strtoull(v, nullptr, 10) : fallback;
}

double Millis(std::chrono::steady_clock::time_point since) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - since).count();
}

} // namespace

// Callers' pointers are on the stack or in callee-saved registers, which setjmp saves: far cheaper than a full
// context, and this runs at every VM lock transition.
extern "C" u64 RiftCaptureRegisters(u64* regs);

void CaptureThreadState(VmThread& t) {
    // Registers this function and its callers saved on the stack lie above the stack pointer it records.
    t.savedRsp = RiftCaptureRegisters(t.savedRegs);
}

void CaptureCurrentThread() {
    if (VmThread* t = CurrentThread)
        CaptureThreadState(*t);
}

void InitThreadStack(VmThread& t) {
    ULONG_PTR low, high;
    GetCurrentThreadStackLimits(&low, &high);
    t.stackHigh = high;
    t.osId = GetCurrentThreadId();
    // Java code may use up to 64 MiB, and the rest of the reservation is left for throwing StackOverflowError.
    t.stackLimit = std::max<u64>(low + std::min<u64>((high - low) / 4, u64(1) << 20), high - (u64(64) << 20));
}

Heap::Heap(Vm& vm) : m_vm(vm) {
    m_limit = std::max<usize>(EnvSize("RIFT_HEAP_MB", 3072), 64) << 20;
    m_nursery = std::max<usize>(EnvSize("RIFT_NURSERY_MB", 32), 1) << 20;
    // Memory comes first: a bigger nursery only spaces collections out, and past 64 MB that saves little time.
    m_maxNursery = std::getenv("RIFT_NURSERY_MB") ? m_nursery : std::min(usize(64) << 20, m_limit / 8);
    if (std::getenv("RIFT_GC_MIN_KB"))
        m_nursery = m_maxNursery = std::max<usize>(EnvSize("RIFT_GC_MIN_KB", 0), 64) << 10;
    m_minNursery = m_nursery;
    m_growth = u32(std::max<usize>(EnvSize("RIFT_GC_GROWTH", 150), 110));
    m_stress = std::getenv("RIFT_GC_STRESS") != nullptr;
    m_trace = std::getenv("RIFT_GC_TRACE") != nullptr;
    m_verify = std::getenv("RIFT_GC_VERIFY") != nullptr;
    m_oldTrigger = m_stress ? m_nursery * 4 : MinOldTrigger;
    m_maxTenureAge = m_tenureAge = u32(std::clamp<usize>(EnvSize("RIFT_GC_TENURE", 3), 1, 15));
    u32 cores = std::max(1u, std::thread::hardware_concurrency());
    m_workers = std::make_unique<GcWorkers>(u32(std::clamp<usize>(EnvSize("RIFT_GC_THREADS", std::min(8u, (cores + 1) / 2)), 1, 64)));
    m_survivorLimit = m_nursery / 2;
    m_nextCollection = m_nursery;
    m_tlabSize = std::clamp(m_nursery / 16, usize(4) << 10, usize(128) << 10) & ~(TlabAlign - 1);

    m_reserved = ((m_limit * 2 + (usize(256) << 20)) + RegionSize - 1) & ~(RegionSize - 1);
    m_bump.base = VM::Reserve(m_reserved, true, m_watched);
    bool unused;
    m_bump.starts = reinterpret_cast<u64*>(VM::Reserve(m_reserved / 64, false, unused));
    if (!m_bump.base || !m_bump.starts) {
        std::fprintf(stderr, "rift: cannot reserve %zu MB for the heap\n", m_reserved >> 20);
        std::exit(1);
    }
    if (m_trace)
        std::fprintf(stderr, "[rift] heap reserved %zu MB at %p, start bits at %p\n", m_reserved >> 20,
                     static_cast<void*>(m_bump.base), static_cast<void*>(m_bump.starts));
    m_regions.resize(m_reserved >> RegionShift);
    for (usize i = 0; i < m_regions.size(); ++i) {
        m_regions[i].base = m_bump.base + (i << RegionShift);
        m_regions[i].starts = m_bump.starts + i * WordsPerRegion;
    }
}

Heap::~Heap() {
    VM::Release(m_bump.base);
    VM::Release(reinterpret_cast<u8*>(m_bump.starts));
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
    r.permanent = false;
    if (&r == m_permRegion)
        m_permRegion = nullptr;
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
    u64 word = m_bump.starts[w] & ((bit & 63) == 63 ? ~u64(0) : (u64(2) << (bit & 63)) - 1);
    while (true) {
        if (word) {
            usize b = w * 64 + 63 - usize(std::countl_zero(word));
            return b < low ? nullptr : m_bump.base + (b << 3);
        }
        if (w * 64 <= low)
            return nullptr;
        word = m_bump.starts[--w];
    }
}

Object* Heap::ObjectContaining(const void* p, bool youngOnly) const {
    u32 i = IndexOf(p);
    if (i >= m_highWater)
        return nullptr;
    Kind kind = m_regions[i].kind;
    if (kind == Kind::Free)
        return nullptr;
    if (kind == Kind::LargeTail || kind == Kind::Large || kind == Kind::YoungLarge) {
        while (m_regions[i].kind == Kind::LargeTail)
            --i;
        if (youngOnly && m_regions[i].kind != Kind::YoungLarge)
            return nullptr;
        auto* o = reinterpret_cast<Object*>(m_regions[i].base);
        return o->klass ? o : nullptr;
    }
    if (youngOnly && kind != Kind::Young)
        return nullptr;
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

// Eden is the holes left in nursery regions by tenured objects, then fresh regions.
bool Heap::RefillYoung(usize bytes) {
    SyncUsed();
    for (; m_holedCursor < m_holed.size(); ++m_holedCursor) {
        Region& r = m_regions[m_holed[m_holedCursor]];
        while (r.kind == Kind::Young && r.nextFree < r.free.size()) {
            Range g = r.free[r.nextFree++];
            g.begin = AlignUp(g.begin);
            g.end = AlignDown(g.end);
            if (g.end > g.begin && usize(g.end - g.begin) >= bytes) {
                m_current = &r;
                m_bump.top = m_zeroed = m_accounted = g.begin;
                m_youngLimit = g.end;
                CapEnd();
                return true;
            }
        }
    }
    Region* r = TakeRegion(Kind::Young);
    if (!r)
        return false;
    m_young.push_back(u32(r - m_regions.data()));
    m_current = r;
    m_bump.top = m_accounted = r->base;
    m_youngLimit = r->base + RegionSize;
    m_zeroed = r->zeroed ? m_youngLimit : m_bump.top;
    r->zeroed = false;
    CapEnd();
    return true;
}

// An old slot now names a survivor: its page is scanned again at the next scavenge.
void Heap::Remember(Object** slot) { RememberIn(m_rememberedNext, slot); }

void Heap::RememberIn(std::vector<u8*>& out, Object** slot) {
    u32 i = IndexOf(slot);
    if (i >= m_highWater)
        return;
    Kind k = m_regions[i].kind;
    if (k == Kind::Old || k == Kind::Large || k == Kind::LargeTail || k == Kind::YoungLarge)
        out.push_back(reinterpret_cast<u8*>(reinterpret_cast<uintptr_t>(slot) & ~uintptr_t(VM::PageSize - 1)));
}

// Copy buffers of scavenge workers are carved from the shared survivor and old space under the GC lock.
constexpr usize LabSize = usize(32) << 10;

u8* Heap::SurvivorLab(ScavengeWorker& w, usize bytes) {
    if (usize(w.survEnd - w.survTop) < bytes) {
        std::lock_guard lock(m_gcMutex);
        usize chunk = std::max(bytes, LabSize);
        if (m_survivorCarved + chunk > m_survivorLimit)
            return nullptr;
        if (usize(m_survEnd - m_survTop) < chunk) {
            if (usize(m_survEnd - m_survTop) >= bytes) {
                chunk = usize(m_survEnd - m_survTop);
            } else {
                Region* r = TakeRegion(Kind::Survivor);
                if (!r)
                    return nullptr;
                r->zeroed = false;
                m_survivorRegions.push_back(u32(r - m_regions.data()));
                m_survTop = r->base;
                m_survEnd = r->base + RegionSize;
            }
        }
        w.survTop = m_survTop;
        m_survTop += chunk;
        w.survEnd = m_survTop;
        m_survivorCarved += chunk;
    }
    u8* p = w.survTop;
    w.survTop += bytes;
    return p;
}

u8* Heap::PromotionLab(ScavengeWorker& w, usize bytes) {
    if (usize(w.oldEnd - w.oldTop) < bytes) {
        std::lock_guard lock(m_gcMutex);
        if (usize(m_oldEnd - m_oldTop) < bytes && !RefillOld(bytes))
            return nullptr;
        usize chunk = std::min(std::max(bytes, LabSize), usize(m_oldEnd - m_oldTop));
        w.oldTop = m_oldTop;
        m_oldTop += chunk;
        w.oldEnd = m_oldTop;
    }
    u8* p = w.oldTop;
    w.oldTop += bytes;
    return p;
}

void Heap::ExtendYoung(usize bytes) {
    u8* end = std::min(m_youngLimit, std::max(m_bump.top + bytes, m_zeroed + ZeroChunk));
    std::memset(m_zeroed, 0, usize(end - m_zeroed));
    m_zeroed = end;
    CapEnd();
}

void* Heap::Allocate(usize bytes) {
    bytes = (bytes + 7) & ~usize(7);
    if (m_permanentDepth && bytes < LargeObjectSize) {
        SyncUsed();
        return AllocatePermanent(bytes);
    }
    VmThread* t = CurrentThread;
    if (!t || bytes > m_tlabSize / 4) {
        if (t)
            t->allocated.fetch_add(bytes, std::memory_order_relaxed);
        return AllocateShared(bytes);
    }
    Tlab& l = t->tlab;
    if (usize(l.end - l.top) < bytes) {
        u8* chunk = static_cast<u8*>(AllocateShared(m_tlabSize, true));
        if (!chunk)
            return nullptr;
        t->allocated.fetch_add(m_tlabSize, std::memory_order_relaxed);
        ClearStart(chunk);
        l.top = chunk;
        l.end = chunk + m_tlabSize;
        l.base = m_bump.base;
        l.starts = m_bump.starts;
    }
    u8* p = l.top;
    l.top += bytes;
    SetStart(p);
    return p;
}

bool Heap::RefillTlab(VmThread& t) {
    u8* chunk;
    u8* dirty;
    usize size;
    {
        VmScope scope(t);
        size = m_tlabSize;
        chunk = static_cast<u8*>(AllocateShared(size, true, &dirty));
        if (!chunk)
            return false;
        ClearStart(chunk);
    }
    // Still in Java: no collection can recycle the buffer before it is zeroed.
    // Plain stores keep the buffer in cache for the objects about to fill it; a large memset may bypass the cache.
    auto* end = reinterpret_cast<__m128i*>(chunk + size);
    for (auto* p = reinterpret_cast<__m128i*>(uintptr_t(dirty) & ~uintptr_t(63)); p < end; p += 4) {
        _mm_store_si128(p, _mm_setzero_si128());
        _mm_store_si128(p + 1, _mm_setzero_si128());
        _mm_store_si128(p + 2, _mm_setzero_si128());
        _mm_store_si128(p + 3, _mm_setzero_si128());
    }
    t.allocated.fetch_add(size, std::memory_order_relaxed);
    t.tlab.top = chunk;
    t.tlab.end = chunk + size;
    t.tlab.base = m_bump.base;
    t.tlab.starts = m_bump.starts;
    return true;
}

void* Heap::AllocateLocal(VmThread& t, usize bytes) {
    bytes = (bytes + 7) & ~usize(7);
    if (bytes > m_tlabSize / 4 || std::atomic_ref(m_permanentDepth).load(std::memory_order_relaxed))
        return nullptr;
    Tlab& l = t.tlab;
    if (usize(l.end - l.top) < bytes && !RefillTlab(t))
        return nullptr;
    u8* p = l.top;
    l.top += bytes;
    SetStart(p);
    return p;
}

void Heap::RetireTlabs() {
    m_vm.ForEachThread([](VmThread& t) { t.tlab.top = t.tlab.end = nullptr; });
}

// Nursery space shared by all threads: buffers, and objects too big for one. Allocations take whole multiples of
// TlabAlign.
void* Heap::AllocateShared(usize bytes, bool buffer, u8** dirty) {
    bytes = (bytes + TlabAlign - 1) & ~(TlabAlign - 1);
    SyncUsed();
    if (bytes >= LargeObjectSize) {
        // Large objects count against the nursery, so the scavenge that follows frees those that died young.
        if (m_used + bytes >= m_nextCollection && !m_collecting)
            CollectYoung();
        return AllocateLarge(bytes, true);
    }
    if (m_oldUsed + bytes >= m_oldTrigger && !m_collecting)
        CollectFull();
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
    if (usize(m_zeroed - m_bump.top) < bytes) {
        usize left = m_current ? usize(m_youngLimit - m_bump.top) : 0;
        if (left >= bytes) {
            if (!dirty)
                ExtendYoung(bytes);
        } else if (!buffer && bytes > MediumObject && left >= MediumObject) {
            return AllocateOld(bytes, true);
        } else if (!RefillYoung(bytes)) {
            return nullptr;
        }
        if (usize(m_zeroed - m_bump.top) < bytes && !dirty)
            ExtendYoung(bytes);
    }
    u8* p = m_bump.top;
    m_bump.top += bytes;
    if (dirty) {
        // The caller zeroes from *dirty on, outside the lock.
        *dirty = std::min(m_zeroed, m_bump.top);
        m_zeroed = std::max(m_zeroed, m_bump.top);
    }
    SetStart(p);
    SyncUsed();
    CapEnd();
    return p;
}

void* Heap::AllocateTenured(usize bytes) {
    bytes = (bytes + 7) & ~usize(7);
    if (bytes >= LargeObjectSize)
        return AllocateLarge(bytes, false);
    if (Used() + bytes > m_limit && !m_collecting)
        CollectFull();
    return AllocateOld(bytes, true);
}

void* Heap::AllocatePermanent(usize bytes) {
    if (usize(m_permEnd - m_permTop) < bytes || !m_permRegion || m_permRegion->kind != Kind::Old) {
        Region* r = TakeRegion(Kind::Old);
        if (!r)
            return nullptr;
        r->permanent = true;
        r->zeroed = false;
        m_old.push_back(u32(r - m_regions.data()));
        m_permRegion = r;
        m_permTop = r->base;
        m_permEnd = r->base + RegionSize;
    }
    u8* p = m_permTop;
    m_permTop += bytes;
    std::memset(p, 0, bytes);
    SetStart(p);
    m_oldUsed += bytes;
    return p;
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

void* Heap::AllocateLarge(usize bytes, bool young) {
    young = young && !m_collecting;
    if (!m_collecting && Used() + bytes > m_limit)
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
        r.kind = i != first ? Kind::LargeTail : young ? Kind::YoungLarge : Kind::Large;
        r.span = i == first ? span : 0;
    }
    u8* p = m_regions[first].base;
    SetStart(p);
    if (young) {
        m_youngLarge.push_back(first);
        m_used += usize(span) << RegionShift;
        CapEnd();
    } else {
        m_oldUsed += usize(span) << RegionShift;
    }
    return p;
}

void Heap::PinForever(Object* o) {
    std::atomic_ref<u32>(o->flags).fetch_or(PermanentBit);
    if (IsYoung(o) && !(o->flags & TenuredBit))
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
    const u8* low = m_bump.base;
    const u8* high = m_bump.base + (usize(m_highWater) << RegionShift);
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
        scan(reinterpret_cast<const u8*>(t.savedRegs), reinterpret_cast<const u8*>(std::end(t.savedRegs)));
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

template <typename F, typename D>
void Heap::ForEachStrongSlot(Object* o, const u8* lo, const u8* hi, F&& f, D&& discover) {
    RClass* k = o->klass;
    if (k->refKind != RefKind::Weak && k->refKind != RefKind::Phantom) {
        ForEachSlot(o, lo, hi, f);
        return;
    }
    u8* referent = reinterpret_cast<u8*>(o) + m_vm.ReferentOffset();
    ForEachSlot(o, lo, hi, [&](Object*& s) {
        if (reinterpret_cast<u8*>(&s) == referent) {
            if (s)
                discover(o);
        } else {
            f(s);
        }
    });
}

// Links a reference whose referent died onto the pending list.
void Heap::EnqueueReference(Object* ref) {
    Object*& discovered = ref->At<Object*>(m_vm.DiscoveredOffset());
    Object*& head = m_vm.PendingReferences();
    discovered = head;
    if (head && m_regions[IndexOf(head)].kind == Kind::Survivor)
        Remember(&discovered);
    head = ref;
}

void Heap::PinYoung(Object* o) {
    if (o->flags & (PinnedBit | TenuredBit))
        return;
    o->flags |= PinnedBit;
    m_pinnedNow.push_back(o);
    m_regions[IndexOf(o)].pinned = true;
}

// Copies a young object once, whichever worker gets there first: workers claim it by swapping its klass word for
// the tagged address of their copy, then publish the forwarding bit and the plain address. The start bit of a copy
// is set only once the copy is whole, so a worker scanning the same old page never sees half an object.
void Heap::Evacuate(Object*& slot, ScavengeWorker& w) {
    Object* o = slot;
    if (!IsYoung(o))
        return;
    std::atomic_ref<uintptr_t> klass(*reinterpret_cast<uintptr_t*>(&o->klass));
    std::atomic_ref<u32> flags(o->flags);
    Object* n;
    while (true) {
        uintptr_t k = klass.load(std::memory_order_acquire);
        u32 f = flags.load(std::memory_order_acquire);
        if (k & 1) {
            n = reinterpret_cast<Object*>(k & ~uintptr_t(1));
            break;
        }
        if (f & ForwardedBit) {
            n = reinterpret_cast<Object*>(klass.load(std::memory_order_acquire) & ~uintptr_t(1));
            break;
        }
        if (f & (PinnedBit | TenuredBit))
            return;
        Region& r = m_regions[IndexOf(o)];
        if (r.kind == Kind::YoungLarge) {
            // Kept in place: marked like a pinned object and scanned once.
            if (flags.compare_exchange_strong(f, f | PinnedBit)) {
                r.pinned = true;
                w.pinned.push_back(o);
                PushSlots(o, w);
                return;
            }
            continue;
        }
        auto* c = reinterpret_cast<RClass*>(k);
        usize size = c->isArray
                         ? (ArrayHeaderSize + (usize(static_cast<Array*>(o)->length) << c->elemShift) + 7) & ~usize(7)
                         : c->instanceSize;
        u32 age = (f & AgeMask) >> AgeShift;
        bool survivor = !m_promoteAll && age + 1 < m_tenureAge;
        u8* p = survivor ? SurvivorLab(w, size) : nullptr;
        survivor = p != nullptr;
        if (!p && !(p = PromotionLab(w, size))) {
            std::fprintf(stderr, "rift: out of memory while promoting %zu bytes\n", size);
            std::abort();
        }
        std::memcpy(p, o, size);
        n = reinterpret_cast<Object*>(p);
        n->klass = c;
        n->flags = (f & ~(AgeMask | ForwardedBit)) | (survivor ? (age + 1) << AgeShift : 0);
        uintptr_t expected = k;
        if (!klass.compare_exchange_strong(expected, reinterpret_cast<uintptr_t>(n) | 1, std::memory_order_acq_rel)) {
            // Another worker copied it first: the space was the last taken from this worker's buffer.
            (survivor ? w.survTop : w.oldTop) -= size;
            continue;
        }
        // Only the worker whose claim succeeded writes the flags from here on.
        flags.store(f | ForwardedBit, std::memory_order_release);
        klass.store(reinterpret_cast<uintptr_t>(n), std::memory_order_release);
        if (w.alone)
            m_bump.starts[Bit(p) >> 6] |= u64(1) << (Bit(p) & 63);
        else
            std::atomic_ref<u64>(m_bump.starts[Bit(p) >> 6]).fetch_or(u64(1) << (Bit(p) & 63), std::memory_order_release);
        (survivor ? w.survived : w.promoted) += size;
        slot = n;
        if (survivor)
            RememberIn(w.remembered, &slot);
        PushSlots(n, w);
        return;
    }
    slot = n;
    if (m_regions[IndexOf(n)].kind == Kind::Survivor)
        RememberIn(w.remembered, &slot);
}

// The first field is taken first, so an object's first child is copied right after it.
void Heap::PushSlots(Object* o, ScavengeWorker& w) {
    usize before = w.stack.size();
    ForEachStrongSlot(
        o, nullptr, HighestAddress,
        [&](Object*& s) {
            if (IsYoung(s))
                w.stack.push_back(&s);
        },
        [&](Object* ref) { w.discovered.push_back(ref); });
    std::reverse(w.stack.begin() + before, w.stack.end());
}

void Heap::ScanWrittenPage(u8* page, ScavengeWorker& w) {
    u32 i = IndexOf(page);
    if (i >= m_highWater)
        return;
    const u8* lo = page;
    const u8* hi = page + VM::PageSize;
    auto visit = [&](Object*& s) {
        if (IsYoung(s))
            w.stack.push_back(&s);
    };
    auto discover = [&](Object* ref) { w.discovered.push_back(ref); };
    if (m_regions[i].kind == Kind::LargeTail)
        while (m_regions[i].kind == Kind::LargeTail)
            --i;
    Region& r = m_regions[i];
    if (r.kind == Kind::Large) {
        auto* o = reinterpret_cast<Object*>(r.base);
        if (o->klass)
            ForEachStrongSlot(o, lo, hi, visit, discover);
        return;
    }
    if (r.kind != Kind::Old)
        return;
    if (lo > r.base)
        if (u8* s = StartBefore(r, lo - 8)) {
            auto* o = reinterpret_cast<Object*>(s);
            if (o->klass && s + SizeOf(o) > lo)
                ForEachStrongSlot(o, lo, hi, visit, discover);
        }
    for (usize w = Bit(lo) >> 6, end = Bit(hi) >> 6; w < end; ++w)
        for (u64 bits = m_bump.starts[w]; bits; bits &= bits - 1) {
            auto* o = reinterpret_cast<Object*>(m_bump.base + ((w * 64 + usize(std::countr_zero(bits))) << 3));
            if (o->klass)
                ForEachStrongSlot(o, lo, hi, visit, discover);
        }
}

// Keeps what stays in a nursery region, tenured objects and those pinned now (or, after marking, the live tenured
// ones), and makes the space between them holes for new objects. Returns the bytes kept; an empty region is freed.
usize Heap::RetireNurseryRegion(Region& r, bool afterMark) {
    r.free.clear();
    r.nextFree = 0;
    r.pinned = false;
    u8* cursor = r.base;
    usize kept = 0;
    for (usize w = 0; w < WordsPerRegion; ++w)
        for (u64 bits = r.starts[w]; bits; bits &= bits - 1) {
            u32 b = u32(std::countr_zero(bits));
            u8* p = r.base + ((w * 64 + b) << 3);
            auto* o = reinterpret_cast<Object*>(p);
            u32 f = o->flags;
            bool keep = afterMark ? (f & MarkBit) && (f & TenuredBit)
                                  : (f & (PinnedBit | TenuredBit)) && !(f & ForwardedBit);
            if (!keep) {
                r.starts[w] &= ~(u64(1) << b);
                continue;
            }
            usize size = SizeOf(o);
            if (afterMark) {
                o->flags &= ~MarkBit;
                m_tenuredYoung.push_back(o);
            } else if (!(f & TenuredBit)) {
                o->flags |= TenuredBit;
                m_tenuredYoung.push_back(o);
                m_oldUsed += size;
            }
            if (usize(p - cursor) >= MinHole)
                r.free.push_back({cursor, p});
            kept += size;
            cursor = p + size;
        }
    if (!kept) {
        FreeRegion(r);
        return 0;
    }
    if (usize(r.base + RegionSize - cursor) >= MinHole)
        r.free.push_back({cursor, r.base + RegionSize});
    if (!r.free.empty())
        m_holed.push_back(u32(&r - m_regions.data()));
    return kept;
}

// Rebuilds a nursery region around the objects that stay in it, sorted by address: they count as old from now on,
// and the space between them becomes holes for new objects.
usize Heap::RetireKept(Region& r, std::span<Object*> kept) {
    std::memset(r.starts, 0, BitmapBytesPerRegion);
    r.free.clear();
    r.nextFree = 0;
    r.pinned = false;
    u8* cursor = r.base;
    usize bytes = 0;
    for (Object* o : kept) {
        auto* p = reinterpret_cast<u8*>(o);
        usize size = SizeOf(o);
        if (!(o->flags & TenuredBit)) {
            o->flags |= TenuredBit;
            m_oldUsed += size;
        }
        m_tenuredYoung.push_back(o);
        SetStart(p);
        if (usize(p - cursor) >= MinHole)
            r.free.push_back({cursor, p});
        bytes += size;
        cursor = p + size;
    }
    if (usize(r.base + RegionSize - cursor) >= MinHole)
        r.free.push_back({cursor, r.base + RegionSize});
    if (!r.free.empty())
        m_holed.push_back(u32(&r - m_regions.data()));
    return bytes;
}

void Heap::Scavenge(bool promoteAll) {
    auto start = std::chrono::steady_clock::now();
    ++m_youngCollections;
    m_promoted = m_survived = 0;
    m_promoteAll = promoteAll;
    SyncUsed();
    usize nursery = m_used;
    std::string phases;
    auto phaseStart = std::chrono::steady_clock::now();
    auto phase = [&](const char* name) {
        if (!m_trace)
            return;
        auto now = std::chrono::steady_clock::now();
        phases += std::format(" {}={:.2f}", name, std::chrono::duration<double, std::milli>(now - phaseStart).count());
        phaseStart = now;
    };
    m_survivorCarved = 0;
    std::vector<u32> from = std::move(m_young);
    m_young.clear();
    m_holed.clear();
    m_holedCursor = 0;
    m_current = nullptr;
    m_bump.top = m_bump.end = m_zeroed = m_accounted = m_youngLimit = nullptr;
    RetireTlabs();
    m_survTop = m_survEnd = nullptr;
    m_survivorRegions.clear();

    phase("pins");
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

    phase("roots");
    m_pages.swap(m_remembered);
    m_remembered.clear();
    m_rememberedNext.clear();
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
    std::sort(m_pages.begin(), m_pages.end());
    m_pages.erase(std::unique(m_pages.begin(), m_pages.end()), m_pages.end());
    usize pages = m_pages.size();

    phase("watch");
    std::vector<Object**> roots;
    usize rootCount = 0;
    m_vm.ForEachRoot([&](Object*& o) {
        ++rootCount;
        if (IsYoung(o))
            roots.push_back(&o);
    });
    phase("vmroots");
    if (m_trace)
        phases += std::format(" [{} roots, {} young]", rootCount, roots.size());
    ScavengeParallel(roots, nursery);
    phase("copy");
    bool enqueued = false;
    for (Object* ref : m_discovered) {
        Object*& s = ref->At<Object*>(m_vm.ReferentOffset());
        Object* o = s;
        if (!o || !IsYoung(o))
            continue;
        if (o->flags & ForwardedBit) {
            s = reinterpret_cast<Object*>(o->klass);
            if (m_regions[IndexOf(s)].kind == Kind::Survivor)
                Remember(&s);
        } else if (!(o->flags & (PinnedBit | TenuredBit))) {
            s = nullptr;
            EnqueueReference(ref);
            enqueued = true;
        }
    }
    m_discovered.clear();
    if (enqueued)
        m_vm.NotifyPendingReferences();
    m_vm.ProcessWeak([this](Object* o) -> Object* {
        if (!IsYoung(o))
            return o;
        if (o->flags & ForwardedBit)
            return reinterpret_cast<Object*>(o->klass);
        return (o->flags & (PinnedBit | TenuredBit)) ? o : nullptr;
    });

    phase("weak");
    usize pinned = m_pinnedNow.size();
    for (u32 i : m_youngLarge) {
        Region& r = m_regions[i];
        if (reinterpret_cast<Object*>(r.base)->flags & PinnedBit) {
            r.kind = Kind::Large;
            r.pinned = false;
            m_oldUsed += usize(r.span) << RegionShift;
        } else {
            for (u32 j = i, end = i + r.span; j < end; ++j)
                FreeRegion(m_regions[j]);
        }
    }
    m_youngLarge.clear();
    // Only pinned and tenured objects stay in nursery regions: regions holding none are freed, and the others are
    // rebuilt from those objects alone, without walking the dead ones.
    std::vector<Object*> kept(m_tenuredYoung.begin(), m_tenuredYoung.end());
    for (Object* o : m_pinnedNow)
        if (m_regions[IndexOf(o)].kind == Kind::Young)
            kept.push_back(o);
    std::sort(kept.begin(), kept.end());
    kept.erase(std::unique(kept.begin(), kept.end()), kept.end());
    m_tenuredYoung.clear();
    for (u32 i : from) {
        Region& r = m_regions[i];
        auto lo = std::lower_bound(kept.begin(), kept.end(), reinterpret_cast<Object*>(r.base));
        auto hi = std::lower_bound(lo, kept.end(), reinterpret_cast<Object*>(r.base + RegionSize));
        if (lo == hi)
            FreeRegion(r);
        else if (RetireKept(r, std::span<Object*>(&*lo, usize(hi - lo))))
            m_young.push_back(i);
    }
    for (Object* o : m_pinnedNow)
        o->flags &= ~PinnedBit;
    m_pinnedNow.clear();
    for (u32 i : m_survivorRegions) {
        m_regions[i].kind = Kind::Young;
        m_young.push_back(i);
    }
    if (!m_survivorRegions.empty() && usize(m_survEnd - m_survTop) >= MinHole) {
        Region& r = m_regions[m_survivorRegions.back()];
        r.free = {{m_survTop, m_survEnd}};
        m_holed.push_back(m_survivorRegions.back());
    }
    m_survTop = m_survEnd = nullptr;
    m_used = 0;
    phase("retire");
    m_nextCollection = m_nursery;
    if (!promoteAll)
        AdaptTenuring();
    std::sort(m_rememberedNext.begin(), m_rememberedNext.end());
    m_rememberedNext.erase(std::unique(m_rememberedNext.begin(), m_rememberedNext.end()), m_rememberedNext.end());
    m_remembered.swap(m_rememberedNext);
    if (m_verify)
        Verify("young");
    if (m_trace)
        std::fprintf(stderr,
                     "[rift] young gc #%u: %.1f MB nursery, %.1f MB survived, %.1f MB promoted, %zu pinned, %zu "
                     "pages, %zu remembered, old %.1f MB, committed %.1f MB, %.2f ms\n",
                     m_youngCollections, double(nursery) / (1 << 20), double(m_survived) / (1 << 20),
                     double(m_promoted) / (1 << 20), pinned, pages, m_remembered.size(),
                     double(m_oldUsed) / (1 << 20), double(m_committed) / (1 << 20), Millis(start));
    if (m_trace && std::getenv("RIFT_GC_TRACE")[0] == '2')
        std::fprintf(stderr, "[rift]   phases:%s\n", phases.c_str());
}

// Survivors are copied at every scavenge until they are old enough; when they fill the survivor space, objects are
// promoted sooner, and when little survives they get more time to die.
void Heap::AdaptTenuring() {
    if (m_survived > m_survivorLimit / 4 * 3 && m_tenureAge > 1)
        --m_tenureAge;
    else if (m_survived < m_survivorLimit / 8 && m_tenureAge < m_maxTenureAge)
        ++m_tenureAge;
}

void Heap::CollectYoung() {
    if (m_collecting)
        return;
    m_vm.StopTheWorld();
    m_collecting = true;
    m_peakUsed = std::max(m_peakUsed, Used());
    ++m_collections;
    m_lastCollection = std::chrono::steady_clock::now().time_since_epoch().count();
    auto start = std::chrono::steady_clock::now();
    Scavenge(false);
    AdaptNursery(Millis(start));
    m_youngNanos += i64((std::chrono::steady_clock::now().time_since_epoch().count() - m_lastCollection));
    m_lastCollection = std::chrono::steady_clock::now().time_since_epoch().count();
    m_collecting = false;
    if (m_oldUsed >= m_oldTrigger || (m_stress && m_youngCollections % 4 == 0))
        CollectFull();
    m_vm.ResumeTheWorld();
}

void Heap::AdaptNursery(double pauseMs) {
    auto now = std::chrono::steady_clock::now();
    double elapsed = std::chrono::duration<double, std::milli>(now - m_lastScavengeEnd).count();
    m_lastScavengeEnd = now;
    if (m_stress)
        return;
    double share = pauseMs / std::max(elapsed, 0.001);
    if (share > 0.05 && m_nursery < m_maxNursery) {
        m_nursery = std::min(m_nursery * 2, m_maxNursery);
        m_cheapScavenges = 0;
    } else if (share < 0.01 && m_nursery > m_minNursery) {
        if (++m_cheapScavenges >= 4) {
            m_nursery = std::max(m_nursery / 2, m_minNursery);
            m_cheapScavenges = 0;
        }
    } else {
        m_cheapScavenges = 0;
    }
    m_survivorLimit = m_nursery / 2;
    m_nextCollection = m_nursery;
    m_tlabSize = std::clamp(m_nursery / 16, usize(4) << 10, usize(128) << 10) & ~(TlabAlign - 1);
}

void Heap::Collect() { CollectFull(); }

namespace {

bool TryMark(Object* o) {
    std::atomic_ref<u32> flags(o->flags);
    return !(flags.load(std::memory_order_relaxed) & MarkBit) && !(flags.fetch_or(MarkBit) & MarkBit);
}

// Shared work for parallel marking: packets of grey objects, and the number of workers waiting for one.
template <class T>
struct WorkPool {
    std::mutex mutex;
    std::vector<std::vector<T>> packets;
    u32 idle = 0;
    u32 workers;
    // Whether a packet would be taken soon: the pool is empty or a worker waits. Read without the lock, so busy
    // workers lock only when sharing helps.
    std::atomic<bool> hungry{true};
    void Update() { hungry.store(packets.empty() || idle, std::memory_order_relaxed); }
};

} // namespace

// Copies everything young reachable from the roots, the written old pages and the objects kept in place. Workers
// take roots and pages in chunks, then trace from their own copies, sharing packets of grey objects with idle ones.
void Heap::ScavengeParallel(const std::vector<Object**>& roots, usize nursery) {
    constexpr usize PacketSize = 256;
    std::vector<Object*> kept(m_pinnedNow.begin(), m_pinnedNow.end());
    kept.insert(kept.end(), m_tenuredYoung.begin(), m_tenuredYoung.end());
    // Small nurseries are not worth waking the workers for.
    u32 count = nursery >= (usize(4) << 20) ? m_workers->Count() : 1;
    std::vector<ScavengeWorker> workers(count);
    for (ScavengeWorker& w : workers)
        w.alone = count == 1;
    std::atomic<usize> rootCursor{0}, pageCursor{0}, keptCursor{0};
    WorkPool<Object**> pool;
    pool.workers = count;
    auto work = [&](u32 id) {
        ScavengeWorker& w = workers[id];
        auto visit = [&](Object*& s) {
            if (IsYoung(s))
                w.stack.push_back(&s);
        };
        auto discover = [&](Object* ref) { w.discovered.push_back(ref); };
        auto drain = [&] {
            while (!w.stack.empty()) {
                Object** s = w.stack.back();
                w.stack.pop_back();
                Evacuate(*s, w);
                if (count > 1 && w.stack.size() >= 2 * PacketSize && pool.hungry.load(std::memory_order_relaxed)) {
                    std::lock_guard lock(pool.mutex);
                    if (pool.packets.empty() || pool.idle) {
                        pool.packets.emplace_back(w.stack.end() - PacketSize, w.stack.end());
                        w.stack.resize(w.stack.size() - PacketSize);
                        pool.Update();
                    }
                }
            }
        };
        for (usize i; (i = rootCursor.fetch_add(PacketSize)) < roots.size();) {
            for (usize j = i, end = std::min(roots.size(), i + PacketSize); j < end; ++j)
                visit(*roots[j]);
            drain();
        }
        for (usize i; (i = pageCursor.fetch_add(8)) < m_pages.size();) {
            for (usize j = i, end = std::min(m_pages.size(), i + 8); j < end; ++j)
                ScanWrittenPage(m_pages[j], w);
            drain();
        }
        for (usize i; (i = keptCursor.fetch_add(PacketSize)) < kept.size();) {
            for (usize j = i, end = std::min(kept.size(), i + PacketSize); j < end; ++j)
                ForEachStrongSlot(kept[j], nullptr, HighestAddress, visit, discover);
            drain();
        }
        if (count == 1)
            return;
        while (true) {
            drain();
            std::unique_lock lock(pool.mutex);
            if (!pool.packets.empty()) {
                w.stack = std::move(pool.packets.back());
                pool.packets.pop_back();
                pool.Update();
                continue;
            }
            ++pool.idle;
            pool.Update();
            while (true) {
                if (!pool.packets.empty()) {
                    --pool.idle;
                    w.stack = std::move(pool.packets.back());
                    pool.packets.pop_back();
                    pool.Update();
                    break;
                }
                if (pool.idle == pool.workers)
                    return;
                lock.unlock();
                std::this_thread::yield();
                lock.lock();
            }
        }
    };
    if (count == 1)
        work(0);
    else
        m_workers->Run(work);
    for (ScavengeWorker& w : workers) {
        m_survived += w.survived;
        m_promoted += w.promoted;
        m_rememberedNext.insert(m_rememberedNext.end(), w.remembered.begin(), w.remembered.end());
        m_discovered.insert(m_discovered.end(), w.discovered.begin(), w.discovered.end());
        m_pinnedNow.insert(m_pinnedNow.end(), w.pinned.begin(), w.pinned.end());
    }
    m_oldUsed += m_promoted;
}

// Marks everything reachable from roots, which are already marked, on all GC workers.
void Heap::MarkParallel(std::vector<Object*>& roots) {
    constexpr usize PacketSize = 512;
    WorkPool<Object*> pool;
    pool.workers = m_workers->Count();
    for (usize i = 0; i < roots.size(); i += PacketSize)
        pool.packets.emplace_back(roots.begin() + i, roots.begin() + std::min(roots.size(), i + PacketSize));
    std::mutex discoveredMutex;
    m_workers->Run([&](u32) {
        std::vector<Object*> stack;
        std::vector<Object*> discovered;
        auto visit = [&](Object*& s) {
            if (s && TryMark(s))
                stack.push_back(s);
        };
        auto discover = [&](Object* ref) { discovered.push_back(ref); };
        struct Flush {
            std::vector<Object*>& from;
            std::vector<Object*>& to;
            std::mutex& m;
            ~Flush() {
                std::lock_guard lock(m);
                to.insert(to.end(), from.begin(), from.end());
            }
        } flush{discovered, m_discovered, discoveredMutex};
        while (true) {
            while (!stack.empty()) {
                Object* o = stack.back();
                stack.pop_back();
                if (o->klass)
                    ForEachStrongSlot(o, nullptr, HighestAddress, visit, discover);
                if (stack.size() >= 2 * PacketSize) {
                    std::lock_guard lock(pool.mutex);
                    if (pool.packets.empty() || pool.idle) {
                        pool.packets.emplace_back(stack.end() - PacketSize, stack.end());
                        stack.resize(stack.size() - PacketSize);
                    }
                }
            }
            std::unique_lock lock(pool.mutex);
            if (!pool.packets.empty()) {
                stack = std::move(pool.packets.back());
                pool.packets.pop_back();
                continue;
            }
            ++pool.idle;
            while (true) {
                if (!pool.packets.empty()) {
                    --pool.idle;
                    stack = std::move(pool.packets.back());
                    pool.packets.pop_back();
                    break;
                }
                if (pool.idle == pool.workers)
                    return;
                lock.unlock();
                std::this_thread::yield();
                lock.lock();
            }
        }
    });
}

// Drops the unmarked objects of an old region and records its holes and live bytes; touches nothing shared.
void Heap::SweepRegion(Region& r) {
    r.free.clear();
    r.nextFree = 0;
    u8* cursor = r.base;
    usize live = 0;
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
            if (usize(p - cursor) >= MinHole)
                r.free.push_back({cursor, p});
            usize size = SizeOf(o);
            live += size;
            cursor = p + size;
        }
    if (live && usize(r.base + RegionSize - cursor) >= MinHole)
        r.free.push_back({cursor, r.base + RegionSize});
    r.live = live;
}

void Heap::Sweep() {
    usize live = 0;
    m_permRegion = nullptr;
    m_permTop = m_permEnd = nullptr;
    m_old.clear();
    m_tenuredYoung.clear();
    m_holed.clear();
    m_holedCursor = 0;
    std::vector<u32> young = std::move(m_young);
    m_young.clear();
    for (u32 i : young)
        if (usize kept = RetireNurseryRegion(m_regions[i], true)) {
            live += kept;
            m_young.push_back(i);
        }
    std::vector<u32> old;
    for (u32 i = 0; i < m_highWater; ++i)
        if (m_regions[i].kind == Kind::Old)
            old.push_back(i);
    std::atomic<usize> next = 0;
    m_workers->Run([&](u32) {
        for (usize k; (k = next.fetch_add(1)) < old.size();)
            SweepRegion(m_regions[old[k]]);
    });
    for (u32 i : old) {
        Region& r = m_regions[i];
        if (!r.live) {
            FreeRegion(r);
            continue;
        }
        live += r.live;
        m_old.push_back(i);
    }
    for (u32 i = 0; i < m_highWater; ++i) {
        Region& r = m_regions[i];
        if (r.kind != Kind::Large)
            continue;
        auto* o = reinterpret_cast<Object*>(r.base);
        if (o->flags & MarkBit) {
            o->flags &= ~MarkBit;
            live += usize(r.span) << RegionShift;
        } else {
            for (u32 j = i, end = i + r.span; j < end; ++j)
                FreeRegion(m_regions[j]);
        }
    }
    m_oldUsed = live;
}

void Heap::CollectFull() {
    if (m_collecting)
        return;
    m_vm.StopTheWorld();
    m_collecting = true;
    m_peakUsed = std::max(m_peakUsed, Used());
    ++m_collections;
    m_lastCollection = std::chrono::steady_clock::now().time_since_epoch().count();
    Scavenge(true);
    auto start = std::chrono::steady_clock::now();
    usize before = m_oldUsed;
    std::vector<Object*> roots;
    auto root = [&](Object* o) {
        if (o && TryMark(o))
            roots.push_back(o);
    };
    auto pinRegion = [&](Object* o) {
        if (o)
            m_regions[IndexOf(o)].pinned = true;
        root(o);
    };
    ScanThreads([&](const void* p) { pinRegion(ObjectContaining(p, false)); });
    for (auto& [o, n] : m_pins)
        pinRegion(o);
    m_vm.ForEachNativeHeld(pinRegion);
    m_vm.ForEachRoot([&](Object*& o) { root(o); });
    MarkParallel(roots);
    bool enqueued = false;
    for (Object* ref : m_discovered) {
        Object*& s = ref->At<Object*>(m_vm.ReferentOffset());
        if (s && !(s->flags & MarkBit)) {
            s = nullptr;
            EnqueueReference(ref);
            enqueued = true;
        }
    }
    m_discovered.clear();
    if (enqueued)
        m_vm.NotifyPendingReferences();
    m_vm.ProcessWeak([](Object* o) -> Object* { return (o->flags & MarkBit) ? o : nullptr; });
    Sweep();
    ResetOldAllocator();
    usize compacted = Compact();
    for (Region& r : m_regions)
        r.pinned = false;
    m_oldTrigger = std::max(m_stress ? m_nursery * 4 : MinOldTrigger, m_oldUsed / 100 * m_growth);
    // Keep free what the nursery still needs beyond the young regions it holds, and a little slack.
    usize young = 0;
    for (u32 i = 0; i < m_highWater; ++i)
        if (Kind k = m_regions[i].kind; k == Kind::Young || k == Kind::Survivor || k == Kind::YoungLarge)
            young += RegionSize;
    TrimFreeRegions((m_nursery > young ? m_nursery - young : 0) + (usize(8) << RegionShift));
    // Only old regions are watched; nursery pages stay marked written so rewriting them takes no write-watch fault.
    for (u32 i = 0; i < m_highWater; ++i)
        if (Kind k = m_regions[i].kind; k == Kind::Old || k == Kind::Large || k == Kind::LargeTail)
            VM::ResetWritten(m_regions[i].base, RegionSize, m_watched);
    if (m_verify)
        Verify("full");
    if (m_trace || m_vm.Tracing())
        std::fprintf(stderr,
                     "[rift] full gc #%u: old %.1f -> %.1f MB, %.1f MB compacted, committed %.1f MB, %u threads, "
                     "%.2f ms\n",
                     m_collections, double(before) / (1 << 20), double(m_oldUsed) / (1 << 20),
                     double(compacted) / (1 << 20), double(m_committed) / (1 << 20), m_workers->Count(),
                     Millis(start));
    m_fullNanos += i64((std::chrono::steady_clock::now().time_since_epoch().count() - m_lastCollection));
    ++m_fullCollections;
    m_lastCollection = std::chrono::steady_clock::now().time_since_epoch().count();
    m_collecting = false;
    m_vm.ResumeTheWorld();
}

template <typename F> void Heap::ForEachLiveObject(F&& f) {
    for (u32 i = 0; i < m_highWater; ++i) {
        Region& r = m_regions[i];
        if (r.kind == Kind::Large || r.kind == Kind::YoungLarge) {
            f(reinterpret_cast<Object*>(r.base));
            continue;
        }
        if (r.kind != Kind::Old && r.kind != Kind::Young)
            continue;
        for (usize w = 0; w < WordsPerRegion; ++w)
            for (u64 bits = r.starts[w]; bits; bits &= bits - 1)
                f(reinterpret_cast<Object*>(r.base + ((w * 64 + usize(std::countr_zero(bits))) << 3)));
    }
}

// Moves the live objects of sparse old regions into the rest of old space and frees those regions. Regions holding
// an object something outside the heap points to directly (stacks, native code, compiled code) stay. Returns the
// bytes moved.
usize Heap::Compact() {
    if (!m_stress && (m_old.size() < 8 || m_old.size() * RegionSize < m_oldUsed / 100 * 130))
        return 0;
    constexpr usize MaxMoved = usize(96) << 20;
    usize sparse = RegionSize / 100 * (m_stress ? 95 : 40);
    std::vector<u32> candidates;
    for (u32 i : m_old)
        if (!m_regions[i].pinned && !m_regions[i].permanent && m_regions[i].live < sparse)
            candidates.push_back(i);
    std::sort(candidates.begin(), candidates.end(),
              [&](u32 a, u32 b) { return m_regions[a].live < m_regions[b].live; });
    std::vector<u32> victims;
    usize moving = 0;
    for (u32 i : candidates) {
        Region& r = m_regions[i];
        if (moving + r.live > MaxMoved)
            break;
        bool permanent = false;
        for (usize w = 0; w < WordsPerRegion && !permanent; ++w)
            for (u64 bits = r.starts[w]; bits && !permanent; bits &= bits - 1)
                permanent = reinterpret_cast<Object*>(r.base + ((w * 64 + usize(std::countr_zero(bits))) << 3))
                                ->flags &
                            PermanentBit;
        if (permanent)
            continue;
        r.kind = Kind::Evacuating;
        moving += r.live;
        victims.push_back(i);
    }
    if (victims.size() < (m_stress ? 1u : 2u)) {
        for (u32 i : victims)
            m_regions[i].kind = Kind::Old;
        return 0;
    }
    std::erase_if(m_old, [&](u32 i) { return m_regions[i].kind == Kind::Evacuating; });
    ResetOldAllocator();
    usize moved = 0;
    for (u32 i : victims) {
        Region& r = m_regions[i];
        for (usize w = 0; w < WordsPerRegion; ++w)
            for (u64 bits = r.starts[w]; bits; bits &= bits - 1) {
                auto* o = reinterpret_cast<Object*>(r.base + ((w * 64 + usize(std::countr_zero(bits))) << 3));
                usize size = SizeOf(o);
                auto* n = static_cast<Object*>(AllocateOld(size, false));
                if (!n) {
                    std::fprintf(stderr, "rift: out of memory while compacting\n");
                    std::abort();
                }
                std::memcpy(n, o, size);
                o->klass = reinterpret_cast<RClass*>(n);
                o->flags |= ForwardedBit;
                moved += size;
            }
        m_oldUsed -= r.live;
    }
    auto forward = [this](Object*& s) {
        if (s && m_regions[IndexOf(s)].kind == Kind::Evacuating)
            s = reinterpret_cast<Object*>(s->klass);
    };
    m_vm.ForEachRoot(forward);
    std::vector<Object*> objects;
    ForEachLiveObject([&](Object* o) { objects.push_back(o); });
    std::atomic<usize> next = 0;
    m_workers->Run([&](u32) {
        constexpr usize Chunk = 1024;
        for (usize k; (k = next.fetch_add(Chunk)) < objects.size();)
            for (usize e = std::min(objects.size(), k + Chunk); k < e; ++k)
                if (objects[k]->klass)
                    ForEachSlot(objects[k], nullptr, HighestAddress, forward);
    });
    m_vm.ProcessWeak([this](Object* o) -> Object* {
        return m_regions[IndexOf(o)].kind == Kind::Evacuating ? reinterpret_cast<Object*>(o->klass) : o;
    });
    for (u32 i : victims) {
        m_regions[i].kind = Kind::Old;
        FreeRegion(m_regions[i]);
    }
    return moved;
}

// RIFT_GC_VERIFY: after each collection every reference in roots and heap objects must name an object start, and
// an old slot naming a survivor must be on a remembered page.
void Heap::Verify(const char* when) {
    usize bad = 0;
    auto report = [&](Object* o, const char* why, const void* holder) {
        if (++bad <= 10)
            std::fprintf(stderr, "[rift] verify %s: %s %p (flags %x) from %p (region kind %d, holder %p flags %x)\n", when, why, static_cast<void*>(o),
                         IndexOf(o) < m_highWater ? o->flags : 0u, holder,
                         IndexOf(holder) < m_highWater ? int(m_regions[IndexOf(holder)].kind) : -1,
                         IndexOf(holder) < m_highWater ? static_cast<void*>(ObjectContaining(holder, false)) : nullptr,
                         IndexOf(holder) < m_highWater && ObjectContaining(holder, false) ? ObjectContaining(holder, false)->flags : 0u);
    };
    auto check = [&](Object* o, const void* holder) {
        if (!o)
            return true;
        if (!IsObject(o) || !o->klass || (o->flags & (ForwardedBit | PinnedBit))) {
            report(o, "bad reference", holder);
            return false;
        }
        return true;
    };
    m_vm.ForEachRoot([&](Object*& o) { check(o, &o); });
    for (u32 i = 0; i < m_highWater; ++i) {
        Region& r = m_regions[i];
        bool old = r.kind == Kind::Old || r.kind == Kind::Large;
        if (!old && r.kind != Kind::Young && r.kind != Kind::YoungLarge)
            continue;
        for (usize w = 0; w < WordsPerRegion; ++w)
            for (u64 bits = r.starts[w]; bits; bits &= bits - 1) {
                auto* o = reinterpret_cast<Object*>(r.base + ((w * 64 + usize(std::countr_zero(bits))) << 3));
                if (!o->klass)
                    continue;
                ForEachSlot(o, nullptr, HighestAddress, [&](Object*& s) {
                    if (!check(s, &s) || !old || !s || !IsYoung(s) || (s->flags & TenuredBit))
                        return;
                    u8* page = reinterpret_cast<u8*>(reinterpret_cast<uintptr_t>(&s) & ~uintptr_t(VM::PageSize - 1));
                    if (!std::binary_search(m_remembered.begin(), m_remembered.end(), page))
                        report(s, "unremembered survivor", &s);
                });
            }
    }
    if (bad)
        std::fprintf(stderr, "[rift] verify %s: %zu bad references\n", when, bad);
}

} // namespace Rift::Runtime
