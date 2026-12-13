#pragma once

// Views of String value arrays: Latin-1 bytes or UTF-16 code units in platform order.

#include "Rift/Lib/Core/Access.h"

namespace Rift::Lib {

RIFT_INLINE u8* L1(Array* a) { return Bytes(a); }
RIFT_INLINE u16* U16(Array* a) { return reinterpret_cast<u16*>(Bytes(a)); }
RIFT_INLINE i32 Units16(Array* a) { return Len(a) >> 1; }

} // namespace Rift::Lib
