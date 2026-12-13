#pragma once

#include "Rift/HIR/Graph.h"

#include <optional>
#include <span>

namespace Rift {
class Universe;
struct JMethod;
} // namespace Rift

namespace Rift::Opt {

enum class Intrinsic : u16 {
#define X(id, kind) id,
#include "Rift/Opt/Intrinsics.def"
#undef X
    Count
};

const char* IntrinsicName(Intrinsic id);
// True for intrinsics that may throw (the HIR op is IntrinsicGuard).
bool IntrinsicMayThrow(Intrinsic id);
// The intrinsic a resolved method implements, if any.
std::optional<Intrinsic> FindIntrinsic(Universe& u, const JMethod* m);

// True for Unsafe accessors that become raw memory ops.
bool IsUnsafeAccess(Universe& u, const JMethod* m);
// Set in the aux of a RawStore, beside its type, when a full fence must follow it.
inline constexpr u64 RawFence = 0x100;

// Evaluates an intrinsic over constant operand bits (canonical HIR constant encoding). No value when the call
// would throw.
std::optional<u64> FoldIntrinsic(Intrinsic id, std::span<const u64> args);

struct IntrinsifyStats {
    u32 calls = 0;
    u32 unsafe = 0;
    u32 boxes = 0;
};

// Replaces calls of intrinsic methods with Intrinsic values, and Unsafe memory accessors with raw memory ops.
IntrinsifyStats Intrinsify(HIR::Graph& g);

} // namespace Rift::Opt
