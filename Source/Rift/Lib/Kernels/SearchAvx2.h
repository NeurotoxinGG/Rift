#pragma once

// AVX2 forms of the search kernels for inputs of at least 64 bytes; callers check Cpu().avx2.

#include "Rift/Lib/Platform/Cpu.h"

#if defined(RIFT_X64)

namespace Rift::Lib::Kernels::Avx2 {

usize MismatchBytes(const u8* a, const u8* b, usize n);
i64 FindU8(const u8* p, usize n, u8 c);
i64 FindU16(const u16* p, usize n, u16 c);

} // namespace Rift::Lib::Kernels::Avx2

#endif
