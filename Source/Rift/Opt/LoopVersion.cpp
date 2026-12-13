#include "Rift/Opt/LoopVersion.h"

#include "Rift/Analysis/Dominators.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>
#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace Rift::Opt {

namespace {

using namespace HIR;

constexpr u32 MaxRegion = 1500;
constexpr u32 MaxChecks = 16;

class Versioner {
public:
    explicit Versioner(Graph& g) : G(g), U(g.GetUniverse()), m_dom(g), m_loops(g, m_dom) {}

    VersionStats Run() {
        if (m_loops.HasIrreducible())
            return m_stats;
        const auto& all = m_loops.Loops();
        std::vector<u8> outer(all.size(), 0);
        for (const Analysis::Loop& l : all)
            if (l.parent != NoIndex)
                outer[l.parent] = 1;
        for (u32 i = 0; i < all.size(); ++i)
            if (!outer[i] && !G.B(all[i].header).versioned && Version(all[i]))
                break;
        return m_stats;
    }

private:
    // One step of the chain run ahead of the fast copy.
    struct Item {
        enum Kind : u8 { Class, NonNull, Load, Index, Range } kind;
        ValueId value; // the ClassIs, the NullCheck, the GetField or the BoundsCheck
        bool test = false;
        // Range: the index is a counter from init stepping by one while below limit (or at most it), plus offset.
        ValueId init = NoIndex, limit = NoIndex;
        i32 offset = 0;
        bool inclusive = false;
    };

    static bool ConstI32(const Graph& g, ValueId v, i32& out) {
        if (g.V(v).op != Op::Const || g.V(v).type != Type::I32)
            return false;
        out = i32(u32(g.V(v).aux));
        return true;
    }

    // Whether idx is a counter of the loop plus a constant: one that enters at init, steps by one on every back
    // edge, and is below limit (or at most it) under a test that every back edge passes.
    bool CounterRange(const Analysis::Loop& loop, ValueId idx, BlockId at, Item& it,
                      const std::function<bool(ValueId)>& avail) const {
        ValueId p = idx;
        i32 c = 0;
        if (G.V(idx).op == Op::Add) {
            if (ConstI32(G, G.Operand(idx, 1), c))
                p = G.Operand(idx, 0);
            else if (ConstI32(G, G.Operand(idx, 0), c))
                p = G.Operand(idx, 1);
        }
        BlockId h = loop.header;
        if (G.V(p).op != Op::Param || G.V(p).type != Type::I32 || G.V(p).block != h)
            return false;
        auto inLoop = [&](BlockId b) { return std::find(loop.blocks.begin(), loop.blocks.end(), b) != loop.blocks.end(); };
        u32 index = u32(G.V(p).aux);
        std::vector<ValueId> scratch;
        std::vector<BlockId> latches;
        ValueId init = NoIndex;
        for (const PredEdge& pe : G.B(h).preds) {
            ValueId arg = G.EdgeArgs(pe.block, pe.succIndex, scratch)[index];
            if (inLoop(pe.block)) {
                i32 one;
                bool step = G.V(arg).op == Op::Add && ((G.Operand(arg, 0) == p && ConstI32(G, G.Operand(arg, 1), one)) ||
                                                       (G.Operand(arg, 1) == p && ConstI32(G, G.Operand(arg, 0), one))) &&
                            one == 1;
                if (!step && arg != p)
                    return false;
                latches.push_back(pe.block);
            } else {
                if (init != NoIndex && init != arg)
                    return false;
                init = arg;
            }
        }
        if (init == NoIndex)
            return false;
        for (BlockId d = at; inLoop(d);) {
            const Block& blk = G.B(d);
            if (blk.preds.size() == 1 && inLoop(blk.preds[0].block)) {
                const PredEdge& pe = blk.preds[0];
                ValueId term = G.Terminator(pe.block);
                if (term != NoIndex && G.V(term).op == Op::Branch && G.B(pe.block).succs[0].target != G.B(pe.block).succs[1].target) {
                    ValueId cond = G.Operand(term, 0);
                    const Value& cv = G.V(cond);
                    if (cv.op == Op::Compare && !(cv.aux & CompareUnordered) && G.V(G.Operand(cond, 0)).type == Type::I32) {
                        Cond k = CompareCond(cv.aux);
                        if (pe.succIndex != 0)
                            k = Negate(k);
                        ValueId a = G.Operand(cond, 0), b = G.Operand(cond, 1);
                        if (b == p && a != p) {
                            std::swap(a, b);
                            k = Swap(k);
                        }
                        if (a == p && (k == Cond::Lt || k == Cond::Le) && avail(b) &&
                            std::all_of(latches.begin(), latches.end(), [&](BlockId l) { return m_dom.Dominates(d, l); })) {
                            it.init = init;
                            it.limit = b;
                            it.offset = c;
                            it.inclusive = k == Cond::Le;
                            return true;
                        }
                    }
                }
            }
            BlockId idom = m_dom.Idom(d);
            if (idom == d || d == h)
                break;
            d = idom;
        }
        return false;
    }

