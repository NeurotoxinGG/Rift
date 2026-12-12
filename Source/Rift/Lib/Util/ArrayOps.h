#pragma once

#include "Rift/Lib/Core/Access.h"

namespace Rift::Lib {

// System.arraycopy with the JDK's checks and messages; raises through t.
void ArrayCopy(VmThread* t, Object* src, i32 srcPos, Object* dst, i32 dstPos, i32 length);

} // namespace Rift::Lib
