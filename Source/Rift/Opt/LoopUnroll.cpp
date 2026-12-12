#include "Rift/Opt/LoopUnroll.h"

#include "Rift/Analysis/Dominators.h"

#include <algorithm>
#include <unordered_map>

namespace Rift::Opt {

using namespace HIR;

namespace {

struct Candidate {
    BlockId header;
    BlockId body;
    u32 bodySucc;   // index of the header's branch successor that enters the body
    ValueId cond;   // the header's compare
    u32 ivOperand;  // which compare operand is the induction parameter
    ValueId limit;  // the loop-invariant bound
    i32 step;
    u32 factor;
};

class Unroller {
public:
    explicit Unroller(Graph& g) : G(g) {}

    UnrollStats Run() {
        std::vector<Candidate> cands;
        {
            Analysis::Dominators dom(G);
            Analysis::LoopInfo loops(G, dom);
            if (loops.HasIrreducible())
                return m_stats;
            for (const Analysis::Loop& loop : loops.Loops())
                if (auto c = Match(loop))
                    cands.push_back(*c);
        }
        for (const Candidate& c : cands) {
            Transform(c);
            ++m_stats.loops;
        }
        return m_stats;
    }

private:
    std::vector<ValueId> Args(BlockId b, u32 succ) const {
        std::vector<ValueId> scratch;
        auto span = G.EdgeArgs(b, succ, scratch);
        return {span.begin(), span.end()};
    }

    bool InLoop(ValueId v, BlockId h, BlockId l) const {
        BlockId b = G.V(v).block;
        return b == h || b == l;
    }

    std::optional<Candidate> Match(const Analysis::Loop& loop) const {
        if (loop.blocks.size() != 2 || loop.latches.size() != 1)
            return std::nullopt;
        BlockId h = loop.header, l = loop.latches[0];
        if (l == h || G.B(l).preds.size() != 1 || !G.B(l).params.empty() || G.B(h).exceptional)
            return std::nullopt;
        ValueId term = G.Terminator(h), lterm = G.Terminator(l);
        if (term == NoIndex || G.V(term).op != Op::Branch || lterm == NoIndex || G.V(lterm).op != Op::Jump)
            return std::nullopt;
        const Block& hb = G.B(h);
        u32 bodySucc = hb.succs[0].target == l ? 0 : hb.succs[1].target == l ? 1 : 2;
        if (bodySucc == 2 || hb.succs[bodySucc].argCount != 0 || hb.succs[0].target == hb.succs[1].target)
            return std::nullopt;
        // The header holds nothing but its compare.
        ValueId cond = G.Operand(term, 0);
        if (G.V(cond).op != Op::Compare || G.V(cond).block != h || G.B(h).first != cond || G.V(cond).next != term ||
            G.UseCount(cond) != 1)
            return std::nullopt;
        Cond k = CompareCond(G.V(cond).aux);
        // Normalize to "iv < bound enters the body".
        ValueId a = G.Operand(cond, 0), b = G.Operand(cond, 1);
        if (bodySucc == 1)
            k = Negate(k);
        u32 ivOperand;
        if (k == Cond::Lt)
            ivOperand = 0;
        else if (k == Cond::Gt)
            ivOperand = 1;
        else
            return std::nullopt;
        ValueId iv = ivOperand == 0 ? a : b, bound = ivOperand == 0 ? b : a;
        if (G.V(iv).op != Op::Param || G.V(iv).block != h || G.V(iv).type != Type::I32 || InLoop(bound, h, l) ||
            G.V(bound).type != Type::I32)
            return std::nullopt;
        u32 index = u32(std::find(hb.params.begin(), hb.params.end(), iv) - hb.params.begin());
        ValueId next = Args(l, 0)[index];
        const Value& n = G.V(next);
        if (n.op != Op::Add)
            return std::nullopt;
        ValueId other = G.Operand(next, 0) == iv ? G.Operand(next, 1) : G.Operand(next, 1) == iv ? G.Operand(next, 0) : NoIndex;
        if (other == NoIndex || G.V(other).op != Op::Const)
            return std::nullopt;
        i32 step = i32(u32(G.V(other).aux));
        if (step <= 0 || step > (1 << 20))
            return std::nullopt;
        // The body must not use the compare, and stays small.
        u32 size = 0;
        for (ValueId v = G.B(l).first; v != lterm; v = G.V(v).next) {
            ++size;
            for (u32 i = 0; i < G.OperandCount(v); ++i)
                if (G.Operand(v, i) == cond)
                    return std::nullopt;
        }
        u32 factor = size <= 16 ? 4 : size <= 40 ? 2 : 1;
        if (factor == 1)
            return std::nullopt;
        return Candidate{h, l, bodySucc, cond, ivOperand, bound, step, factor};
    }

    ValueId Clone(ValueId v, BlockId into, ValueId before, std::unordered_map<ValueId, ValueId>& map) {
        const Value x = G.V(v);
        std::vector<ValueId> ops;
        for (u32 i = 0; i < G.OperandCount(v); ++i) {
            ValueId o = G.Operand(v, i);
            auto it = map.find(o);
            ops.push_back(it == map.end() ? o : it->second);
        }
        ValueId c = before == NoIndex ? G.Append(into, x.op, x.type, ops, x.aux) : G.InsertBefore(before, x.op, x.type, ops, x.aux);
        G.V(c).bci = x.bci;
        G.StampOf(c) = G.StampOf(v);
        map[v] = c;
        return c;
    }

