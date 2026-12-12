#pragma once

#include "Rift/Support/Types.h"

namespace Rift::Lib::Kernels {

// The Java polynomial hash: h = 31 * h + x for each element, starting from init.
i32 Hash31U8(i32 init, const u8* p, usize n);
i32 Hash31I8(i32 init, const i8* p, usize n);
i32 Hash31U16(i32 init, const u16* p, usize n);
i32 Hash31I16(i32 init, const i16* p, usize n);
i32 Hash31I32(i32 init, const i32* p, usize n);

} // namespace Rift::Lib::Kernels
