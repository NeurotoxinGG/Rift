#include "Rift/Opt/IfConvert.h"

#include <unordered_map>

namespace Rift::Opt {

using namespace HIR;

namespace {

constexpr u32 MaxArmValues = 4;

class IfConverter {
public:
    explicit IfConverter(Graph& g) : G(g) {}

    IfConvertStats Run() {
        for (BlockId b = 0; b < G.BlockCount(); ++b)
            if (!G.B(b).dead && TryConvert(b))
                ++m_stats.converted;
        if (m_stats.converted)
            G.RemoveUnreachableBlocks();
        return m_stats;
    }

private:
    bool Cheap(const Value& x) const {
        if (!IsPure(x.op) || MayThrow(x.op) || x.op == Op::Param)
            return false;
        switch (x.op) {
        case Op::Div:
        case Op::Rem:
        case Op::ConstString:
        case Op::ConstClass:
        case Op::ConstMethodType:
        case Op::ConstMethodHandle:
        case Op::ConstDynamic:
        case Op::ExceptionObject:
            return false;
        default:
            return true;
        }
    }

    std::vector<ValueId> Args(BlockId b, u32 succ) const {
        std::vector<ValueId> scratch;
        auto span = G.EdgeArgs(b, succ, scratch);
        return {span.begin(), span.end()};
    }

    // An arm block: entered only from b, no params, cheap values, ends in a jump.
    bool Arm(BlockId a, BlockId b, u32& count) const {
        const Block& blk = G.B(a);
        if (blk.preds.size() != 1 || blk.preds[0].block != b || !blk.params.empty() || blk.exceptional)
            return false;
        ValueId term = G.Terminator(a);
        if (term == NoIndex || G.V(term).op != Op::Jump)
            return false;
        for (ValueId v = blk.first; v != term; v = G.V(v).next) {
            if (!Cheap(G.V(v)) || ++count > MaxArmValues)
                return false;
        }
        return true;
    }

    bool TryConvert(BlockId b) {
        ValueId term = G.Terminator(b);
        if (term == NoIndex || G.V(term).op != Op::Branch)
            return false;
        const Block& blk = G.B(b);
        BlockId t = blk.succs[0].target, f = blk.succs[1].target;
        if (t == f || t == b || f == b)
            return false;
        u32 count = 0;
        BlockId keep, join;
        std::vector<ValueId> argsT, argsF;
        bool tArm = blk.succs[0].argCount == 0 && Arm(t, b, count);
        bool fArm = blk.succs[1].argCount == 0 && Arm(f, b, count);
        auto jumpTarget = [&](BlockId a) { return G.B(a).succs[0].target; };
        if (tArm && fArm && jumpTarget(t) == jumpTarget(f)) {
            join = jumpTarget(t);
            keep = t;
            argsT = Args(t, 0);
            argsF = Args(f, 0);
        } else if (fArm && jumpTarget(f) == t) {
            join = t;
            keep = f;
            argsT = Args(b, 0);
            argsF = Args(f, 0);
        } else if (tArm && jumpTarget(t) == f) {
            join = f;
            keep = t;
            argsT = Args(t, 0);
            argsF = Args(b, 1);
        } else {
            return false;
        }
        if (join == b || G.B(join).preds.size() != 2 || G.B(join).exceptional)
            return false;
        // Every join parameter must differ in at most a select; nothing to gain when no parameter differs.
        bool differs = false;
        for (usize i = 0; i < argsT.size(); ++i)
            differs |= argsT[i] != argsF[i];
        if (!differs)
            return false;

        ValueId cond = G.Operand(term, 0);
        std::unordered_map<ValueId, ValueId> moved;
        auto hoist = [&](BlockId a) {
            if (a == join)
                return;
            ValueId at = G.Terminator(a);
            for (ValueId v = G.B(a).first; v != at;) {
                ValueId next = G.V(v).next;
                const Value x = G.V(v);
                std::vector<ValueId> ops;
                for (u32 i = 0; i < G.OperandCount(v); ++i) {
                    ValueId o = G.Operand(v, i);
                    auto it = moved.find(o);
                    ops.push_back(it == moved.end() ? o : it->second);
                }
                ValueId c = G.InsertBefore(term, x.op, x.type, ops, x.aux);
                G.V(c).bci = x.bci;
                G.StampOf(c) = G.StampOf(v);
                moved[v] = c;
                v = next;
            }
        };
        hoist(t);
        hoist(f);
        auto map = [&](ValueId v) {
            auto it = moved.find(v);
            return it == moved.end() ? v : it->second;
        };
        std::vector<ValueId> sel(argsT.size());
        for (usize i = 0; i < argsT.size(); ++i) {
            ValueId a = map(argsT[i]), c = map(argsF[i]);
            if (a == c) {
                sel[i] = a;
                continue;
            }
            ValueId ops[3] = {cond, a, c};
            sel[i] = G.InsertBefore(term, Op::Select, G.V(G.B(join).params[i]).type, ops);
        }
        // Branch to the kept block only, which now jumps to the join with the selected values.
        G.FoldToJump(b, keep == t ? 0 : 1);
        if (keep != join) {
            ValueId kt = G.Terminator(keep);
            for (ValueId v = G.B(keep).first; v != kt;) {
                ValueId next = G.V(v).next;
                G.ReplaceAllUses(v, map(v));
                G.Remove(v);
                v = next;
            }
            for (usize i = 0; i < sel.size(); ++i)
                G.SetOperand(kt, u32(i), sel[i]);
        }
        return true;
    }

    Graph& G;
    IfConvertStats m_stats;
};

} // namespace

IfConvertStats IfConvert(Graph& g) { return IfConverter(g).Run(); }

} // namespace Rift::Opt
