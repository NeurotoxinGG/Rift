#pragma once

#include "Rift/Runtime/GcWorkers.h"
#include "Rift/Runtime/Object.h"

#include <algorithm>
#include <memory>
#include <span>
#include <functional>
#include <unordered_map>
#include <vector>

namespace Rift::Runtime {

class Vm;
struct VmThread;

// Records the registers and stack pointer of the current thread before it releases the VM lock,
// so the collector can scan its native stack conservatively.
void CaptureThreadState(VmThread& t);
void InitThreadStack(VmThread& t);

// Generational region heap.
//
// New objects are bump-allocated in nursery regions. A scavenge copies the reachable ones into survivor regions, or
// into old space once they are old enough. Objects a native stack or register may point to (interior pointers
// included), or that native code holds, are pinned: they stay where they are and count as old from then on, and new
// objects are allocated in the holes around them. Old space is mark-swept and its sparse regions compacted; empty regions go back to the OS.
//
// There is no write barrier. The heap is reserved with OS write watching, and the scavenger visits the reference
// slots of old objects on pages written since the last collection, plus the pages it left holding references to
// survivors, so compiled code, the interpreter and native code store references with plain moves.
class Heap {
public:
    static constexpr usize LargeObjectSize = usize(256) << 10;
    static constexpr u32 RegionShift = 20;
    static constexpr usize RegionSize = usize(1) << RegionShift;

    explicit Heap(Vm& vm);
    ~Heap();

    // Allocates from the current thread's buffer, refilling it from the nursery as needed.
    void* Allocate(usize bytes);
    // Allocates from t's buffer for compiled code that runs without the VM lock; null when the object is too big
    // for a buffer or the heap is full. A refill takes the lock only to carve the buffer, and zeroes it after.
    void* AllocateLocal(VmThread& t, usize bytes);
    // Buffers and directly allocated nursery objects start and end on this boundary, so no word of the start bitmap
    // is written by two threads.
    static constexpr usize TlabAlign = 512;
    void* AllocateTenured(usize bytes);
    usize Used() const { return m_used + usize(m_bump.top - m_accounted) + m_oldUsed; }
    usize Committed() const { return m_committed; }
    usize Limit() const { return m_limit; }
    void Collect();
    u32 Collections() const { return m_collections; }
    // When the last collection finished, in steady_clock ticks; 0 before the first.
    i64 LastCollection() const { return m_lastCollection; }
    // For the management beans: scavenges and full collections, the steady_clock ticks they took, and the most the
    // heap held, sampled before each full collection and on request.
    u32 YoungCollections() const { return m_youngCollections; }
    u32 FullCollections() const { return m_fullCollections; }
    i64 YoungTime() const { return m_youngNanos; }
    i64 FullTime() const { return m_fullNanos; }
    usize PeakUsed() { return m_peakUsed = std::max(m_peakUsed, Used()); }
    void ResetPeak() { m_peakUsed = Used(); }
    usize OldUsed() const { return m_oldUsed; }
    usize NurserySize() const { return m_nursery; }
    bool IsObject(const void* p) const;

    // Keeps o at its address for good, for objects compiled code embeds.
    void PinForever(Object* o);
    usize CommittedBytes() const { return m_committed; }
    // While a scope is open, allocations go to permanent regions, which are never compacted.
    struct PermanentScope {
        Heap& heap;
        explicit PermanentScope(Heap& h) : heap(h) { ++heap.m_permanentDepth; }
        ~PermanentScope() { --heap.m_permanentDepth; }
    };
    // Keeps o at its address while native code holds a pointer into it.
    void Pin(Object* o);
    void Unpin(Object* o);

private:
    // Survivor: a nursery region receiving survivors during a scavenge; it becomes Young afterwards.
    // Evacuating: an old region being compacted away during a full collection.
    // YoungLarge heads a large object allocated since the last scavenge: one the scavenge reaches becomes Large,
    // and one it does not is freed without waiting for a full collection.
    enum class Kind : u8 { Free, Young, Survivor, Old, Large, LargeTail, Evacuating, YoungLarge };
    struct Range {
        u8* begin;
        u8* end;
    };
    struct Region {
        u8* base;
        u64* starts;
        std::vector<Range> free; // old: holes found by the last sweep
        u32 nextFree = 0;
        u32 span = 0; // large: regions the object covers
        usize live = 0; // bytes found live by the last sweep
        Kind kind = Kind::Free;
        bool committed = false;
        bool zeroed = true;
        bool pinned = false;
        bool permanent = false;
    };

