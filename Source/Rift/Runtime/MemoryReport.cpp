#include "Rift/Runtime/MemoryReport.h"

#include "Rift/Support/HeapProfile.h"
#include "Rift/Support/Types.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>

namespace Rift::Runtime {

namespace {

std::vector<std::pair<const char*, std::function<usize()>>>& Sources() {
    static std::vector<std::pair<const char*, std::function<usize()>>> sources;
    return sources;
}

void Report() {
    struct Allocation {
        void* base;
        usize committed;
        DWORD type;
        usize resident = 0;
    };
    // Resident bytes of a committed range.
    auto Resident = [](u8* p, usize size) {
        std::vector<PSAPI_WORKING_SET_EX_INFORMATION> pages(size >> 12);
        for (usize i = 0; i < pages.size(); ++i)
            pages[i].VirtualAddress = p + (i << 12);
        usize n = 0;
        if (!pages.empty() &&
            QueryWorkingSetEx(GetCurrentProcess(), pages.data(), DWORD(pages.size() * sizeof(pages[0]))))
            for (auto& page : pages)
                n += page.VirtualAttributes.Valid;
        return n << 12;
    };
    usize residentByType[3] = {};
    std::vector<Allocation> allocations;
    usize byType[3] = {};
    MEMORY_BASIC_INFORMATION mbi;
    for (u8* p = nullptr; VirtualQuery(p, &mbi, sizeof(mbi)); p = static_cast<u8*>(mbi.BaseAddress) + mbi.RegionSize) {
        if (mbi.State != MEM_COMMIT)
            continue;
        int t = mbi.Type == MEM_IMAGE ? 0 : mbi.Type == MEM_MAPPED ? 1 : 2;
        byType[t] += mbi.RegionSize;
        if (allocations.empty() || allocations.back().base != mbi.AllocationBase)
            allocations.push_back({mbi.AllocationBase, 0, mbi.Type});
        allocations.back().committed += mbi.RegionSize;
        usize r = Resident(static_cast<u8*>(mbi.BaseAddress), mbi.RegionSize);
        allocations.back().resident += r;
        residentByType[t] += r;
    }
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
    HEAP_SUMMARY hs{};
    hs.cb = sizeof(hs);
    HeapSummary(GetProcessHeap(), 0, &hs);
    std::fprintf(stderr,
                 "[rift] memory: working set %zu MB, private %zu MB; committed image %zu MB, mapped %zu MB, private "
                 "%zu MB; C heap %zu MB allocated of %zu MB\n",
                 usize(pmc.WorkingSetSize >> 20), usize(pmc.PrivateUsage >> 20), byType[0] >> 20, byType[1] >> 20,
                 byType[2] >> 20, usize(hs.cbAllocated >> 20), usize(hs.cbCommitted >> 20));
    std::fprintf(stderr, "[rift]   resident: image %zu MB, mapped %zu MB, private %zu MB\n", residentByType[0] >> 20,
                 residentByType[1] >> 20, residentByType[2] >> 20);
    for (auto& [name, bytes] : Sources())
        std::fprintf(stderr, "[rift]   %s: %zu MB\n", name, bytes() >> 20);
    PrintHeapProfile(stderr, 30);
    // Which allocations are segments of a Windows heap, and of which one.
    std::vector<std::pair<void*, int>> heapOf;
    HANDLE heaps[64];
    DWORD heapCount = std::min<DWORD>(GetProcessHeaps(64, heaps), 64);
    for (DWORD h = 0; h < heapCount; ++h) {
        PROCESS_HEAP_ENTRY e{};
        if (!HeapLock(heaps[h]))
            continue;
        while (HeapWalk(heaps[h], &e))
            if ((e.wFlags & PROCESS_HEAP_REGION) || ((e.wFlags & PROCESS_HEAP_ENTRY_BUSY) && e.cbData >= (1u << 20))) {
                MEMORY_BASIC_INFORMATION r;
                if (VirtualQuery(e.lpData, &r, sizeof(r)))
                    heapOf.push_back({r.AllocationBase, int(h)});
            }
        HeapUnlock(heaps[h]);
    }
    usize inHeaps = 0;
    for (const Allocation& a : allocations)
        for (auto& [base, h] : heapOf)
            if (base == a.base) {
                inHeaps += a.committed;
                break;
            }
    std::fprintf(stderr, "[rift]   %lu heaps hold %zu MB\n", heapCount, inHeaps >> 20);
    std::sort(allocations.begin(), allocations.end(),
              [](const Allocation& a, const Allocation& b) { return a.resident > b.resident; });
    for (usize i = 0; i < allocations.size() && i < 24; ++i) {
        const Allocation& a = allocations[i];
        char name[MAX_PATH] = "";
        if (a.type != MEM_PRIVATE)
            GetMappedFileNameA(GetCurrentProcess(), a.base, name, MAX_PATH);
        for (auto& [base, h] : heapOf)
            if (base == a.base)
                std::snprintf(name, sizeof(name), "heap %d", h);
        std::fprintf(stderr, "[rift]   %8zu KB (%zu resident) at %p %s %s\n", a.committed >> 10, a.resident >> 10, a.base,
                     a.type == MEM_IMAGE ? "image" : a.type == MEM_MAPPED ? "mapped" : "private", name);
    }
}

} // namespace

void AddMemorySource(const char* name, std::function<usize()> bytes) {
    Sources().emplace_back(name, std::move(bytes));
}

void StartMemoryReport() {
    const char* env = std::getenv("RIFT_MEM_REPORT");
    if (!env)
        return;
    int seconds = std::max(1, std::atoi(env));
    std::thread([seconds] {
        while (true) {
            std::this_thread::sleep_for(std::chrono::seconds(seconds));
            Report();
        }
    }).detach();
}

} // namespace Rift::Runtime
