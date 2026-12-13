#include "Rift/Support/HeapProfile.h"

#include "Rift/Support/SmallHeap.h"
#include "Rift/Support/Types.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <new>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dbghelp.h>

namespace Rift {

namespace {

constexpr u32 Depth = 12;
constexpr u32 TableSize = 1 << 16;
constexpr u64 Magic = 0x52494654'48454150;

struct Site {
    std::atomic<u32> hash;
    void* frames[Depth];
    std::atomic<i64> live;
    std::atomic<i64> count;
};

Site g_sites[TableSize];

struct Header {
    u64 magic;
    u32 size;
    u32 site;
};
static_assert(sizeof(Header) == 16);

// Read once, on the first allocation; a plain flag, since every allocation asks.
int g_enabled = -1;

bool Enabled() {
    if (g_enabled < 0)
        g_enabled = std::getenv("RIFT_HEAP_PROFILE") != nullptr;
    return g_enabled;
}

u32 SiteOf() {
    void* frames[Depth + 2];
    ULONG hash = 0;
    USHORT n = RtlCaptureStackBackTrace(2, Depth, frames, &hash);
    u32 h = hash ? u32(hash) : 1;
    for (u32 i = h & (TableSize - 1), probes = 0; probes < TableSize; i = (i + 1) & (TableSize - 1), ++probes) {
        u32 cur = g_sites[i].hash.load(std::memory_order_acquire);
        if (cur == h)
            return i;
        if (cur == 0) {
            u32 expected = 0;
            if (g_sites[i].hash.compare_exchange_strong(expected, ~0u)) {
                for (u32 k = 0; k < Depth; ++k)
                    g_sites[i].frames[k] = k < n ? frames[k] : nullptr;
                g_sites[i].hash.store(h, std::memory_order_release);
                return i;
            }
            while (g_sites[i].hash.load(std::memory_order_acquire) == ~0u) {
            }
            if (g_sites[i].hash.load() == h)
                return i;
        }
    }
    return 0;
}

void* Allocate(usize n) {
    if (!Enabled())
        return SmallAllocate(n);
    auto* h = static_cast<Header*>(std::malloc(n + sizeof(Header)));
    if (!h)
        throw std::bad_alloc();
    u32 site = SiteOf();
    *h = {Magic, u32(std::min<usize>(n, ~0u)), site};
    g_sites[site].live.fetch_add(i64(n), std::memory_order_relaxed);
    g_sites[site].count.fetch_add(1, std::memory_order_relaxed);
    return h + 1;
}

void Free(void* p) {
    if (!p)
        return;
    if (!Enabled()) {
        SmallFree(p);
        return;
    }
    Header* h = static_cast<Header*>(p) - 1;
    g_sites[h->site].live.fetch_sub(i64(h->size), std::memory_order_relaxed);
    g_sites[h->site].count.fetch_sub(1, std::memory_order_relaxed);
    std::free(h);
}

} // namespace

bool HeapProfileEnabled() { return Enabled(); }

void PrintHeapProfile(std::FILE* out, int top) {
    if (!Enabled())
        return;
    static bool symbols = SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    (void)symbols;
    std::vector<u32> order;
    for (u32 i = 0; i < TableSize; ++i)
        if (g_sites[i].hash.load() && g_sites[i].live.load() > 0)
            order.push_back(i);
    std::sort(order.begin(), order.end(), [](u32 a, u32 b) { return g_sites[a].live.load() > g_sites[b].live.load(); });
    alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 256];
    auto* info = reinterpret_cast<SYMBOL_INFO*>(buffer);
    std::vector<std::pair<std::string, i64>> byFunction;
    for (u32 i : order) {
        std::string first = "?";
        for (u32 f = 0; f < Depth && g_sites[i].frames[f]; ++f) {
            info->SizeOfStruct = sizeof(SYMBOL_INFO);
            info->MaxNameLen = 255;
            DWORD64 disp = 0;
            if (!SymFromAddr(GetCurrentProcess(), DWORD64(g_sites[i].frames[f]), &disp, info))
                continue;
            std::string_view name(info->Name);
            if (name.starts_with("std::") || name.starts_with("operator new") || name.find("Allocate") == 0)
                continue;
            first = name;
            break;
        }
        auto it = std::find_if(byFunction.begin(), byFunction.end(), [&](auto& e) { return e.first == first; });
        if (it == byFunction.end())
            byFunction.emplace_back(first, g_sites[i].live.load());
        else
            it->second += g_sites[i].live.load();
    }
    std::sort(byFunction.begin(), byFunction.end(), [](auto& a, auto& b) { return a.second > b.second; });
    for (usize k = 0; k < byFunction.size() && k < usize(top); ++k)
        std::fprintf(out, "[rift] heap by function %8lld KB: %s\n", byFunction[k].second >> 10,
                     byFunction[k].first.c_str());
    for (usize k = 0; k < order.size() && k < usize(top); ++k) {
        Site& s = g_sites[order[k]];
        std::fprintf(out, "[rift] heap %8lld KB in %lld blocks:", s.live.load() >> 10, s.count.load());
        int shown = 0;
        for (u32 f = 0; f < Depth && s.frames[f] && shown < 6; ++f) {
            info->SizeOfStruct = sizeof(SYMBOL_INFO);
            info->MaxNameLen = 255;
            DWORD64 disp = 0;
            if (!SymFromAddr(GetCurrentProcess(), DWORD64(s.frames[f]), &disp, info))
                continue;
            std::string_view name(info->Name);
            if (name.starts_with("std::") || name.starts_with("operator new") || name.find("Allocate") == 0)
                continue;
            std::fprintf(out, " %s%s", shown ? "< " : "", info->Name);
            ++shown;
        }
        std::fprintf(out, "\n");
    }
}

} // namespace Rift

void* operator new(std::size_t n) { return Rift::Allocate(n); }
void* operator new[](std::size_t n) { return Rift::Allocate(n); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    try {
        return Rift::Allocate(n);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
    try {
        return Rift::Allocate(n);
    } catch (...) {
        return nullptr;
    }
}
void operator delete(void* p) noexcept { Rift::Free(p); }
void operator delete[](void* p) noexcept { Rift::Free(p); }
void operator delete(void* p, std::size_t) noexcept { Rift::Free(p); }
void operator delete[](void* p, std::size_t) noexcept { Rift::Free(p); }

#else

namespace Rift {
bool HeapProfileEnabled() { return false; }
void PrintHeapProfile(std::FILE*, int) {}
} // namespace Rift

#endif
