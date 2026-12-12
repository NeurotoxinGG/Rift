#pragma once

#include "Rift/Support/Types.h"

namespace Rift {
struct JClass;
}

namespace Rift::HIR {

struct Stamp {
    enum : u8 { NonNull = 1, Exact = 2, AlwaysNull = 4 };

    JClass* klass = nullptr;
    u8 flags = 0;

    bool IsNonNull() const { return flags & NonNull; }
    bool IsExact() const { return flags & Exact; }
    bool IsAlwaysNull() const { return flags & AlwaysNull; }
};

} // namespace Rift::HIR
