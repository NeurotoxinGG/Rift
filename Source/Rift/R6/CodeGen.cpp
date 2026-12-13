#include "Rift/R6/CodeGen.h"

#include "Rift/R6/Cpu.h"
#include "Rift/Support/Assert.h"
#include "Rift/R6/X64.h"
#include "Rift/Support/Vector.h"

#include <algorithm>
#include <cmath>
#include <bit>
#include <format>
#include <cstring>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace Rift::R6 {

using namespace MIR;

namespace {

struct Loc {
    enum Kind : u8 { None, Gp, Fp, Stack, Imm, Area };
    Kind kind = None;
    u8 reg = 0;
    i32 off = 0;
    i64 imm = 0;
    u8 vec = 0; // a 256-bit value: a ymm register or 32 bytes of stack

    bool operator==(const Loc& o) const {
        if (kind != o.kind)
            return false;
        switch (kind) {
        case Gp:
        case Fp:
            return reg == o.reg;
        case Stack:
        case Area:
            return off == o.off;
        case Imm:
            return imm == o.imm;
        default:
            return true;
        }
    }
};

constexpr Gpr Scratch0 = Gpr::R10, Scratch1 = Gpr::R11;
constexpr Xmm FScratch0 = Xmm::X15, FScratch1 = Xmm::X14;

// Allocation order: caller-saved first (free to use), then callee-saved (one push each).
constexpr Gpr GprOrder[] = {Gpr::Rax, Gpr::Rcx, Gpr::Rdx, Gpr::R8,  Gpr::R9,  Gpr::Rbx, Gpr::Rsi,
                            Gpr::Rdi, Gpr::R12, Gpr::R13, Gpr::R14, Gpr::R15, Gpr::Rbp};
constexpr u32 GprCalleeSaved = 1u << u32(Gpr::Rbx) | 1u << u32(Gpr::Rbp) | 1u << u32(Gpr::Rsi) | 1u << u32(Gpr::Rdi) |
                               1u << u32(Gpr::R12) | 1u << u32(Gpr::R13) | 1u << u32(Gpr::R14) | 1u << u32(Gpr::R15);
constexpr u32 GprCallClobber = 1u << u32(Gpr::Rax) | 1u << u32(Gpr::Rcx) | 1u << u32(Gpr::Rdx) | 1u << u32(Gpr::R8) |
                               1u << u32(Gpr::R9);
constexpr u32 XmmAllocatable = 0x3fff; // xmm0-13
constexpr u32 XmmCalleeSaved = 0x3fc0; // xmm6-13 of those
constexpr u32 XmmCallClobber = 0x003f;

Cc IntCc(Cond c) {
    switch (c) {
    case Cond::Eq:
        return Cc::E;
    case Cond::Ne:
        return Cc::NE;
    case Cond::Lt:
        return Cc::L;
    case Cond::Ge:
        return Cc::GE;
    case Cond::Gt:
        return Cc::G;
    case Cond::Le:
        return Cc::LE;
    case Cond::Below:
        return Cc::B;
    case Cond::AboveEq:
        return Cc::AE;
    case Cond::Above:
        return Cc::A;
    default:
        return Cc::BE;
    }
}

bool FitsI32(i64 v) { return v >= INT32_MIN && v <= INT32_MAX; }

Alu AluOf(Op op) {
    switch (op) {
    case Op::Add: return Alu::Add;
    case Op::Sub: return Alu::Sub;
    case Op::And: return Alu::And;
    case Op::Or: return Alu::Or;
    default: return Alu::Xor;
    }
}

// The condition that holds with the operands of a compare swapped.
Cc SwapCc(Cc c) {
    switch (c) {
    case Cc::L: return Cc::G;
    case Cc::G: return Cc::L;
    case Cc::LE: return Cc::GE;
    case Cc::GE: return Cc::LE;
    case Cc::B: return Cc::A;
    case Cc::A: return Cc::B;
    case Cc::BE: return Cc::AE;
    case Cc::AE: return Cc::BE;
    default: return c;
    }
}

// I32 values live zero-extended in 64-bit registers, so a 32-bit constant is held as its unsigned bits; any of
// them encodes as the imm32 of a 32-bit instruction.
bool ImmFits(i64 v, bool w64) { return w64 ? FitsI32(v) : true; }

class Gen {
public:
    Gen(const Function& f, std::string& error) : F(f), m_error(error) {}

    bool Run(std::vector<u8>& out, CodeStats* stats);

private:
    void Order();
    void Number();
    void Liveness();
    void Allocate();
    void Fuse();
    void LocalRegisters();
    void Layout();
    void Emit();
    void EmitBlock(BlockId b, BlockId next);
    u32 m_coldStart = 0;
    void EmitInst(ValueId v);
    void EmitTerminator(BlockId b, ValueId v, BlockId next);
    void EmitEdge(BlockId from, u32 succ);
    // Edges passing the same constants to a block's parameters share their moves in a pad laid out just before it.
    struct Pad {
        Label label;
        std::vector<std::pair<u32, i64>> moves; // parameter, constant
    };
    std::vector<Pad> m_pads;
    std::vector<i32> m_padOf;                  // per block
    std::vector<std::vector<u8>> m_padUser;    // per block and successor
    void Pads();
    Label EdgeLabel(BlockId from, u32 succ) const {
        BlockId t = F.B(from).succs[succ].target;
        return !m_padUser[from].empty() && m_padUser[from][succ] ? m_pads[m_padOf[t]].label : m_labels[t];
    }
    void EmitReturn();

    // Constants are rebuilt at each use, a wide one from the literals.
    bool Remat(ValueId v) const { return F.I(v).op == Op::StackAddr || F.I(v).op == Op::Const; }
    bool Needed(ValueId v) const { return F.I(v).ty != Ty::Void && !Remat(v); }
    Loc L(ValueId v) const {
        if (m_inInst && !m_local.empty())
            if (auto it = m_local.find(u64(v) << 32 | m_emitBlock); it != m_local.end())
                for (const LocalReg& s : it->second)
                    if (s.lo <= m_emitPos && m_emitPos <= s.hi)
                        return Loc{Loc::Gp, s.reg};
        return m_loc[v];
    }
    Mem StackMem(i32 off) const { return At(Gpr::Rsp, off); }

    void ToGpr(Gpr dst, const Loc& src);
    void FromGpr(const Loc& dst, Gpr src);
    void ToXmm(Xmm dst, const Loc& src, bool dbl);
    void FromXmm(const Loc& dst, Xmm src, bool dbl);
    Gpr GprOf(ValueId v, Gpr scratch);
    Xmm XmmOf(ValueId v, Xmm scratch);
    Gpr DestGpr(ValueId v) { return L(v).kind == Loc::Gp ? Gpr(L(v).reg) : Scratch0; }
    Xmm DestXmm(ValueId v) { return L(v).kind == Loc::Fp ? Xmm(L(v).reg) : FScratch0; }
    void FinishGpr(ValueId v, Gpr r) {
        if (L(v).kind != Loc::Gp || Gpr(L(v).reg) != r)
            FromGpr(L(v), r);
    }
    void FinishXmm(ValueId v, Xmm r) {
        if (L(v).kind != Loc::Fp || Xmm(L(v).reg) != r)
            FromXmm(L(v), r, F.I(v).ty == Ty::F64);
    }
    Xmm VecOf(ValueId v, Xmm scratch) {
        const Loc& l = L(v);
        if (l.kind == Loc::Fp)
            return Xmm(l.reg);
        A.VLoadU(scratch, StackMem(l.off));
        return scratch;
    }
    void FinishVec(ValueId v, Xmm r) {
        const Loc& l = L(v);
        if (l.kind == Loc::Fp)
            A.VMov(Xmm(l.reg), r);
        else if (l.kind == Loc::Stack)
            A.VStoreU(StackMem(l.off), r);
    }
    void EmitVector(ValueId v);
    Mem Address(ValueId v);
    Cc Compare(ValueId c, bool& floatEq, bool& floatNe);
    void ParallelMove(std::vector<std::pair<Loc, Loc>> moves);
    void MoveOne(const Loc& dst, const Loc& src);

