#pragma once

namespace Rift {

// With RIFT_BOOT_TRACE set, prints the milliseconds since the first mark and the mark's name to stderr.
void BootMark(const char* what);

} // namespace Rift
