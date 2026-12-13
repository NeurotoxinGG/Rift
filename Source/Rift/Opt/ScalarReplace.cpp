#include "Rift/Opt/ScalarReplace.h"

#include "Rift/Analysis/Dominators.h"
#include "Rift/HIR/Graph.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace Rift::Opt {

using namespace HIR;

namespace {

// A group of objects that never escape: allocations of one class (or arrays of one type and constant length) and
// the block parameters that only ever receive them. Each member's fields become SSA values; a parameter's fields
// become parameters of its block that the edges fill from the member they pass.
class Replacer {
public:
    explicit Replacer(Graph& g) : G(g), U(g.GetUniverse()), m_dom(g) {}

    ScalarReplaceStats Run();

private:
    struct Group {
        std::vector<ValueId> members;  // allocations and parameters
        std::unordered_map<ValueId, u32> memberOf; // every alias (member, null check, pi) -> member index
        std::vector<ValueId> aliases;  // non-member aliases, users after their operands
        std::vector<u64> fields; // field pointers, or element indices of an array
        std::vector<Type> types;
        u64 klass = 0; // the allocations' aux
        bool array = false;
        i64 length = 0;
        ValueId lengthValue = NoIndex;
    };

    u32 FieldIndex(const Group& c, u64 key) const {
        return u32(std::find(c.fields.begin(), c.fields.end(), key) - c.fields.begin());
    }
    void AddSlot(Group& c, u64 key, Type t) {
        if (std::find(c.fields.begin(), c.fields.end(), key) == c.fields.end()) {
            c.fields.push_back(key);
            c.types.push_back(t);
        }
    }
    bool ConstIndex(const Group& c, ValueId idx, u64& out) const {
        const Value& x = G.V(idx);
        if (x.op != Op::Const)
            return false;
        i64 i = i64(x.aux);
        if (i < 0 || i >= c.length)
            return false;
        out = u64(i);
        return true;
    }
    u64 KeyOf(ValueId access) const {
        const Value& x = G.V(access);
        if (x.op == Op::GetField || x.op == Op::PutField)
            return reinterpret_cast<u64>(x.Ptr<JField>());
        return G.V(G.Operand(access, 1)).aux;
    }
    JClass* ClassOf(const Group& c) const { return reinterpret_cast<JClass*>(c.klass); }
    BlockId DefBlock(ValueId m) const { return G.V(m).block; }
    // The successor and parameter an edge argument at operand index of terminator t feeds, or false for a fixed one.
    bool EdgeParam(ValueId t, u32 index, u32& succ, ValueId& param) const {
        const Block& b = G.B(G.V(t).block);
        for (u32 s = 0; s < b.succs.size(); ++s) {
            const Edge& e = b.succs[s];
            if (index >= e.argBegin && index < u32(e.argBegin) + e.argCount) {
                succ = s;
                param = G.B(e.target).params[index - e.argBegin];
                return true;
            }
        }
        return false;
    }

    bool Analyze(ValueId n, Group& c);
    bool Disjoint(const Group& c) const;
    void Replace(Group& c);
    void ComputeFrontiers();

