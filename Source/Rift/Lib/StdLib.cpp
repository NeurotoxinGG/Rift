#include "Rift/Lib/StdLib.h"

#include "Rift/Lib/IntrinsicTable.h"

#include <cstdlib>
#include <string_view>

namespace Rift::Lib {

// RIFT_STDLIB=0 leaves every method to its Java implementation, for comparisons; RIFT_STDLIB=all also registers
// the table-only entries, to test them against the JDK.
void RegisterStdLib(Runtime::Natives& n) {
    const char* env = std::getenv("RIFT_STDLIB");
    std::string_view mode = env ? env : "";
    if (mode == "0")
        return;
    for (const LibIntrinsic& e : LibIntrinsics())
        if (!(e.flags & TableOnly) || mode == "all") {
            n.Register(e.owner, e.name, e.desc, e.native);
            // Library natives allocate and throw through the VM, which takes the lock for what needs it.
            n.Leaf(e.native);
        }
}

} // namespace Rift::Lib
