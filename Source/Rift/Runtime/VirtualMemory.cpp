#include "Rift/Runtime/VirtualMemory.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace Rift::Runtime::VirtualMemory {

#ifdef _WIN32

u8* Reserve(usize bytes, bool watch, bool& watched) {
    watched = false;
    if (watch)
        if (void* p = VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE)) {
            watched = true;
            return static_cast<u8*>(p);
        }
    return static_cast<u8*>(VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_READWRITE));
}

void Release(u8* base) { VirtualFree(base, 0, MEM_RELEASE); }

bool Commit(u8* p, usize bytes) { return VirtualAlloc(p, bytes, MEM_COMMIT, PAGE_READWRITE) != nullptr; }

void Decommit(u8* p, usize bytes) { VirtualFree(p, bytes, MEM_DECOMMIT); }

void WrittenPages(u8* p, usize bytes, bool watched, std::vector<u8*>& out) {
    if (!watched) {
        for (usize off = 0; off < bytes; off += PageSize)
            out.push_back(p + off);
        return;
    }
    constexpr ULONG_PTR Batch = 8192;
    void* pages[Batch];
    u8* end = p + bytes;
    while (p < end) {
        ULONG_PTR count = Batch;
        DWORD granularity = 0;
        if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, p, usize(end - p), pages, &count, &granularity) != 0) {
            for (; p < end; p += PageSize)
                out.push_back(p);
            return;
        }
        for (ULONG_PTR i = 0; i < count; ++i)
            out.push_back(static_cast<u8*>(pages[i]));
        if (count < Batch)
            return;
        p = static_cast<u8*>(pages[count - 1]) + PageSize;
    }
}

void ResetWritten(u8* p, usize bytes, bool watched) {
    if (watched && bytes)
        ResetWriteWatch(p, bytes);
}

#else

u8* Reserve(usize bytes, bool, bool& watched) {
    watched = false;
    void* p = mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? nullptr : static_cast<u8*>(p);
}

void Release(u8*) {}

bool Commit(u8* p, usize bytes) { return mprotect(p, bytes, PROT_READ | PROT_WRITE) == 0; }

void Decommit(u8* p, usize bytes) {
    madvise(p, bytes, MADV_DONTNEED);
    mprotect(p, bytes, PROT_NONE);
}

void WrittenPages(u8* p, usize bytes, bool, std::vector<u8*>& out) {
    for (usize off = 0; off < bytes; off += PageSize)
        out.push_back(p + off);
}

void ResetWritten(u8*, usize, bool) {}

#endif

} // namespace Rift::Runtime::VirtualMemory
