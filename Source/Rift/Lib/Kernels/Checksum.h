#pragma once

// java.util.zip checksums. Crc32 takes and returns the finished value (zlib convention, as CRC32 does);
// Crc32cRaw works on the un-inverted register, as CRC32C.updateBytes does.

#include "Rift/Support/Types.h"

namespace Rift::Lib::Kernels {

u32 Crc32(u32 crc, const u8* p, usize n);
u32 Crc32cRaw(u32 crc, const u8* p, usize n);
u32 Adler32(u32 adler, const u8* p, usize n);

} // namespace Rift::Lib::Kernels
