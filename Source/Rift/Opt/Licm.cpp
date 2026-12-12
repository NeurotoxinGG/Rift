#include "Rift/Opt/Licm.h"

#include "Rift/Analysis/Dominators.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace Rift::Opt {

using namespace HIR;

namespace {

class LoopOptimizer {
public:
    explicit LoopOptimizer(Graph& g) : G(g) {}

    LicmStats Run() {
        // Each transformation adds blocks, so analyses are rebuilt per loop; loops are visited innermost first.
        std::set<BlockId> done;
        for (u32 round = 0; round < 64; ++round) {
            Analysis::Dominators dom(G);
            Analysis::LoopInfo loops(G, dom);
            if (loops.HasIrreducible())
                break;
            std::vector<const Analysis::Loop*> order;
            for (const Analysis::Loop& l : loops.Loops())
                if (!done.count(l.header))
                    order.push_back(&l);
            if (order.empty())
                break;
            std::sort(order.begin(), order.end(), [](auto* a, auto* b) { return a->depth > b->depth; });
            const Analysis::Loop& loop = *order.front();
            done.insert(loop.header);
            Process(loop, dom);
        }
        return m_stats;
    }

private:
    struct Summary {
        bool calls = false;
        bool mayThrow = false;
        bool exceptionEdges = false;
        std::unordered_set<const JField*> storedFields;
        std::unordered_set<u8> storedArrays; // element types
    };

    ValueId Strip(ValueId v) const {
        while (G.V(v).op == Op::NullCheck)
            v = G.Operand(v, 0);
        return v;
    }

    bool NonNull(ValueId v) const { return G.V(v).op == Op::NullCheck || G.StampOf(v).IsNonNull(); }

    // A block outside the loop that is the only way in and falls straight into the header.
    BlockId Preheader(const Analysis::Loop& loop, const std::unordered_set<BlockId>& in) {
        BlockId outside = NoIndex;
        u32 succ = 0;
        for (const PredEdge& p : G.B(loop.header).preds) {
            if (in.count(p.block))
                continue;
            if (outside != NoIndex)
                return NoIndex;
            outside = p.block;
            succ = p.succIndex;
        }
        if (outside == NoIndex)
            return NoIndex;
        ValueId t = G.Terminator(outside);
        if (G.V(t).op == Op::TryJump)
            return NoIndex;
        if (G.B(outside).succs.size() == 1)
            return outside;
        return G.SplitEdge(outside, succ);
    }

    Summary Summarize(const std::unordered_set<BlockId>& in) const {
        Summary s;
        for (BlockId b : in)
            for (ValueId v = G.B(b).first; v != NoIndex; v = G.V(v).next) {
                const Value& x = G.V(v);
                if (MayThrow(x.op))
                    s.mayThrow = true;
                switch (x.op) {
                case Op::PutField:
                case Op::PutStatic:
                    s.storedFields.insert(x.Ptr<JField>());
                    if (x.Ptr<JField>()->IsVolatile())
                        s.calls = true;
                    break;
                case Op::GetField:
                case Op::GetStatic:
                    if (x.Ptr<JField>()->IsVolatile())
                        s.calls = true;
                    break;
                case Op::ArrayStore:
                    s.storedArrays.insert(u8(G.V(G.Operand(v, 2)).type));
                    break;
                case Op::TryJump:
                    s.exceptionEdges = true;
                    break;
                case Op::ClassInit:
                case Op::MonitorEnter:
                case Op::MonitorExit:
                case Op::LinkError:
                    s.calls = true;
                    break;
                default:
                    if (IsInvoke(x.op))
                        s.calls = true;
                    break;
                }
            }
        return s;
    }

    bool Invariant(ValueId v, const std::unordered_set<BlockId>& in) const {
        for (u32 i = 0; i < G.OperandCount(v); ++i)
            if (in.count(G.V(G.Operand(v, i)).block))
                return false;
        return true;
    }

    bool Hoistable(ValueId v, const Summary& s) const {
        const Value& x = G.V(v);
        if (x.op == Op::Param || IsTerminator(x.op))
            return false;
        if (IsPure(x.op) && !MayThrow(x.op)) {
            switch (x.op) {
            case Op::ExceptionObject:
                return false;
            default:
                return true;
            }
        }
        switch (x.op) {
        case Op::ArrayLength:
            return NonNull(G.Operand(v, 0));
        case Op::GetField:
            return !s.calls && !x.Ptr<JField>()->IsVolatile() && !s.storedFields.count(x.Ptr<JField>()) &&
                   NonNull(G.Operand(v, 0));
        case Op::GetStatic:
            return !s.calls && !x.Ptr<JField>()->IsVolatile() && !s.storedFields.count(x.Ptr<JField>());
        default:
            return false;
        }
    }

    void Process(const Analysis::Loop& loop, const Analysis::Dominators& dom) {
        std::unordered_set<BlockId> in(loop.blocks.begin(), loop.blocks.end());
        if (G.B(loop.header).exceptional)
            return;
        BlockId pre = Preheader(loop, in);
        if (pre == NoIndex)
            return;
        Summary s = Summarize(in);
        Hoist(loop, in, pre, s, dom);
        if (!s.calls && !s.mayThrow && !s.exceptionEdges)
            Promote(loop, in, pre);
    }

