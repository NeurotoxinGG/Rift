#include "Rift/Opt/RangeChecks.h"

#include "Rift/Analysis/Dominators.h"
#include "Rift/HIR/Graph.h"
#include "Rift/Opt/Kernels.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>
#include <map>
#include <tuple>

namespace Rift::Opt {

using namespace HIR;

namespace {

class MemoryOptimizer {
public:
    explicit MemoryOptimizer(Graph& g) : G(g), m_dom(g), m_loops(g, m_dom) {}

    MemoryStats Run();

private:
    ValueId Strip(ValueId v) const {
        while (G.V(v).op == Op::NullCheck || G.V(v).op == Op::Pi || G.V(v).op == Op::BoundsCheck)
            v = G.Operand(v, G.V(v).op == Op::BoundsCheck ? 1 : 0);
        return v;
    }
    enum class Writes { Nothing, Elements, Anything };
    // What memory v may write that a load before it could have read; a new object is nothing anyone read.
    Writes WritesOf(ValueId v) const {
        const Value& x = G.V(v);
        switch (x.op) {
        case Op::New:
        case Op::Box:
        case Op::NewArray:
        case Op::NewMultiArray:
        case Op::ProfileReceiver:
            return Writes::Nothing;
        case Op::ArrayStore:
        case Op::VecStore:
            return Writes::Elements;
        case Op::InvokeStatic:
        case Op::InvokeSpecial:
        case Op::InvokeVirtual: {
            const JMethod* m = x.Ptr<JMethod>();
            const SymbolTable& s = G.GetUniverse().Symbols();
            std::string_view owner = s.Str(m->owner->name), name = s.Str(m->name);
            if (x.op == Op::InvokeStatic && owner == "java/lang/System" && name == "arraycopy")
                return Writes::Elements;
            if (Kernel k; x.op == Op::InvokeStatic && FindKernel(G.GetUniverse(), m, k))
                return KernelWritesElements(k) ? Writes::Elements : Writes::Nothing;
            // Object.clone copies into a new object; an array's cannot be overridden.
            if (x.op != Op::InvokeStatic && owner == "java/lang/Object" && name == "clone") {
                JClass* k = G.StampOf(G.Operand(v, 0)).klass;
                if (x.op == Op::InvokeSpecial || (k && k->IsArray()))
                    return Writes::Nothing;
            }
            return Writes::Anything;
        }
        default:
            return HasEffect(x.op) && !IsGuard(x.op) ? Writes::Anything : Writes::Nothing;
        }
    }
    bool ConstI32(ValueId v, i32& out) const {
        if (G.V(v).op != Op::Const || G.V(v).type != Type::I32)
            return false;
        out = i32(u32(G.V(v).aux));
        return true;
    }
    bool NonNegative(ValueId v) const;
    bool WithinLength(ValueId bound, ValueId arr) const;
    bool CountsUpFromNonNegative(ValueId p) const;
    bool InLoop(const Analysis::Loop& loop, BlockId b) const {
        return std::find(loop.blocks.begin(), loop.blocks.end(), b) != loop.blocks.end();
    }
    bool Guarded(ValueId idx, BlockId at, ValueId arr, bool needNonNegative) const;
    // An int comparison a k b that a dominating branch decided.
    struct Fact {
        ValueId a;
        Cond k;
        ValueId b;
    };
    // The facts that hold along the edge out of 'from' to its successor succ, or at 'from' when succ is NoIndex.
    void FactsAt(BlockId from, u32 succ, std::vector<Fact>& out) const;
    static bool Implies(const std::vector<Fact>& facts, ValueId x, Cond k, ValueId y);
    bool AtLeastZero(const std::vector<Fact>& facts, ValueId x) const;
    bool BoundedLoopIndex(ValueId idx, BlockId at, ValueId arr) const;
    void EliminateBoundsChecks();
    // Key: (kind, base, index or field). Kinds: 0 array element, 1 instance field, 2 static field.
    using Key = std::tuple<u8, ValueId, u64>;
    using Known = std::map<Key, ValueId>;
    void ForwardLoads(BlockId b, Known& known);
    Known EntryKnown(BlockId b, const std::vector<Known>& exits, const std::vector<u8>& done) const;
    // Drops from known what the loop headed by h may write.
    void ClobberLoop(BlockId h, Known& known) const;