    void Transform(const Candidate& c) {
        BlockId h = c.header, l = c.body;
        ValueId term = G.Terminator(h);
        u32 exitSucc = 1 - c.bodySucc;
        BlockId exit = G.B(h).succs[exitSucc].target;
        std::vector<ValueId> exitArgs = Args(h, exitSucc);
        std::vector<ValueId> latchArgs = Args(l, 0);
        std::vector<ValueId> params = G.B(h).params;
        std::vector<ValueId> body;
        for (ValueId v = G.B(l).first; v != G.Terminator(l); v = G.V(v).next)
            body.push_back(v);

        // Remainder loop: a copy of the original, entered from the main loop's exit.
        BlockId rh = G.NewBlock(), rl = G.NewBlock();
        G.B(rh).bci = G.B(h).bci;
        G.B(rl).bci = G.B(l).bci;
        std::unordered_map<ValueId, ValueId> rmap;
        std::vector<ValueId> rparams;
        for (ValueId p : params) {
            ValueId q = G.AddParam(rh, G.V(p).type);
            G.StampOf(q) = G.StampOf(p);
            rmap[p] = q;
            rparams.push_back(q);
        }
        ValueId rcond = Clone(c.cond, rh, NoIndex, rmap);
        auto mapped = [](std::unordered_map<ValueId, ValueId>& m, const std::vector<ValueId>& vs) {
            std::vector<ValueId> out;
            for (ValueId v : vs) {
                auto it = m.find(v);
                out.push_back(it == m.end() ? v : it->second);
            }
            return out;
        };
        std::vector<ValueId> rexit = mapped(rmap, exitArgs);
        EdgeSpec redges[2];
        redges[c.bodySucc] = {rl, {}};
        redges[exitSucc] = {exit, rexit};
        ValueId rt = G.Terminate(rh, Op::Branch, std::span<const ValueId>(&rcond, 1), std::span<const EdgeSpec>(redges, 2));
        G.V(rt).bci = G.V(term).bci;
        for (ValueId v : body)
            Clone(v, rl, NoIndex, rmap);
        std::vector<ValueId> rlatch = mapped(rmap, latchArgs);
        ValueId rj = G.Terminate(rl, Op::Jump, {}, {{rh, rlatch}});
        G.V(rj).bci = G.V(G.Terminator(l)).bci;

        // Uses of the header's parameters after the loop now see the remainder loop's values.
        for (usize i = 0; i < params.size(); ++i) {
            std::vector<std::pair<ValueId, u32>> uses;
            G.ForEachUse(params[i], [&](ValueId user, u32 index) { uses.push_back({user, index}); });
            for (auto [user, index] : uses) {
                BlockId ub = G.V(user).block;
                if (ub != h && ub != l && ub != rh && ub != rl)
                    G.SetOperand(user, index, rparams[i]);
            }
        }

        // Main loop bound: iv < bound - (factor - 1) * step proves the unrolled copies stay in range. A bound too
        // close to INT_MIN for the subtraction leaves everything to the remainder loop.
        i64 span = i64(c.factor - 1) * c.step;
        ValueId at = G.V(c.limit).op == Op::Param ? G.B(G.V(c.limit).block).first : G.V(c.limit).next;
        BlockId lb = G.V(c.limit).block;
        auto k32 = [&](i64 v) { return G.InsertBefore(at, Op::Const, Type::I32, {}, u64(i64(i32(v)))); };
        ValueId small = G.InsertBefore(at, Op::Compare, Type::Bool, {c.limit, k32(INT32_MIN + span)}, u64(Cond::Lt));
        ValueId sub = G.InsertBefore(at, Op::Sub, Type::I32, {c.limit, k32(span)});
        ValueId mainLimit = G.InsertBefore(at, Op::Select, Type::I32, {small, k32(INT32_MIN), sub});
        // The main loop also stops short of INT_MAX, so i + c for the small offsets in its body never wraps; the
        // remainder loop runs the iterations past that.
        constexpr i64 Headroom = 4096;
        ValueId big = G.InsertBefore(at, Op::Compare, Type::Bool, {mainLimit, k32(INT32_MAX - Headroom)}, u64(Cond::Gt));
        mainLimit = G.InsertBefore(at, Op::Select, Type::I32, {big, k32(INT32_MAX - Headroom), mainLimit});
        (void)lb;

        ValueId ops[2];
        ops[c.ivOperand] = params[std::find(params.begin(), params.end(), G.Operand(c.cond, c.ivOperand)) - params.begin()];
        ops[1 - c.ivOperand] = mainLimit;
        ValueId mcond = G.Append(h, Op::Compare, Type::Bool, ops, G.V(c.cond).aux);
        u32 bci = G.V(term).bci;
        G.Remove(term);
        G.Remove(c.cond);
        EdgeSpec medges[2];
        medges[c.bodySucc] = {l, {}};
        medges[exitSucc] = {rh, params};
        ValueId mt = G.Terminate(h, Op::Branch, std::span<const ValueId>(&mcond, 1), std::span<const EdgeSpec>(medges, 2));
        G.V(mt).bci = bci;

        // Main body: factor copies, each fed by the previous copy's next-iteration values.
        ValueId lterm = G.Terminator(l);
        std::vector<ValueId> cur = latchArgs;
        for (u32 k = 1; k < c.factor; ++k) {
            std::unordered_map<ValueId, ValueId> m;
            for (usize i = 0; i < params.size(); ++i)
                m[params[i]] = cur[i];
            for (ValueId v : body)
                Clone(v, l, lterm, m);
            cur = mapped(m, latchArgs);
        }
        for (usize i = 0; i < cur.size(); ++i)
            G.SetOperand(lterm, u32(i), cur[i]);
    }

    Graph& G;
    UnrollStats m_stats;
};

} // namespace

UnrollStats UnrollLoops(Graph& g) { return Unroller(g).Run(); }

} // namespace Rift::Opt