    const Function& F;
    std::string& m_error;
    std::vector<Reloc> m_relocs;
    // Call targets read from a table after the code: the address, or a symbol's relocated one, and each call's
    // displacement to its entry.
    std::vector<std::pair<i64, u32>> m_literals;
    std::vector<std::pair<u32, u32>> m_literalUses;
    u32 m_literalBase = 0;
    std::vector<std::pair<u32, u32>> m_callSites;
    std::map<std::pair<i64, u32>, u32> m_literalIndex;
    u32 Literal(i64 value, u32 sym) {
        auto [it, fresh] = m_literalIndex.try_emplace({value, sym}, u32(m_literals.size()));
        if (fresh)
            m_literals.push_back({value, sym});
        return it->second;
    }
    void CallLiteral(i64 target, u32 sym) { m_literalUses.push_back({A.CallRip(), Literal(target, sym)}); }
    // Points the [rip] operand of the instruction just emitted, which ends in its displacement, at a literal.
    void UseLiteral(i64 value, u32 sym = None) { m_literalUses.push_back({A.Offset() - 4, Literal(value, sym)}); }
    // A 64-bit constant or symbol the function needs more than once comes from the literals: a literal used once
    // would cost more than a movabs.
    std::map<std::pair<i64, u32>, u32> m_constCount;
    bool Pooled(i64 value, u32 sym = None) const {
        auto it = m_constCount.find({value, sym});
        return it != m_constCount.end() && it->second >= 2;
    }
    static bool Wide(i64 v) { return v < INT32_MIN || v > i64(0xffffffff); }
    void MovImm(Gpr dst, i64 imm) {
        if (Wide(imm) && Pooled(imm)) {
            A.Load64(dst, Rip());
            UseLiteral(imm);
        } else {
            A.MovRI(dst, imm);
        }
    }
    Assembler A;
    std::vector<BlockId> m_order;
    std::vector<u32> m_pos;
    std::vector<u32> m_blockStart, m_blockEnd;
    std::vector<u32> m_uses;
    std::vector<u32> m_start, m_end;
    // Live ranges per value, sorted and disjoint: a value holds its location only inside them, so a register is free
    // in the holes, such as the hot code between a definition and its uses in cold blocks laid out at the end.
    std::vector<std::vector<std::pair<u32, u32>>> m_ranges;
    std::vector<BlockId> m_defBlock;
    bool Overlaps(ValueId a, ValueId v) const;
    bool EdgeEmpty(BlockId from, u32 succ) const;
    std::vector<Loc> m_loc;
    std::vector<std::pair<u32, u64>> m_clobbers; // position -> gpr mask | xmm mask << 32
    std::vector<Label> m_labels;
    std::vector<i32> m_areaOffset;
    u32 m_spillSlots = 0;
    // Vector values in registers that live across calls, with the slot each is saved to around them: no ymm
    // register keeps its upper half across a call.
    std::vector<std::pair<ValueId, i32>> m_vecSaves;
    // Values in volatile registers that live across calls in cold blocks, with the slot each is saved to around them.
    std::vector<std::pair<ValueId, i32>> m_coldSaves;
    bool m_hasVec = false;
    Label m_entry;
    u32 m_usedGpr = 0, m_usedXmm = 0;
    u32 m_maxStackArgs = 0;
    u32 m_areaBytes = 0;
    u32 m_frame = 0;   // bytes subtracted from rsp after the pushes
    u32 m_spillBase = 0;
    u32 m_xmmSave = 0;
    std::vector<Gpr> m_pushed;
    std::vector<u32> m_layoutPos;
    std::vector<u8> m_loopHead; // targets of back edges in the layout, aligned for the front end
    // A spilled value can hold a register over a stretch of one block where one is free: from its definition, then
    // stored to its slot when used elsewhere too, or reloaded before its first use there.
    struct LocalReg {
        u32 lo, hi;
        u8 reg;
        bool store;
    };
    std::unordered_map<u64, std::vector<LocalReg>> m_local; // value << 32 | block
    // Spilled values that held a register up to some position before losing it to another value.
    struct Segment {
        ValueId v;
        u32 lo, hi;
        u8 reg;
    };
    std::vector<Segment> m_segs;
    bool Splittable(ValueId v) const { return F.I(v).ty == Ty::I32 || F.I(v).ty == Ty::I64; }
    // Values a block expects in a register on entry, which an edge reloads unless the predecessor ends with it there.
    std::vector<std::vector<std::pair<ValueId, u8>>> m_entryRegs;
    bool HeldAtEnd(ValueId v, BlockId b, u8 reg) const {
        auto it = m_local.find(u64(v) << 32 | b);
        if (it == m_local.end())
            return false;
        u32 end = m_blockEnd[b] + 1;
        for (const LocalReg& s : it->second)
            if (s.reg == reg && s.lo <= end && end <= s.hi)
                return true;
        return false;
    }
    bool EntryReload(BlockId from, BlockId to, ValueId v, u8 reg) const {
        return m_defBlock[v] == to || !HeldAtEnd(v, from, reg);
    }
    struct Reload {
        u32 pos;
        ValueId v;
        u8 reg;
    };
    std::vector<std::vector<Reload>> m_reloads; // per block
    bool m_inInst = false;
    BlockId m_emitBlock = None;
    u32 m_emitPos = 0;
    ValueId m_skip = None;       // a compare fused into the following branch
    ValueId m_foldedLoad = None; // a load the following compare reads from memory itself
    std::vector<u8> m_fused;
    std::vector<u32> m_emitAt; // where a fused instruction is emitted
    std::vector<std::pair<ValueId, ValueId>> m_rmw; // a store's fused operation and its other operand
};

void Gen::Order() {
    std::vector<u8> seen(F.BlockCount(), 0);
    std::vector<BlockId> post;
    std::vector<std::pair<BlockId, u32>> stack{{0, 0}};
    seen[0] = 1;
    while (!stack.empty()) {
        auto& [b, i] = stack.back();
        const auto& succs = F.B(b).succs;
        if (i < succs.size()) {
            BlockId s = succs[i++].target;
            if (!seen[s]) {
                seen[s] = 1;
                stack.push_back({s, 0});
            }
        } else {
            post.push_back(b);
            stack.pop_back();
        }
    }
    std::reverse(post.begin(), post.end());
    for (BlockId b : post)
        if (!F.B(b).cold)
            m_order.push_back(b);
    // Loop rotation: a header that ends in a branch moves after its last latch, so each iteration runs a single
    // conditional branch at the bottom instead of a jump back to a test at the top.
    std::vector<u32> pos(F.BlockCount(), ~0u);
    for (u32 i = 0; i < m_order.size(); ++i)
        pos[m_order[i]] = i;
    std::vector<u8> moved(F.BlockCount(), 0);
    for (u32 i = u32(m_order.size()); i-- > 0;) {
        BlockId l = m_order[i];
        ValueId term = F.Terminator(l);
        if (term == None || F.I(term).op != Op::Jump)
            continue;
        BlockId h = F.B(l).succs[0].target;
        if (h == 0 || pos[h] == ~0u || pos[h] >= pos[l] || moved[h])
            continue;
        ValueId ht = F.Terminator(h);
        if (ht == None || F.I(ht).op != Op::Branch)
            continue;
        moved[h] = 1;
        m_order.erase(m_order.begin() + pos[h]);
        m_order.insert(m_order.begin() + pos[l], h); // l shifted down by one, so h lands right after it
        for (u32 k = 0; k < m_order.size(); ++k)
            pos[m_order[k]] = k;
        i = pos[l];
    }
    for (BlockId b : post)
        if (F.B(b).cold)
            m_order.push_back(b);
}

void Gen::Number() {
    m_pos.assign(F.InstCount(), 0);
    m_blockStart.assign(F.BlockCount(), 0);
    m_blockEnd.assign(F.BlockCount(), 0);
    m_uses.assign(F.InstCount(), 0);
    m_defBlock.assign(F.InstCount(), None);
    u32 p = 2;
    for (BlockId b : m_order) {
        const Block& blk = F.B(b);
        m_blockStart[b] = p;
        for (ValueId v : blk.params) {
            m_pos[v] = p;
            m_defBlock[v] = b;
        }
        p += 2;
        for (ValueId v : blk.insts) {
            m_pos[v] = p;
            m_defBlock[v] = b;
            p += 2;
            for (u32 i = 0; i < F.OperandCount(v); ++i)
                ++m_uses[F.Operand(v, i)];
        }
        m_blockEnd[b] = p - 2;
        for (const Succ& s : blk.succs)
            for (u32 i = 0; i < s.argCount; ++i)
                ++m_uses[F.EdgeArg(s, i)];
    }
}

void Gen::Liveness() {
    u32 n = F.InstCount();
    u32 nb = F.BlockCount();
    // Only values used outside the block defining them take part in the dataflow; they are numbered densely, so
    // the sets stay small however large the function is. A use in another block is always upward exposed.
    std::vector<u32> global(n, None);
    std::vector<ValueId> globals;
    auto use = [&](ValueId o, BlockId b) {
        if (m_defBlock[o] != b && global[o] == None && Needed(o)) {
            global[o] = u32(globals.size());
            globals.push_back(o);
        }
    };
    for (BlockId b : m_order) {
        const Block& blk = F.B(b);
        for (ValueId v : blk.insts)
            for (u32 i = 0; i < F.OperandCount(v); ++i)
                use(F.Operand(v, i), b);
        for (const Succ& s : blk.succs)
            for (u32 i = 0; i < s.argCount; ++i)
                use(F.EdgeArg(s, i), b);
    }
    u32 words = (u32(globals.size()) + 63) / 64;
    std::vector<u64> liveIn(usize(nb) * words, 0), liveOut(usize(nb) * words, 0), gen(usize(nb) * words, 0),
        kill(usize(nb) * words, 0);
    auto set = [&](std::vector<u64>& s, BlockId b, u32 g) { s[usize(b) * words + g / 64] |= 1ull << (g % 64); };
    for (BlockId b : m_order) {
        const Block& blk = F.B(b);
        auto mark = [&](ValueId o) {
            if (global[o] != None && m_defBlock[o] != b)
                set(gen, b, global[o]);
        };
        for (ValueId v : blk.params)
            if (global[v] != None)
                set(kill, b, global[v]);
        for (ValueId v : blk.insts) {
            for (u32 i = 0; i < F.OperandCount(v); ++i)
                mark(F.Operand(v, i));
            if (global[v] != None)
                set(kill, b, global[v]);
        }
        for (const Succ& s : blk.succs)
            for (u32 i = 0; i < s.argCount; ++i)
                mark(F.EdgeArg(s, i));
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (usize k = m_order.size(); k-- > 0;) {
            BlockId b = m_order[k];
            const Block& blk = F.B(b);
            for (u32 w = 0; w < words; ++w) {
                u64 out = 0;
                for (const Succ& s : blk.succs)
                    out |= liveIn[usize(s.target) * words + w];
                liveOut[usize(b) * words + w] = out;
            }
            for (u32 w = 0; w < words; ++w) {
                u64 in = gen[usize(b) * words + w] |
                         (liveOut[usize(b) * words + w] & ~kill[usize(b) * words + w]);
                if (in != liveIn[usize(b) * words + w]) {
                    liveIn[usize(b) * words + w] = in;
                    changed = true;
                }
            }
        }
    }
    m_start.assign(n, 0);
    m_end.assign(n, 0);
    m_ranges.assign(n, {});
    // Per block, a value is live from its definition (or the block start) to its last use (or past the end when it
    // is live out). Blocks may be laid out before the definitions they use (rotated loops); that falls out naturally.
    std::vector<u32> last(n, 0);
    std::vector<ValueId> touched;
    for (BlockId b : m_order) {
        const Block& blk = F.B(b);
        auto touch = [&](ValueId o, u32 p) {
            if (!Needed(o))
                return;
            if (!last[o])
                touched.push_back(o);
            last[o] = std::max(last[o], p);
        };
        for (ValueId v : blk.params)
            touch(v, m_pos[v]);
        for (ValueId v : blk.insts) {
            for (u32 i = 0; i < F.OperandCount(v); ++i)
                touch(F.Operand(v, i), m_pos[v]);
            touch(v, m_pos[v]);
        }
        for (const Succ& s : blk.succs)
            for (u32 i = 0; i < s.argCount; ++i)
                touch(F.EdgeArg(s, i), m_blockEnd[b]);
        for (u32 w = 0; w < words; ++w)
            for (u64 bits = liveOut[usize(b) * words + w]; bits; bits &= bits - 1)
                touch(globals[w * 64 + u32(std::countr_zero(bits))], m_blockEnd[b] + 1);
        for (ValueId o : touched) {
            u32 lo = m_defBlock[o] == b ? m_pos[o] : m_blockStart[b];
            auto& r = m_ranges[o];
            if (!r.empty() && lo <= r.back().second + 2)
                r.back().second = std::max(r.back().second, last[o]);
            else
                r.push_back({lo, last[o]});
            last[o] = 0;
        }
        touched.clear();
    }
    for (ValueId v = 0; v < n; ++v) {
        if (m_ranges[v].empty()) {
            m_start[v] = m_end[v] = m_pos[v];
        } else {
            m_start[v] = m_ranges[v].front().first;
            m_end[v] = m_ranges[v].back().second;
        }
    }
}

// Whether a and v are live at the same time. An operand whose range ends at the instruction defining the other may
// hand over its register, except to a block parameter, whose value arrives by an edge move.
bool Gen::Overlaps(ValueId a, ValueId v) const {
    const auto& ra = m_ranges[a];
    const auto& rv = m_ranges[v];
    if (ra.empty() || rv.empty())
        return false;
    // v starts after a: a long list of a's ranges is searched for the first one v can meet.
    usize i = 0, j = 0;
    if (ra.size() > 8)
        i = usize(std::lower_bound(ra.begin(), ra.end(), rv.front().first,
                                   [](const auto& x, u32 f) { return x.second < f; }) -
                  ra.begin());
    while (i < ra.size() && j < rv.size()) {
        auto [alo, ahi] = ra[i];
        auto [vlo, vhi] = rv[j];
        if (ahi < vlo) {
            ++i;
        } else if (vhi < alo) {
            ++j;
        } else if (ahi == vlo && vlo == m_pos[v] && F.I(v).op != Op::Param && alo < vlo) {
            ++i;
        } else if (vhi == alo && alo == m_pos[a] && F.I(a).op != Op::Param && vlo < alo) {
            ++j;
        } else {
            return true;
        }
    }
    return false;
}

void Gen::Allocate() {
    u32 n = F.InstCount();
    m_loc.assign(n, Loc{});
    for (BlockId b : m_order)
        for (ValueId v : F.B(b).insts) {
            const Inst& in = F.I(v);
            u64 mask = 0;
            // A call in a cold block keeps no register from anyone: the values it would clobber are saved around it
            // instead, so hot code can keep them in volatile registers.
            if ((in.op == Op::Call || in.op == Op::CallInd) && !F.B(b).cold)
                mask = GprCallClobber | u64(XmmCallClobber) << 32;
            else if (in.op == Op::SDiv || in.op == Op::SRem || in.op == Op::UDiv || in.op == Op::URem ||
                     in.op == Op::MulHigh || in.op == Op::UMulHigh)
                mask = 1u << u32(Gpr::Rax) | 1u << u32(Gpr::Rdx);
            else if (in.op == Op::Cas)
                mask = 1u << u32(Gpr::Rax);
            else if ((in.op == Op::Rotl || in.op == Op::Rotr ||
                      (!Target().bmi2 && (in.op == Op::Shl || in.op == Op::Sar || in.op == Op::Shr))) &&
                     F.I(F.Operand(v, 1)).op != Op::Const)
                mask = 1u << u32(Gpr::Rcx);
            if (mask)
                m_clobbers.push_back({m_pos[v], mask});
            if (in.op == Op::Const && Remat(v))
                m_loc[v] = Loc{Loc::Imm, 0, 0, in.ty == Ty::I32 ? i64(u32(in.imm)) : in.imm};
        }
    std::vector<ValueId> order;
    for (BlockId b : m_order) {
        for (ValueId v : F.B(b).params)
            order.push_back(v);
        for (ValueId v : F.B(b).insts)
            if (Needed(v))
                order.push_back(v);
    }
    std::stable_sort(order.begin(), order.end(), [&](ValueId a, ValueId b) { return m_start[a] < m_start[b]; });
    auto forbidden = [&](ValueId v) {
        u64 mask = 0;
        for (auto [lo, hi] : m_ranges[v]) {
            auto it = std::upper_bound(m_clobbers.begin(), m_clobbers.end(), std::pair<u32, u64>{lo, ~0ull});
            for (; it != m_clobbers.end() && it->first < hi; ++it)
                mask |= it->second;
        }
        return mask;
    };
    // Values that would rather share a register: edge arguments and their parameters, results and first operands.
    std::vector<std::vector<ValueId>> hints(n);
    for (BlockId b : m_order) {
        const Block& blk = F.B(b);
        for (const Succ& s : blk.succs)
            for (u32 i = 0; i < s.argCount; ++i) {
                ValueId a = F.EdgeArg(s, i), p = F.B(s.target).params[i];
                if (Needed(a)) {
                    hints[a].push_back(p);
                    hints[p].push_back(a);
                }
            }
        for (ValueId v : blk.insts) {
            const Inst& in = F.I(v);
            if (in.operandCount && Needed(v) && in.op != Op::Call && in.op != Op::CallInd && in.op != Op::Load && in.op != Op::Store &&
                Needed(F.Operand(v, 0)))
                hints[v].push_back(F.Operand(v, 0));
        }
    }
    // Fixed registers that save a move: call arguments dying at the call, results of calls and divisions, and an
    // indirect call target kept out of the argument registers.
    std::vector<u8> prefer(n, 0xff);
    std::vector<u32> avoid(n, 0);
    for (BlockId b : m_order)
        for (ValueId v : F.B(b).insts) {
            const Inst& in = F.I(v);
            static constexpr Gpr ArgRegs[] = {Gpr::Rcx, Gpr::Rdx, Gpr::R8, Gpr::R9};
            if (in.op == Op::Call || in.op == Op::CallInd) {
                u32 first = in.op == Op::CallInd;
                u32 count = std::min(in.operandCount - first, 4u);
                for (u32 i = 0; i < count; ++i) {
                    ValueId o = F.Operand(v, first + i);
                    if (Needed(o) && prefer[o] == 0xff && m_end[o] == m_pos[v] && !IsFloat(F.I(o).ty))
                        prefer[o] = u8(ArgRegs[i]);
                    if (first)
                        avoid[F.Operand(v, 0)] |= 1u << u32(ArgRegs[i]);
                }
                if (Needed(v))
                    prefer[v] = u8(Gpr::Rax);
            } else if (in.op == Op::SDiv || in.op == Op::UDiv || in.op == Op::Cas) {
                prefer[v] = u8(Gpr::Rax);
            } else if (in.op == Op::SRem || in.op == Op::URem || in.op == Op::MulHigh || in.op == Op::UMulHigh) {
                prefer[v] = u8(Gpr::Rdx);
            }
        }
    // What keeping each value in a register saves: its definition and uses, ten times more per loop around them, with
    // loops read off the layout's back edges and cold blocks next to free.
    std::vector<float> weight(n, 0.0f);
    struct UseAt {
        u32 pos;
        float w;
        bool reg;
    };
    std::vector<std::vector<UseAt>> usesOf(n);
    std::vector<std::pair<u32, u32>> loops; // layout spans of back edges
    {
        std::vector<u32> layout(F.BlockCount(), ~0u), depth(m_order.size(), 0);
        for (u32 i = 0; i < m_order.size(); ++i)
            layout[m_order[i]] = i;
        for (u32 i = 0; i < m_order.size(); ++i)
            if (!F.B(m_order[i]).cold)
                for (const Succ& s : F.B(m_order[i]).succs)
                    if (layout[s.target] <= i && !F.B(s.target).cold) {
                        loops.push_back({m_blockStart[s.target], m_blockEnd[m_order[i]] + 1});
                        for (u32 k = layout[s.target]; k <= i; ++k)
                            ++depth[k];
                    }
        for (u32 i = 0; i < m_order.size(); ++i) {
            const Block& blk = F.B(m_order[i]);
            float f = blk.cold ? 0.01f : float(std::pow(10.0, std::min(depth[i], 4u)));
            for (ValueId v : blk.params)
                weight[v] += f;
            for (ValueId v : blk.insts) {
                weight[v] += f;
                // Terminators other than a branch read their operands where they live, not from a register.
                bool reg = !IsTerminator(F.I(v).op) || F.I(v).op == Op::Branch;
                for (u32 k = 0; k < F.I(v).operandCount; ++k) {
                    weight[F.Operand(v, k)] += f;
                    usesOf[F.Operand(v, k)].push_back({m_pos[v], f, reg});
                }
            }
            for (const Succ& s : blk.succs)
                for (u32 k = 0; k < s.argCount; ++k) {
                    weight[F.EdgeArg(s, k)] += f;
                    usesOf[F.EdgeArg(s, k)].push_back({m_blockEnd[m_order[i]] + 1, f, false});
                }
        }
    }
    std::vector<std::vector<BlockId>> preds(F.BlockCount());
    for (BlockId b : m_order)
        for (const Succ& sc : F.B(b).succs)
            preds[sc.target].push_back(b);
    // Where a value losing its register at s keeps it up to: its last use before s, but not into a loop that runs
    // past s, whose back edge would reload it on every trip. Zero when the uses kept are not worth the reloads on
    // the edges entering the segment from outside.
    auto SegmentEnd = [&](ValueId x, u32 s) -> u32 {
        u32 start = m_start[x], last = 0;
        auto lastBefore = [&](u32 limit) {
            u32 l = 0;
            for (const UseAt& u : usesOf[x])
                if (u.reg && u.pos < limit)
                    l = std::max(l, u.pos);
            return l;
        };
        last = lastBefore(s);
        for (bool again = true; again && last >= start;) {
            again = false;
            for (auto [hlo, hhi] : loops)
                if (hlo <= last && last <= hhi && hhi >= s && hlo >= start) {
                    last = lastBefore(hlo);
                    again = true;
                    break;
                }
        }
        if (last < start || last == 0)
            return 0;
        u32 kept = 0, edges = 0;
        for (const UseAt& u : usesOf[x])
            if (u.reg && u.pos >= start && u.pos <= last)
                ++kept;
        auto it = std::lower_bound(m_order.begin(), m_order.end(), start,
                                   [&](BlockId b, u32 p) { return m_blockStart[b] < p; });
        for (; it != m_order.end() && m_blockStart[*it] <= last; ++it) {
            BlockId b = *it;
            bool in = m_defBlock[x] == b ? F.I(x).op == Op::Param
                                         : std::any_of(m_ranges[x].begin(), m_ranges[x].end(), [&](const auto& r) {
                                               return r.first <= m_blockStart[b] && m_blockStart[b] <= r.second;
                                           });
            if (in)
                for (BlockId p : preds[b])
                    edges += m_blockEnd[p] + 1 < start || m_blockEnd[p] + 1 > last;
        }
        return kept > 2 * edges ? last : 0;
    };
    std::vector<ValueId> active;
    auto spill = [&](ValueId v) {
        bool vec = F.I(v).ty == Ty::V256;
        m_loc[v] = Loc{Loc::Stack, 0, i32(m_spillSlots * 8), 0, u8(vec)};
        m_spillSlots += vec ? 4 : 1;
    };
    for (ValueId v : order) {
        bool vec = F.I(v).ty == Ty::V256;
        bool fp = IsFloat(F.I(v).ty) || vec;
        std::erase_if(active, [&](ValueId a) { return m_end[a] < m_start[v]; });
        // Registers held by values live at the same time as v, and how many such values hold each.
        u32 busy = 0;
        u8 holders[16] = {};
        for (ValueId a : active) {
            const Loc& l = m_loc[a];
            if ((l.kind == Loc::Fp) != fp || !Overlaps(a, v))
                continue;
            busy |= 1u << l.reg;
            ++holders[l.reg];
        }
        u64 bad = forbidden(v);
        u32 badMask = vec ? 0 : fp ? u32(bad >> 32) : u32(bad);
        i32 pick = -1;
        if (!fp && prefer[v] != 0xff && !((badMask | busy) >> prefer[v] & 1))
            pick = prefer[v];
        for (ValueId h : hints[v]) {
            if (pick >= 0)
                break;
            const Loc& l = m_loc[h];
            if ((l.kind == Loc::Fp) != fp || (l.kind != Loc::Gp && l.kind != Loc::Fp))
                continue;
            u32 r = l.reg;
            if (!((badMask | busy) >> r & 1) && (!fp || (XmmAllocatable >> r & 1))) {
                pick = i32(r);
                break;
            }
        }
        if (pick >= 0) {
        } else if (fp) {
            for (u32 r = 0; r < 14; ++r)
                if (!((badMask | busy) >> r & 1) && (XmmAllocatable >> r & 1)) {
                    // Prefer volatile registers for intervals that cross no call.
                    pick = i32(r);
                    break;
                }
        } else {
            for (u32 pass = 0; pass < 2 && pick < 0; ++pass)
                for (Gpr g : GprOrder) {
                    u32 r = u32(g);
                    if (!((badMask | busy | (pass ? 0 : avoid[v])) >> r & 1)) {
                        pick = i32(r);
                        break;
                    }
                }
        }
        if (pick < 0) {
            // Spill the cheapest of this value and the overlapping ones that alone hold a register it could take;
            // between equals, the one that ends last.
            // A victim keeps its register up to its last use before v, so only its later uses count against it.
            auto cost = [&](ValueId a) {
                if (a == v || !Splittable(a))
                    return weight[a];
                float c = 0;
                // An earlier use in a loop around v reloads on every trip.
                for (const UseAt& u : usesOf[a])
                    if (u.pos >= m_start[v] || std::any_of(loops.begin(), loops.end(), [&](const auto& l) {
                            return l.first <= u.pos && m_start[v] <= l.second;
                        }))
                        c += u.w;
                return c;
            };
            // Costs per position held: a short-lived temporary frees its register soon, while spilling a value
            // that lives on frees one for its whole remaining range.
            auto density = [&](ValueId a, float c) { return c / float(m_end[a] - std::max(m_start[a], m_start[v]) + 1); };
            ValueId victim = None;
            float victimCost = 0;
            for (ValueId a : active) {
                const Loc& l = m_loc[a];
                if ((l.kind == Loc::Fp) != fp || (badMask >> l.reg & 1) || holders[l.reg] != 1 || !Overlaps(a, v))
                    continue;
                if (fp && !(XmmAllocatable >> l.reg & 1))
                    continue;
                float c = density(a, cost(a));
                if (victim == None || c < victimCost || (c == victimCost && m_end[a] > m_end[victim])) {
                    victim = a;
                    victimCost = c;
                }
            }
            float own = density(v, weight[v]);
            if (victim != None && (victimCost < own || (victimCost == own && m_end[victim] > m_end[v]))) {
                pick = m_loc[victim].reg;
                std::erase(active, victim);
                if (Splittable(victim))
                    if (u32 last = SegmentEnd(victim, m_start[v]))
                        m_segs.push_back({victim, m_start[victim], last, u8(pick)});
                spill(victim);
            } else {
                spill(v);
                continue;
            }
        }
        m_loc[v] = Loc{fp ? Loc::Fp : Loc::Gp, u8(pick), 0, 0, u8(vec)};
        active.push_back(v);
        if (fp)
            m_usedXmm |= 1u << pick;
        else
            m_usedGpr |= 1u << pick;
    }
    // Spilled values that are never live together share a slot; the heaviest take the slots nearest rsp, which
    // short displacements reach.
    {
        std::vector<ValueId> spilled;
        for (ValueId v : order)
            if (m_loc[v].kind == Loc::Stack && !m_loc[v].vec)
                spilled.push_back(v);
        std::stable_sort(spilled.begin(), spilled.end(), [&](ValueId a, ValueId b) { return weight[a] > weight[b]; });
        std::vector<std::vector<ValueId>> slots;
        for (ValueId v : spilled) {
            // The entry moves write the thread and arguments before their positions: they share with nothing.
            bool entry = F.I(v).op == Op::Thread || F.I(v).op == Op::Args;
            usize k = entry ? slots.size() : 0;
            if (spilled.size() <= 4096)
                for (; k < slots.size(); ++k)
                    if (std::none_of(slots[k].begin(), slots[k].end(), [&](ValueId a) {
                            return Overlaps(a, v) || Overlaps(v, a) || F.I(a).op == Op::Thread || F.I(a).op == Op::Args;
                        }))
                        break;
            if (spilled.size() > 4096 || k == slots.size()) {
                k = slots.size();
                slots.emplace_back();
            }
            slots[k].push_back(v);
            m_loc[v].off = i32(k * 8);
        }
        m_spillSlots = u32(slots.size());
        for (ValueId v : order)
            if (m_loc[v].kind == Loc::Stack && m_loc[v].vec) {
                m_loc[v].off = i32(m_spillSlots * 8);
                m_spillSlots += 4;
            }
    }
    std::vector<u32> calls;
    for (BlockId b : m_order)
        for (ValueId v : F.B(b).insts)
            if (F.I(v).op == Op::Call || F.I(v).op == Op::CallInd)
                calls.push_back(m_pos[v]);
    for (ValueId v = 0; v < n; ++v) {
        const Loc& l = m_loc[v];
        bool volatileGpr = l.kind == Loc::Gp && (GprCallClobber >> l.reg & 1);
        bool volatileXmm = l.kind == Loc::Fp && (XmmCallClobber >> l.reg & 1);
        if (F.I(v).ty == Ty::V256 || (!volatileGpr && !volatileXmm))
            continue;
        bool across = false;
        for (auto [lo, hi] : m_ranges[v])
            for (u32 c : calls)
                across |= lo < c && c < hi;
        if (across) {
            m_coldSaves.push_back({v, i32(m_spillSlots * 8)});
            ++m_spillSlots;
        }
    }
    for (ValueId v = 0; v < n; ++v) {
        if (F.I(v).ty != Ty::V256)
            continue;
        m_hasVec = true;
        if (m_loc[v].kind != Loc::Fp)
            continue;
        bool across = false;
        for (auto [lo, hi] : m_ranges[v])
            for (u32 c : calls)
                across |= lo < c && c < hi;
        if (across) {
            m_vecSaves.push_back({v, i32(m_spillSlots * 8)});
            m_spillSlots += 4;
        }
    }
}

// Marks the loads read by the compare or operation after them (1), the compares whose flags feed the select or
// branch after them (2), and loads and operations whose result a store puts back in place (3): all are emitted
// later, by their user.
void Gen::Fuse() {
    m_fused.assign(F.InstCount(), 0);
    m_emitAt.assign(F.InstCount(), 0);
    m_rmw.assign(F.InstCount(), {None, None});
    std::vector<ValueId> user(F.InstCount(), None);
    for (BlockId b : m_order) {
        const Block& blk = F.B(b);
        for (usize i = 0; i < blk.insts.size(); ++i) {
            ValueId v = blk.insts[i];
            const Inst& in = F.I(v);
            if (IsTerminator(in.op))
                break;
            usize after = i + 1;
            while (in.op == Op::Load && after < blk.insts.size() && Remat(blk.insts[after]) &&
                   F.I(blk.insts[after]).op == Op::Const)
                ++after;
            if (in.op == Op::Load && m_uses[v] == 1 && after < blk.insts.size()) {
                ValueId c = blk.insts[after];
                const Inst& ci = F.I(c);
                // A compare or an integer operation of the same width takes the load as its memory operand; an
                // operation with a constant keeps the load, which is no larger than loading the constant.
                bool exact = (in.ty == Ty::I32 && (in.mem == MIR::Mem::I32 || in.mem == MIR::Mem::U32)) ||
                             (in.ty == Ty::I64 && in.mem == MIR::Mem::U64);
                bool operand = ci.operandCount >= 2 && (F.Operand(c, 0) == v || F.Operand(c, 1) == v);
                ValueId other = !operand ? v : F.Operand(c, 0) == v ? F.Operand(c, 1) : F.Operand(c, 0);
                bool alu = ci.op == Op::Add || ci.op == Op::Sub || ci.op == Op::And || ci.op == Op::Or ||
                           ci.op == Op::Xor || ci.op == Op::Mul;
                // load; op; store back to the same place: one operation on memory. Not on indexed addresses:
                // back-to-back updates of one element (mark bits) run slower than a separate load and store.
                if (alu && exact && in.operandCount == 1 && ci.op != Op::Mul && ci.ty == in.ty && other != v && m_uses[c] == 1 &&
                    (F.Operand(c, 0) == v || ci.op != Op::Sub)) {
                    usize k = after + 1;
                    while (k < blk.insts.size() && Remat(blk.insts[k]) && F.I(blk.insts[k]).op == Op::Const)
                        ++k;
                    ValueId st = k < blk.insts.size() ? blk.insts[k] : None;
                    bool same = st != None && F.I(st).op == Op::Store && F.I(st).mem == in.mem &&
                                F.I(st).imm == in.imm && F.I(st).scale == in.scale &&
                                F.I(st).operandCount == in.operandCount + 1 &&
                                F.Operand(st, F.I(st).operandCount - 1) == c;
                    for (u32 o = 0; same && o < in.operandCount; ++o)
                        same = F.Operand(st, o) == F.Operand(v, o);
                    if (same) {
                        m_fused[v] = m_fused[c] = 3;
                        user[v] = user[c] = st;
                        m_rmw[st] = {c, other};
                        continue;
                    }
                }
                if (exact && ci.op == Op::Cmp && other != v && (F.Operand(c, 0) == v || F.Operand(c, 1) == v)) {
                    m_fused[v] = 1;
                    user[v] = c;
                    continue;
                }
                if (alu && exact && ci.ty == in.ty && other != v && m_loc[other].kind != Loc::Imm &&
                    (F.Operand(c, 1) == v || ci.op != Op::Sub)) {
                    m_fused[v] = 1;
                    user[v] = c;
                    continue;
                }
            }
            if (in.op == Op::Cmp && m_uses[v] == 1) {
                usize k = i + 1;
                while (k < blk.insts.size() && Remat(blk.insts[k]) && F.I(blk.insts[k]).op == Op::Const)
                    ++k;
                if (k < blk.insts.size()) {
                    ValueId t = blk.insts[k];
                    const Inst& ti = F.I(t);
                    const Loc& d = m_loc[t];
                    auto holds = [&](ValueId x) { return m_loc[x].kind == Loc::Gp && m_loc[x].reg == d.reg; };
                    // The destination is loaded with the else value first, which must not overwrite a compare
                    // operand, unless it already holds that value.
                    auto keeps = [&] {
                        return holds(F.Operand(t, 2)) || (!holds(F.Operand(v, 0)) && !holds(F.Operand(v, 1)));
                    };
                    if (ti.op == Op::Select && F.Operand(t, 0) == v && !IsFloat(ti.ty) && d.kind == Loc::Gp &&
                        m_fused[F.Operand(v, 0)] != 1 && m_fused[F.Operand(v, 1)] != 1 &&
                        Gpr(d.reg) != Scratch0 && Gpr(d.reg) != Scratch1 && keeps() && !holds(F.Operand(t, 1))) {
                        m_fused[v] = 2;
                        user[v] = t;
                    }
                }
            }
            if ((in.op == Op::Cmp || in.op == Op::FCmp) && m_uses[v] == 1 && i + 1 < blk.insts.size()) {
                ValueId t = blk.insts[i + 1];
                if (F.I(t).op == Op::Branch && F.Operand(t, 0) == v) {
                    m_fused[v] = 2;
                    user[v] = t;
                }
            }
        }
    }
    for (BlockId b : m_order) {
        const auto& insts = F.B(b).insts;
        for (usize i = insts.size(); i-- > 0;) {
            ValueId v = insts[i];
            if (m_fused[v])
                m_emitAt[v] = m_fused[user[v]] ? m_emitAt[user[v]] : m_pos[user[v]];
        }
    }
}

void Gen::LocalRegisters() {
    u32 positions = 0;
    for (BlockId b : m_order)
        positions = std::max(positions, m_blockEnd[b] + 4);
    // Which positions each register is taken at, by values or clobbers.
    std::vector<std::vector<u8>> taken(16);
    auto mark = [&](u32 r, u32 lo, u32 hi) {
        auto& t = taken[r];
        if (t.empty())
            t.assign(positions, 0);
        for (u32 p = lo; p <= hi && p < positions; ++p)
            t[p] = 1;
    };
    for (ValueId v = 0; v < F.InstCount(); ++v)
        if (m_loc[v].kind == Loc::Gp)
            for (auto [lo, hi] : m_ranges[v])
                mark(m_loc[v].reg, lo, hi);
    for (auto [p, mask] : m_clobbers)
        for (u32 r = 0; r < 16; ++r)
            if (mask >> r & 1)
                mark(r, p, p);
    // A fused instruction reads its operands where its user is emitted.
    for (BlockId b : m_order)
        for (ValueId v : F.B(b).insts)
            if (m_fused[v])
                for (u32 i = 0; i < F.OperandCount(v); ++i)
                    if (const Loc& l = m_loc[F.Operand(v, i)]; l.kind == Loc::Gp)
                        mark(l.reg, m_pos[v], m_emitAt[v]);
    auto isFree = [&](u32 r, u32 lo, u32 hi) {
        const auto& t = taken[r];
        if (t.empty())
            return true;
        for (u32 p = lo; p <= hi && p < positions; ++p)
            if (t[p])
                return false;
        return true;
    };
    auto spilledInt = [&](ValueId v) {
        return m_loc[v].kind == Loc::Stack && (F.I(v).ty == Ty::I32 || F.I(v).ty == Ty::I64) && !m_fused[v];
    };
    m_reloads.assign(F.BlockCount(), {});
    auto freeMask = [&](u32 lo, u32 hi) {
        u32 mask = 0;
        for (Gpr g : GprOrder)
            if (isFree(u32(g), lo, hi))
                mask |= 1u << u32(g);
        return mask;
    };
    // A callee-saved register not pushed yet costs a push and a pop.
    auto pick = [&](u32 mask) {
        i32 fallback = -1;
        for (Gpr g : GprOrder) {
            u32 r = u32(g);
            if (!(mask >> r & 1))
                continue;
            if (!(GprCalleeSaved >> r & 1) || (m_usedGpr >> r & 1))
                return u32(r);
            if (fallback < 0)
                fallback = i32(r);
        }
        return u32(fallback);
    };
    // A call in a cold block clobbers volatile registers without marking them, so no stretch spans one there.
    std::vector<std::vector<u32>> coldCalls(F.BlockCount());
    std::vector<u32> preds(F.BlockCount(), 0), solePred(F.BlockCount(), None);
    for (BlockId b : m_order) {
        const Block& blk = F.B(b);
        for (ValueId v : blk.insts)
            if ((F.I(v).op == Op::Call || F.I(v).op == Op::CallInd) && blk.cold)
                coldCalls[b].push_back(m_pos[v]);
        for (const Succ& sc : blk.succs) {
            ++preds[sc.target];
            solePred[sc.target] = b;
        }
    }
    auto crossesCall = [&](BlockId b, u32 from, u32 to) {
        return std::any_of(coldCalls[b].begin(), coldCalls[b].end(), [&](u32 c) { return from <= c && c < to; });
    };
    std::vector<u8> done(F.BlockCount(), 0);
    std::unordered_map<u64, u32> lastPoint; // value << 32 | block -> its last use or definition there
    // Segments from the allocator become pieces per block. One reaching a block start has the edges in reload it;
    // one in a volatile register reloads after each call in a cold block.
    std::unordered_set<u64> segmented;
    for (const Segment& sg : m_segs) {
        ValueId x = sg.v;
        if (m_fused[x])
            continue;
        bool entry = F.I(x).op == Op::Thread || F.I(x).op == Op::Args || F.I(x).op == Op::Param;
        for (auto [rlo, rhi] : m_ranges[x]) {
            u32 lo = std::max(rlo, sg.lo), hi = std::min(rhi, sg.hi);
            if (lo > hi)
                continue;
            auto it = std::upper_bound(m_order.begin(), m_order.end(), lo,
                                       [&](u32 p, BlockId b) { return p < m_blockStart[b]; });
            if (it != m_order.begin())
                --it;
            for (; it != m_order.end() && m_blockStart[*it] <= hi; ++it) {
                BlockId b = *it;
                u32 a = std::max(lo, m_blockStart[b]), c = std::min(hi, m_blockEnd[b] + 1);
                if (a > c)
                    continue;
                mark(sg.reg, a, c);
                u64 key = u64(x) << 32 | b;
                bool def = m_defBlock[x] == b && a == m_pos[x] && !entry;
                m_local[key].push_back(LocalReg{a, c, sg.reg, def});
                lastPoint[key] = c;
                segmented.insert(key);
                if (!(GprCalleeSaved >> sg.reg & 1))
                    for (u32 call : coldCalls[b])
                        if (a < call && call < c)
                            m_reloads[b].push_back({call + 1, x, sg.reg});
            }
        }
    }
    std::unordered_map<ValueId, std::vector<u32>> uses;
    std::vector<ValueId> seen;
    for (BlockId b : m_order) {
        const Block& blk = F.B(b);
        uses.clear();
        seen.clear();
        auto use = [&](ValueId o, u32 at) {
            if (!spilledInt(o))
                return;
            auto [it, fresh] = uses.try_emplace(o);
            if (fresh)
                seen.push_back(o);
            it->second.push_back(at);
        };
        for (ValueId v : blk.insts) {
            const Inst& in = F.I(v);
            // Of a terminator, only a branch's condition: edge moves read the slots. A fused instruction reads its
            // operands where its user is emitted.
            if (IsTerminator(in.op) && in.op != Op::Branch)
                continue;
            for (u32 i = 0; i < (in.op == Op::Branch ? 1u : in.operandCount); ++i)
                use(F.Operand(v, i), m_fused[v] ? m_emitAt[v] : m_pos[v]);
        }
        for (ValueId o : seen) {
            std::vector<u32>& at = uses[o];
            std::sort(at.begin(), at.end());
            bool hasSeg = segmented.contains(u64(o) << 32 | b);
            if (hasSeg) {
                const auto& pieces = m_local[u64(o) << 32 | b];
                std::erase_if(at, [&](u32 p) {
                    return std::any_of(pieces.begin(), pieces.end(),
                                       [&](const LocalReg& s) { return s.lo <= p && p <= s.hi; });
                });
                if (at.empty())
                    continue;
            }
            // Params sit at the start; the entry moves write the thread and arguments straight to their slots.
            bool entry = F.I(o).op == Op::Thread || F.I(o).op == Op::Args;
            bool defHere = m_defBlock[o] == b && m_pos[o] != m_blockStart[b] && !entry && !hasSeg;
            // From the only predecessor, the register the value ends there in carries on into this block.
            // It may pass through a few blocks that do not use it on the way.
            i32 inherit = -1;
            BlockId p = solePred[b];
            std::vector<BlockId> through;
            u32 throughMask = ~0u;
            auto single = [&](BlockId x) { return preds[x] == 1 && solePred[x] != None && done[solePred[x]]; };
            if (!defHere && !hasSeg && single(b) && m_defBlock[o] != b)
                while (through.size() < 4 && !lastPoint.contains(u64(o) << 32 | p) && m_defBlock[o] != p &&
                       single(p) && !crossesCall(p, m_blockStart[p], m_blockEnd[p] + 2)) {
                    throughMask &= freeMask(m_blockStart[p], m_blockEnd[p] + 1);
                    through.push_back(p);
                    p = solePred[p];
                }
            if (!defHere && !hasSeg && single(b) && m_defBlock[o] != b && throughMask)
                if (auto lp = lastPoint.find(u64(o) << 32 | p); lp != lastPoint.end()) {
                    u32 from = lp->second, end = m_blockEnd[p] + 1;
                    bool def = m_defBlock[o] == p && m_pos[o] == from;
                    auto found = m_local.find(u64(o) << 32 | p);
                    LocalReg* last = found == m_local.end() ? nullptr : &found->second.back();
                    // Another successor may have carried it to the end already.
                    bool carried = last && last->hi == end;
                    bool open = last && (last->hi == from || carried);
                    u32 mask = (open ? 1u << last->reg : ~0u) & freeMask(m_blockStart[b], at.front()) &
                               (carried ? ~0u : freeMask(open ? from + 1 : from, end)) & throughMask;
                    if (mask && !crossesCall(p, from, end + 1)) {
                        u32 r = open ? last->reg : pick(mask);
                        mark(r, from, end);
                        m_usedGpr |= 1u << r;
                        for (BlockId t : through) {
                            mark(r, m_blockStart[t], m_blockEnd[t] + 1);
                            m_local[u64(o) << 32 | t].push_back(LocalReg{m_blockStart[t], m_blockEnd[t] + 1, u8(r), false});
                            lastPoint[u64(o) << 32 | t] = m_blockStart[t];
                        }
                        if (open) {
                            last->hi = end;
                        } else {
                            // A definition with no use in its block stores for the other paths; a use reloads.
                            m_local[u64(o) << 32 | p].push_back(LocalReg{from, end, u8(r), def});
                            if (!def)
                                m_reloads[p].push_back({from, o, u8(r)});
                        }
                        inherit = i32(r);
                    }
                }
            // Stretches from the definition, the block start or a use through the following uses, as long as one
            // register stays free over them all; each ends where none does.
            std::vector<u32> points;
            if (defHere)
                points.push_back(m_pos[o]);
            else if (inherit >= 0)
                points.push_back(m_blockStart[b]);
            points.insert(points.end(), at.begin(), at.end());
            lastPoint[u64(o) << 32 | b] = std::max(lastPoint[u64(o) << 32 | b], points.back());
            for (usize i = 0; i < points.size();) {
                u32 lo = points[i];
                bool first = i == 0 && (defHere || inherit >= 0);
                u32 mask = first && inherit >= 0 ? 1u << inherit : freeMask(lo, lo);
                usize j = i;
                while (j + 1 < points.size()) {
                    u32 from = points[j], to = points[j + 1];
                    if (crossesCall(b, from, to))
                        break;
                    u32 m = mask & freeMask(from, to);
                    if (!m)
                        break;
                    mask = m;
                    ++j;
                }
                usize count = j - i + 1 - (first ? 1 : 0);
                u32 hi = points[j];
                i = j + 1;
                if (!mask || count < (first ? 1u : 2u) || (hi == lo && !first))
                    continue;
                u32 r = pick(mask);
                mark(r, lo, hi);
                m_usedGpr |= 1u << r;
                m_local[u64(o) << 32 | b].push_back(LocalReg{lo, hi, u8(r), first && defHere && count < m_uses[o]});
                if (!first)
                    m_reloads[b].push_back({lo, o, u8(r)});
            }
        }
        done[b] = 1;
    }
    for (auto& r : m_reloads)
        std::sort(r.begin(), r.end(), [](const Reload& x, const Reload& y) { return x.pos < y.pos; });
    m_entryRegs.assign(F.BlockCount(), {});
    for (const auto& [key, pieces] : m_local) {
        ValueId x = ValueId(key >> 32);
        BlockId b = BlockId(key & 0xffffffffu);
        for (const LocalReg& s : pieces)
            if (s.lo == m_blockStart[b] && (m_defBlock[x] != b || F.I(x).op == Op::Param))
                m_entryRegs[b].push_back({x, s.reg});
    }
    for (auto& e : m_entryRegs)
        std::sort(e.begin(), e.end());
}

void Gen::Layout() {
    m_areaOffset.assign(F.InstCount(), 0);
    bool calls = false;
    for (BlockId b : m_order)
        for (ValueId v : F.B(b).insts) {
            const Inst& in = F.I(v);
            if (in.op == Op::Call || in.op == Op::CallInd) {
                calls = true;
                u32 args = in.operandCount - (in.op == Op::CallInd);
                if (args > 4)
                    m_maxStackArgs = std::max(m_maxStackArgs, args - 4);
            }
        }
    // Spill slots sit right above the outgoing arguments, the hottest first, so most take a one-byte displacement.
    u32 off = calls ? 32 + 8 * m_maxStackArgs : 0;
    bool areas = false;
    m_spillBase = off;
    off += 8 * m_spillSlots;
    for (BlockId b : m_order)
        for (ValueId v : F.B(b).insts)
            if (F.I(v).op == Op::StackAddr && m_uses[v]) {
                areas = true;
                off = (off + 15) & ~15u;
                m_areaOffset[v] = i32(off);
                off += u32((F.I(v).imm + 7) & ~7);
            }
    off = (off + 15) & ~15u;
    m_xmmSave = off;
    u32 savedXmm = std::popcount(m_usedXmm & XmmCalleeSaved);
    off += 16 * savedXmm;
    for (Gpr g : GprOrder)
        if ((GprCalleeSaved >> u32(g) & 1) && (m_usedGpr >> u32(g) & 1))
            m_pushed.push_back(g);
    // On entry rsp is 8 mod 16; after pushes and the subtraction it must be 0 mod 16, unless nothing is called and
    // no area is laid out.
    u32 pushed = u32(m_pushed.size()) * 8;
    while ((calls || areas) && (8 + pushed + off) % 16)
        off += 8;
    m_frame = off;
    for (ValueId v = 0; v < F.InstCount(); ++v) {
        if (m_loc[v].kind == Loc::Stack)
            m_loc[v].off += i32(m_spillBase);
        if (F.I(v).op == Op::StackAddr)
            m_loc[v] = Loc{Loc::Area, 0, m_areaOffset[v]};
    }
}

void Gen::ToGpr(Gpr dst, const Loc& src) {
    switch (src.kind) {
    case Loc::Gp:
        A.MovRR(true, dst, Gpr(src.reg));
        break;
    case Loc::Fp:
        A.MovdFromX(true, dst, Xmm(src.reg));
        break;
    case Loc::Stack:
        A.Load64(dst, StackMem(src.off));
        break;
    case Loc::Imm:
        MovImm(dst, src.imm);
        break;
    case Loc::Area:
        A.Lea(dst, StackMem(src.off));
        break;
    default:
        break;
    }
}

void Gen::FromGpr(const Loc& dst, Gpr src) {
    if (dst.kind == Loc::Gp)
        A.MovRR(true, Gpr(dst.reg), src);
    else if (dst.kind == Loc::Fp)
        A.MovdToX(true, Xmm(dst.reg), src);
    else if (dst.kind == Loc::Stack)
        A.Store(8, StackMem(dst.off), src);
}

void Gen::ToXmm(Xmm dst, const Loc& src, bool dbl) {
    switch (src.kind) {
    case Loc::Fp:
        A.MovX(dbl, dst, Xmm(src.reg));
        break;
    case Loc::Stack:
        A.LoadX(true, dst, StackMem(src.off));
        break;
    case Loc::Gp:
        A.MovdToX(true, dst, Gpr(src.reg));
        break;
    default:
        if (src.imm == 0) {
            A.Xorps(dst, dst);
        } else if (Pooled(src.imm)) {
            A.LoadX(true, dst, Rip());
            UseLiteral(src.imm);
        } else {
            A.MovRI(Scratch1, src.imm);
            A.MovdToX(true, dst, Scratch1);
        }
        break;
    }
}

void Gen::FromXmm(const Loc& dst, Xmm src, bool dbl) {
    if (dst.kind == Loc::Fp)
        A.MovX(dbl, Xmm(dst.reg), src);
    else if (dst.kind == Loc::Stack)
        A.StoreX(true, StackMem(dst.off), src); // whole 64-bit slot, the upper half of an f32 is don't-care
    else if (dst.kind == Loc::Gp)
        A.MovdFromX(true, Gpr(dst.reg), src);
}

Gpr Gen::GprOf(ValueId v, Gpr scratch) {
    const Loc& l = L(v);
    if (l.kind == Loc::Gp)
        return Gpr(l.reg);
    ToGpr(scratch, l);
    return scratch;
}

Xmm Gen::XmmOf(ValueId v, Xmm scratch) {
    const Loc& l = L(v);
    if (l.kind == Loc::Fp)
        return Xmm(l.reg);
    ToXmm(scratch, l, F.I(v).ty == Ty::F64);
    return scratch;
}

void Gen::MoveOne(const Loc& dst, const Loc& src) {
    if (dst == src)
        return;
    if (dst.vec || src.vec) {
        Xmm s = src.kind == Loc::Fp ? Xmm(src.reg) : FScratch0;
        if (src.kind == Loc::Stack)
            A.VLoadU(s, StackMem(src.off));
        if (dst.kind == Loc::Fp)
            A.VMov(Xmm(dst.reg), s);
        else if (dst.kind == Loc::Stack)
            A.VStoreU(StackMem(dst.off), s);
        return;
    }
    if (dst.kind == Loc::Gp) {
        ToGpr(Gpr(dst.reg), src);
    } else if (dst.kind == Loc::Fp) {
        ToXmm(Xmm(dst.reg), src, true);
    } else if (dst.kind == Loc::Stack) {
        if (src.kind == Loc::Gp)
            A.Store(8, StackMem(dst.off), Gpr(src.reg));
        else if (src.kind == Loc::Fp)
            A.StoreX(true, StackMem(dst.off), Xmm(src.reg));
        else {
            ToGpr(Scratch1, src);
            A.Store(8, StackMem(dst.off), Scratch1);
        }
    }
}

// Performs the moves as if simultaneously. Cycles are broken through r10 or xmm15.
void Gen::ParallelMove(std::vector<std::pair<Loc, Loc>> moves) {
    std::erase_if(moves, [](const auto& m) { return m.first == m.second || m.first.kind == Loc::None; });
    auto isSource = [&](const Loc& l, usize except) {
        for (usize i = 0; i < moves.size(); ++i)
            if (i != except && moves[i].second == l)
                return true;
        return false;
    };
    while (!moves.empty()) {
        bool progress = false;
        for (usize i = 0; i < moves.size(); ++i) {
            if (!isSource(moves[i].first, i)) {
                MoveOne(moves[i].first, moves[i].second);
                moves.erase(moves.begin() + i);
                progress = true;
                break;
            }
        }
        if (progress)
            continue;
        Loc d = moves[0].first;
        Loc tmp = d.kind == Loc::Fp || d.vec ? Loc{Loc::Fp, u8(FScratch0), 0, 0, d.vec} : Loc{Loc::Gp, u8(Scratch0)};
        MoveOne(tmp, d);
        for (auto& m : moves)
            if (m.second == d)
                m.second = tmp;
    }
}

Mem Gen::Address(ValueId v) {
    const Inst& in = F.I(v);
    ValueId base = F.Operand(v, 0);
    ValueId index = in.op == Op::Load ? (in.operandCount > 1 ? F.Operand(v, 1) : None)
                                      : (in.operandCount > 2 ? F.Operand(v, 1) : None);
    i64 disp = in.imm;
    Gpr b;
    const Loc& bl = L(base);
    if (bl.kind == Loc::Area) {
        b = Gpr::Rsp;
        disp += bl.off;
    } else if (bl.kind == Loc::Imm && index == None && FitsI32(bl.imm + disp)) {
        return Mem{Gpr::None, Gpr::None, 1, i32(bl.imm + disp)};
    } else {
        b = GprOf(base, Scratch0);
    }
    if (index == None)
        return At(b, i32(disp));
    const Loc& il = L(index);
    if (il.kind == Loc::Imm && FitsI32(disp + il.imm * in.scale))
        return At(b, i32(disp + il.imm * in.scale));
    return At(b, GprOf(index, Scratch1), in.scale, i32(disp));
}

void Gen::EmitReturn() {
    u32 slot = m_xmmSave;
    for (u32 r = 0; r < 16; ++r)
        if ((m_usedXmm & XmmCalleeSaved) >> r & 1) {
            A.MovupsLoad(Xmm(r), StackMem(i32(slot)));
            slot += 16;
        }
    if (m_hasVec)
        A.Vzeroupper();
    if (m_frame)
        A.AluRI(Alu::Add, true, Gpr::Rsp, i32(m_frame));
    for (usize i = m_pushed.size(); i-- > 0;)
        A.Pop(m_pushed[i]);
    A.Ret();
}

// Emits the compare and returns the condition that holds when it is true. Float equality needs the parity flag
// too, reported through floatEq/floatNe.
Cc Gen::Compare(ValueId c, bool& floatEq, bool& floatNe) {
    const Inst& in = F.I(c);
    floatEq = floatNe = false;
    ValueId a = F.Operand(c, 0), b = F.Operand(c, 1);
    if (in.op == Op::Cmp) {
        bool w64 = IsWide(F.I(a).ty);
        const Loc& lb = L(b);
        if (a == m_foldedLoad || b == m_foldedLoad) {
            bool first = a == m_foldedLoad;
            ValueId o = first ? b : a;
            Mem m = Address(m_foldedLoad);
            m_foldedLoad = None;
            Cc cc = IntCc(in.cond);
            const Loc& lo = L(o);
            if (lo.kind == Loc::Imm && ImmFits(lo.imm, w64)) {
                A.AluMI(Alu::Cmp, w64 ? 8 : 4, m, i32(lo.imm));
                return first ? cc : SwapCc(cc);
            }
            Gpr r;
            if (lo.kind == Loc::Gp) {
                r = Gpr(lo.reg);
            } else {
                bool r10 = m.base == Scratch0 || m.index == Scratch0, r11 = m.base == Scratch1 || m.index == Scratch1;
                if (r10 && r11) {
                    A.Lea(Scratch0, m);
                    m = At(Scratch0);
                }
                r = r11 ? Scratch0 : Scratch1;
                if (r10 && r11)
                    r = Scratch1;
                ToGpr(r, lo);
            }
            A.AluRM(Alu::Cmp, w64, r, m);
            return first ? SwapCc(cc) : cc;
        }
        // A spilled operand is compared in its slot.
        if (L(a).kind == Loc::Stack && lb.kind == Loc::Imm && ImmFits(lb.imm, w64)) {
            A.AluMI(Alu::Cmp, w64 ? 8 : 4, StackMem(L(a).off), i32(lb.imm));
            return IntCc(in.cond);
        }
        Gpr ra = GprOf(a, Scratch0);
        if (lb.kind == Loc::Imm && lb.imm == 0)
            A.TestRR(w64, ra, ra);
        else if (lb.kind == Loc::Imm && ImmFits(lb.imm, w64))
            A.AluRI(Alu::Cmp, w64, ra, i32(lb.imm));
        else if (lb.kind == Loc::Stack)
            A.AluRM(Alu::Cmp, w64, ra, StackMem(lb.off));
        else if (lb.kind == Loc::Imm && Pooled(lb.imm)) {
            A.AluRM(Alu::Cmp, w64, ra, Rip());
            UseLiteral(lb.imm);
        } else
            A.AluRR(Alu::Cmp, w64, ra, GprOf(b, Scratch1));
        return IntCc(in.cond);
    }
    bool dbl = F.I(a).ty == Ty::F64;
    switch (in.cond) {
    case Cond::Lt:
    case Cond::Le:
        A.Ucomi(dbl, XmmOf(b, FScratch0), XmmOf(a, FScratch1));
        return in.cond == Cond::Lt ? Cc::A : Cc::AE;
    default:
        A.Ucomi(dbl, XmmOf(a, FScratch0), XmmOf(b, FScratch1));
        break;
    }
    switch (in.cond) {
    case Cond::Gt:
        return Cc::A;
    case Cond::Ge:
        return Cc::AE;
    case Cond::Unordered:
        return Cc::P;
    case Cond::Ordered:
        return Cc::NP;
    case Cond::Eq:
        floatEq = true;
        return Cc::E;
    default:
        floatNe = true;
        return Cc::NE;
    }
}

void Gen::EmitInst(ValueId v) {
    const Inst& in = F.I(v);
    bool w64 = in.ty == Ty::I64;
    auto op0 = [&] { return F.Operand(v, 0); };
    auto op1 = [&] { return F.Operand(v, 1); };
    switch (in.op) {
    case Op::Const:
        if (!Remat(v)) {
            Gpr d = DestGpr(v);
            MovImm(d, in.imm);
            FinishGpr(v, d);
        }
        break;
    case Op::Param:
    case Op::Thread:
    case Op::Args:
    case Op::StackAddr:
        break;
    case Op::Sym: {
        Gpr d = DestGpr(v);
        if (Pooled(in.imm, in.sym)) {
            A.Load64(d, Rip());
            UseLiteral(in.imm, in.sym);
        } else {
            m_relocs.push_back({A.MovRI64(d, in.imm), in.sym});
        }
        FinishGpr(v, d);
        break;
    }
    case Op::Add:
    case Op::Sub:
    case Op::And:
    case Op::Or:
    case Op::Xor:
    case Op::Mul: {
        ValueId a = op0(), b = op1();
        if (m_foldedLoad != None && (a == m_foldedLoad || b == m_foldedLoad)) {
            ValueId o = a == m_foldedLoad ? b : a;
            Mem m = Address(m_foldedLoad);
            m_foldedLoad = None;
            // The address may use the destination or the scratch registers; work in one it leaves alone.
            auto inMem = [&](Gpr r) { return m.base == r || m.index == r; };
            Gpr t = DestGpr(v);
            if (inMem(t)) {
                if (!inMem(Scratch0)) {
                    t = Scratch0;
                } else if (!inMem(Scratch1)) {
                    t = Scratch1;
                } else {
                    A.Lea(Scratch0, m);
                    m = At(Scratch0);
                    t = Scratch1;
                }
            }
            ToGpr(t, L(o));
            if (in.op == Op::Mul)
                A.ImulRM(w64, t, m);
            else
                A.AluRM(in.op == Op::Add   ? Alu::Add
                        : in.op == Op::Sub ? Alu::Sub
                        : in.op == Op::And ? Alu::And
                        : in.op == Op::Or  ? Alu::Or
                                           : Alu::Xor,
                        w64, t, m);
            FinishGpr(v, t);
            break;
        }
        Gpr d = DestGpr(v);
        // A commutative operation whose second operand already sits in the destination works on it in place.
        if (in.op != Op::Sub && L(b).kind == Loc::Gp && Gpr(L(b).reg) == d &&
            !(L(a).kind == Loc::Gp && Gpr(L(a).reg) == d))
            std::swap(a, b);
        const Loc& la = L(a);
        const Loc& lb = L(b);
        bool aInD = la.kind == Loc::Gp && Gpr(la.reg) == d;
        bool bInD = lb.kind == Loc::Gp && Gpr(lb.reg) == d;
        auto lea = [&](Mem m) {
            if (w64)
                A.Lea(d, m);
            else
                A.Lea32(d, m);
            FinishGpr(v, d);
        };
        // Into a register apart from the operands: lea adds without a copy first.
        if (!aInD && !bInD && la.kind == Loc::Gp) {
            Gpr ra = Gpr(la.reg);
            if (in.op == Op::Add && lb.kind == Loc::Imm && ImmFits(lb.imm, w64))
                return lea(At(ra, i32(lb.imm)));
            if (in.op == Op::Sub && lb.kind == Loc::Imm && (w64 ? FitsI32(-lb.imm) : true))
                return lea(At(ra, i32(-lb.imm)));
            if (in.op == Op::Add && lb.kind == Loc::Gp)
                return lea(At(ra, Gpr(lb.reg), 1));
        }
        if (in.op == Op::Mul && lb.kind == Loc::Imm && ImmFits(lb.imm, w64)) {
            A.ImulRRI(w64, d, GprOf(a, d), i32(lb.imm));
            FinishGpr(v, d);
            break;
        }
        // a - b with b already in the destination: negate it in place and add a.
        if (in.op == Op::Sub && bInD && !aInD) {
            A.Neg(w64, d);
            if (la.kind == Loc::Imm && ImmFits(la.imm, w64))
                A.AluRI(Alu::Add, w64, d, i32(la.imm));
            else if (la.kind == Loc::Stack)
                A.AluRM(Alu::Add, w64, d, StackMem(la.off));
            else
                A.AluRR(Alu::Add, w64, d, GprOf(a, Scratch1));
            FinishGpr(v, d);
            break;
        }
        if (bInD)
            d = Scratch0;
        ToGpr(d, la);
        if (in.op == Op::Mul) {
            if (lb.kind == Loc::Imm && ImmFits(lb.imm, w64))
                A.ImulRRI(w64, d, d, i32(lb.imm));
            else
                A.ImulRR(w64, d, GprOf(b, Scratch1));
        } else {
            Alu alu = in.op == Op::Add   ? Alu::Add
                      : in.op == Op::Sub ? Alu::Sub
                      : in.op == Op::And ? Alu::And
                      : in.op == Op::Or  ? Alu::Or
                                         : Alu::Xor;
            if (lb.kind == Loc::Imm && ImmFits(lb.imm, w64))
                A.AluRI(alu, w64, d, i32(lb.imm));
            else if (lb.kind == Loc::Stack)
                A.AluRM(alu, w64, d, StackMem(lb.off));
            else if (lb.kind == Loc::Imm && Pooled(lb.imm)) {
                A.AluRM(alu, w64, d, Rip());
                UseLiteral(lb.imm);
            } else
                A.AluRR(alu, w64, d, GprOf(b, Scratch1));
        }
        FinishGpr(v, d);
        break;
    }
    case Op::Shl:
    case Op::Sar:
    case Op::Shr:
    case Op::Rotl:
    case Op::Rotr: {
        Shift sh = in.op == Op::Shl    ? Shift::Shl
                   : in.op == Op::Sar  ? Shift::Sar
                   : in.op == Op::Shr  ? Shift::Shr
                   : in.op == Op::Rotl ? Shift::Rol
                                       : Shift::Ror;
        ValueId a = op0(), b = op1();
        const Loc& lv = L(v);
        if (L(b).kind == Loc::Imm) {
            Gpr d = DestGpr(v);
            u8 count = u8(L(b).imm & (w64 ? 63 : 31));
            if (sh == Shift::Shl && count == 1 && L(a).kind == Loc::Gp && Gpr(L(a).reg) != d) {
                Gpr ra = Gpr(L(a).reg);
                if (w64)
                    A.Lea(d, At(ra, ra, 1));
                else
                    A.Lea32(d, At(ra, ra, 1));
            } else {
                ToGpr(d, L(a));
                A.ShiftI(sh, w64, d, count);
            }
            FinishGpr(v, d);
        } else if (Target().bmi2 && in.op != Op::Rotl && in.op != Op::Rotr) {
            Gpr d = DestGpr(v);
            A.ShiftX(sh, w64, d, GprOf(a, Scratch0), GprOf(b, Scratch1));
            FinishGpr(v, d);
        } else if (lv.kind == Loc::Gp && Gpr(lv.reg) != Gpr::Rcx &&
                   !(L(b).kind == Loc::Gp && L(b).reg == lv.reg)) {
            Gpr d = Gpr(lv.reg);
            ToGpr(d, L(a));
            ToGpr(Gpr::Rcx, L(b));
            A.ShiftCl(sh, w64, d);
        } else {
            ToGpr(Scratch0, L(a));
            ToGpr(Gpr::Rcx, L(b));
            A.ShiftCl(sh, w64, Scratch0);
            FromGpr(L(v), Scratch0);
        }
        break;
    }
    case Op::SDiv:
    case Op::SRem: {
        Label special = A.NewLabel(), done = A.NewLabel();
        ToGpr(Scratch0, L(op1()));
        ToGpr(Gpr::Rax, L(op0()));
        A.AluRI(Alu::Cmp, w64, Scratch0, -1);
        A.Jcc(Cc::E, special);
        A.SignExtendAx(w64);
        A.Idiv(w64, Scratch0);
        if (in.op == Op::SRem)
            A.MovRR(true, Gpr::Rax, Gpr::Rdx);
        A.Jmp(done);
        A.Bind(special);
        if (in.op == Op::SDiv)
            A.Neg(w64, Gpr::Rax);
        else
            A.MovRI(Gpr::Rax, 0);
        A.Bind(done);
        FromGpr(L(v), Gpr::Rax);
        break;
    }
    case Op::Neg: {
        Gpr d = DestGpr(v);
        ToGpr(d, L(op0()));
        A.Neg(w64, d);
        FinishGpr(v, d);
        break;
    }
    case Op::Clz:
    case Op::Ctz:
    case Op::Popcnt: {
        bool ow = IsWide(F.I(op0()).ty);
        Gpr s = GprOf(op0(), Scratch0);
        Gpr d = DestGpr(v);
        const CpuFeatures& cpu = Target();
        if (in.op == Op::Popcnt) {
            A.Popcnt(ow, d, s);
        } else if (in.op == Op::Clz && cpu.lzcnt) {
            A.Lzcnt(ow, d, s);
        } else if (in.op == Op::Ctz && cpu.bmi1) {
            A.Tzcnt(ow, d, s);
        } else if (in.op == Op::Clz) {
            // bsr leaves ZF set on zero; 63 ^ 31 (127 ^ 63) then gives the width.
            A.MovRI(Scratch1, ow ? 127 : 63);
            A.Bsr(ow, d, s);
            A.Cmov(Cc::E, true, d, Scratch1);
            A.AluRI(Alu::Xor, false, d, ow ? 63 : 31);
        } else {
            A.MovRI(Scratch1, ow ? 64 : 32);
            A.Bsf(ow, d, s);
            A.Cmov(Cc::E, true, d, Scratch1);
        }
        FinishGpr(v, d);
        break;
    }
    case Op::Bswap: {
        Gpr d = DestGpr(v);
        ToGpr(d, L(op0()));
        A.Bswap(w64, d);
        FinishGpr(v, d);
        break;
    }
    case Op::UDiv:
    case Op::URem: {
        ToGpr(Scratch0, L(op1()));
        ToGpr(Gpr::Rax, L(op0()));
        A.AluRR(Alu::Xor, false, Gpr::Rdx, Gpr::Rdx);
        A.Div(w64, Scratch0);
        FromGpr(L(v), in.op == Op::UDiv ? Gpr::Rax : Gpr::Rdx);
        break;
    }
    case Op::MulHigh:
    case Op::UMulHigh: {
        ToGpr(Scratch0, L(op1()));
        ToGpr(Gpr::Rax, L(op0()));
        if (in.op == Op::MulHigh)
            A.Imul1(w64, Scratch0);
        else
            A.Mul1(w64, Scratch0);
        FromGpr(L(v), Gpr::Rdx);
        break;
    }
    case Op::FRound: {
        bool dbl = in.ty == Ty::F64;
        Xmm d = DestXmm(v);
        A.Round(dbl, d, XmmOf(op0(), FScratch1), u8(in.imm & 3));
        FinishXmm(v, d);
        break;
    }
    case Op::FFma: {
        // acc = c, then acc += a * b. One factor may come from memory, the other needs a register.
        bool dbl = in.ty == Ty::F64;
        ValueId x = op0(), y = op1();
        if (L(x).kind != Loc::Fp && L(y).kind == Loc::Fp)
            std::swap(x, y);
        if (L(x).kind != Loc::Fp && L(x).kind == Loc::Stack)
            std::swap(x, y);
        ToXmm(FScratch0, L(F.Operand(v, 2)), dbl);
        Xmm rx = XmmOf(x, FScratch1);
        const Loc& ly = L(y);
        if (ly.kind == Loc::Fp) {
            A.Fmadd231(dbl, FScratch0, rx, Xmm(ly.reg));
        } else if (ly.kind == Loc::Stack) {
            A.Fmadd231M(dbl, FScratch0, rx, StackMem(ly.off));
        } else {
            // A constant factor goes through a stack slot so it never needs a third register.
            RIFT_CHECK(ly.kind == Loc::Imm);
            A.MovRI(Scratch0, ly.imm);
            A.Push(Scratch0);
            A.Fmadd231M(dbl, FScratch0, rx, At(Gpr::Rsp));
            A.Pop(Scratch0);
        }
        FromXmm(L(v), FScratch0, dbl);
        break;
    }
    case Op::FMin:
    case Op::FMax: {
        bool dbl = in.ty == Ty::F64;
        Label nan = A.NewLabel(), diff = A.NewLabel(), done = A.NewLabel();
        ToXmm(FScratch0, L(op0()), dbl);
        Xmm b = XmmOf(op1(), FScratch1);
        A.Ucomi(dbl, FScratch0, b);
        A.Jcc(Cc::P, nan);
        A.Jcc(Cc::NE, diff);
        // Equal: only the signs of zeros can differ; or keeps -0.0 for min, and keeps +0.0 for max.
        if (in.op == Op::FMin)
            A.Orps(FScratch0, b);
        else
            A.Andps(FScratch0, b);
        A.Jmp(done);
        A.Bind(diff);
        A.SseOp(in.op == Op::FMin ? Sse::Min : Sse::Max, dbl, FScratch0, b);
        A.Jmp(done);
        A.Bind(nan);
        A.SseOp(Sse::Add, dbl, FScratch0, b);
        A.Bind(done);
        FromXmm(L(v), FScratch0, dbl);
        break;
    }
    case Op::FAdd:
    case Op::FSub:
    case Op::FMul:
    case Op::FDiv: {
        bool dbl = in.ty == Ty::F64;
        Sse op = in.op == Op::FAdd ? Sse::Add : in.op == Op::FSub ? Sse::Sub : in.op == Op::FMul ? Sse::Mul : Sse::Div;
        ValueId b = op1();
        Xmm d = DestXmm(v);
        if (L(b).kind == Loc::Fp && Xmm(L(b).reg) == d)
            d = FScratch0;
        ToXmm(d, L(op0()), dbl);
        A.SseOp(op, dbl, d, XmmOf(b, FScratch1));
        FinishXmm(v, d);
        break;
    }
    case Op::FSqrt: {
        bool dbl = in.ty == Ty::F64;
        Xmm d = DestXmm(v);
        A.SseOp(Sse::Sqrt, dbl, d, XmmOf(op0(), FScratch1));
        FinishXmm(v, d);
        break;
    }
    case Op::FNeg: {
        ToGpr(Scratch0, L(op0()));
        if (in.ty == Ty::F64) {
            A.MovRI(Scratch1, i64(0x8000000000000000ull));
            A.AluRR(Alu::Xor, true, Scratch0, Scratch1);
        } else {
            A.AluRI(Alu::Xor, false, Scratch0, i32(0x80000000u));
        }
        FromGpr(L(v), Scratch0);
        break;
    }
    case Op::Cmp:
    case Op::FCmp: {
        if (v == m_skip)
            break;
        // setcc writes only the low byte; clearing the register first keeps it from depending on whatever last wrote
        // it, which can chain loop iterations together. The clear goes before the compare when the compare leaves
        // the register alone, as a short xor.
        ValueId a = op0(), b = op1();
        const Loc& lv = L(v);
        auto holds = [&](ValueId x) { return L(x).kind == Loc::Gp && L(x).reg == lv.reg; };
        Gpr z = Scratch0;
        bool early = false, late = false;
        bool folded = a == m_foldedLoad || b == m_foldedLoad;
        if (!folded && lv.kind == Loc::Gp && !holds(a) && !holds(b)) {
            z = Gpr(lv.reg);
            early = true;
        } else if (in.op == Op::Cmp && lv.kind == Loc::Gp) {
            // The destination holds an operand: set its low byte and widen it afterwards.
            z = Gpr(lv.reg);
            late = true;
        } else if (in.op == Op::FCmp || (L(a).kind == Loc::Gp && !folded)) {
            early = true;
        }
        if (early)
            A.AluRR(Alu::Xor, false, z, z);
        bool feq, fne;
        Cc cc = Compare(v, feq, fne);
        if (late) {
            A.Setcc(cc, z);
            A.MovZx(1, z, z);
            break;
        }
        if (!early)
            A.MovRIKeepFlags(z, 0);
        if (feq || fne) {
            A.MovRIKeepFlags(Scratch1, 0);
            A.Setcc(feq ? Cc::NP : Cc::P, z);
            A.Setcc(cc, Scratch1);
            A.AluRR(feq ? Alu::And : Alu::Or, false, z, Scratch1);
        } else {
            A.Setcc(cc, z);
        }
        FinishGpr(v, z);
        break;
    }
    case Op::Select: {
        ValueId c = op0(), a = F.Operand(v, 1), b = F.Operand(v, 2);
        if (IsFloat(in.ty)) {
            bool dbl = in.ty == Ty::F64;
            Label other = A.NewLabel(), done = A.NewLabel();
            A.TestRI(false, GprOf(c, Scratch0), 1);
            A.Jcc(Cc::E, other);
            ToXmm(FScratch0, L(a), dbl);
            A.Jmp(done);
            A.Bind(other);
            ToXmm(FScratch0, L(b), dbl);
            A.Bind(done);
            FromXmm(L(v), FScratch0, dbl);
        } else if (c == m_skip) {
            // cmp; cmov straight into the destination, which holds the other value beforehand.
            Gpr d = Gpr(L(v).reg);
            if (L(b).kind == Loc::Imm)
                A.MovRI(d, L(b).imm);
            else
                ToGpr(d, L(b));
            // The compare needs r11 only for an operand neither in a register nor an immediate.
            ValueId cb = F.Operand(c, 1);
            bool early = L(a).kind == Loc::Imm && F.Operand(c, 0) != m_foldedLoad && F.Operand(c, 1) != m_foldedLoad &&
                         (L(cb).kind == Loc::Gp || (L(cb).kind == Loc::Imm && ImmFits(L(cb).imm, IsWide(F.I(cb).ty))));
            if (early)
                A.MovRI(Scratch1, L(a).imm);
            bool feq, fne;
            Cc cc = Compare(c, feq, fne);
            Gpr ra;
            if (early) {
                ra = Scratch1;
            } else if (L(a).kind == Loc::Imm) {
                A.MovRIKeepFlags(Scratch1, L(a).imm);
                ra = Scratch1;
            } else {
                ra = GprOf(a, Scratch1);
            }
            A.Cmov(cc, true, d, ra);
        } else {
            ToGpr(Scratch0, L(b));
            Gpr rc = GprOf(c, Scratch1);
            A.TestRI(false, rc, 1);
            Gpr ra;
            if (L(a).kind == Loc::Imm) {
                A.MovRIKeepFlags(Scratch1, L(a).imm);
                ra = Scratch1;
            } else {
                ra = GprOf(a, Scratch1);
            }
            A.Cmov(Cc::NE, true, Scratch0, ra);
            FromGpr(L(v), Scratch0);
        }
        break;
    }
    case Op::SExt8:
    case Op::SExt16:
    case Op::ZExt8:
    case Op::ZExt16:
    case Op::Bool:
    case Op::SExt32:
    case Op::ZExt32:
    case Op::Trunc: {
        Gpr s = GprOf(op0(), Scratch0);
        Gpr d = DestGpr(v);
        switch (in.op) {
        case Op::SExt8:
            A.MovSx(1, false, d, s);
            break;
        case Op::SExt16:
            A.MovSx(2, false, d, s);
            break;
        case Op::ZExt8:
            A.MovZx(1, d, s);
            break;
        case Op::ZExt16:
            A.MovZx(2, d, s);
            break;
        case Op::Bool:
            if (d != s)
                A.MovRR(false, d, s);
            A.AluRI(Alu::And, false, d, 1);
            break;
        case Op::SExt32:
            A.Movsxd(d, s);
            break;
        case Op::ZExt32:
            if (d != s)
                A.MovRR(false, d, s);
            break;
        default:
            A.MovRR(false, d, s);
            break;
        }
        FinishGpr(v, d);
        break;
    }
    case Op::IToF: {
        bool dbl = in.ty == Ty::F64;
        Gpr s = GprOf(op0(), Scratch0);
        A.Xorps(FScratch0, FScratch0);
        A.CvtSi2F(dbl, F.I(op0()).ty == Ty::I64, FScratch0, s);
        FromXmm(L(v), FScratch0, dbl);
        break;
    }
    case Op::FToI: {
        bool dbl = F.I(op0()).ty == Ty::F64;
        Xmm s = XmmOf(op0(), FScratch1);
        Label done = A.NewLabel(), nan = A.NewLabel();
        A.CvttF2Si(dbl, w64, Scratch0, s);
        if (w64) {
            A.MovRI(Scratch1, i64(0x8000000000000000ull));
            A.AluRR(Alu::Cmp, true, Scratch0, Scratch1);
        } else {
            A.AluRI(Alu::Cmp, false, Scratch0, i32(0x80000000u));
        }
        A.Jcc(Cc::NE, done);
        A.Ucomi(dbl, s, s);
        A.Jcc(Cc::P, nan);
        A.Xorps(FScratch0, FScratch0);
        A.Ucomi(dbl, s, FScratch0);
        A.Jcc(Cc::BE, done);
        A.MovRI(Scratch0, w64 ? INT64_MAX : INT32_MAX);
        A.Jmp(done);
        A.Bind(nan);
        A.MovRI(Scratch0, 0);
        A.Bind(done);
        FromGpr(L(v), Scratch0);
        break;
    }
    case Op::FToF: {
        bool toDbl = in.ty == Ty::F64;
        Xmm s = XmmOf(op0(), FScratch1);
        A.CvtF2F(toDbl, FScratch0, s);
        FromXmm(L(v), FScratch0, toDbl);
        break;
    }
    case Op::BitsToF:
        ToXmm(FScratch0, L(op0()), true);
        FromXmm(L(v), FScratch0, true);
        break;
    case Op::FToBits:
        ToGpr(Scratch0, L(op0()));
        if (in.ty == Ty::I32)
            A.MovRR(false, Scratch0, Scratch0);
        FromGpr(L(v), Scratch0);
        break;
    case Op::Vec:
        EmitVector(v);
        break;
    case Op::Cas:
        ToGpr(Scratch0, L(op0()));
        ToGpr(Scratch1, L(F.Operand(v, 2)));
        ToGpr(Gpr::Rax, L(op1()));
        A.LockCmpxchg(w64, At(Scratch0), Scratch1);
        FromGpr(L(v), Gpr::Rax);
        break;
    case Op::Fence:
        A.Fence();
        break;
    case Op::Load: {
        Mem m = Address(v);
        if (in.mem == MIR::Mem::V256) {
            Xmm d = DestXmm(v);
            A.VLoadU(d, m);
            FinishVec(v, d);
            break;
        }
        if (in.mem == MIR::Mem::F32 || in.mem == MIR::Mem::F64) {
            Xmm d = DestXmm(v);
            A.LoadX(in.mem == MIR::Mem::F64, d, m);
            FinishXmm(v, d);
            break;
        }
        Gpr d = DestGpr(v);
        switch (in.mem) {
        case MIR::Mem::U8:
            A.Load(1, false, d, m);
            break;
        case MIR::Mem::I8:
            A.Load(1, true, d, m, w64);
            break;
        case MIR::Mem::U16:
            A.Load(2, false, d, m);
            break;
        case MIR::Mem::I16:
            A.Load(2, true, d, m, w64);
            break;
        case MIR::Mem::U32:
            A.Load(4, false, d, m);
            break;
        case MIR::Mem::I32:
            A.Load(4, w64, d, m);
            break;
        default:
            A.Load(8, false, d, m);
            break;
        }
        FinishGpr(v, d);
        break;
    }
    case Op::Store: {
        Mem m = Address(v);
        if (auto [o, x] = m_rmw[v]; o != None) {
            bool w = F.I(o).ty == Ty::I64;
            Alu alu = AluOf(F.I(o).op);
            const Loc& lx = L(x);
            if (lx.kind == Loc::Imm && ImmFits(lx.imm, w)) {
                A.AluMI(alu, w ? 8 : 4, m, i32(lx.imm));
                break;
            }
            Gpr r;
            if (lx.kind == Loc::Gp) {
                r = Gpr(lx.reg);
            } else {
                bool r10 = m.base == Scratch0 || m.index == Scratch0, r11 = m.base == Scratch1 || m.index == Scratch1;
                if (r10 && r11) {
                    A.Lea(Scratch0, m);
                    m = At(Scratch0);
                }
                r = r11 && !r10 ? Scratch0 : Scratch1;
                ToGpr(r, lx);
            }
            A.AluMR(alu, w, m, r);
            break;
        }
        ValueId val = F.Operand(v, in.operandCount - 1);
        const Loc& lv = L(val);
        u8 size = MemSize(in.mem);
        if (in.mem == MIR::Mem::V256) {
            A.VStoreU(m, VecOf(val, FScratch0));
            break;
        }
        if (in.mem == MIR::Mem::F32 || in.mem == MIR::Mem::F64) {
            if (lv.kind == Loc::Fp) {
                A.StoreX(in.mem == MIR::Mem::F64, m, Xmm(lv.reg));
                break;
            }
            // Bits held elsewhere store like integers of the same size.
        }
        if (lv.kind == Loc::Imm && ImmFits(lv.imm, size == 8)) {
            A.StoreImm(size, m, i32(lv.imm));
            break;
        }
        // The address may use r10/r11 already, so take the value into a register they cannot hold.
        Gpr r;
        if (lv.kind == Loc::Gp) {
            r = Gpr(lv.reg);
        } else {
            bool usesR11 = m.index == Scratch1 || m.base == Scratch1;
            bool usesR10 = m.index == Scratch0 || m.base == Scratch0;
            if (!usesR11)
                r = Scratch1;
            else if (!usesR10)
                r = Scratch0;
            else {
                // Both scratch registers form the address: rebuild it in r10.
                A.Lea(Scratch0, m);
                m = At(Scratch0);
                r = Scratch1;
            }
            ToGpr(r, lv);
        }
        A.Store(size, m, r);
        break;
    }
    case Op::Call:
    case Op::CallInd: {
        std::vector<std::pair<Loc, Loc>> moves;
        std::vector<std::pair<Xmm, i32>> saved;
        std::vector<std::pair<ValueId, Loc>> coldSaved;
        for (auto [sv, off] : m_coldSaves)
            for (auto [lo, hi] : m_ranges[sv])
                if (lo < m_pos[v] && m_pos[v] < hi) {
                    coldSaved.push_back({sv, Loc{Loc::Stack, 0, i32(m_spillBase) + off}});
                    MoveOne(coldSaved.back().second, L(sv));
                }
        for (auto [sv, off] : m_vecSaves)
            for (auto [lo, hi] : m_ranges[sv])
                if (lo < m_pos[v] && m_pos[v] < hi) {
                    saved.push_back({Xmm(L(sv).reg), i32(m_spillBase) + off});
                    A.VStoreU(StackMem(saved.back().second), saved.back().first);
                }
        if (m_hasVec)
            A.Vzeroupper();
        static constexpr Gpr ArgRegs[] = {Gpr::Rcx, Gpr::Rdx, Gpr::R8, Gpr::R9};
        i64 flags = in.op == Op::CallInd ? in.imm : 0;
        u32 first = in.op == Op::CallInd ? (flags & CallEntersSafe ? 2 : 1) : 0;
        u32 count = in.operandCount - first;
        for (u32 i = 4; i < count; ++i) {
            ToGpr(Scratch0, L(F.Operand(v, first + i)));
            A.Store(8, StackMem(i32(32 + 8 * (i - 4))), Scratch0);
        }
        if (flags & CallEntersSafe) {
            // The registers a collector scans while the callee runs, then the stack above here, then the state.
            ToGpr(Scratch0, L(F.Operand(v, 1)));
            static constexpr Gpr Saved[] = {Gpr::Rbx, Gpr::Rbp, Gpr::Rdi, Gpr::Rsi,
                                            Gpr::R12, Gpr::R13, Gpr::R14, Gpr::R15};
            for (u32 i = 0; i < 8; ++i)
                A.Store(8, At(Scratch0, i32(8 * i)), Saved[i]);
            A.Store(8, At(Scratch0, 256), Gpr::Rsp);
            A.StoreImm(4, At(Scratch0, i32(flags >> 32)), 0);
        }
        // Argument moves only ever use r10 as a temporary, so r11 holds the target across them.
        // An indirect target already in a register the argument moves leave alone is called where it is.
        Gpr target = Scratch1;
        if (first) {
            const Loc& t = L(F.Operand(v, 0));
            bool free = t.kind == Loc::Gp && Gpr(t.reg) != Scratch0;
            for (u32 i = 0; free && i < count && i < 4; ++i)
                free = Gpr(t.reg) != ArgRegs[i];
            if (free)
                target = Gpr(t.reg);
            else
                ToGpr(Scratch1, t);
        }
        for (u32 i = 0; i < count && i < 4; ++i)
            moves.push_back({Loc{Loc::Gp, u8(ArgRegs[i])}, L(F.Operand(v, first + i))});
        ParallelMove(moves);
        if (flags & CallXmmArgs)
            for (u32 i = 0; i < count && i < 4; ++i)
                A.MovdToX(true, Xmm(i), ArgRegs[i]);
        if (first) {
            A.CallR(target);
        } else if (in.sym == None && in.imm == SelfCall) {
            A.CallL(m_entry);
        } else {
            CallLiteral(in.imm, in.sym);
        }
        if (in.bci != None)
            m_callSites.push_back({u32(A.Code().size()), in.bci});
        if (flags & CallFpResult)
            A.MovdFromX(true, Gpr::Rax, Xmm(0));
        if (in.ty != Ty::Void)
            FromGpr(L(v), Gpr::Rax);
        for (auto [r, off] : saved)
            A.VLoadU(r, StackMem(off));
        for (auto& [sv, slot] : coldSaved)
            MoveOne(L(sv), slot);
        break;
    }
    default:
        m_error = std::format("unsupported MIR op {}", u32(in.op));
        break;
    }
}

void Gen::EmitVector(ValueId v) {
    const Inst& in = F.I(v);
    VecOp op = DecodeVec(u64(in.imm));
    u8 count = VecCount(u64(in.imm));
    auto binary = [&](u8 map, u8 opc) {
        Xmm a = VecOf(F.Operand(v, 0), FScratch1), b = VecOf(F.Operand(v, 1), FScratch0);
        Xmm d = DestXmm(v);
        A.VOp(1, map, true, opc, d, a, b);
        FinishVec(v, d);
    };
    auto shift = [&](u8 opc, u8 ext) {
        Xmm a = VecOf(F.Operand(v, 0), FScratch1);
        Xmm d = DestXmm(v);
        A.VShiftI(opc, ext, d, a, count);
        FinishVec(v, d);
    };
    switch (op) {
    case VecOp::Add32: return binary(1, 0xfe);
    case VecOp::Add64: return binary(1, 0xd4);
    case VecOp::Sub32: return binary(1, 0xfa);
    case VecOp::Sub64: return binary(1, 0xfb);
    case VecOp::Mul32: return binary(2, 0x40);
    case VecOp::And: return binary(1, 0xdb);
    case VecOp::Or: return binary(1, 0xeb);
    case VecOp::Xor: return binary(1, 0xef);
    case VecOp::Shl32: return shift(0x72, 6);
    case VecOp::Sar32: return shift(0x72, 4);
    case VecOp::Shr32: return shift(0x72, 2);
    case VecOp::Shl64: return shift(0x73, 6);
    case VecOp::Shr64: return shift(0x73, 2);
    case VecOp::Splat32:
    case VecOp::Splat64: {
        bool q = op == VecOp::Splat64;
        Xmm d = DestXmm(v);
        A.VMovToX(q, d, GprOf(F.Operand(v, 0), Scratch0));
        A.VBroadcast(q, true, d, d);
        FinishVec(v, d);
        return;
    }
    case VecOp::SExtLo:
    case VecOp::SExtHi: {
        Xmm a = VecOf(F.Operand(v, 0), FScratch1);
        if (op == VecOp::SExtHi) {
            A.VExtractHi(FScratch0, a);
            a = FScratch0;
        }
        Xmm d = DestXmm(v);
        A.VPmovsxdq(d, a);
        FinishVec(v, d);
        return;
    }
    case VecOp::Iota32: {
        Xmm d = DestXmm(v);
        A.MovRI(Scratch0, i64(0x0000000100000000));
        A.VMovToX(true, FScratch0, Scratch0);
        A.MovRI(Scratch0, i64(0x0000000300000002));
        A.VMovToX(true, FScratch1, Scratch0);
        A.VOp(1, 1, false, 0x6c, FScratch0, FScratch0, FScratch1); // vpunpcklqdq: 0 1 2 3
        A.MovRI(Scratch0, 4);
        A.VMovToX(false, FScratch1, Scratch0);
        A.VBroadcast(false, false, FScratch1, FScratch1);
        A.VOp(1, 1, false, 0xfe, FScratch1, FScratch0, FScratch1); // 4 5 6 7
        A.VInsertHi(d, FScratch0, FScratch1);
        FinishVec(v, d);
        return;
    }
    default: {
        // Reductions: fold the halves together, then the lanes within the low half.
        u8 opc;
        bool q;
        switch (op) {
        case VecOp::RedAdd32: opc = 0xfe, q = false; break;
        case VecOp::RedAdd64: opc = 0xd4, q = true; break;
        case VecOp::RedAnd: opc = 0xdb, q = false; break;
        case VecOp::RedOr: opc = 0xeb, q = false; break;
        case VecOp::RedXor32: opc = 0xef, q = false; break;
        case VecOp::RedXor64: opc = 0xef, q = true; break;
        case VecOp::RedAnd64: opc = 0xdb, q = true; break;
        case VecOp::RedOr64: opc = 0xeb, q = true; break;
        default:
            m_error = std::format("unsupported vector op {}", u32(op));
            return;
        }
        Xmm a = VecOf(F.Operand(v, 0), FScratch1);
        A.VExtractHi(FScratch0, a);
        A.VOp(1, 1, false, opc, FScratch0, FScratch0, a);
        A.VShufd(FScratch1, FScratch0, 0x4e);
        A.VOp(1, 1, false, opc, FScratch0, FScratch0, FScratch1);
        if (!q) {
            A.VShufd(FScratch1, FScratch0, 0xb1);
            A.VOp(1, 1, false, opc, FScratch0, FScratch0, FScratch1);
        }
        Gpr d = DestGpr(v);
        A.VMovFromX(q, d, FScratch0);
        FinishGpr(v, d);
        return;
    }
    }
}

void Gen::EmitEdge(BlockId from, u32 succ) {
    const Succ& s = F.B(from).succs[succ];
    std::vector<std::pair<Loc, Loc>> moves;
    const auto& params = F.B(s.target).params;
    const Pad* pad = m_padUser[from].empty() || !m_padUser[from][succ] ? nullptr : &m_pads[m_padOf[s.target]];
    for (u32 i = 0; i < s.argCount; ++i)
        if (!pad || std::none_of(pad->moves.begin(), pad->moves.end(), [&](const auto& m) { return m.first == i; }))
            moves.push_back({L(params[i]), L(F.EdgeArg(s, i))});
    // A split parameter starting out in a register gets its argument there as well as in its slot.
    for (auto [x, reg] : m_entryRegs[s.target])
        if (m_defBlock[x] == s.target)
            for (u32 i = 0; i < s.argCount; ++i)
                if (params[i] == x)
                    moves.push_back({Loc{Loc::Gp, reg}, L(F.EdgeArg(s, i))});
    ParallelMove(moves);
    for (auto [x, reg] : m_entryRegs[s.target])
        if (m_defBlock[x] != s.target && EntryReload(from, s.target, x, reg))
            ToGpr(Gpr(reg), m_loc[x]);
}

// Whether taking the edge moves nothing, so a branch can go straight to the target.
bool Gen::EdgeEmpty(BlockId from, u32 succ) const {
    const Succ& s = F.B(from).succs[succ];
    const auto& params = F.B(s.target).params;
    for (u32 i = 0; i < s.argCount; ++i) {
        const Loc& d = m_loc[params[i]];
        if (d.kind != Loc::None && !(d == m_loc[F.EdgeArg(s, i)]))
            return false;
    }
    for (auto [x, reg] : m_entryRegs[s.target])
        if (EntryReload(from, s.target, x, reg))
            return false;
    return true;
}

void Gen::EmitTerminator(BlockId b, ValueId v, BlockId next) {
    const Inst& in = F.I(v);
    const Block& blk = F.B(b);
    switch (in.op) {
    case Op::Jump:
        EmitEdge(b, 0);
        if (blk.succs[0].target != next)
            A.Jmp(EdgeLabel(b, 0));
        break;
    case Op::Branch: {
        ValueId c = F.Operand(v, 0);
        Cc cc;
        bool feq = false, fne = false;
        if (c == m_skip) {
            m_inInst = true;
            cc = Compare(c, feq, fne);
            m_inInst = false;
        } else {
            m_inInst = true;
            if (L(c).kind == Loc::Stack)
                A.TestMI8(StackMem(L(c).off), 1);
            else
                A.TestRI(false, GprOf(c, Scratch0), 1);
            m_inInst = false;
            cc = Cc::NE;
        }
        // Jump on the condition to one successor and fall into the other, preferring to fall into the next block.
        // With neither next, the jump goes to the successor whose edge moves nothing, and the other's moves follow.
        u32 js = 0, fs = 1;
        bool stub0 = !EdgeEmpty(b, 0), stub1 = !EdgeEmpty(b, 1);
        bool neither = blk.succs[0].target != next && blk.succs[1].target != next;
        // A loop's back edge takes the conditional jump, so an iteration runs one taken branch.
        bool back0 = m_layoutPos[blk.succs[0].target] <= m_layoutPos[b];
        bool back1 = m_layoutPos[blk.succs[1].target] <= m_layoutPos[b];
        if ((blk.succs[0].target == next && blk.succs[1].target != next) || (neither && stub0 && !stub1) ||
            (neither && stub0 == stub1 && back1 && !back0)) {
            std::swap(js, fs);
            if (feq || fne) {
                std::swap(feq, fne);
                cc = feq ? Cc::E : Cc::NE;
            } else {
                cc = Invert(cc);
            }
        }
        const Succ& j = blk.succs[js];
        const Succ& f = blk.succs[fs];
        bool stub = js == 0 ? stub0 : stub1;
        Label jl = stub ? A.NewLabel() : m_labels[j.target];
        if (feq) {
            Label skip = A.NewLabel();
            A.Jcc(Cc::P, skip);
            A.Jcc(Cc::E, jl);
            A.Bind(skip);
        } else if (fne) {
            A.Jcc(Cc::P, jl);
            A.Jcc(Cc::NE, jl);
        } else {
            A.Jcc(cc, jl);
        }
        EmitEdge(b, fs);
        if (f.target != next || stub)
            A.Jmp(EdgeLabel(b, fs));
        if (stub) {
            A.Bind(jl);
            EmitEdge(b, js);
            A.Jmp(EdgeLabel(b, js));
        }
        break;
    }
    case Op::Switch: {
        Gpr key = GprOf(F.Operand(v, 0), Scratch0);
        if (key == Scratch0) {
            // Edge moves may use r10; keep the key in r11 instead.
            A.MovRR(true, Scratch1, Scratch0);
            key = Scratch1;
        }
        std::vector<std::pair<Label, u32>> stubs;
        for (usize i = 0; i < blk.switchKeys.size(); ++i) {
            const Succ& s = blk.succs[i + 1];
            A.AluRI(Alu::Cmp, false, key, blk.switchKeys[i]);
            if (!EdgeEmpty(b, u32(i + 1))) {
                Label l = A.NewLabel();
                stubs.push_back({l, u32(i + 1)});
                A.Jcc(Cc::E, l);
            } else {
                A.Jcc(Cc::E, m_labels[s.target]);
            }
        }
        EmitEdge(b, 0);
        A.Jmp(EdgeLabel(b, 0));
        for (auto [l, succ] : stubs) {
            A.Bind(l);
            EmitEdge(b, succ);
            A.Jmp(EdgeLabel(b, succ));
        }
        break;
    }
    case Op::Ret:
        if (in.operandCount)
            ToGpr(Gpr::Rax, L(F.Operand(v, 0)));
        EmitReturn();
        break;
    case Op::Trap:
        A.Ud2();
        break;
    default:
        break;
    }
}

void Gen::Pads() {
    m_padOf.assign(F.BlockCount(), -1);
    m_padUser.assign(F.BlockCount(), {});
    std::vector<std::vector<std::pair<BlockId, u32>>> in(F.BlockCount());
    for (BlockId b : m_order)
        for (u32 k = 0; k < F.B(b).succs.size(); ++k)
            in[F.B(b).succs[k].target].push_back({b, k});
    auto arg = [&](BlockId b, u32 k, u32 p) -> const Loc& { return m_loc[F.EdgeArg(F.B(b).succs[k], p)]; };
    for (u32 i = 1; i < m_order.size(); ++i) {
        BlockId t = m_order[i];
        const auto& params = F.B(t).params;
        if (params.empty() || in[t].size() < 2 || m_loopHead[t])
            continue;
        std::vector<std::pair<u32, i64>> moves;
        for (u32 p = 0; p < params.size(); ++p) {
            if (m_loc[params[p]].kind == Loc::None ||
                std::any_of(m_entryRegs[t].begin(), m_entryRegs[t].end(), [&](const auto& e) { return e.first == params[p]; }))
                continue;
            std::map<i64, u32> count;
            for (auto [b, k] : in[t])
                if (p < F.B(b).succs[k].argCount && arg(b, k, p).kind == Loc::Imm)
                    ++count[arg(b, k, p).imm];
            auto best = std::max_element(count.begin(), count.end(),
                                         [](const auto& x, const auto& y) { return x.second < y.second; });
            if (best != count.end() && best->second >= 2)
                moves.push_back({p, best->first});
        }
        if (moves.empty())
            continue;
        auto user = [&](BlockId b, u32 k) {
            return std::all_of(moves.begin(), moves.end(), [&](const auto& m) {
                return m.first < F.B(b).succs[k].argCount && arg(b, k, m.first).kind == Loc::Imm &&
                       arg(b, k, m.first).imm == m.second;
            });
        };
        u32 users = 0;
        for (auto [b, k] : in[t])
            users += user(b, k);
        // The block laid out before may fall into t only by way of the pad.
        BlockId prev = m_order[i - 1];
        bool ok = users >= 2;
        for (u32 k = 0; ok && k < F.B(prev).succs.size(); ++k)
            if (F.B(prev).succs[k].target == t)
                ok = F.Terminator(prev) != None && F.I(F.Terminator(prev)).op == Op::Jump && user(prev, k);
        if (!ok)
            continue;
        for (auto [b, k] : in[t])
            if (user(b, k)) {
                if (m_padUser[b].empty())
                    m_padUser[b].assign(F.B(b).succs.size(), 0);
                m_padUser[b][k] = 1;
            }
        m_padOf[t] = i32(m_pads.size());
        m_pads.push_back({A.NewLabel(), std::move(moves)});
    }
}

void Gen::EmitBlock(BlockId b, BlockId next) {
    if (m_padOf[b] >= 0) {
        const Pad& pad = m_pads[m_padOf[b]];
        A.Bind(pad.label);
        std::vector<std::pair<Loc, Loc>> moves;
        for (auto [p, imm] : pad.moves)
            moves.push_back({m_loc[F.B(b).params[p]], Loc{Loc::Imm, 0, 0, imm}});
        ParallelMove(moves);
    }
    if (m_loopHead[b])
        A.Align(16);
    A.Bind(m_labels[b]);
    const Block& blk = F.B(b);
    m_emitBlock = b;
    usize reload = 0;
    const auto& reloads = m_reloads.empty() ? std::vector<Reload>{} : m_reloads[b];
    for (usize i = 0; i < blk.insts.size(); ++i) {
        ValueId v = blk.insts[i];
        const Inst& in = F.I(v);
        for (; reload < reloads.size() && reloads[reload].pos <= m_pos[v]; ++reload)
            ToGpr(Gpr(reloads[reload].reg), m_loc[reloads[reload].v]);
        m_emitPos = m_pos[v];
        if (IsTerminator(in.op)) {
            m_inInst = false;
            EmitTerminator(b, v, next);
            break;
        }
        if (m_fused[v] == 3)
            continue;
        if (m_fused[v] == 1) {
            m_foldedLoad = v;
            continue;
        }
        if (m_fused[v] == 2)
            m_skip = v;
        m_inInst = true;
        EmitInst(v);
        m_inInst = false;
        if (!m_error.empty())
            return;
        if (!m_local.empty())
            if (auto it = m_local.find(u64(v) << 32 | b); it != m_local.end() && it->second[0].lo == m_pos[v] &&
                                                           it->second[0].store)
                FromGpr(m_loc[v], Gpr(it->second[0].reg));
    }
}

void Gen::Emit() {
    for (BlockId b : m_order)
        for (ValueId v : F.B(b).insts)
            if (F.I(v).op == Op::Const)
                m_constCount[{m_loc[v].imm, None}] += m_uses[v];
            else if (F.I(v).op == Op::Sym)
                ++m_constCount[{F.I(v).imm, F.I(v).sym}];
    m_entry = A.NewLabel();
    A.Bind(m_entry);
    for (Gpr g : m_pushed)
        A.Push(g);
    if (m_frame)
        A.AluRI(Alu::Sub, true, Gpr::Rsp, i32(m_frame));
    u32 slot = m_xmmSave;
    for (u32 r = 0; r < 16; ++r)
        if ((m_usedXmm & XmmCalleeSaved) >> r & 1) {
            A.MovupsStore(StackMem(i32(slot)), Xmm(r));
            slot += 16;
        }
    std::vector<std::pair<Loc, Loc>> entry;
    static constexpr Gpr ArgRegs[] = {Gpr::Rdx, Gpr::R8, Gpr::R9};
    for (ValueId v : F.B(0).insts) {
        const Inst& in = F.I(v);
        if (in.op == Op::Thread && m_uses[v]) {
            entry.push_back({L(v), Loc{Loc::Gp, u8(Gpr::Rcx)}});
        } else if (in.op == Op::Args && m_uses[v]) {
            if (in.imm < 3) {
                entry.push_back({L(v), Loc{Loc::Gp, u8(ArgRegs[in.imm])}});
            } else {
                Loc src{Loc::Stack};
                src.off = i32(m_pushed.size() * 8 + m_frame + 8 + 8 * (in.imm + 1));
                entry.push_back({L(v), src});
            }
        } else {
            continue;
        }
        // A spilled entry value that starts out in a register goes to both.
        if (auto it = m_local.find(u64(v) << 32 | 0); it != m_local.end() && it->second[0].lo == m_pos[v])
            entry.push_back({Loc{Loc::Gp, it->second[0].reg}, entry.back().second});
    }
    ParallelMove(entry);
    m_labels.resize(F.BlockCount());
    for (BlockId b = 0; b < F.BlockCount(); ++b)
        m_labels[b] = A.NewLabel();
    m_layoutPos.assign(F.BlockCount(), ~0u);
    for (u32 i = 0; i < m_order.size(); ++i)
        m_layoutPos[m_order[i]] = i;
    m_loopHead.assign(F.BlockCount(), 0);
    for (BlockId p : m_order)
        if (!F.B(p).cold)
            for (const Succ& s : F.B(p).succs)
                if (m_layoutPos[s.target] <= m_layoutPos[p] && !F.B(s.target).cold)
                    m_loopHead[s.target] = 1;
    Pads();
    u32 coldStart = ~0u;
    for (usize i = 0; i < m_order.size() && m_error.empty(); ++i) {
        if (coldStart == ~0u && F.B(m_order[i]).cold)
            coldStart = A.Offset();
        EmitBlock(m_order[i], i + 1 < m_order.size() ? m_order[i + 1] : None);
    }
    u32 hotEnd = coldStart == ~0u ? A.Offset() : coldStart;
    A.FinishShort();
    m_coldStart = coldStart == ~0u ? u32(A.Code().size()) : A.Moved(hotEnd);
    for (Reloc& r : m_relocs)
        r.offset = A.Moved(r.offset);
    for (auto& use : m_literalUses)
        use.first = A.Moved(use.first);
    for (auto& call : m_callSites)
        call.first = A.Moved(call.first);
    if (m_literals.empty())
        return;
    std::vector<u8>& code = A.Code();
    while (code.size() % 8)
        code.push_back(0xcc);
    u32 base = m_literalBase = u32(code.size());
    for (auto [value, sym] : m_literals) {
        if (sym != None)
            m_relocs.push_back({u32(code.size()), sym});
        for (int i = 0; i < 8; ++i)
            code.push_back(u8(u64(value) >> (8 * i)));
    }
    for (auto [at, index] : m_literalUses) {
        i32 disp = i32(base + 8 * index) - i32(at + 4);
        std::memcpy(code.data() + at, &disp, 4);
    }
}

bool Gen::Run(std::vector<u8>& out, CodeStats* stats) {
    Order();
    Number();
    Liveness();
    Allocate();
    Fuse();
    LocalRegisters();
    Layout();
    Emit();
    if (!m_error.empty())
        return false;
    out = std::move(A.Code());
    if (stats) {
        stats->spills = m_spillSlots;
        stats->coldStart = m_coldStart;
        stats->frameSize = m_frame;
        stats->relocs = std::move(m_relocs);
        stats->literalBase = m_literals.empty() ? 0 : m_literalBase;
        stats->literalUses = std::move(m_literalUses);
        stats->callSites = std::move(m_callSites);
    }
    return true;
}

} // namespace

bool Generate(const Function& f, std::vector<u8>& code, std::string& error, CodeStats* stats) {
    Gen g(f, error);
    return g.Run(code, stats);
}

} // namespace Rift::R6
