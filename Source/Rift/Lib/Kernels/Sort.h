#pragma once

// Ascending sorts of primitive arrays with Java's ordering: floating point sorts by -0.0 < 0.0 with NaNs last,
// in the positions Arrays.sort leaves them.

#include "Rift/Support/Types.h"

namespace Rift::Lib::Kernels {

void Sort(i8* p, usize n);
void Sort(i16* p, usize n);
void Sort(u16* p, usize n);
void Sort(i32* p, usize n);
void Sort(i64* p, usize n);
void Sort(f32* p, usize n);
void Sort(f64* p, usize n);

} // namespace Rift::Lib::Kernels
