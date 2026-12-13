#include "Rift/Support/Sampler.h"
#include "Rift/Support/Types.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#include <timeapi.h>
#endif

namespace Rift {

#ifdef _WIN32
namespace {

constexpr int Depth = 24;
struct Sample {
    DWORD64 pc[Depth];
    int n;
};
std::vector<Sample>* g_samples = nullptr;
HANDLE g_target = nullptr;
HANDLE g_thread = nullptr;
volatile bool g_stop = false;
volatile bool g_reported = false;
SRWLOCK g_codeLock = SRWLOCK_INIT;
std::map<DWORD64, std::pair<usize, std::string>>* g_code = nullptr;

std::string Name(DWORD64 pc) {
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
    auto* info = reinterpret_cast<SYMBOL_INFO*>(buf);
    info->SizeOfStruct = sizeof(SYMBOL_INFO);
    info->MaxNameLen = 255;
    AcquireSRWLockShared(&g_codeLock);
    auto it = g_code->upper_bound(pc);
    bool found = it != g_code->begin() && pc < (--it)->first + it->second.first;
    std::string code = found ? it->second.second : std::string();
    DWORD64 offset = found ? pc - it->first : 0;
    ReleaseSRWLockShared(&g_codeLock);
    // RIFT_SAMPLE_PC=<text>: report generated code whose name holds the text by offset, in 16-byte buckets.
    static const char* byPc = std::getenv("RIFT_SAMPLE_PC");
    if (found && byPc && code.find(byPc) != std::string::npos)
        return std::format("{}+{:x}", code, offset & ~DWORD64(15));
    if (found)
        return code;
    DWORD64 disp = 0;
    if (SymFromAddr(GetCurrentProcess(), pc, &disp, info))
        return info->Name;
    return "[generated]";
}

void Report() {
    if (g_reported)
        return;
    g_reported = true;
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    std::map<DWORD64, std::string> names;
    auto name = [&](DWORD64 pc) -> const std::string& {
        auto it = names.find(pc);
        if (it == names.end())
            it = names.emplace(pc, Name(pc)).first;
        return it->second;
    };
    std::map<std::string, u64> self, total, callers;
    // RIFT_SAMPLE_CALLERS=<text>: which non-matching frame is closest above frames whose name holds the text.
    const char* callersOf = std::getenv("RIFT_SAMPLE_CALLERS");
    for (const Sample& s : *g_samples) {
        if (!s.n)
            continue;
        ++self[name(s.pc[0])];
        if (callersOf) {
            int i = 0;
            while (i < s.n && name(s.pc[i]).find(callersOf) == std::string::npos)
                ++i;
            while (i < s.n && name(s.pc[i]).find(callersOf) != std::string::npos)
                ++i;
            for (int j = i; j < s.n && j < i + 2; ++j)
                if (j > 0 && name(s.pc[j - 1]).find(callersOf) != std::string::npos || j == i + 1)
                    ++callers[(j == i ? "" : "  <- ") + name(s.pc[j])];
        }
        std::map<std::string, bool> seen;
        for (int i = 0; i < s.n; ++i)
            if (!seen[name(s.pc[i])]) {
                seen[name(s.pc[i])] = true;
                ++total[name(s.pc[i])];
            }
    }
    auto top = [](const std::map<std::string, u64>& m, const char* title, usize count) {
        std::vector<std::pair<u64, std::string>> v;
        for (auto& [k, n] : m)
            v.push_back({n, k});
        std::sort(v.rbegin(), v.rend());
        std::fprintf(stderr, "%s\n", title);
        for (usize i = 0; i < v.size() && i < count; ++i)
            std::fprintf(stderr, "%8llu  %s\n", static_cast<unsigned long long>(v[i].first), v[i].second.c_str());
    };
    std::fprintf(stderr, "[sample] %zu samples\n", g_samples->size());
    top(self, "-- self", 30);
    top(total, "-- inclusive", 50);
    if (callersOf)
        top(callers, "-- callers", 40);
    std::fflush(stderr);
}

DWORD WINAPI Run(void*) {
    timeBeginPeriod(1);
    // A value above 1 is how many seconds to sample before reporting on its own.
    double seconds = std::atof(std::getenv("RIFT_SAMPLE"));
    ULONGLONG until = seconds > 1 ? GetTickCount64() + ULONGLONG(seconds * 1000) : ~0ull;
    while (!g_stop) {
        Sleep(1);
        if (GetTickCount64() >= until) {
            Report();
            return 0;
        }
        if (SuspendThread(g_target) == DWORD(-1))
            break;
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_FULL;
        if (GetThreadContext(g_target, &ctx)) {
            Sample s{};
            // Walk unwind data where it exists; generated code has none, so it ends the walk.
            CONTEXT c = ctx;
            for (s.n = 0; s.n < Depth && c.Rip; ++s.n) {
                s.pc[s.n] = c.Rip;
                DWORD64 base = 0;
                RUNTIME_FUNCTION* f = RtlLookupFunctionEntry(c.Rip, &base, nullptr);
                if (!f) {
                    ++s.n;
                    break;
                }
                void* handler = nullptr;
                DWORD64 frame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, f, &c, &handler, &frame, nullptr);
            }
            g_samples->push_back(s);
        }
        ResumeThread(g_target);
    }
    return 0;
}

} // namespace

void StartSampler() {
    if (!std::getenv("RIFT_SAMPLE") || g_thread)
        return;
    g_samples = new std::vector<Sample>();
    g_samples->reserve(1 << 16);
    g_code = new std::map<DWORD64, std::pair<usize, std::string>>();
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_target, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);
    g_thread = CreateThread(nullptr, 0, Run, nullptr, 0, nullptr);
}

void SamplerReport() {
    if (!g_thread)
        return;
    g_stop = true;
    WaitForSingleObject(g_thread, INFINITE);
    Report();
}
bool Sampling() { return g_code != nullptr; }

void SamplerNameCode(const void* start, usize size, std::string name) {
    if (!g_code)
        return;
    AcquireSRWLockExclusive(&g_codeLock);
    (*g_code)[DWORD64(start)] = {size, std::move(name)};
    ReleaseSRWLockExclusive(&g_codeLock);
}
#else
void StartSampler() {}
void SamplerReport() {}
bool Sampling() { return false; }
void SamplerNameCode(const void*, usize, std::string) {}
#endif

} // namespace Rift
