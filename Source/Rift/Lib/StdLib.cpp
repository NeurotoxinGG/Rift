#include "Rift/Lib/StdLib.h"

#include "Rift/Lib/IntrinsicTable.h"

#include <cstdlib>
#include <string_view>

namespace Rift::Lib {

// RIFT_STDLIB=0 leaves every method to its Java implementation, for comparisons.
void RegisterStdLib(Runtime::Natives& n) {
    if (const char* e = std::getenv("RIFT_STDLIB"); e && std::string_view(e) == "0")
        return;
    for (const LibIntrinsic& e : LibIntrinsics())
        if (!(e.flags & TableOnly))
            n.Register(e.owner, e.name, e.desc, e.native);
}

} // namespace Rift::Lib