    void Hoist(const Analysis::Loop& loop, const std::unordered_set<BlockId>& in, BlockId pre, const Summary& s,
               const Analysis::Dominators& dom) {
        ValueId at = G.Terminator(pre);
        std::vector<BlockId> blocks(loop.blocks.begin(), loop.blocks.end());
        std::sort(blocks.begin(), blocks.end(), [&](BlockId a, BlockId b) { return dom.RpoIndex(a) < dom.RpoIndex(b); });
        bool changed = true;
        while (changed) {
            changed = false;
            for (BlockId b : blocks)
                for (ValueId v = G.B(b).first; v != NoIndex;) {
                    ValueId next = G.V(v).next;
                    if (Invariant(v, in) && Hoistable(v, s)) {
                        const Value x = G.V(v);
                        std::vector<ValueId> ops;
                        for (u32 i = 0; i < G.OperandCount(v); ++i)
                            ops.push_back(G.Operand(v, i));
                        ValueId c = G.InsertBefore(at, x.op, x.type, ops, x.aux);
                        G.V(c).bci = x.bci;
                        G.StampOf(c) = G.StampOf(v);
                        G.ReplaceAllUses(v, c);
                        G.Remove(v);
                        ++m_stats.hoisted;
                        changed = true;
                    }
                    v = next;
                }
        }
    }

    // Keeps a field of a loop-invariant object in SSA values across the loop: one load before it, one store on
    // each exit. Only for loops that neither call nor throw, so no one can observe the field meanwhile.
    void Promote(const Analysis::Loop& loop, const std::unordered_set<BlockId>& in, BlockId pre) {
        std::map<std::pair<ValueId, const JField*>, bool> keys;
        std::unordered_map<const JField*, ValueId> baseOf;
        std::unordered_set<const JField*> bad;
        for (BlockId b : in)
            for (ValueId v = G.B(b).first; v != NoIndex; v = G.V(v).next) {
                const Value& x = G.V(v);
                if (x.op != Op::GetField && x.op != Op::PutField)
                    continue;
                const JField* f = x.Ptr<JField>();
                ValueId base = Strip(G.Operand(v, 0));
                auto [it, fresh] = baseOf.emplace(f, base);
                if (!fresh && it->second != base)
                    bad.insert(f);
                if (in.count(G.V(base).block) || f->IsVolatile())
                    bad.insert(f);
                if (x.op == Op::PutField)
                    keys[{base, f}] = true;
            }
        for (auto& [key, stored] : keys) {
            if (bad.count(key.second))
                continue;
            PromoteOne(loop, in, pre, key.first, key.second);
            ++m_stats.promoted;
        }
    }

    void PromoteOne(const Analysis::Loop& loop, const std::unordered_set<BlockId>& in, BlockId pre, ValueId base,
                    const JField* field) {
        Analysis::Dominators dom(G);
        Type vt = FromBasicType(field->type);
        // The initial value, loaded once before the loop. A non-null base: the loop's own accesses prove it.
        ValueId baseRef = base;
        ValueId init = G.InsertBefore(G.Terminator(pre), Op::GetField, vt, {baseRef}, reinterpret_cast<u64>(field));
        // Parameters at the header and every merge inside the loop hold the current value.
        std::unordered_map<BlockId, ValueId> param;
        for (BlockId b : loop.blocks)
            if (b == loop.header || G.B(b).preds.size() > 1)
                param[b] = G.AddParam(b, vt);
        std::unordered_map<BlockId, ValueId> out;
        std::vector<std::pair<BlockId, ValueId>> stack{{loop.header, init}};
        while (!stack.empty()) {
            auto [b, cur] = stack.back();
            stack.pop_back();
            if (auto it = param.find(b); it != param.end())
                cur = it->second;
            for (ValueId v = G.B(b).first; v != NoIndex;) {
                ValueId next = G.V(v).next;
                const Value& x = G.V(v);
                if ((x.op == Op::GetField || x.op == Op::PutField) && x.Ptr<JField>() == field &&
                    Strip(G.Operand(v, 0)) == base) {
                    if (x.op == Op::GetField) {
                        G.ReplaceAllUses(v, cur);
                    } else {
                        ValueId val = G.Operand(v, 1);
                        if (G.V(val).type != vt)
                            val = G.InsertBefore(v, Op::Narrow, vt, {val});
                        cur = val;
                    }
                    G.Remove(v);
                }
                v = next;
            }
            out[b] = cur;
            for (BlockId c : dom.Children(b))
                if (in.count(c))
                    stack.push_back({c, cur});
        }
        // Edge arguments into the new parameters, from the preheader and from inside the loop.
        auto feed = [&](BlockId from, ValueId value) {
            const auto succs = G.B(from).succs;
            for (u32 s = 0; s < succs.size(); ++s)
                if (param.count(succs[s].target)) {
                    G.AppendEdgeArgs(from, s, std::span<const ValueId>(&value, 1));
                }
        };
        feed(pre, init);
        for (BlockId b : loop.blocks)
            feed(b, out[b]);
        // A store on every exit edge.
        std::vector<std::pair<BlockId, u32>> exits;
        for (BlockId b : loop.blocks)
            for (u32 s = 0; s < G.B(b).succs.size(); ++s)
                if (!in.count(G.B(b).succs[s].target))
                    exits.push_back({b, s});
        for (auto [b, s] : exits) {
            BlockId n = G.SplitEdge(b, s);
            ValueId ops[2] = {base, out[b]};
            ValueId st = G.InsertBefore(G.Terminator(n), Op::PutField, Type::Void, ops, reinterpret_cast<u64>(field));
            G.V(st).bci = G.V(G.Terminator(n)).bci;
        }
    }

    Graph& G;
    LicmStats m_stats;
};

} // namespace

LicmStats OptimizeLoops(Graph& g) { return LoopOptimizer(g).Run(); }

} // namespace Rift::Opt
