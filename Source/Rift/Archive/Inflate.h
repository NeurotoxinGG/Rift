#pragma once

#include "Rift/Support/Types.h"

#include <span>
#include <vector>

namespace Rift {

enum class InflateResult : u8 { Ok, BadData, Truncated, SizeMismatch };

InflateResult Inflate(std::span<const u8> in, u8* out, usize outSize);
InflateResult Inflate(std::span<const u8> in, std::vector<u8>& out);
// Decodes a complete stream of unknown size; consumed receives the bytes read from in.
InflateResult Inflate(std::span<const u8> in, std::vector<u8>& out, usize& consumed);

} // namespace Rift
