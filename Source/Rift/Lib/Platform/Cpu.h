#pragma once

#include "Rift/Support/Types.h"

#if defined(_M_X64) || defined(__x86_64__)
#define RIFT_X64 1
#elif defined(_M_ARM64) || defined(__aarch64__)
#define RIFT_ARM64 1
#endif

// Functions using instructions beyond the baseline are compiled with a target attribute on GCC and Clang; MSVC
// accepts any intrinsic in any function.
#if defined(RIFT_X64) && !defined(_MSC_VER)
#define RIFT_TARGET(isa) __attribute__((target(isa)))
#else
#define RIFT_TARGET(isa)
#endif
#define RIFT_AVX2 RIFT_TARGET("avx2,bmi,bmi2,popcnt,lzcnt")
#define RIFT_SSE42 RIFT_TARGET("sse4.2,popcnt")
#define RIFT_CLMUL RIFT_TARGET("sse4.2,pclmul")

namespace Rift::Lib {

struct CpuInfo {
    bool sse42 = false;
    bool popcnt = false;
    bool avx2 = false;
    bool bmi2 = false;
    bool pclmul = false;
    bool armCrc = false;
    bool armPmull = false;
};

// Host features, detected once. Kernels pick their implementation from these at first use.
const CpuInfo& Cpu();

} // namespace Rift::Lib
