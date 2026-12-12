#pragma once

#include "Rift/Support/Types.h"

namespace Rift::HIR {

namespace OpFlag {
enum : u8 {
    Pure = 1 << 0,
    Read = 1 << 1,
    Effect = 1 << 2,
    MayThrow = 1 << 3,
    Terminator = 1 << 4,
    Guard = Pure | MayThrow | 1 << 5,
    Alloc = Effect | MayThrow | 1 << 6,
    Call = Read | Effect | MayThrow | 1 << 7,
};
}

enum class Op : u8 {
#define X(name, flags) name,
#include "Rift/HIR/Opcodes.def"
#undef X
    Count
};

inline constexpr u8 OpFlags[] = {
#define X(name, flags) [] { using namespace OpFlag; return u8(flags); }(),
#include "Rift/HIR/Opcodes.def"
#undef X
};

constexpr bool IsPure(Op op) { return OpFlags[u8(op)] & OpFlag::Pure; }
constexpr bool MayThrow(Op op) { return OpFlags[u8(op)] & OpFlag::MayThrow; }
constexpr bool IsTerminator(Op op) { return OpFlags[u8(op)] & OpFlag::Terminator; }
constexpr bool HasEffect(Op op) { return OpFlags[u8(op)] & OpFlag::Effect; }
constexpr bool ReadsMemory(Op op) { return OpFlags[u8(op)] & OpFlag::Read; }
constexpr bool IsGuard(Op op) { return (OpFlags[u8(op)] & OpFlag::Guard) == OpFlag::Guard; }
constexpr bool IsInvoke(Op op) { return op >= Op::InvokeStatic && op <= Op::InvokeHandle; }

const char* OpName(Op op);

enum class Cond : u8 { Eq, Ne, Lt, Ge, Gt, Le, Below, AboveEq, Above, BelowEq };

constexpr Cond Negate(Cond c) {
    constexpr Cond table[] = {Cond::Ne,      Cond::Eq,    Cond::Ge,      Cond::Lt,    Cond::Le,
                              Cond::Gt,      Cond::AboveEq, Cond::Below, Cond::BelowEq, Cond::Above};
    return table[u8(c)];
}

constexpr Cond Swap(Cond c) {
    constexpr Cond table[] = {Cond::Eq,    Cond::Ne,    Cond::Gt,      Cond::Le,    Cond::Lt,
                              Cond::Ge,    Cond::Above, Cond::BelowEq, Cond::Below, Cond::AboveEq};
    return table[u8(c)];
}

const char* CondName(Cond c);

// Compare aux layout: low bits hold the Cond; for float operands this bit makes the result true when unordered.
inline constexpr u64 CompareUnordered = 0x80;
constexpr Cond CompareCond(u64 aux) { return Cond(aux & 0x7f); }

} // namespace Rift::HIR
