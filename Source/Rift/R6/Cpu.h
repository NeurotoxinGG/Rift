#pragma once

#include "Rift/Support/Types.h"

namespace Rift::R6 {

// Instruction set extensions code may use. The JIT targets the host; an AOT build fixes a level up front.
struct CpuFeatures {
    bool popcnt = false;
    bool lzcnt = false;
    bool bmi1 = false;
    bool bmi2 = false;
    bool sse41 = false;
    bool sse42 = false;
    bool avx = false;
    bool avx2 = false;
    bool fma = false;
    bool pclmul = false;
};

CpuFeatures HostCpu();
// x86-64-v2: popcnt, SSE4.1, SSE4.2.
CpuFeatures BaselineV2();
// x86-64-v3: v2 plus AVX, AVX2, BMI1, BMI2, LZCNT, FMA.
CpuFeatures BaselineV3();

// The features code generation targets.
const CpuFeatures& Target();
void SetTarget(const CpuFeatures& f);

} // namespace Rift::R6