    bool InRegion(ValueId v) const { return m_in[G.V(v).block]; }

    // A narrowing inside the loop is only as true as the guard it sits behind: the chain looks at what it narrows.
    ValueId Source(ValueId v) const {
        while (G.V(v).op == Op::Pi && InRegion(v))
            v = G.Operand(v, 0);
        return v;
    }

    // The loop's blocks plus the blocks off it that only lead to a throw and are entered from nowhere else.
    void BuildRegion(const Analysis::Loop& loop) {
        m_in.assign(G.BlockCount(), 0);
        for (BlockId b : loop.blocks)
            m_in[b] = 1;
        m_region = loop.blocks;
        std::vector<u8> cold(G.BlockCount(), 0);
        std::vector<BlockId> rpo = G.ReversePostOrder();
        for (bool changed = true; changed;) {
            changed = false;
            for (usize i = rpo.size(); i-- > 0;) {
                BlockId b = rpo[i];
                ValueId t = G.Terminator(b);
                if (cold[b] || t == NoIndex)
                    continue;
                bool c = G.V(t).op == Op::Throw;
                if (!c && G.V(t).op != Op::Return && !G.B(b).succs.empty()) {
                    c = true;
                    for (const Edge& e : G.B(b).succs)
                        c &= cold[e.target] != 0;
                }
                if (c)
                    cold[b] = changed = true;
            }
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (usize i = 0; i < m_region.size(); ++i)
                for (const Edge& e : G.B(m_region[i]).succs) {
                    BlockId t = e.target;
                    if (m_in[t] || !cold[t])
                        continue;
                    bool inner = true;
                    for (const PredEdge& p : G.B(t).preds)
                        inner &= m_in[p.block] != 0;
                    if (inner) {
                        m_in[t] = 1;
                        m_region.push_back(t);
                        changed = true;
                    }
                }
        }
    }

    bool UsedAsBranch(ValueId v) const {
        bool branch = false;
        G.ForEachUse(v, [&](ValueId user, u32) { branch |= G.V(user).op == Op::Branch; });
        return branch;
    }

    // The tests and loads that can run ahead of the loop, in order; false when nothing would be learned.
    bool PlanChain(const Analysis::Loop& loop) {
        m_items.clear();
        m_avail.clear();
        m_class.clear();
        m_nonNull.clear();
        auto avail = [&](ValueId v) { return !InRegion(v) || m_avail.count(v); };
        auto knownClass = [&](ValueId v) -> JClass* {
            if (auto it = m_class.find(v); it != m_class.end())
                return it->second;
            return G.StampOf(v).klass;
        };
        auto nonNull = [&](ValueId v) { return m_nonNull.count(v) || G.StampOf(v).IsNonNull(); };
        bool learned = false;
        for (bool changed = true; changed && m_items.size() < MaxChecks;) {
            changed = false;
            for (BlockId b : loop.blocks)
                for (ValueId v = G.B(b).first; v != NoIndex && m_items.size() < MaxChecks; v = G.V(v).next) {
                    const Value& x = G.V(v);
                    if (m_avail.count(v) || m_speculated.count(v) || m_elided.count(v))
                        continue;
                    if (x.op == Op::ClassIs) {
                        ValueId r = Source(G.Operand(v, 0));
                        if (!avail(r) || m_class.count(r) || !UsedAsBranch(v))
                            continue;
                        m_items.push_back({Item::Class, v});
                        m_class[r] = x.Ptr<JClass>();
                        m_nonNull.insert(r);
                        m_speculated.insert(v);
                        learned = changed = true;
                    } else if (x.op == Op::NullCheck) {
                        ValueId r = Source(G.Operand(v, 0));
                        if (!avail(r))
                            continue;
                        m_items.push_back({Item::NonNull, v, !nonNull(r)});
                        m_nonNull.insert(r);
                        m_nonNull.insert(v);
                        if (auto it = m_class.find(r); it != m_class.end())
                            m_class[v] = it->second;
                        m_avail.insert(v);
                        changed = true;
                    } else if (x.op == Op::BoundsCheck) {
                        ValueId arr = Source(G.Operand(v, 0)), idx = G.Operand(v, 1);
                        if (!avail(arr) || !nonNull(arr))
                            continue;
                        Item it{Item::Index, v};
                        if (!avail(idx) && !CounterRange(loop, idx, b, it, avail))
                            continue;
                        if (it.limit != NoIndex)
                            it.kind = Item::Range;
                        else
                            m_avail.insert(v);
                        m_items.push_back(it);
                        m_elided.insert(v);
                        learned = changed = true;
                    } else if (x.op == Op::GetField) {
                        ValueId o = Source(G.Operand(v, 0));
                        const JField* f = x.Ptr<JField>();
                        if (!avail(o) || !f->IsFinal() || f->IsVolatile() || !nonNull(o) || m_stored.count(f))
                            continue;
                        JClass* k = knownClass(o);
                        if (!k || !U.IsAssignable(k, f->owner))
                            continue;
                        m_items.push_back({Item::Load, v});
                        m_avail.insert(v);
                        changed = true;
                    }
                }
        }
        return learned;
    }