    u32 IndexOf(const void* p) const {
        usize off = usize(static_cast<const u8*>(p) - m_bump.base);
        return static_cast<const u8*>(p) >= m_bump.base && off < m_reserved ? u32(off >> RegionShift) : ~0u;
    }
    bool IsYoung(const Object* o) const {
        u32 i = IndexOf(o);
        return i != ~0u && (m_regions[i].kind == Kind::Young || m_regions[i].kind == Kind::YoungLarge);
    }
    usize Bit(const u8* p) const { return usize(p - m_bump.base) >> 3; }
    void SetStart(const u8* p) { m_bump.starts[Bit(p) >> 6] |= u64(1) << (Bit(p) & 63); }
    void ClearStart(const u8* p) { m_bump.starts[Bit(p) >> 6] &= ~(u64(1) << (Bit(p) & 63)); }
    bool IsStart(const u8* p) const { return m_bump.starts[Bit(p) >> 6] >> (Bit(p) & 63) & 1; }
    u8* StartBefore(const Region& r, const u8* p) const;
    Object* ObjectContaining(const void* p, bool youngOnly) const;
    usize SizeOf(Object* o) const;

    Region* TakeRegion(Kind kind);
    void FreeRegion(Region& r);
    bool CommitRegion(Region& r);
    void DecommitRegion(Region& r);
    bool RefillYoung(usize bytes);
    void Remember(Object** slot);
    void RememberIn(std::vector<u8*>& out, Object** slot);
    usize RetireNurseryRegion(Region& r, bool afterMark);
    usize RetireKept(Region& r, std::span<Object*> kept);
    void ExtendYoung(usize bytes);
    void* AllocateShared(usize bytes, bool buffer = false, u8** dirty = nullptr);
    bool RefillTlab(VmThread& t);
    void RetireTlabs();
    usize m_tlabSize = usize(32) << 10;
    void* AllocateOld(usize bytes, bool zero);
    void* AllocatePermanent(usize bytes);
    bool RefillOld(usize bytes);
    void* AllocateLarge(usize bytes, bool young);
    void ResetOldAllocator();

    void ScanThreads(const std::function<void(const void*)>& f);
    template <typename F> void ForEachSlot(Object* o, const u8* lo, const u8* hi, F&& f);
    // Like ForEachSlot, but the referent of a weak or phantom reference goes to discover instead of f.
    template <typename F, typename D>
    void ForEachStrongSlot(Object* o, const u8* lo, const u8* hi, F&& f, D&& discover);
    void EnqueueReference(Object* ref);
    void CollectYoung();
    void CollectFull();
    void Scavenge(bool promoteAll);
    void PinYoung(Object* o);
    // What one GC worker of a parallel scavenge owns: its grey objects, the space it copies into, and what it
    // found for the collector to merge afterwards.
    struct ScavengeWorker {
        std::vector<Object**> stack; // slots still to copy; copying when a slot is taken keeps children near parents
        std::vector<u8*> remembered;
        std::vector<Object*> discovered;
        std::vector<Object*> pinned;
        u8* survTop = nullptr;
        u8* survEnd = nullptr;
        u8* oldTop = nullptr;
        u8* oldEnd = nullptr;
        usize survived = 0;
        usize promoted = 0;
        bool alone = true; // no other worker copies at the same time
    };
    void Evacuate(Object*& slot, ScavengeWorker& w);
    void PushSlots(Object* o, ScavengeWorker& w);
    void ScanWrittenPage(u8* page, ScavengeWorker& w);
    void ScavengeParallel(const std::vector<Object**>& roots, usize nursery);
    u8* SurvivorLab(ScavengeWorker& w, usize bytes);
    u8* PromotionLab(ScavengeWorker& w, usize bytes);
    void MarkParallel(std::vector<Object*>& roots);
    void SweepRegion(Region& r);
    void Sweep();
    void AdaptTenuring();
    usize Compact();
    template <typename F> void ForEachLiveObject(F&& f);
    void TrimFreeRegions(usize keep);
    void Verify(const char* when);

