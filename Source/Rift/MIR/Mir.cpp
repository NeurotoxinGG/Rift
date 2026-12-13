#include "Rift/MIR/Mir.h"

#include <algorithm>
#include <format>

namespace Rift::MIR {

BlockId Function::NewBlock() {
    m_blocks.emplace_back();
    return BlockId(m_blocks.size() - 1);
}

ValueId Function::AddParam(BlockId b, Ty t) {
    Inst in{Op::Param, t};
    in.block = b;
    in.imm = i64(m_blocks[b].params.size());
    m_insts.push_back(in);
    ValueId v = ValueId(m_insts.size() - 1);
    m_blocks[b].params.push_back(v);
    return v;
}

ValueId Function::EmitN(BlockId b, Op op, Ty t, const std::vector<ValueId>& operands, i64 imm) {
    Inst in{op, t};
    in.block = b;
    in.imm = imm;
    in.operandBegin = u32(m_operands.size());
    in.operandCount = u32(operands.size());
    m_operands.insert(m_operands.end(), operands.begin(), operands.end());
    m_insts.push_back(in);
    ValueId v = ValueId(m_insts.size() - 1);
    m_blocks[b].insts.push_back(v);
    return v;
}

ValueId Function::Emit(BlockId b, Op op, Ty t, std::initializer_list<ValueId> operands, i64 imm) {
    return EmitN(b, op, t, std::vector<ValueId>(operands), imm);
}

void Function::AddSucc(BlockId b, BlockId to, const std::vector<ValueId>& args) {
    m_blocks[b].succs.push_back({to, u32(m_edgeArgs.size()), u32(args.size())});
    m_edgeArgs.insert(m_edgeArgs.end(), args.begin(), args.end());
}

void Function::Jump(BlockId b, BlockId to, const std::vector<ValueId>& args) {
    Emit(b, Op::Jump, Ty::Void);
    AddSucc(b, to, args);
}

void Function::Branch(BlockId b, ValueId cond, BlockId t, BlockId f, const std::vector<ValueId>& targs,
                      const std::vector<ValueId>& fargs) {
    Emit(b, Op::Branch, Ty::Void, {cond});
    AddSucc(b, t, targs);
    AddSucc(b, f, fargs);
}

void Function::Ret(BlockId b, ValueId v) {
    if (v == None)
        Emit(b, Op::Ret, Ty::Void);
    else
        Emit(b, Op::Ret, Ty::Void, {v});
}

void Function::Trap(BlockId b) { Emit(b, Op::Trap, Ty::Void); }

void Function::SinkCompares() {
    std::vector<u32> uses(m_insts.size(), 0);
    std::vector<ValueId> user(m_insts.size(), None);
    for (const Block& blk : m_blocks) {
        for (ValueId v : blk.insts)
            for (u32 i = 0; i < m_insts[v].operandCount; ++i) {
                ValueId o = Operand(v, i);
                ++uses[o];
                user[o] = v;
            }
        for (const Succ& s : blk.succs)
            for (u32 i = 0; i < s.argCount; ++i)
                uses[EdgeArg(s, i)] += 2;
    }
    for (Block& blk : m_blocks) {
        auto& insts = blk.insts;
        for (usize i = 0; i + 1 < insts.size(); ++i) {
            ValueId v = insts[i];
            const Inst& in = m_insts[v];
            if ((in.op != Op::Cmp && in.op != Op::FCmp) || uses[v] != 1)
                continue;
            ValueId u = user[v];
            if (m_insts[u].block != in.block || (m_insts[u].op != Op::Select && m_insts[u].op != Op::Branch) ||
                Operand(u, 0) != v)
                continue;
            auto at = std::find(insts.begin() + i + 1, insts.end(), u);
            if (at == insts.end() || at == insts.begin() + i + 1)
                continue;
            insts.erase(insts.begin() + i);
            at = std::find(insts.begin() + i, insts.end(), u);
            insts.insert(at, v);
            --i;
        }
    }
}

namespace {

const char* OpName(Op op) {
    static const char* names[] = {"param", "thread", "args",  "const", "sym", "stackaddr", "add",    "sub",    "mul",
                                  "and",   "or",     "xor",   "shl",   "sar",       "shr",    "sdiv",   "srem",
                                  "neg",   "clz",    "ctz",   "popcnt", "bswap",    "rotl",   "rotr",   "udiv",  "urem",
                                  "mulhigh", "umulhigh", "fadd",   "fsub",  "fmul",  "fdiv",      "fneg",   "fsqrt",
                                  "fround", "ffma", "fmin", "fmax", "cmp",
                                  "fcmp",  "select", "sext8", "sext16", "zext8",    "zext16", "bool",   "sext32", "zext32",
                                  "trunc", "itof",   "ftoi",  "ftof",  "bitstof",   "ftobits", "load",  "store",
                                  "call",  "callind", "vec", "cas", "fence", "jump",   "branch", "switch", "ret",     "trap"};
    return names[u32(op)];
}

const char* TyName(Ty t) {
    static const char* names[] = {"void", "i32", "i64", "f32", "f64", "v256"};
    return names[u32(t)];
}

} // namespace

std::string Function::Print() const {
    std::string out = std::format("function {}\n", name);
    for (BlockId b = 0; b < BlockCount(); ++b) {
        const Block& blk = m_blocks[b];
        out += std::format("b{}(", b);
        for (usize i = 0; i < blk.params.size(); ++i)
            out += std::format("{}v{}: {}", i ? ", " : "", blk.params[i], TyName(I(blk.params[i]).ty));
        out += blk.cold ? "):  ; cold\n" : "):\n";
        for (ValueId v : blk.insts) {
            const Inst& in = I(v);
            out += in.ty == Ty::Void ? "  " : std::format("  v{}: {} = ", v, TyName(in.ty));
            out += OpName(in.op);
            for (u32 i = 0; i < in.operandCount; ++i)
                out += std::format("{} v{}", i ? "," : "", Operand(v, i));
            if (in.op == Op::Const || in.op == Op::Load || in.op == Op::Store || in.op == Op::StackAddr ||
                in.op == Op::Call || in.op == Op::Vec)
                out += std::format(" #{:#x}", in.imm);
            if (in.sym != None)
                out += std::format(" @{}", symbols[in.sym]);
            if (in.op == Op::Cmp || in.op == Op::FCmp)
                out += std::format(" cond{}", u32(in.cond));
            for (usize s = 0; s < blk.succs.size() && IsTerminator(in.op); ++s) {
                const Succ& sc = blk.succs[s];
                out += std::format("{} b{}(", s ? "," : "", sc.target);
                for (u32 i = 0; i < sc.argCount; ++i)
                    out += std::format("{}v{}", i ? ", " : "", EdgeArg(sc, i));
                out += ")";
            }
            out += "\n";
        }
    }
    return out;
}

} // namespace Rift::MIR
