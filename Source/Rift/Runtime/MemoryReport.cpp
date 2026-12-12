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
    };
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
    for (auto& [name, bytes] : Sources())
        std::fprintf(stderr, "[rift]   %s: %zu MB\n", name, bytes() >> 20);
    PrintHeapProfile(stderr, 30);
    std::sort(allocations.begin(), allocations.end(),
              [](const Allocation& a, const Allocation& b) { return a.committed > b.committed; });
    for (usize i = 0; i < allocations.size() && i < 12; ++i) {
        const Allocation& a = allocations[i];
        char name[MAX_PATH] = "";
        if (a.type != MEM_PRIVATE)
            GetMappedFileNameA(GetCurrentProcess(), a.base, name, MAX_PATH);
        std::fprintf(stderr, "[rift]   %8zu KB at %p %s %s\n", a.committed >> 10, a.base,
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
