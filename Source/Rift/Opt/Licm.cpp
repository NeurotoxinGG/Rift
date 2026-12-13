#include "Rift/Opt/Licm.h"

#include "Rift/Analysis/Dominators.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>
#include <map>
#include <tuple>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace Rift::Opt {

using namespace HIR;

namespace {

class LoopOptimizer {
public:
    LoopOptimizer(Graph& g, bool hoistOnly) : G(g), m_hoistOnly(hoistOnly) {}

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
        while (G.V(v).op == Op::NullCheck || G.V(v).op == Op::Pi)
            v = G.Operand(v, 0);
        return v;
    }

    bool NonNull(ValueId v) const { return G.V(v).op == Op::NullCheck || G.StampOf(v).IsNonNull(); }

    // Whether every object v can hold has field f. Inside an inlined virtual call v may be typed by an interface
    // while f belongs to the one class a guard let through; loading f ahead of that guard reads some other object.
    bool HasField(ValueId v, const JField* f) const {
        const Stamp& s = G.StampOf(v);
        return s.klass && G.GetUniverse().IsAssignable(s.klass, f->owner);
    }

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
                case Op::RawStore:
                case Op::RawCas:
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
        // Class tests stay in the loop for versioning to decide once for the whole loop.
        if (m_hoistOnly && x.op == Op::ClassIs)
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
        case Op::GetField: {
            // Final fields are trusted: no call changes one once its object is constructed.
            const JField* f = x.Ptr<JField>();
            return (!s.calls || f->IsFinal()) && !f->IsVolatile() && !s.storedFields.count(f) &&
                   NonNull(G.Operand(v, 0)) && HasField(G.Operand(v, 0), f);
        }
        case Op::GetStatic: {
            const JField* f = x.Ptr<JField>();
            Universe& u = G.GetUniverse();
            bool stable = u.stableStatic && u.stableStatic(f);
            return (!s.calls || stable) && !f->IsVolatile() && !s.storedFields.count(f);
        }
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
        for (u32 i = 0; i < 8; ++i) {
            u32 before = m_stats.hoisted;
            Hoist(loop, in, pre, s, dom);
            if (!m_hoistOnly)
                pre = HoistGuarded(loop, in, pre, s, dom);
            if (m_stats.hoisted == before)
                break;
        }
        if (m_hoistOnly)
            return;
        if (!s.calls && !s.mayThrow && !s.exceptionEdges)
            Promote(loop, in, pre);
        else if (!s.exceptionEdges)
            Cache(loop, in, pre);
    }

    // Whether v may change fields the loop keeps in SSA values, so they are read again after it.
    bool Clobbers(ValueId v) const {
        const Value& x = G.V(v);
        switch (x.op) {
        case Op::RawStore:
        case Op::RawCas:
        case Op::ClassInit:
        case Op::MonitorEnter:
        case Op::MonitorExit:
        case Op::LinkError:
            return true;
        case Op::GetField:
        case Op::GetStatic:
        case Op::PutField:
        case Op::PutStatic:
            return x.Ptr<JField>()->IsVolatile();
        default:
            return IsInvoke(x.op);
        }
    }

    // In a loop that calls or throws, a field of an invariant object (or a static one) the loop reads is kept in SSA
    // values too: loaded before the loop, set by the loop's own stores, which stay, and loaded again after whatever
    // else may change it. Memory always holds the same value, so calls and exceptions see nothing different.
    void Cache(const Analysis::Loop& loop, const std::unordered_set<BlockId>& in, BlockId pre) {
        struct Key {
            ValueId base = NoIndex; // of the loads; NoIndex for a static field
            ValueId raw = NoIndex;  // a loaded reference to it from outside the loop
            bool loaded = false;
            bool bad = false;
        };
        std::map<const JField*, Key> keys;
        bool inits = false;
        for (BlockId b : in)
            for (ValueId v = G.B(b).first; v != NoIndex; v = G.V(v).next) {
                const Value& x = G.V(v);
                inits |= x.op == Op::ClassInit;
                if (x.op != Op::GetField && x.op != Op::GetStatic && x.op != Op::PutField && x.op != Op::PutStatic)
                    continue;
                const JField* f = x.Ptr<JField>();
                Key& k = keys[f];
                if (f->IsVolatile())
                    k.bad = true;
                if (x.op == Op::GetStatic) {
                    k.loaded = true;
                } else if (x.op == Op::GetField) {
                    // Loads from one invariant object only; stores to others are read past.
                    ValueId base = Strip(G.Operand(v, 0)), raw = G.Operand(v, 0);
                    if (in.count(G.V(base).block) || !HasField(raw, f) || (k.loaded && k.base != base))
                        k.bad = true;
                    k.loaded = true;
                    k.base = base;
                    // Loaded ahead of the loop, where nothing proves the object non-null.
                    if (k.raw == NoIndex && !in.count(G.V(raw).block) && NonNull(raw))
                        k.raw = raw;
                }
            }
        if (!Threadable(loop, in, pre))
            return;
        u32 cached = 0;
        for (auto& [f, k] : keys) {
            if (k.bad || !k.loaded || cached >= 4 || (f->IsStatic() ? inits : k.raw == NoIndex))
                continue;
            CacheOne(loop, in, pre, k.base, k.raw, f);
            ++cached;
            ++m_stats.promoted;
        }
    }

    void CacheOne(const Analysis::Loop& loop, const std::unordered_set<BlockId>& in, BlockId pre, ValueId base,
                  ValueId baseRef, const JField* field) {
        Analysis::Dominators dom(G);
        Type vt = FromBasicType(field->type);
        bool isStatic = base == NoIndex;
        auto load = [&](ValueId before) {
            ValueId r = isStatic ? G.InsertBefore(before, Op::GetStatic, vt, {}, reinterpret_cast<u64>(field))
                                 : G.InsertBefore(before, Op::GetField, vt, {baseRef}, reinterpret_cast<u64>(field));
            G.V(r).bci = G.V(before).bci;
            return r;
        };
        auto same = [&](ValueId v) {
            const Value& x = G.V(v);
            if (x.Ptr<JField>() != field)
                return false;
            if (isStatic)
                return x.op == Op::GetStatic || x.op == Op::PutStatic;
            return (x.op == Op::GetField || x.op == Op::PutField) && Strip(G.Operand(v, 0)) == base;
        };
        Stamp stamp;
        ValueId init = load(G.Terminator(pre));
        std::unordered_map<BlockId, ValueId> param;
        for (BlockId b : loop.blocks)
            if (b == loop.header || G.B(b).preds.size() > 1)
                param[b] = G.AddParam(b, vt);
        std::unordered_map<BlockId, ValueId> out;
        std::vector<ValueId> loads;
        std::vector<std::pair<BlockId, ValueId>> stack{{loop.header, init}};
        while (!stack.empty()) {
            auto [b, cur] = stack.back();
            stack.pop_back();
            if (auto it = param.find(b); it != param.end())
                cur = it->second;
            for (ValueId v = G.B(b).first; v != NoIndex;) {
                ValueId next = G.V(v).next;
                const Value& x = G.V(v);
                bool access = x.op == Op::GetField || x.op == Op::PutField || x.op == Op::GetStatic || x.op == Op::PutStatic;
                if (access && same(v)) {
                    if (x.op == Op::GetField || x.op == Op::GetStatic) {
                        if (vt == Type::Ref && !stamp.klass)
                            stamp = G.StampOf(v);
                        G.ReplaceAllUses(v, cur);
                        G.Remove(v);
                    } else {
                        ValueId val = G.Operand(v, isStatic ? 0 : 1);
                        if (G.V(val).type != vt)
                            val = G.InsertBefore(v, Op::Narrow, vt, {val});
                        cur = val;
                    }
                } else if (Clobbers(v) || (x.op == Op::PutField && x.Ptr<JField>() == field)) {
                    cur = load(next);
                    loads.push_back(cur);
                }
                v = next;
            }
            out[b] = cur;
            for (BlockId c : dom.Children(b))
                if (in.count(c))
                    stack.push_back({c, cur});
        }
        if (vt == Type::Ref) {
            stamp.flags &= ~Stamp::NonNull;
            G.StampOf(init) = stamp;
            for (ValueId l : loads)
                G.StampOf(l) = stamp;
            for (auto [b, p] : param)
                G.StampOf(p) = stamp;
        }
        auto feed = [&](BlockId from, ValueId value) {
            const auto succs = G.B(from).succs;
            for (u32 s = 0; s < succs.size(); ++s)
                if (param.count(succs[s].target))
                    G.AppendEdgeArgs(from, s, std::span<const ValueId>(&value, 1));
        };
        feed(pre, init);
        for (BlockId b : loop.blocks)
            feed(b, out[b]);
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
                    // A null is no instance of any class, so a class test of a null-checked invariant value can
                    // test the value itself, ahead of the loop.
                    if (G.V(v).op == Op::ClassIs && G.V(G.Operand(v, 0)).op == Op::NullCheck &&
                        !in.count(G.V(G.Operand(G.Operand(v, 0), 0)).block))
                        G.SetOperand(v, 0, G.Operand(G.Operand(v, 0), 0));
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

    bool Loadable(const JField* f, const Summary& s) const {
        return (!s.calls || f->IsFinal()) && !f->IsVolatile() && !s.storedFields.count(f);
    }

    // The invariant condition under which the loop loads field f from base inside block b: a class test of base
    // that b sits behind, or, when base's own type has the field, base being non-null.
    ValueId GuardOf(BlockId b, ValueId base, const JField* f, const std::unordered_set<BlockId>& in,
                    const Analysis::Dominators& dom, bool& nullOnly) const {
        Universe& u = G.GetUniverse();
        for (BlockId a = b; in.count(a); a = dom.Idom(a)) {
            if (a == NoIndex || G.B(a).preds.size() != 1)
                continue;
            const PredEdge& p = G.B(a).preds[0];
            ValueId t = G.Terminator(p.block);
            if (!in.count(p.block) || p.succIndex != 0 || t == NoIndex || G.V(t).op != Op::Branch)
                continue;
            ValueId c = G.Operand(t, 0);
            if (G.V(c).op == Op::ClassIs && Strip(G.Operand(c, 0)) == base && !in.count(G.V(c).block) &&
                u.IsAssignable(G.V(c).Ptr<JClass>(), f->owner)) {
                nullOnly = false;
                return c;
            }
        }
        const Stamp& st = G.StampOf(base);
        if (st.klass && u.IsAssignable(st.klass, f->owner)) {
            nullOnly = true;
            return base;
        }
        return NoIndex;
    }

    // Loads of fields no one in the loop changes, from invariant objects the loop only reaches behind a check,
    // move ahead of the loop behind the same check: cond ? load : zero, the zero never seen where the load ran.
    // Inlined virtual calls in a loop leave such loads behind each receiver class test.
    BlockId HoistGuarded(const Analysis::Loop& loop, const std::unordered_set<BlockId>& in, BlockId pre,
                         const Summary& s, const Analysis::Dominators& dom) {
        struct Item {
            ValueId load;
            ValueId base;
            ValueId cond;
            bool nullOnly;
        };
        std::vector<Item> items;
        for (BlockId b : loop.blocks)
            for (ValueId v = G.B(b).first; v != NoIndex; v = G.V(v).next) {
                if (G.V(v).op != Op::GetField || !Loadable(G.V(v).Ptr<JField>(), s))
                    continue;
                ValueId base = Strip(G.Operand(v, 0));
                if (in.count(G.V(base).block))
                    continue;
                bool nullOnly = false;
                ValueId cond = GuardOf(b, base, G.V(v).Ptr<JField>(), in, dom, nullOnly);
                if (cond != NoIndex)
                    items.push_back({v, base, cond, nullOnly});
            }
        std::map<std::tuple<ValueId, const JField*, ValueId>, ValueId> done;
        for (const Item& it : items) {
            const Value x = G.V(it.load);
            const JField* f = x.Ptr<JField>();
            auto key = std::make_tuple(it.base, f, it.cond);
            if (auto d = done.find(key); d != done.end()) {
                G.ReplaceAllUses(it.load, d->second);
                G.Remove(it.load);
                ++m_stats.hoisted;
                continue;
            }
            ValueId jump = G.Terminator(pre);
            if (G.V(jump).op != Op::Jump || G.B(pre).succs.size() != 1)
                break;
            BlockId header = G.B(pre).succs[0].target;
            std::vector<ValueId> args;
            {
                std::vector<ValueId> scratch;
                auto span = G.EdgeArgs(pre, 0, scratch);
                args.assign(span.begin(), span.end());
            }
            u32 bci = G.V(jump).bci;
            G.Remove(jump);
            BlockId yes = G.NewBlock(), no = G.NewBlock(), join = G.NewBlock();
            for (BlockId nb : {yes, no, join})
                G.B(nb).bci = G.B(pre).bci;
            ValueId cond = it.cond;
            if (it.nullOnly) {
                ValueId null = G.Append(pre, Op::ConstNull, Type::Ref);
                cond = G.Append(pre, Op::Compare, Type::Bool, {it.base, null}, u64(Cond::Ne));
            }
            ValueId br = G.Terminate(pre, Op::Branch, std::span<const ValueId>(&cond, 1), {{yes, {}}, {no, {}}});
            G.V(br).bci = bci;
            ValueId load = G.Append(yes, Op::GetField, x.type, {it.base}, x.aux);
            G.V(load).bci = x.bci;
            G.StampOf(load) = G.StampOf(it.load);
            G.Terminate(yes, Op::Jump, {}, {{join, std::vector<ValueId>{load}}});
            ValueId zero = x.type == Type::Ref ? G.Append(no, Op::ConstNull, Type::Ref) : G.Append(no, Op::Const, x.type, {}, 0);
            G.Terminate(no, Op::Jump, {}, {{join, std::vector<ValueId>{zero}}});
            ValueId p = G.AddParam(join, x.type);
            G.StampOf(p) = G.StampOf(it.load);
            G.StampOf(p).flags &= ~Stamp::NonNull;
            ValueId j = G.Terminate(join, Op::Jump, {}, {{header, args}});
            G.V(j).bci = bci;
            G.ReplaceAllUses(it.load, p);
            G.Remove(it.load);
            done[key] = p;
            pre = join;
            ++m_stats.hoisted;
        }
        return pre;
    }

    // Whether every way into the loop's merges comes from the loop's own blocks or the preheader, so a value
    // threaded through new parameters reaches each of them. Blocks split off inner loops are not in the list.
    bool Threadable(const Analysis::Loop& loop, const std::unordered_set<BlockId>& in, BlockId pre) const {
        for (BlockId b : loop.blocks)
            if (b == loop.header || G.B(b).preds.size() > 1)
                for (const PredEdge& p : G.B(b).preds)
                    if (!in.count(p.block) && p.block != pre)
                        return false;
        return true;
    }

    // Keeps a field of a loop-invariant object in SSA values across the loop: one load before it, one store on
    // each exit. Only for loops that neither call nor throw, so no one can observe the field meanwhile.
    void Promote(const Analysis::Loop& loop, const std::unordered_set<BlockId>& in, BlockId pre) {
        std::map<std::pair<ValueId, const JField*>, bool> keys;
        std::unordered_map<const JField*, ValueId> baseOf;
        std::unordered_map<const JField*, ValueId> rawOf; // an access's own operand from outside the loop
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
                ValueId raw = G.Operand(v, 0);
                if (!HasField(raw, f))
                    bad.insert(f);
                // A narrowing inside the loop of a reference from outside that already has the field: the
                // outside one loads the initial value.
                ValueId outer = raw;
                while (in.count(G.V(outer).block) && (G.V(outer).op == Op::Pi || G.V(outer).op == Op::NullCheck))
                    outer = G.Operand(outer, 0);
                if (!in.count(G.V(outer).block) && HasField(outer, f) && NonNull(outer))
                    rawOf.emplace(f, outer);
                else if (!in.count(G.V(raw).block))
                    rawOf.emplace(f, raw);
                if (in.count(G.V(base).block) || f->IsVolatile())
                    bad.insert(f);
                if (x.op == Op::PutField)
                    keys[{base, f}] = true;
            }
        if (!Threadable(loop, in, pre))
            return;
        for (auto& [key, stored] : keys) {
            if (bad.count(key.second) || !rawOf.count(key.second))
                continue;
            PromoteOne(loop, in, pre, key.first, rawOf[key.second], key.second);
            ++m_stats.promoted;
        }
    }

    void PromoteOne(const Analysis::Loop& loop, const std::unordered_set<BlockId>& in, BlockId pre, ValueId base,
                    ValueId baseRef, const JField* field) {
        Analysis::Dominators dom(G);
        Type vt = FromBasicType(field->type);
        // The initial value, loaded once before the loop. A non-null base: the loop's own accesses prove it.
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
    bool m_hoistOnly;
    LicmStats m_stats;
};

} // namespace

LicmStats OptimizeLoops(Graph& g, bool hoistOnly) { return LoopOptimizer(g, hoistOnly).Run(); }

} // namespace Rift::Opt