    bool Version(const Analysis::Loop& loop) {
        BuildRegion(loop);
        // Inside a try the copy could drop a block's only throwing op, which its exception edge needs.
        u32 size = 0;
        bool tries = false;
        for (BlockId b : m_region) {
            G.ForEachValue(b, [&](ValueId) { ++size; });
            ValueId t = G.Terminator(b);
            tries |= t != NoIndex && G.V(t).op == Op::TryJump;
        }
        if (size > MaxRegion || tries)
            return false;
        m_speculated.clear();
        m_elided.clear();
        m_stored.clear();
        for (BlockId b : m_region)
            G.ForEachValue(b, [&](ValueId v) {
                if (G.V(v).op == Op::PutField)
                    m_stored.insert(G.V(v).Ptr<JField>());
            });
        if (!PlanChain(loop))
            return false;
        // One entry edge, so the chain has one place to start from.
        BlockId h = loop.header;
        u32 entries = 0;
        PredEdge entry{};
        for (const PredEdge& p : G.B(h).preds)
            if (!m_in[p.block]) {
                ++entries;
                entry = p;
            }
        if (entries != 1)
            return false;
        // Values the loop defines and code after it reads: each such read must sit under an exit only the loop
        // enters, which then takes the value from either copy as a parameter.
        struct Escape {
            ValueId value;
            BlockId exit;
        };
        std::vector<Escape> escapes;
        std::vector<BlockId> exits;
        for (BlockId b : m_region)
            for (const Edge& e : G.B(b).succs)
                if (!m_in[e.target] && std::find(exits.begin(), exits.end(), e.target) == exits.end())
                    exits.push_back(e.target);
        auto dedicated = [&](BlockId e) {
            for (const PredEdge& p : G.B(e).preds)
                if (!m_in[p.block])
                    return false;
            return true;
        };
        for (BlockId b : m_region) {
            auto visit = [&](ValueId v) {
                std::vector<BlockId> seen;
                bool ok = true;
                G.ForEachUse(v, [&](ValueId user, u32) {
                    BlockId ub = G.V(user).block;
                    if (m_in[ub] || !ok)
                        return;
                    BlockId found = NoIndex;
                    for (BlockId e : exits)
                        if (dedicated(e) && m_dom.Dominates(e, ub)) {
                            found = e;
                            break;
                        }
                    if (found == NoIndex) {
                        ok = false;
                        return;
                    }
                    if (std::find(seen.begin(), seen.end(), found) == seen.end()) {
                        seen.push_back(found);
                        escapes.push_back({v, found});
                    }
                });
                return ok;
            };
            for (ValueId p : G.B(b).params)
                if (!visit(p))
                    return false;
            for (ValueId v = G.B(b).first; v != NoIndex; v = G.V(v).next)
                if (!visit(v))
                    return false;
        }

        // The chain, in a block of its own on the entry edge.
        BlockId pre = G.SplitEdge(entry.block, entry.succIndex);
        std::vector<ValueId> entryArgs;
        {
            std::vector<ValueId> scratch;
            auto a = G.EdgeArgs(pre, 0, scratch);
            entryArgs.assign(a.begin(), a.end());
        }
        G.Remove(G.Terminator(pre));
        std::unordered_map<ValueId, ValueId> map; // original value -> its counterpart in the fast copy
        BlockId cur = pre;
        auto get = [&](ValueId v) {
            auto it = map.find(v);
            return it != map.end() ? it->second : v;
        };
        auto fail = [&](ValueId cond) {
            BlockId next = G.NewBlock();
            G.B(next).bci = G.B(h).bci;
            EdgeSpec edges[] = {{next, {}}, {h, entryArgs}};
            G.Terminate(cur, Op::Branch, std::span<const ValueId>(&cond, 1), edges);
            cur = next;
        };
        auto narrow = [&](ValueId r, JClass* k, bool exact) {
            ValueId src = get(r);
            ValueId pi = G.Append(cur, Op::Pi, Type::Ref, {src});
            Stamp s = G.StampOf(src);
            if (k) {
                s.klass = k;
                if (exact)
                    s.flags |= Stamp::Exact;
            }
            s.flags |= Stamp::NonNull;
            G.StampOf(pi) = s;
            map[r] = pi;
        };
        ValueId yes = NoIndex;
        for (const Item& it : m_items) {
            switch (it.kind) {
            case Item::Class: {
                ValueId r = Source(G.Operand(it.value, 0));
                ValueId c = G.Append(cur, Op::ClassIs, Type::Bool, {get(r)}, G.V(it.value).aux);
                fail(c);
                narrow(r, G.V(it.value).Ptr<JClass>(), true);
                ++m_stats.checks;
                break;
            }
            case Item::NonNull: {
                ValueId r = Source(G.Operand(it.value, 0));
                if (it.test) {
                    ValueId null = G.Append(cur, Op::ConstNull, Type::Ref);
                    ValueId c = G.Append(cur, Op::Compare, Type::Bool, {get(r), null}, u64(Cond::Ne));
                    fail(c);
                    narrow(r, nullptr, false);
                    ++m_stats.checks;
                }
                map[it.value] = get(r);
                break;
            }
            case Item::Index:
            case Item::Range: {
                ValueId arr = get(Source(G.Operand(it.value, 0)));
                ValueId len = G.Append(cur, Op::ArrayLength, Type::I32, {arr});
                if (it.kind == Item::Index) {
                    ValueId idx = get(G.Operand(it.value, 1));
                    fail(G.Append(cur, Op::Compare, Type::Bool, {idx, len}, u64(Cond::Below)));
                    map[it.value] = idx;
                } else {
                    // In 64 bits nothing overflows: init + offset >= 0 and limit + offset (+ 1 when inclusive) <= length.
                    auto wide = [&](ValueId x) { return G.Append(cur, Op::Convert, Type::I64, {get(x)}); };
                    ValueId off = G.Append(cur, Op::Const, Type::I64, {}, u64(i64(it.offset)));
                    ValueId lo = G.Append(cur, Op::Add, Type::I64, {wide(it.init), off});
                    ValueId zero = G.Append(cur, Op::Const, Type::I64, {}, 0);
                    fail(G.Append(cur, Op::Compare, Type::Bool, {lo, zero}, u64(Cond::Ge)));
                    ValueId end = G.Append(cur, Op::Const, Type::I64, {}, u64(i64(it.offset) + (it.inclusive ? 1 : 0)));
                    ValueId hi = G.Append(cur, Op::Add, Type::I64, {wide(it.limit), end});
                    ValueId len64 = G.Append(cur, Op::Convert, Type::I64, {len});
                    fail(G.Append(cur, Op::Compare, Type::Bool, {hi, len64}, u64(Cond::Le)));
                }
                ++m_stats.checks;
                break;
            }
            case Item::Load: {
                const Value& x = G.V(it.value);
                ValueId o = Source(G.Operand(it.value, 0));
                ValueId l = G.Append(cur, Op::GetField, x.type, {get(o)}, x.aux);
                G.StampOf(l) = G.StampOf(it.value);
                map[it.value] = l;
                break;
            }
            }
        }
        for (ValueId v : m_speculated) {
            if (yes == NoIndex)
                yes = G.Append(cur, Op::Const, Type::Bool, {}, 1);
            map[v] = yes;
        }

        // The fast copy.
        std::unordered_map<BlockId, BlockId> blocks;
        for (BlockId b : m_region) {
            BlockId c = G.NewBlock();
            G.B(c).bci = G.B(b).bci;
            G.B(c).exceptional = G.B(b).exceptional;
            G.B(c).speculated = true;
            blocks[b] = c;
            for (ValueId p : G.B(b).params) {
                ValueId cp = G.AddParam(c, G.V(p).type);
                G.StampOf(cp) = G.StampOf(p);
                map[p] = cp;
            }
        }
        std::vector<BlockId> order;
        for (BlockId b : m_dom.ReversePostOrder())
            if (m_in[b])
                order.push_back(b);
        for (BlockId b : order) {
            BlockId c = blocks[b];
            for (ValueId v = G.B(b).first; v != NoIndex; v = G.V(v).next) {
                const Value x = G.V(v);
                if (map.count(v) && !m_elided.count(v))
                    continue;
                if (m_elided.count(v)) {
                    map[v] = get(G.Operand(v, 1));
                    continue;
                }
                if (IsTerminator(x.op)) {
                    const auto& succs = G.B(b).succs;
                    u32 edgeArgs = 0;
                    for (const Edge& e : succs)
                        edgeArgs += e.argCount;
                    std::vector<ValueId> fixed;
                    for (u32 i = 0; i + edgeArgs < x.operandCount; ++i)
                        fixed.push_back(get(G.Operand(v, i)));
                    std::vector<std::vector<ValueId>> args(succs.size());
                    std::vector<ValueId> scratch;
                    for (u32 s = 0; s < succs.size(); ++s)
                        for (ValueId a : G.EdgeArgs(b, s, scratch))
                            args[s].push_back(get(a));
                    std::vector<EdgeSpec> edges;
                    for (u32 s = 0; s < succs.size(); ++s) {
                        BlockId t = succs[s].target;
                        edges.push_back({m_in[t] ? blocks[t] : t, args[s]});
                    }
                    ValueId t = G.Terminate(c, x.op, fixed, edges, x.aux);
                    G.V(t).bci = x.bci;
                    continue;
                }
                std::vector<ValueId> ops;
                for (u32 i = 0; i < x.operandCount; ++i)
                    ops.push_back(get(G.Operand(v, i)));
                ValueId n = G.Append(c, x.op, x.type, ops, x.aux);
                G.V(n).bci = x.bci;
                G.StampOf(n) = G.StampOf(v);
                map[v] = n;
            }
        }
        {
            std::vector<ValueId> args;
            for (ValueId a : entryArgs)
                args.push_back(get(a));
            EdgeSpec edges[] = {{blocks[h], args}};
            G.Terminate(cur, Op::Jump, {}, edges);
        }

        // Each read after the loop takes the value from whichever copy ran. Blocks made since the analyses ran are
        // the chain's and the copy's.
        const u32 known = u32(m_in.size());
        for (const Escape& e : escapes) {
            ValueId v = e.value;
            ValueId p = G.AddParam(e.exit, G.V(v).type);
            G.StampOf(p) = G.StampOf(v);
            std::vector<PredEdge> preds = G.B(e.exit).preds;
            for (const PredEdge& pe : preds) {
                bool fast = pe.block >= known || !m_in[pe.block];
                ValueId arg = fast ? get(v) : v;
                G.AppendEdgeArgs(pe.block, pe.succIndex, std::span<const ValueId>(&arg, 1));
            }
            std::vector<std::pair<ValueId, u32>> uses;
            G.ForEachUse(v, [&](ValueId user, u32 i) {
                BlockId ub = G.V(user).block;
                if (ub != NoIndex && ub < known && !m_in[ub] && m_dom.Dominates(e.exit, ub))
                    uses.push_back({user, i});
            });
            for (auto [user, i] : uses)
                G.SetOperand(user, i, p);
        }
        G.B(h).versioned = true;
        G.B(blocks[h]).versioned = true;
        ++m_stats.loops;
        return true;
    }

    Graph& G;
    Universe& U;
    Analysis::Dominators m_dom;
    Analysis::LoopInfo m_loops;
    VersionStats m_stats;
    std::vector<u8> m_in;
    std::vector<BlockId> m_region;
    std::vector<Item> m_items;
    std::unordered_set<ValueId> m_avail;
    std::unordered_set<ValueId> m_speculated;
    std::unordered_set<ValueId> m_elided; // bounds checks the chain decides for the whole loop
    std::unordered_set<ValueId> m_nonNull;
    std::unordered_set<const JField*> m_stored;
    std::unordered_map<ValueId, JClass*> m_class;
};

} // namespace

VersionStats VersionLoops(Graph& g) {
    Versioner v(g);
    return v.Run();
}

} // namespace Rift::Opt
