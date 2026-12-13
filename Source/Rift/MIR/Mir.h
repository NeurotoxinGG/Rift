#pragma once

#include "Rift/Support/Types.h"

#include <string>
#include <string_view>
#include <vector>

namespace Rift::MIR {

using ValueId = u32;
using BlockId = u32;
constexpr u32 None = ~0u;

enum class Ty : u8 { Void, I32, I64, F32, F64, V256 };

inline bool IsFloat(Ty t) { return t == Ty::F32 || t == Ty::F64; }
inline bool IsWide(Ty t) { return t == Ty::I64 || t == Ty::F64; }

enum class Cond : u8 { Eq, Ne, Lt, Ge, Gt, Le, Below, AboveEq, Above, BelowEq, Unordered, Ordered };

// Memory access kinds for Load (size in bytes and whether the value is sign-extended into its type).
enum class Mem : u8 { U8, I8, U16, I16, U32, I32, U64, F32, F64, V256 };

inline u8 MemSize(Mem m) {
    switch (m) {
    case Mem::U8:
    case Mem::I8:
        return 1;
    case Mem::U16:
    case Mem::I16:
        return 2;
    case Mem::U32:
    case Mem::I32:
    case Mem::F32:
        return 4;
    case Mem::V256:
        return 32;
    default:
        return 8;
    }
}

enum class Op : u8 {
    Param,     // block parameter
    Thread,    // the VmThread* the function was entered with
    Args,      // incoming argument imm after the thread: 0-2 in rdx, r8, r9, the rest on the stack
    Const,     // imm (float constants hold their bits)
    Sym,       // I64 address imm of the relocatable symbol sym; never folded into other instructions
    StackAddr, // address of a frame area of imm bytes, distinct per instruction
    Add, Sub, Mul, And, Or, Xor, Shl, Sar, Shr,
    SDiv, SRem, // Java semantics: MIN / -1 == MIN, MIN % -1 == 0; divisor is never zero
    Neg,
    Clz, Ctz, Popcnt, // of the operand's width; I32 result
    Bswap,
    Rotl, Rotr,
    UDiv, URem,         // divisor is never zero
    MulHigh, UMulHigh,  // high half of the full product
    FAdd, FSub, FMul, FDiv, FNeg, FSqrt,
    FRound,       // imm: 0 nearest-even, 1 floor, 2 ceil, 3 toward zero; needs SSE4.1
    FFma,         // a * b + c with one rounding; needs FMA
    FMin, FMax,   // Java semantics: NaN wins, -0.0 < +0.0
    Cmp,  // integer or reference compare of a, b by cond; I32 0/1 result
    FCmp, // float compare; Unordered/Ordered test for NaN, others are false on NaN
    Select, // a ? b : c
    SExt8, SExt16, ZExt8, ZExt16, Bool, // canonicalize the low bits of an I32
    SExt32, // I32 -> I64
    ZExt32, // I32 -> I64
    Trunc,  // I64 -> I32
    IToF,   // I32/I64 (operand type) -> F32/F64
    FToI,   // F32/F64 -> I32/I64, saturating with NaN -> 0
    FToF,   // F32 <-> F64
    BitsToF, FToBits,
    Load,  // [a + b * scale + imm] with b optional; mem and scale in aux
    Store, // [a + b * scale + imm] = c
    Call,  // native call of the function at imm (the symbol sym when set) with operands as arguments; I64 or Void result
    CallInd, // native call of the function operand 0 points to, with the remaining operands as arguments
    Vec,     // AVX2 operation imm, an encoded VecOp, on V256 values; reductions give I32/I64
    Cas,     // atomic compare-and-exchange at address a: b expected, c new; the old value, I32 or I64
    Fence,   // full memory barrier
    // Terminators.
    Jump, Branch, Switch, Ret, Trap,
};

inline bool IsTerminator(Op op) { return op >= Op::Jump; }

// The imm of a Call to the function being compiled, entered directly.
constexpr i64 SelfCall = -1;

// Flags in the imm of a CallInd that calls a C function with a native signature (JNI).
constexpr i64 CallXmmArgs = 1;  // the first four arguments go to xmm0-3 as well, for parameters that are floats
constexpr i64 CallFpResult = 2; // the result comes back in xmm0
// Operand 1, not an argument, is the thread's register save area: before the call the callee-saved registers go
// there and the stack pointer right after them (at +256), then 0 (the safe state) goes to the 32-bit word at the
// signed offset in bits 32-63 from it. A collector may then run while the callee does.
constexpr i64 CallEntersSafe = 4;

struct Inst {
    Op op;
    Ty ty;
    Cond cond = Cond::Eq;
    Mem mem = Mem::U64;
    u8 scale = 1;
    BlockId block = None;
    u32 operandBegin = 0;
    u32 operandCount = 0;
    i64 imm = 0;
    u32 bci = None;
    u32 sym = None; // index into Function::symbols
};

struct Succ {
    BlockId target;
    u32 argBegin;
    u32 argCount;
};

struct Block {
    std::vector<ValueId> params;
    std::vector<ValueId> insts; // body, terminator last
    std::vector<Succ> succs;
    std::vector<i32> switchKeys; // Switch: succs[0] is the default, succs[i + 1] takes switchKeys[i]
    bool cold = false;
};

class Function {
public:
    std::string name;
    // Names of the runtime entities Sym values and calls refer to, for code that is relocated after compilation.
    std::vector<std::string> symbols;

