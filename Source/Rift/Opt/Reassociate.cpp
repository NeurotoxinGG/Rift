#include "Rift/Opt/Reassociate.h"

#include <algorithm>

namespace Rift::Opt {

using namespace HIR;

namespace {

bool Associative(Op op) { return op == Op::Add || op == Op::Mul || op == Op::And || op == Op::Or || op == Op::Xor; }

class Reassociator {
public:
    explicit Reassociator(Graph& g) : G(g) {}

    ReassociateStats Run() {
        for (BlockId b = 0; b < G.BlockCount(); ++b) {
            if (G.B(b).dead)
                continue;
            std::vector<ValueId> roots;
            G.ForEachValue(b, [&](ValueId v) {
                if (IsRoot(v))
                    roots.push_back(v);
            });
            for (ValueId r : roots)
                Rebuild(r);
        }
        return m_stats;
    }

private:
    bool Same(ValueId v, Op op, Type t, BlockId b) const {
        const Value& x = G.V(v);
        return x.op == op && x.type == t && x.block == b;
    }

    // The top of a tree: an associative op whose result is not consumed by the same op in the same block.
    bool IsRoot(ValueId v) const {
        const Value& x = G.V(v);
        if (!Associative(x.op) || (x.type != Type::I32 && x.type != Type::I64))
            return false;
        bool inner = false;
        if (G.UseCount(v) == 1)
            G.ForEachUse(v, [&](ValueId user, u32) { inner = Same(user, x.op, x.type, x.block); });
        return !inner;
    }

    void Collect(ValueId v, Op op, Type t, BlockId b, std::vector<ValueId>& leaves, std::vector<ValueId>& inner,
                 bool root) {
        if (!root && (!Same(v, op, t, b) || G.UseCount(v) != 1)) {
            leaves.push_back(v);
            return;
        }
        inner.push_back(v);
        Collect(G.Operand(v, 0), op, t, b, leaves, inner, false);
        Collect(G.Operand(v, 1), op, t, b, leaves, inner, false);
    }

    void Rebuild(ValueId root) {
        const Value x = G.V(root);
        std::vector<ValueId> leaves, inner;
        Collect(root, x.op, x.type, x.block, leaves, inner, true);
        if (leaves.size() < 4)
            return;
        // Loop-carried values (block parameters) go last; everything else pairs up level by level.
        std::stable_partition(leaves.begin(), leaves.end(), [&](ValueId l) { return G.V(l).op != Op::Param; });
        auto carried = std::find_if(leaves.begin(), leaves.end(), [&](ValueId l) { return G.V(l).op == Op::Param; });
        std::vector<ValueId> level(leaves.begin(), carried), tail(carried, leaves.end());
        if (tail.empty() || level.size() < 2)
            return;
        while (level.size() > 1) {
            std::vector<ValueId> next;
            for (usize i = 0; i + 1 < level.size(); i += 2)
                next.push_back(G.InsertBefore(root, x.op, x.type, {level[i], level[i + 1]}));
            if (level.size() % 2)
                next.push_back(level.back());
            level = std::move(next);
        }
        ValueId acc = level[0];
        for (usize i = 0; i + 1 < tail.size(); ++i)
            acc = G.InsertBefore(root, x.op, x.type, {acc, tail[i]});
        G.SetOperand(root, 0, acc);
        G.SetOperand(root, 1, tail.back());
        for (ValueId v : inner)
            if (v != root && !G.HasUses(v))
                G.Remove(v);
        ++m_stats.trees;
    }

    Graph& G;
    ReassociateStats m_stats;
};

} // namespace

ReassociateStats Reassociate(Graph& g) { return Reassociator(g).Run(); }

} // namespace Rift::Opt
