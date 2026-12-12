#pragma once

// Per-area tables of library intrinsics, concatenated by LibIntrinsics().

#include <span>

namespace Rift::Lib {

struct LibIntrinsic;

std::span<const LibIntrinsic> StringIntrinsics();
std::span<const LibIntrinsic> StringLatin1Intrinsics();
std::span<const LibIntrinsic> StringUtf16Intrinsics();

} // namespace Rift::Lib