    Vm& m_vm;
    usize m_reserved = 0;
    bool m_watched = false;
    std::vector<Region> m_regions;
    u32 m_highWater = 0;
    std::vector<u32> m_freeCommitted;
    std::vector<u32> m_young;
    std::vector<u32> m_holed;
    u32 m_holedCursor = 0;
    std::vector<u32> m_old;

    Region* m_current = nullptr;
    // The bump allocation state compiled code reads, in one place: top, end (the zeroed frontier or the collection
    // budget, whichever comes first), the heap base and the object start bitmap.
    struct Bump {
        u8* top = nullptr;
        u8* end = nullptr;
        u8* base = nullptr;
        u64* starts = nullptr;
    } m_bump;
    u8* m_zeroed = nullptr;  // memory from top to here is zeroed
    u8* m_accounted = nullptr; // used counts the bump allocations below this
    u8* m_youngLimit = nullptr;
    usize m_used = 0;
    void SyncUsed() {
        m_used += usize(m_bump.top - m_accounted);
        m_accounted = m_bump.top;
    }
    void CapEnd() {
        usize budget = m_nextCollection > m_used ? m_nextCollection - m_used : 0;
        m_bump.end = std::max(m_bump.top, usize(m_zeroed - m_bump.top) < budget ? m_zeroed : m_bump.top + budget);
    }
    usize m_nextCollection = 0;
    usize m_nursery = 0;
    // The nursery grows while scavenges take a large share of the time and shrinks back when they are cheap.
    usize m_minNursery = 0;
    usize m_maxNursery = 0;
    u32 m_cheapScavenges = 0;
    std::chrono::steady_clock::time_point m_lastScavengeEnd = std::chrono::steady_clock::now();
    void AdaptNursery(double pauseMs);

    Region* m_oldRegion = nullptr;
    u8* m_oldTop = nullptr;
    u8* m_oldEnd = nullptr;
    u32 m_oldCursor = 0;
    usize m_oldUsed = 0;
    u32 m_permanentDepth = 0;
    std::vector<Object*> m_discovered;
    Region* m_permRegion = nullptr;
    u8* m_permTop = nullptr;
    u8* m_permEnd = nullptr;
    usize m_oldTrigger = 0;

    std::unique_ptr<GcWorkers> m_workers;
    u32 m_maxTenureAge = 3;
    std::mutex m_gcMutex; // shared allocation state while a parallel scavenge runs
    usize m_survivorCarved = 0;
    std::vector<Object*> m_pinnedNow;
    std::vector<Object*> m_foreverYoung;
    std::vector<Object*> m_tenuredYoung;
    std::vector<u8*> m_remembered;
    std::vector<u8*> m_rememberedNext;
    std::vector<u32> m_survivorRegions;
    u8* m_survTop = nullptr;
    u8* m_survEnd = nullptr;
    usize m_survived = 0;
    usize m_survivorLimit = 0;
    u32 m_tenureAge = 3;
    bool m_promoteAll = false;
    std::unordered_map<Object*, u32> m_pins;
    std::vector<u8*> m_pages;
    usize m_promoted = 0;

    usize m_committed = 0;
    usize m_limit;
    u32 m_growth = 150;
    std::vector<u32> m_youngLarge; // heads of YoungLarge regions
    u32 m_collections = 0;
    i64 m_lastCollection = 0;
    u32 m_fullCollections = 0;
    i64 m_youngNanos = 0, m_fullNanos = 0;
    usize m_peakUsed = 0;
    u32 m_youngCollections = 0;
    bool m_collecting = false;
    bool m_stress = false;
    bool m_trace = false;
    bool m_verify = false;
};

} // namespace Rift::Runtime
