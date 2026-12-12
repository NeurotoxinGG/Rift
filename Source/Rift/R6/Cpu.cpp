#include "Rift/R6/Cpu.h"

#include <immintrin.h>
#include <intrin.h>

namespace Rift::R6 {

namespace {

CpuFeatures g_target = HostCpu();

} // namespace

CpuFeatures HostCpu() {
    CpuFeatures f;
    int r[4];
    __cpuid(r, 0);
    int maxLeaf = r[0];
    __cpuid(r, 1);
    u32 ecx = u32(r[2]);
    f.sse41 = ecx >> 19 & 1;
    f.sse42 = ecx >> 20 & 1;
    f.popcnt = ecx >> 23 & 1;
    f.pclmul = ecx >> 1 & 1;
    bool osAvx = (ecx >> 27 & 1) && (ecx >> 28 & 1) && (_xgetbv(0) & 6) == 6;
    f.avx = osAvx;
    f.fma = osAvx && (ecx >> 12 & 1);
    if (maxLeaf >= 7) {
        __cpuidex(r, 7, 0);
        u32 ebx = u32(r[1]);
        f.bmi1 = ebx >> 3 & 1;
        f.bmi2 = ebx >> 8 & 1;
        f.avx2 = osAvx && (ebx >> 5 & 1);
    }
    __cpuid(r, int(0x80000000));
    if (u32(r[0]) >= 0x80000001u) {
        __cpuid(r, int(0x80000001));
        f.lzcnt = u32(r[2]) >> 5 & 1;
    }
    return f;
}

CpuFeatures BaselineV2() {
    CpuFeatures f;
    f.popcnt = f.sse41 = f.sse42 = f.pclmul = true;
    return f;
}

CpuFeatures BaselineV3() {
    CpuFeatures f = BaselineV2();
    f.lzcnt = f.bmi1 = f.bmi2 = f.avx = f.avx2 = f.fma = true;
    return f;
}

const CpuFeatures& Target() { return g_target; }

void SetTarget(const CpuFeatures& f) { g_target = f; }

} // namespace Rift::R6
