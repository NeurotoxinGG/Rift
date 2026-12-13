#include "Rift/Support/SmallHeap.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <mutex>
#include <new>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace Rift {

namespace {

constexpr usize SpanSize = usize(64) << 10;
constexpr usize SpanHeader = 64;
constexpr usize Reserve = usize(64) << 30;
constexpr usize CommitStep = usize(4) << 20;
constexpr usize MaxSmall = 2048;

// Sizes 16 apart up to 128, then four classes per power of two.
constexpr std::array<u32, 24> Sizes = {16,  32,  48,  64,  80,  96,   112,  128,  160,  192,  224,  256,
                                       320, 384, 448, 512, 640, 768, 896, 1024, 1280, 1536, 1792, 2048};

constexpr std::array<u8, MaxSmall / 16 + 1> MakeClassTable() {
    std::array<u8, MaxSmall / 16 + 1> t{};
    u32 c = 0;
    for (u32 i = 0; i < t.size(); ++i) {
        while (Sizes[c] < i * 16)
            ++c;
        t[i] = u8(c);
    }
    return t;
}
constexpr auto ClassOf = MakeClassTable();

struct FreeBlock {
    FreeBlock* next;
};

struct ThreadCache {
    FreeBlock* free[Sizes.size()] = {};
    u8* top[Sizes.size()] = {};
    u8* end[Sizes.size()] = {};
};

thread_local ThreadCache t_cache;

// The range spans are carved from, aligned to the span size, so a block finds its span by masking its address.
u8* ReserveRange() {
#ifdef _WIN32
    void* p = VirtualAlloc(nullptr, Reserve + SpanSize, MEM_RESERVE, PAGE_NOACCESS);
#else
    void* p = mmap(nullptr, Reserve + SpanSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED)
        p = nullptr;
#endif
    if (!p)
        return nullptr;
    return reinterpret_cast<u8*>((reinterpret_cast<uintptr_t>(p) + SpanSize - 1) & ~uintptr_t(SpanSize - 1));
}

u8* Base() {
    static u8* const base = ReserveRange();
    return base;
}

u8* g_next = nullptr;
u8* g_committed = nullptr;
std::mutex g_mutex;

bool Commit(u8* p, usize n) {
#ifdef _WIN32
    return VirtualAlloc(p, n, MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
    return mprotect(p, n, PROT_READ | PROT_WRITE) == 0;
#endif
}

// A fresh span for size class c, or nullptr when the range is used up.
u8* NewSpan(u32 c) {
    u8* base = Base();
    if (!base)
        return nullptr;
    std::lock_guard lock(g_mutex);
    if (!g_next)
        g_next = g_committed = base;
    if (g_next + SpanSize > base + Reserve)
        return nullptr;
    if (g_next + SpanSize > g_committed) {
        usize step = std::min(CommitStep, usize(base + Reserve - g_committed));
        if (!Commit(g_committed, step))
            return nullptr;
        g_committed += step;
    }
    u8* s = g_next;
    g_next += SpanSize;
    *reinterpret_cast<u32*>(s) = c;
    return s;
}

bool Owns(const void* p) {
    auto* b = static_cast<const u8*>(p);
    u8* base = Base();
    return base && b >= base && b < base + Reserve;
}

} // namespace

void* SmallAllocate(usize n) {
    if (n > MaxSmall) {
        if (void* p = std::malloc(n))
            return p;
        throw std::bad_alloc();
    }
    u32 c = ClassOf[(n + 15) / 16];
    ThreadCache& t = t_cache;
    if (FreeBlock* f = t.free[c]) {
        t.free[c] = f->next;
        return f;
    }
    u32 size = Sizes[c];
    if (usize(t.end[c] - t.top[c]) < size) {
        u8* s = NewSpan(c);
        if (!s) {
            if (void* p = std::malloc(n ? n : 1))
                return p;
            throw std::bad_alloc();
        }
        t.top[c] = s + SpanHeader;
        t.end[c] = s + SpanSize;
    }
    void* p = t.top[c];
    t.top[c] += size;
    return p;
}

void SmallFree(void* p) {
    if (!p)
        return;
    if (!Owns(p)) {
        std::free(p);
        return;
    }
    u8* span = reinterpret_cast<u8*>(reinterpret_cast<uintptr_t>(p) & ~uintptr_t(SpanSize - 1));
    u32 c = *reinterpret_cast<u32*>(span);
    auto* f = static_cast<FreeBlock*>(p);
    f->next = t_cache.free[c];
    t_cache.free[c] = f;
}

} // namespace Rift
