#pragma once

// Double.toString and Float.toString: the shortest decimal that rounds to the value (Giulietti's Schubfach, as
// in jdk.internal.math.DoubleToDecimal), rendered in Java's format.

#include "Rift/Support/Types.h"

namespace Rift::Lib::Kernels {

inline constexpr u32 MaxDoubleChars = 24;
inline constexpr u32 MaxFloatChars = 15;

u32 FormatDouble(f64 v, char* out);
u32 FormatFloat(f32 v, char* out);

} // namespace Rift::Lib::Kernels
