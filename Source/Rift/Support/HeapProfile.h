#pragma once

#include <cstdio>

namespace Rift {

// RIFT_HEAP_PROFILE: operator new records live bytes per allocating call stack; this prints the largest.
bool HeapProfileEnabled();
void PrintHeapProfile(std::FILE* out, int top);

} // namespace Rift
