#include "Rift/Runtime/NativeSupport.h"

namespace Rift::Runtime {

bool Natives::CallJni(VmThread&, JMethod*, const u64*, u32, u64&) { return false; }

bool Natives::OnLibraryLoaded(VmThread&, void*) { return true; }

} // namespace Rift::Runtime
