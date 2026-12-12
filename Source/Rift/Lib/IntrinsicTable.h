#pragma once

#include "Rift/Lib/Core/Abi.h"

#include <span>

namespace Rift::Lib {

// Every Java method the library implements in C++, with the properties compiled code may rely on to call the
// leaf directly or expand it inline.
std::span<const LibIntrinsic> LibIntrinsics();

// The entry for owner.name+desc, or null.
const LibIntrinsic* FindLibIntrinsic(std::string_view owner, std::string_view name, std::string_view desc);

} // namespace Rift::Lib