    u32 Symbol(std::string_view s) {
        for (u32 i = 0; i < symbols.size(); ++i)
            if (symbols[i] == s)
                return i;
        symbols.emplace_back(s);
        return u32(symbols.size() - 1);
    }

    BlockId NewBlock();
    ValueId AddParam(BlockId b, Ty t);
    ValueId Emit(BlockId b, Op op, Ty t, std::initializer_list<ValueId> operands = {}, i64 imm = 0);
    ValueId EmitN(BlockId b, Op op, Ty t, const std::vector<ValueId>& operands, i64 imm = 0);
    // Terminators; edge args follow the successor in order.
    void Jump(BlockId b, BlockId to, const std::vector<ValueId>& args = {});
    void Branch(BlockId b, ValueId cond, BlockId t, BlockId f, const std::vector<ValueId>& targs = {},
                const std::vector<ValueId>& fargs = {});
    void Ret(BlockId b, ValueId v);
    void Trap(BlockId b);
    void AddSucc(BlockId b, BlockId to, const std::vector<ValueId>& args);

    Inst& I(ValueId v) { return m_insts[v]; }
    const Inst& I(ValueId v) const { return m_insts[v]; }
    Block& B(BlockId b) { return m_blocks[b]; }
    const Block& B(BlockId b) const { return m_blocks[b]; }
    u32 InstCount() const { return u32(m_insts.size()); }
    u32 BlockCount() const { return u32(m_blocks.size()); }
    ValueId Operand(ValueId v, u32 i) const { return m_operands[m_insts[v].operandBegin + i]; }
    u32 OperandCount(ValueId v) const { return m_insts[v].operandCount; }
    ValueId EdgeArg(const Succ& s, u32 i) const { return m_edgeArgs[s.argBegin + i]; }
    ValueId Terminator(BlockId b) const { return m_blocks[b].insts.empty() ? None : m_blocks[b].insts.back(); }

    std::string Print() const;

    // Moves each compare used only by a later select or branch in its block to just before that user, so the
    // flags feed it directly.
    void SinkCompares();

private:
    std::vector<Inst> m_insts;
    std::vector<Block> m_blocks;
    std::vector<ValueId> m_operands;
    std::vector<ValueId> m_edgeArgs;
};

} // namespace Rift::MIR
