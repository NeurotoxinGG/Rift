#pragma once

// Per-area tables of library intrinsics, concatenated by LibIntrinsics().

#include <span>

namespace Rift::Lib {

struct LibIntrinsic;

std::span<const LibIntrinsic> StringIntrinsics();
std::span<const LibIntrinsic> StringLatin1Intrinsics();
std::span<const LibIntrinsic> StringUtf16Intrinsics();
std::span<const LibIntrinsic> SystemIntrinsics();
std::span<const LibIntrinsic> ArraysIntrinsics();
std::span<const LibIntrinsic> ArraysSupportIntrinsics();
std::span<const LibIntrinsic> NumberIntrinsics();
std::span<const LibIntrinsic> CharacterIntrinsics();
std::span<const LibIntrinsic> StringBuilderIntrinsics();
std::span<const LibIntrinsic> MathIntrinsics();
std::span<const LibIntrinsic> ZipIntrinsics();
std::span<const LibIntrinsic> CodingIntrinsics();
std::span<const LibIntrinsic> BitsIntrinsics();
std::span<const LibIntrinsic> FloatParseIntrinsics();
std::span<const LibIntrinsic> Base64Intrinsics();
std::span<const LibIntrinsic> BigIntIntrinsics();
std::span<const LibIntrinsic> UnsafeIntrinsics();

} // namespace Rift::Lib
