#include "Rift/Lib/IntrinsicTable.h"

#include "Rift/Lib/Core/Tables.h"

#include <vector>

namespace Rift::Lib {

std::span<const LibIntrinsic> LibIntrinsics() {
    static const std::vector<LibIntrinsic> all = [] {
        std::vector<LibIntrinsic> v;
        for (auto area : {StringIntrinsics, StringLatin1Intrinsics, StringUtf16Intrinsics, SystemIntrinsics,
                          ArraysIntrinsics, ArraysSupportIntrinsics, NumberIntrinsics, CharacterIntrinsics,
                          StringBuilderIntrinsics, MathIntrinsics, ZipIntrinsics, CodingIntrinsics, BitsIntrinsics, FloatParseIntrinsics, Base64Intrinsics, BigIntIntrinsics, UnsafeIntrinsics}) {
            std::span<const LibIntrinsic> s = area();
            v.insert(v.end(), s.begin(), s.end());
        }
        return v;
    }();
    return all;
}

const LibIntrinsic* FindLibIntrinsic(std::string_view owner, std::string_view name, std::string_view desc) {
    for (const LibIntrinsic& e : LibIntrinsics())
        if (e.owner == owner && e.name == name && e.desc == desc)
            return &e;
    return nullptr;
}

} // namespace Rift::Lib
