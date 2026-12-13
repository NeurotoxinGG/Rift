#include "Rift/Lib/Platform/Cpu.h"

#if defined(RIFT_X64)
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#elif defined(RIFT_ARM64) && defined(__linux__)
#include <sys/auxv.h>
#endif

namespace Rift::Lib {

namespace {

#if defined(RIFT_X64)
void CpuId(int leaf, int sub, u32 r[4]) {
#if defined(_MSC_VER)
    int x[4];
    __cpuidex(x, leaf, sub);
    for (int i = 0; i < 4; ++i)
        r[i] = u32(x[i]);
#else
    __cpuid_count(leaf, sub, r[0], r[1], r[2], r[3]);
#endif
}

u64 Xcr0() {
#if defined(_MSC_VER)
    return _xgetbv(0);
#else
    u32 lo, hi;
    __asm__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return (u64(hi) << 32) | lo;
#endif
}
#endif

CpuInfo Detect() {
    CpuInfo c;
#if defined(RIFT_X64)
    u32 r[4];
    CpuId(0, 0, r);
    u32 maxLeaf = r[0];
    CpuId(1, 0, r);
    c.sse42 = r[2] >> 20 & 1;
    c.popcnt = r[2] >> 23 & 1;
    c.pclmul = r[2] >> 1 & 1;
    bool osAvx = (r[2] >> 27 & 1) && (r[2] >> 28 & 1) && (Xcr0() & 6) == 6;
    if (maxLeaf >= 7) {
        CpuId(7, 0, r);
        c.avx2 = osAvx && (r[1] >> 5 & 1) && (r[1] >> 3 & 1);
        c.bmi2 = r[1] >> 8 & 1;
    }
#elif defined(RIFT_ARM64)
#if defined(__APPLE__) || defined(_M_ARM64)
    c.armCrc = true;
    c.armPmull = true;
#elif defined(__linux__)
    unsigned long hw = getauxval(AT_HWCAP);
    c.armCrc = hw & (1ul << 7);
    c.armPmull = hw & (1ul << 4);
#endif
#endif
    return c;
}

} // namespace

const CpuInfo& Cpu() {
    static const CpuInfo info = Detect();
    return info;
}

} // namespace Rift::Lib