    Graph& G;
    Universe& U;
    Analysis::Dominators m_dom;
    std::vector<std::vector<BlockId>> m_df;
    std::unordered_set<ValueId> m_done;
    ScalarReplaceStats m_stats;
};

void Replacer::ComputeFrontiers() {
    m_df.assign(G.BlockCount(), {});
    for (BlockId b : m_dom.ReversePostOrder()) {
        const Block& blk = G.B(b);
        if (blk.preds.size() < 2)
            continue;
        for (const PredEdge& p : blk.preds) {
            if (!m_dom.Reachable(p.block))
                continue;
            for (BlockId runner = p.block; runner != m_dom.Idom(b) && runner != NoIndex; runner = m_dom.Idom(runner)) {
                auto& f = m_df[runner];
                if (std::find(f.begin(), f.end(), b) == f.end())
                    f.push_back(b);
                if (runner == G.Entry())
                    break;
            }
        }
    }
}

bool Replacer::Analyze(ValueId n, Group& c) {
    const Value& nx = G.V(n);
    c.klass = nx.aux;
    if (nx.op == Op::NewArray) {
        auto* ac = reinterpret_cast<JClass*>(nx.aux);
        ValueId len = G.Operand(n, 0);
        if (!ac || G.V(len).op != Op::Const)
            return false;
        c.array = true;
        c.length = i64(G.V(len).aux);
        c.lengthValue = len;
        if (c.length < 0 || c.length > 64 || (ac->dimensions == 1 && ac->elementType == BasicType::Boolean))
            return false;
        Type et = ac->dimensions == 1 ? FromBasicType(ac->elementType) : Type::Ref;
        for (i64 i = 0; i < c.length; ++i)
            AddSlot(c, u64(i), et);
    }
    c.members = {n};
    c.memberOf[n] = 0;
    std::vector<ValueId> work{n};
    std::vector<ValueId> scratch;
    for (;;) {
    while (!work.empty()) {
        ValueId a = work.back();
        work.pop_back();
        u32 member = c.memberOf[a];
        bool ok = true;
        G.ForEachUse(a, [&](ValueId user, u32 index) {
            if (!ok)
                return;
            const Value& u = G.V(user);
            if (u.block == NoIndex || !m_dom.Reachable(u.block)) {
                ok = false;
                return;
            }
            switch (u.op) {
            case Op::NullCheck:
            case Op::Pi:
                if (!c.memberOf.count(user)) {
                    c.memberOf[user] = member;
                    c.aliases.push_back(user);
                    work.push_back(user);
                }
                return;
            case Op::ArrayLength:
                ok = c.array;
                return;
            case Op::ArrayLoad:
            case Op::ArrayStore: {
                u64 k;
                ok = c.array && index == 0 && ConstIndex(c, G.Operand(user, 1), k);
                return;
            }
            case Op::GetField:
            case Op::PutField: {
                auto* f = u.Ptr<JField>();
                if (index != 0 || c.array || f->IsVolatile()) {
                    ok = false;
                    return;
                }
                AddSlot(c, reinterpret_cast<u64>(f), FromBasicType(f->type));
                return;
            }
            // No other thread can see the object, so locking it does nothing.
            case Op::MonitorEnter:
            case Op::MonitorExit:
            case Op::ProfileReceiver:
                return;
            case Op::InstanceOf:
            case Op::ClassIs:
                return;
            case Op::CheckCast:
                ok = !c.array && U.IsAssignable(ClassOf(c), u.Ptr<JClass>());
                return;
            case Op::Compare: {
                // Folds unless it compares two different members, which may be the same object.
                ValueId other = G.Operand(user, 1 - index);
                auto it = c.memberOf.find(other);
                ok = it == c.memberOf.end() || it->second == member;
                return;
            }
            default:
                break;
            }
            u32 succ;
            ValueId param;
            if (IsTerminator(u.op) && EdgeParam(user, index, succ, param) && !c.array) {
                if (auto it = c.memberOf.find(param); it != c.memberOf.end()) {
                    ok = it->second < c.members.size() && c.members[it->second] == param;
                    return;
                }
                if (G.V(param).type != Type::Ref) {
                    ok = false;
                    return;
                }
                c.memberOf[param] = u32(c.members.size());
                c.members.push_back(param);
                work.push_back(param);
                return;
            }
            ok = false;
        });
        if (!ok)
            return false;
    }
    // A parameter member receives members only, on every edge: allocations of the same kind join the group.
    bool grew = false;
    for (usize i = 0; i < c.members.size(); ++i) {
        ValueId m = c.members[i];
        if (G.V(m).op != Op::Param)
            continue;
        BlockId b = DefBlock(m);
        u32 pi = u32(std::find(G.B(b).params.begin(), G.B(b).params.end(), m) - G.B(b).params.begin());
        for (const PredEdge& p : G.B(b).preds) {
            if (!m_dom.Reachable(p.block))
                continue;
            ValueId arg = G.EdgeArgs(p.block, p.succIndex, scratch)[pi];
            if (c.memberOf.count(arg))
                continue;
            const Value& ax = G.V(arg);
            if (ax.op != nx.op || ax.aux != nx.aux || m_done.count(arg))
                return false;
            c.memberOf[arg] = u32(c.members.size());
            c.members.push_back(arg);
            work.push_back(arg);
            grew = true;
        }
    }
    if (!grew)
        break;
    }
    // Every allocation member is the same kind of object.
    for (ValueId m : c.members) {
        const Value& x = G.V(m);
        if (x.op == Op::Param)
            continue;
        if (x.op != nx.op || x.aux != nx.aux)
            return false;
        if (c.array && (G.V(G.Operand(m, 0)).op != Op::Const || i64(G.V(G.Operand(m, 0)).aux) != c.length))
            return false;
    }
    // Two different members may be one object, so comparing them does not fold.
    for (auto& [v, m] : c.memberOf) {
        bool ok = true;
        G.ForEachUse(v, [&](ValueId user, u32 index) {
            if (G.V(user).op != Op::Compare)
                return;
            auto it = c.memberOf.find(G.Operand(user, 1 - index));
            if (it != c.memberOf.end() && it->second != m)
                ok = false;
        });
        if (!ok)
            return false;
    }
    return Disjoint(c);
}

// A member passed into a parameter is the same object as that parameter, so it must not be used again where the
// parameter lives: no use of it may be reachable from the parameter's block without passing its definition first.
bool Replacer::Disjoint(const Group& c) const {
    if (c.members.size() == 1)
        return true;
    std::vector<std::vector<BlockId>> useBlocks(c.members.size());
    for (auto& [v, m] : c.memberOf)
        G.ForEachUse(v, [&](ValueId user, u32) { useBlocks[m].push_back(G.V(user).block); });
    std::vector<ValueId> scratch;
    for (ValueId p : c.members) {
        if (G.V(p).op != Op::Param)
            continue;
        BlockId b = DefBlock(p);
        u32 pi = u32(std::find(G.B(b).params.begin(), G.B(b).params.end(), p) - G.B(b).params.begin());
        std::vector<u32> incoming;
        for (const PredEdge& pe : G.B(b).preds) {
            if (!m_dom.Reachable(pe.block))
                continue;
            u32 m = c.memberOf.at(G.EdgeArgs(pe.block, pe.succIndex, scratch)[pi]);
            if (std::find(incoming.begin(), incoming.end(), m) == incoming.end())
                incoming.push_back(m);
        }
        // Two parameters of one block fed the same member on one edge would be one object.
        for (ValueId q : G.B(b).params)
            if (q != p && c.memberOf.count(q))
                for (const PredEdge& pe : G.B(b).preds) {
                    if (!m_dom.Reachable(pe.block))
                        continue;
                    u32 qi = u32(std::find(G.B(b).params.begin(), G.B(b).params.end(), q) - G.B(b).params.begin());
                    auto args = G.EdgeArgs(pe.block, pe.succIndex, scratch);
                    if (c.memberOf.at(args[pi]) == c.memberOf.at(args[qi]))
                        return false;
                }
        // Once a member became the parameter, its old name must stay unused until it is defined again.
        for (u32 m : incoming) {
            BlockId def = DefBlock(c.members[m]);
            if (def == b || useBlocks[m].empty())
                continue;
            std::vector<u8> seen(G.BlockCount(), 0);
            std::vector<BlockId> work{b};
            seen[b] = 1;
            while (!work.empty()) {
                BlockId x = work.back();
                work.pop_back();
                if (x == def)
                    continue;
                if (std::find(useBlocks[m].begin(), useBlocks[m].end(), x) != useBlocks[m].end())
                    return false;
                for (const Edge& e : G.B(x).succs)
                    if (!seen[e.target]) {
                        seen[e.target] = 1;
                        work.push_back(e.target);
                    }
            }
        }
    }
    return true;
}

void Replacer::Replace(Group& c) {
    const u32 nf = u32(c.fields.size()), nm = u32(c.members.size());
    const std::vector<Type>& types = c.types;
    // New parameters per block, in the order they are added: the member and field each carries, and whether its
    // edges pass the fields of the member they hand to that member parameter.
    struct NewParam {
        u32 member;
        u32 field;
        bool fromEdge;
    };
    std::unordered_map<BlockId, std::vector<NewParam>> added;
    std::unordered_map<u64, ValueId> paramOf; // member << 32 | field, per block via the map below
    std::unordered_map<BlockId, std::vector<std::pair<u64, ValueId>>> entryState;
    std::vector<ValueId> scratch;

    // A parameter member's fields arrive with it.
    for (u32 m = 0; m < nm; ++m) {
        ValueId p = c.members[m];
        if (G.V(p).op != Op::Param)
            continue;
        BlockId b = DefBlock(p);
        for (u32 f = 0; f < nf; ++f) {
            ValueId np = G.AddParam(b, types[f]);
            added[b].push_back({m, f, true});
            entryState[b].push_back({u64(m) << 32 | f, np});
        }
    }
    // Where a member's stores from different paths meet, its fields get parameters.
    std::vector<std::vector<BlockId>> stores(nm);
    for (auto& [v, m] : c.memberOf)
        G.ForEachUse(v, [&](ValueId user, u32 index) {
            Op op = G.V(user).op;
            if ((op == Op::PutField || op == Op::ArrayStore) && index == 0)
                stores[m].push_back(G.V(user).block);
        });
    for (u32 m = 0; m < nm; ++m) {
        BlockId home = DefBlock(c.members[m]);
        for (u32 f = 0; f < nf; ++f) {
            std::vector<BlockId> work = stores[m];
            work.push_back(home);
            std::vector<u8> placed(G.BlockCount(), 0), queued(G.BlockCount(), 0);
            for (BlockId b : work)
                queued[b] = 1;
            while (!work.empty()) {
                BlockId d = work.back();
                work.pop_back();
                for (BlockId y : m_df[d]) {
                    if (y == home || placed[y] || !m_dom.Dominates(home, y))
                        continue;
                    placed[y] = 1;
                    ValueId np = G.AddParam(y, types[f]);
                    added[y].push_back({m, f, false});
                    entryState[y].push_back({u64(m) << 32 | f, np});
                    if (!queued[y]) {
                        queued[y] = 1;
                        work.push_back(y);
                    }
                }
            }
        }
    }

    // Rename along the dominator tree.
    std::unordered_map<u32, std::vector<ValueId>> zeros; // per allocation member, made before it
    std::vector<ValueId> dead;
    std::unordered_map<BlockId, std::vector<std::vector<ValueId>>> extra; // block -> per successor extra args
    auto isAlias = [&](ValueId v) { return c.memberOf.count(v) != 0; };
    using State = std::vector<ValueId>; // nm * nf
    struct Item {
        BlockId block;
        State cur;
    };
    std::vector<Item> stack{{G.Entry(), State(usize(nm) * nf, NoIndex)}};
    while (!stack.empty()) {
        Item it = std::move(stack.back());
        stack.pop_back();
        BlockId b = it.block;
        State& cur = it.cur;
        if (auto e = entryState.find(b); e != entryState.end())
            for (auto [key, p] : e->second)
                cur[usize(key >> 32) * nf + u32(key)] = p;
        for (ValueId v = G.B(b).first; v != NoIndex;) {
            ValueId next = G.V(v).next;
            const Value& x = G.V(v);
            if ((x.op == Op::New || x.op == Op::NewArray) && isAlias(v)) {
                u32 m = c.memberOf[v];
                for (u32 f = 0; f < nf; ++f)
                    cur[usize(m) * nf + f] = G.InsertBefore(v, types[f] == Type::Ref ? Op::ConstNull : Op::Const, types[f]);
                v = next;
                continue;
            }
            auto memberAt = [&](u32 i) { return c.memberOf.at(G.Operand(v, i)); };
            if (x.op == Op::ArrayLength && isAlias(G.Operand(v, 0))) {
                G.ReplaceAllUses(v, c.lengthValue);
                dead.push_back(v);
            } else if ((x.op == Op::GetField || x.op == Op::PutField || x.op == Op::ArrayLoad || x.op == Op::ArrayStore) &&
                       isAlias(G.Operand(v, 0))) {
                u32 m = memberAt(0), f = FieldIndex(c, KeyOf(v));
                ValueId& slot = cur[usize(m) * nf + f];
                if (x.op == Op::PutField || x.op == Op::ArrayStore) {
                    // A store truncates to the slot's type; do it here so every value a slot holds is canonical.
                    ValueId val = G.Operand(v, x.op == Op::ArrayStore ? 2 : 1);
                    if (G.V(val).type != types[f] && IsSubInt(types[f]))
                        val = G.InsertBefore(v, Op::Narrow, types[f], std::span<const ValueId>(&val, 1));
                    slot = val;
                    ++m_stats.stores;
                } else {
                    ValueId repl = slot;
                    if (G.V(repl).type != x.type)
                        repl = G.InsertBefore(v, Op::Narrow, x.type, std::span<const ValueId>(&repl, 1));
                    G.ReplaceAllUses(v, repl);
                    ++m_stats.loads;
                }
                dead.push_back(v);
            } else if ((x.op == Op::MonitorEnter || x.op == Op::MonitorExit || x.op == Op::ProfileReceiver) &&
                       isAlias(G.Operand(v, 0))) {
                dead.push_back(v);
            } else if ((x.op == Op::InstanceOf || x.op == Op::ClassIs) && isAlias(G.Operand(v, 0))) {
                JClass* k = x.Ptr<JClass>();
                bool r = x.op == Op::ClassIs ? k == ClassOf(c) : U.IsAssignable(ClassOf(c), k);
                G.ReplaceAllUses(v, G.InsertBefore(v, Op::Const, Type::Bool, {}, r ? 1 : 0));
                dead.push_back(v);
            } else if (x.op == Op::CheckCast && isAlias(G.Operand(v, 0))) {
                G.ReplaceAllUses(v, G.Operand(v, 0));
                dead.push_back(v);
            } else if (x.op == Op::Compare && (isAlias(G.Operand(v, 0)) || isAlias(G.Operand(v, 1)))) {
                bool same = isAlias(G.Operand(v, 0)) && isAlias(G.Operand(v, 1));
                bool eq = CompareCond(x.aux) == Cond::Eq;
                G.ReplaceAllUses(v, G.InsertBefore(v, Op::Const, Type::Bool, {}, same == eq ? 1 : 0));
                dead.push_back(v);
            }
            v = next;
        }
        const auto& succs = G.B(b).succs;
        for (u32 s = 0; s < succs.size(); ++s) {
            auto a = added.find(succs[s].target);
            if (a == added.end())
                continue;
            auto args = G.EdgeArgs(b, s, scratch);
            const auto& params = G.B(succs[s].target).params;
            auto& e = extra[b];
            e.resize(succs.size());
            for (const NewParam& np : a->second) {
                u32 from = np.member;
                if (np.fromEdge) {
                    ValueId p = c.members[np.member];
                    u32 pi = u32(std::find(params.begin(), params.end(), p) - params.begin());
                    from = c.memberOf.at(args[pi]);
                }
                ValueId val = cur[usize(from) * nf + np.field];
                if (val == NoIndex)
                    val = G.InsertBefore(G.Terminator(b), types[np.field] == Type::Ref ? Op::ConstNull : Op::Const,
                                         types[np.field]);
                e[s].push_back(val);
            }
        }
        for (BlockId child : m_dom.Children(b))
            stack.push_back({child, cur});
    }
    for (auto& [b, perSucc] : extra)
        for (u32 s = 0; s < perSucc.size(); ++s)
            if (!perSucc[s].empty())
                G.AppendEdgeArgs(b, s, perSucc[s]);

    for (ValueId v : dead)
        G.Remove(v);
    for (usize i = c.aliases.size(); i-- > 0;) {
        ValueId a = c.aliases[i];
        G.ReplaceAllUses(a, G.Operand(a, 0));
        G.Remove(a);
    }
    // What is left are members passed to member parameters, which go with them.
    ValueId null = G.InsertBefore(G.Terminator(G.Entry()), Op::ConstNull, Type::Ref);
    for (ValueId m : c.members)
        G.ReplaceAllUses(m, null);
    for (ValueId m : c.members)
        if (G.V(m).op == Op::Param) {
            BlockId b = DefBlock(m);
            const auto& params = G.B(b).params;
            G.RemoveParam(b, u32(std::find(params.begin(), params.end(), m) - params.begin()));
        } else {
            G.Remove(m);
        }
    if (!G.HasUses(null))
        G.Remove(null);
    ++m_stats.allocations;
}

ScalarReplaceStats Replacer::Run() {
    // An object stored only into replaced ones becomes free to go in the next round.
    for (u32 round = 0; round < 4; ++round) {
        std::vector<ValueId> allocs;
        for (BlockId b : m_dom.ReversePostOrder())
            G.ForEachValue(b, [&](ValueId v) {
                if (G.V(v).op == Op::New || G.V(v).op == Op::NewArray)
                    allocs.push_back(v);
            });
        if (allocs.empty())
            break;
        if (m_df.empty())
            ComputeFrontiers();
        u32 before = m_stats.allocations;
        for (ValueId n : allocs) {
            if (m_done.count(n))
                continue;
            Group c;
            if (!Analyze(n, c))
                continue;
            for (ValueId m : c.members)
                m_done.insert(m);
            Replace(c);
        }
        if (m_stats.allocations == before)
            break;
    }
    return m_stats;
}

} // namespace

ScalarReplaceStats ScalarReplace(Graph& g) {
    Replacer r(g);
    return r.Run();
}

} // namespace Rift::Opt
