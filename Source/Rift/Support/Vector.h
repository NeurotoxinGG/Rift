#pragma once

#include "Rift/Support/Types.h"

namespace Rift {

// Operations on 256-bit vectors of eight int or four long lanes, shared by HIR and MIR. An encoded operation keeps
// a shift count in bits 8-15.
enum class VecOp : u8 {
    Add32, Add64, Sub32, Sub64, Mul32, And, Or, Xor,
    Shl32, Sar32, Shr32, Shl64, Shr64, // by the encoded count
    Splat32, Splat64,                  // a scalar in every lane
    SExtLo, SExtHi,                    // the low or high four int lanes sign-extended to longs
    Iota32,                            // 0, 1, ..., 7
    RedAdd32, RedAdd64, RedAnd, RedOr, RedXor32, RedXor64, RedAnd64, RedOr64, // all lanes into a scalar
};

constexpr u64 EncodeVec(VecOp op, u8 count = 0) { return u64(op) | u64(count) << 8; }
constexpr VecOp DecodeVec(u64 e) { return VecOp(e & 0xff); }
constexpr u8 VecCount(u64 e) { return u8(e >> 8); }

} // namespace Rift