    Graph& G;
    Analysis::Dominators m_dom;
    Analysis::LoopInfo m_loops;
    MemoryStats m_stats;
    std::vector<BlockId> m_touched;
};

bool MemoryOptimizer::NonNegative(ValueId v) const {
    i32 c;
    if (ConstI32(v, c))
        return c >= 0;
    switch (G.V(v).op) {
    case Op::ArrayLength:
    case Op::BoundsCheck:
        return true;
    case Op::And:
        return (ConstI32(G.Operand(v, 1), c) && c >= 0) || (ConstI32(G.Operand(v, 0), c) && c >= 0);
    case Op::UShr:
        return ConstI32(G.Operand(v, 1), c) && (c & 31) != 0;
    default:
        return false;
    }
}

// True when bound <= arr.length.
bool MemoryOptimizer::WithinLength(ValueId bound, ValueId arr) const {
    arr = Strip(arr);
    if (G.V(bound).op == Op::ArrayLength && Strip(G.Operand(bound, 0)) == arr)
        return true;
    if (G.V(arr).op == Op::NewArray) {
        ValueId len = G.Operand(arr, 0);
        if (len == bound)
            return true;
        i32 a, b;
        if (ConstI32(len, a) && ConstI32(bound, b))
            return b <= a;
    }
    return false;
}

// A loop header parameter that enters non-negative and only ever grows by one.
bool MemoryOptimizer::CountsUpFromNonNegative(ValueId p) const {
    if (G.V(p).op != Op::Param || G.V(p).type != Type::I32)
        return false;
    BlockId h = G.V(p).block;
    if (!m_loops.IsHeader(h))
        return false;
    const Analysis::Loop& loop = m_loops.Loops()[m_loops.LoopOf(h)];
    u32 index = u32(G.V(p).aux);
    std::vector<ValueId> scratch;
    for (const PredEdge& pe : G.B(h).preds) {
        if (!m_dom.Reachable(pe.block))
            continue;
        ValueId arg = G.EdgeArgs(pe.block, pe.succIndex, scratch)[index];
        if (InLoop(loop, pe.block)) {
            const Value& x = G.V(arg);
            i32 c;
            bool step = x.op == Op::Add && ((G.Operand(arg, 0) == p && ConstI32(G.Operand(arg, 1), c) && c == 1) ||
                                            (G.Operand(arg, 1) == p && ConstI32(G.Operand(arg, 0), c) && c == 1));
            if (!step && arg != p)
                return false;
        } else if (!NonNegative(arg)) {
            return false;
        }
    }
    return true;
}

// Whether a dominating branch proves idx < arr.length (and, with an unsigned compare, idx >= 0) at block 'at'.
bool MemoryOptimizer::Guarded(ValueId idx, BlockId at, ValueId arr, bool needNonNegative) const {
    for (BlockId d = at; d != NoIndex && d != G.Entry();) {
        BlockId idom = m_dom.Idom(d);
        const Block& blk = G.B(d);
        if (blk.preds.size() == 1) {
            const PredEdge& pe = blk.preds[0];
            ValueId term = G.Terminator(pe.block);
            if (term != NoIndex && G.V(term).op == Op::Branch) {
                ValueId cond = G.Operand(term, 0);
                const Value& c = G.V(cond);
                if (c.op == Op::Compare && !(c.aux & CompareUnordered) && G.V(G.Operand(cond, 0)).type == Type::I32) {
                    Cond k = CompareCond(c.aux);
                    if (pe.succIndex != 0)
                        k = Negate(k);
                    ValueId a = G.Operand(cond, 0), b = G.Operand(cond, 1);
                    if (b == idx && a != idx) {
                        std::swap(a, b);
                        k = Swap(k);
                    }
                    if (a == idx) {
                        if (k == Cond::Below && WithinLength(b, arr))
                            return true;
                        if (k == Cond::Lt && !needNonNegative && WithinLength(b, arr))
                            return true;
                    }
                }
            }
        }
        if (idom == d)
            break;
        d = idom;
    }
    return false;
}

void MemoryOptimizer::FactsAt(BlockId from, u32 succ, std::vector<Fact>& out) const {
    auto add = [&](BlockId p, u32 s) {
        ValueId term = G.Terminator(p);
        if (term == NoIndex || G.V(term).op != Op::Branch || G.B(p).succs[0].target == G.B(p).succs[1].target)
            return;
        ValueId cond = G.Operand(term, 0);
        const Value& c = G.V(cond);
        if (c.op != Op::Compare || (c.aux & CompareUnordered) || G.V(G.Operand(cond, 0)).type != Type::I32)
            return;
        Cond k = CompareCond(c.aux);
        out.push_back({G.Operand(cond, 0), s == 0 ? k : Negate(k), G.Operand(cond, 1)});
    };
    if (succ != NoIndex)
        add(from, succ);
    u32 steps = 0;
    for (BlockId d = from; d != NoIndex && d != G.Entry() && steps++ < 64;) {
        const Block& blk = G.B(d);
        if (blk.preds.size() == 1)
            add(blk.preds[0].block, blk.preds[0].succIndex);
        BlockId idom = m_dom.Idom(d);
        if (idom == d)
            break;
        d = idom;
    }
}

// Whether some fact gives x k y, for k one of Lt and Le.
bool MemoryOptimizer::Implies(const std::vector<Fact>& facts, ValueId x, Cond k, ValueId y) {
    for (const Fact& f : facts)
        for (u32 side = 0; side < 2; ++side) {
            ValueId a = side ? f.b : f.a, b = side ? f.a : f.b;
            Cond c = side ? Swap(f.k) : f.k;
            if (a != x || b != y)
                continue;
            if (c == Cond::Lt || (k == Cond::Le && (c == Cond::Le || c == Cond::Eq)))
                return true;
        }
    return false;
}

bool MemoryOptimizer::AtLeastZero(const std::vector<Fact>& facts, ValueId x) const {
    if (NonNegative(x))
        return true;
    for (const Fact& f : facts)
        for (u32 side = 0; side < 2; ++side) {
            ValueId a = side ? f.b : f.a, b = side ? f.a : f.b;
            Cond c = side ? Swap(f.k) : f.k;
            i32 n;
            if (a != x || !ConstI32(b, n))
                continue;
            if (((c == Cond::Ge || c == Cond::Eq) && n >= 0) || (c == Cond::Gt && n >= -1))
                return true;
        }
    return false;
}

// A loop counter that enters at least zero, steps by one, and is below one invariant bound on every edge into the
// header, where the bound is at most the array's length.
bool MemoryOptimizer::BoundedLoopIndex(ValueId p, BlockId at, ValueId arr) const {
    if (m_loops.HasIrreducible() || G.V(p).op != Op::Param || G.V(p).type != Type::I32)
        return false;
    BlockId h = G.V(p).block;
    if (!m_loops.IsHeader(h))
        return false;
    const Analysis::Loop& loop = m_loops.Loops()[m_loops.LoopOf(h)];
    u32 index = u32(G.V(p).aux);
    std::vector<ValueId> scratch;
    std::vector<ValueId> bounds;
    bool first = true;
    for (const PredEdge& pe : G.B(h).preds) {
        if (!m_dom.Reachable(pe.block))
            continue;
        ValueId arg = G.EdgeArgs(pe.block, pe.succIndex, scratch)[index];
        std::vector<Fact> facts;
        FactsAt(pe.block, pe.succIndex, facts);
        if (InLoop(loop, pe.block)) {
            const Value& x = G.V(arg);
            i32 c;
            bool step = x.op == Op::Add && ((G.Operand(arg, 0) == p && ConstI32(G.Operand(arg, 1), c) && c == 1) ||
                                            (G.Operand(arg, 1) == p && ConstI32(G.Operand(arg, 0), c) && c == 1));
            if (!step && arg != p)
                return false;
        } else if (!AtLeastZero(facts, arg)) {
            return false;
        }
        if (first) {
            for (const Fact& f : facts) {
                if (f.a == arg && f.k == Cond::Lt)
                    bounds.push_back(f.b);
                if (f.b == arg && f.k == Cond::Gt)
                    bounds.push_back(f.a);
            }
            first = false;
        }
        std::erase_if(bounds, [&](ValueId b) {
            return (arg != p && !Implies(facts, arg, Cond::Lt, b)) || InLoop(loop, G.V(b).block);
        });
        if (bounds.empty())
            return false;
    }
    std::vector<Fact> facts;
    FactsAt(at, NoIndex, facts);
    ValueId base = Strip(arr);
    for (ValueId b : bounds) {
        if (WithinLength(b, arr))
            return true;
        for (const Fact& f : facts)
            for (u32 side = 0; side < 2; ++side) {
                ValueId x = side ? f.b : f.a, len = side ? f.a : f.b;
                Cond c = side ? Swap(f.k) : f.k;
                if (x == b && (c == Cond::Le || c == Cond::Lt || c == Cond::Eq) && G.V(len).op == Op::ArrayLength &&
                    Strip(G.Operand(len, 0)) == base)
                    return true;
            }
    }
    return false;
}

void MemoryOptimizer::EliminateBoundsChecks() {
    std::vector<ValueId> checks;
    for (BlockId b : m_dom.ReversePostOrder())
        G.ForEachValue(b, [&](ValueId v) {
            if (G.V(v).op == Op::BoundsCheck)
                checks.push_back(v);
        });
    for (ValueId v : checks) {
        ValueId arr = G.Operand(v, 0), idx = G.Operand(v, 1);
        BlockId b = G.V(v).block;
        bool safe = Guarded(idx, b, arr, true);
        if (!safe) {
            i32 c;
            bool nonNeg = NonNegative(idx) || CountsUpFromNonNegative(idx) || (ConstI32(idx, c) && c >= 0);
            safe = nonNeg && Guarded(idx, b, arr, false);
            if (!safe && ConstI32(idx, c) && c >= 0 && G.V(Strip(arr)).op == Op::NewArray) {
                i32 len;
                safe = ConstI32(G.Operand(Strip(arr), 0), len) && c < len;
            }
            // x % d for a non-negative x and x & m lie in [0, |d|) and [0, m].
            i32 len;
            if (!safe && G.V(Strip(arr)).op == Op::NewArray && ConstI32(G.Operand(Strip(arr), 0), len)) {
                const Value& ix = G.V(idx);
                ValueId x = ix.operandCount == 2 ? G.Operand(idx, 0) : NoIndex;
                if (ix.op == Op::Rem && ConstI32(G.Operand(idx, 1), c) && c != 0 && c != INT32_MIN &&
                    (NonNegative(x) || CountsUpFromNonNegative(x)))
                    safe = (c < 0 ? -c : c) <= len;
                else if (ix.op == Op::And && ((ConstI32(G.Operand(idx, 1), c)) || ConstI32(G.Operand(idx, 0), c)) && c >= 0)
                    safe = c < len;
            }
        }
        if (!safe)
            safe = BoundedLoopIndex(idx, b, arr);
        if (!safe)
            continue;
        m_touched.push_back(G.V(v).block);
        G.ReplaceAllUses(v, idx);
        G.Remove(v);
        ++m_stats.boundsChecksRemoved;
    }
}

// What every predecessor of b leaves known; nothing when one is not done yet (a back edge) or ends in a try, whose
// handler edge leaves before the throwing op. Each value left dominates b, since it is on every path into it.
MemoryOptimizer::Known MemoryOptimizer::EntryKnown(BlockId b, const std::vector<Known>& exits,
                                                   const std::vector<u8>& done) const {
    const Block& blk = G.B(b);
    if (blk.preds.empty())
        return {};
    // A loop header takes what its entries know, less what the loop writes: its back edges are not done yet.
    bool header = !m_loops.HasIrreducible() && m_loops.IsHeader(b);
    std::vector<BlockId> from;
    for (const PredEdge& p : blk.preds) {
        ValueId term = G.Terminator(p.block);
        if (term == NoIndex || G.V(term).op == Op::TryJump)
            return {};
        if (!done[p.block]) {
            if (!header)
                return {};
            continue;
        }
        from.push_back(p.block);
    }
    if (from.empty())
        return {};
    Known known = exits[from[0]];
    for (usize i = 1; i < from.size() && !known.empty(); ++i) {
        const Known& other = exits[from[i]];
        for (auto it = known.begin(); it != known.end();) {
            auto o = other.find(it->first);
            if (o == other.end() || o->second != it->second)
                it = known.erase(it);
            else
                ++it;
        }
    }
    if (header && !known.empty())
        ClobberLoop(b, known);
    return known;
}

void MemoryOptimizer::ClobberLoop(BlockId h, Known& known) const {
    const Analysis::Loop& loop = m_loops.Loops()[m_loops.LoopOf(h)];
    auto drop = [&](u8 kind, u64 field) {
        for (auto it = known.begin(); it != known.end();)
            if (std::get<0>(it->first) == kind && (kind == 0 || std::get<2>(it->first) == field))
                it = known.erase(it);
            else
                ++it;
    };
    for (BlockId b : loop.blocks)
        for (ValueId v = G.B(b).first; v != NoIndex && !known.empty(); v = G.V(v).next) {
            const Value& x = G.V(v);
            switch (x.op) {
            case Op::PutField:
            case Op::PutStatic:
                if (x.Ptr<JField>()->IsVolatile())
                    return known.clear();
                drop(x.op == Op::PutField ? 1 : 2, x.aux);
                break;
            case Op::GetField:
            case Op::GetStatic:
                if (x.Ptr<JField>()->IsVolatile())
                    return known.clear();
                break;
            default:
                if (Writes w = WritesOf(v); w == Writes::Anything)
                    return known.clear();
                else if (w == Writes::Elements)
                    drop(0, 0);
                break;
            }
        }
}

void MemoryOptimizer::ForwardLoads(BlockId b, Known& known) {
    auto clearKind = [&](u8 kind, u64 field) {
        for (auto it = known.begin(); it != known.end();)
            if (std::get<0>(it->first) == kind && (kind == 0 || std::get<2>(it->first) == field))
                it = known.erase(it);
            else
                ++it;
    };
    auto forward = [&](ValueId load, ValueId value) {
        if (G.V(value).type != G.V(load).type) {
            if (!IsSubInt(G.V(load).type))
                return false;
            value = G.InsertBefore(load, Op::Narrow, G.V(load).type, std::span<const ValueId>(&value, 1));
        }
        G.ReplaceAllUses(load, value);
        ++m_stats.loadsForwarded;
        return true;
    };
    std::vector<ValueId> dead;
    for (ValueId v = G.B(b).first; v != NoIndex; v = G.V(v).next) {
        const Value& x = G.V(v);
        switch (x.op) {
        case Op::ArrayLoad:
        case Op::GetField:
        case Op::GetStatic: {
            if ((x.op != Op::ArrayLoad) && x.Ptr<JField>()->IsVolatile()) {
                known.clear();
                break;
            }
            Key k = x.op == Op::ArrayLoad   ? Key{0, Strip(G.Operand(v, 0)), Strip(G.Operand(v, 1))}
                    : x.op == Op::GetField ? Key{1, Strip(G.Operand(v, 0)), x.aux}
                                           : Key{2, NoIndex, x.aux};
            if (auto it = known.find(k); it != known.end() && forward(v, it->second))
                dead.push_back(v);
            else
                known[k] = v;
            break;
        }
        case Op::ArrayStore:
            clearKind(0, 0);
            known[Key{0, Strip(G.Operand(v, 0)), Strip(G.Operand(v, 1))}] = G.Operand(v, 2);
            break;
        case Op::PutField:
            if (x.Ptr<JField>()->IsVolatile()) {
                known.clear();
                break;
            }
            clearKind(1, x.aux);
            known[Key{1, Strip(G.Operand(v, 0)), x.aux}] = G.Operand(v, 1);
            break;
        case Op::PutStatic:
            if (x.Ptr<JField>()->IsVolatile()) {
                known.clear();
                break;
            }
            clearKind(2, x.aux);
            known[Key{2, NoIndex, x.aux}] = G.Operand(v, 0);
            break;
        default:
            // A guard writes nothing: when it fails, nothing after it runs.
            if (Writes w = WritesOf(v); w == Writes::Anything)
                known.clear();
            else if (w == Writes::Elements)
                clearKind(0, 0);
            break;
        }
    }
    for (ValueId v : dead)
        G.Remove(v);
    if (!dead.empty())
        m_touched.push_back(b);
}

MemoryStats MemoryOptimizer::Run() {
    if (!m_loops.HasIrreducible())
        EliminateBoundsChecks();
    std::vector<Known> exits(G.BlockCount());
    std::vector<u8> done(G.BlockCount(), 0);
    for (BlockId b : m_dom.ReversePostOrder()) {
        Known known = EntryKnown(b, exits, done);
        ForwardLoads(b, known);
        // A block whose successors all have other predecessors too still passes its facts on through them.
        exits[b] = std::move(known);
        done[b] = 1;
    }
    // A try region may have been there only for an op removed here; collapsed last, the dominator tree stays valid
    // while the passes above use it.
    for (BlockId b : m_touched)
        G.CollapseTryJump(b);
    return m_stats;
}

} // namespace

MemoryStats OptimizeMemory(Graph& g) {
    MemoryOptimizer m(g);
    return m.Run();
}

} // namespace Rift::Opt
