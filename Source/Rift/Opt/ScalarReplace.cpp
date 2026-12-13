#include "Rift/Opt/ScalarReplace.h"

#include "Rift/Analysis/Dominators.h"
#include "Rift/HIR/Graph.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>
#include <unordered_map>

namespace Rift::Opt {

using namespace HIR;

namespace {

class Replacer {
public:
    explicit Replacer(Graph& g) : G(g), m_dom(g) {}

    ScalarReplaceStats Run();

private:
    struct Candidate {
        ValueId alloc;
        std::vector<ValueId> aliases; // the allocation and null checks of it, users after their operands
        std::vector<u64> fields; // field pointers, or element indices of an array
        std::vector<Type> types;
        bool array = false;
        i64 length = 0;
    };

    bool AddSlot(Candidate& c, u64 key, Type t) {
        if (std::find(c.fields.begin(), c.fields.end(), key) == c.fields.end()) {
            c.fields.push_back(key);
            c.types.push_back(t);
        }
        return true;
    }
    bool ConstIndex(const Candidate& c, ValueId idx, u64& out) const {
        const Value& x = G.V(idx);
        if (x.op != Op::Const)
            return false;
        i64 i = i64(x.aux);
        if (i < 0 || i >= c.length)
            return false;
        out = u64(i);
        return true;
    }
    u64 KeyOf(const Candidate& c, ValueId access) const {
        const Value& x = G.V(access);
        if (x.op == Op::GetField || x.op == Op::PutField)
            return reinterpret_cast<u64>(x.Ptr<JField>());
        return G.V(G.Operand(access, 1)).aux;
    }

    bool Analyze(ValueId n, Candidate& c);
    void Replace(Candidate& c);
    void ComputeFrontiers();
    bool IsAlias(ValueId v) const { return v < m_aliasMark.size() && m_aliasMark[v] == m_stamp; }

    Graph& G;
    Analysis::Dominators m_dom;
    std::vector<std::vector<BlockId>> m_df;
    std::vector<u32> m_aliasMark;
    u32 m_stamp = 0;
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

bool Replacer::Analyze(ValueId n, Candidate& c) {
    c.alloc = n;
    c.aliases = {n};
    if (G.V(n).op == Op::NewArray) {
        auto* ac = reinterpret_cast<JClass*>(G.V(n).aux);
        ValueId len = G.Operand(n, 0);
        if (!ac || G.V(len).op != Op::Const)
            return false;
        c.array = true;
        c.length = i64(G.V(len).aux);
        if (c.length < 0 || c.length > 64 || (ac->dimensions == 1 && ac->elementType == BasicType::Boolean))
            return false;
        Type et = ac->dimensions == 1 ? FromBasicType(ac->elementType) : Type::Ref;
        for (i64 i = 0; i < c.length; ++i)
            AddSlot(c, u64(i), et);
    }
    ++m_stamp;
    if (m_aliasMark.size() < G.ValueCount())
        m_aliasMark.resize(G.ValueCount(), 0);
    m_aliasMark[n] = m_stamp;
    for (usize i = 0; i < c.aliases.size(); ++i) {
        bool ok = true;
        G.ForEachUse(c.aliases[i], [&](ValueId user, u32 index) {
            const Value& u = G.V(user);
            if (u.block == NoIndex || !m_dom.Reachable(u.block) || !m_dom.Dominates(G.V(n).block, u.block)) {
                ok = false;
                return;
            }
            switch (u.op) {
            case Op::NullCheck:
            case Op::Pi:
                if (!IsAlias(user)) {
                    m_aliasMark[user] = m_stamp;
                    c.aliases.push_back(user);
                }
                break;
            case Op::ArrayLength:
                if (!c.array) {
                    ok = false;
                    return;
                }
                break;
            case Op::ArrayLoad:
            case Op::ArrayStore: {
                u64 k;
                if (!c.array || index != 0 || !ConstIndex(c, G.Operand(user, 1), k))
                    ok = false;
                return;
            }
            case Op::GetField:
            case Op::PutField: {
                if (index != 0 || c.array) {
                    ok = false;
                    return;
                }
                auto* f = u.Ptr<JField>();
                if (f->IsVolatile()) {
                    ok = false;
                    return;
                }
                AddSlot(c, reinterpret_cast<u64>(f), FromBasicType(f->type));
                break;
            }
            default:
                ok = false;
                return;
            }
        });
        if (!ok)
            return false;
    }
    return true;
}

void Replacer::Replace(Candidate& c) {
    ValueId n = c.alloc;
    BlockId nb = G.V(n).block;
    u32 nf = u32(c.fields.size());
    auto fieldIndex = [&](u64 k) { return u32(std::find(c.fields.begin(), c.fields.end(), k) - c.fields.begin()); };
    const std::vector<Type>& types = c.types;

    // Place a parameter for each field where stores from different paths meet.
    std::vector<std::vector<u32>> defs(nf);
    for (u32 i = 0; i < nf; ++i)
        defs[i].push_back(nb);
    for (ValueId a : c.aliases)
        G.ForEachUse(a, [&](ValueId user, u32) {
            if (G.V(user).op == Op::PutField || G.V(user).op == Op::ArrayStore)
                defs[fieldIndex(KeyOf(c, user))].push_back(G.V(user).block);
        });
    std::unordered_map<BlockId, std::vector<std::pair<u32, ValueId>>> params; // block -> (field, param)
    for (u32 f = 0; f < nf; ++f) {
        std::vector<BlockId> work = defs[f];
        std::vector<u8> placed(G.BlockCount(), 0), queued(G.BlockCount(), 0);
        for (BlockId b : work)
            queued[b] = 1;
        while (!work.empty()) {
            BlockId d = work.back();
            work.pop_back();
            for (BlockId y : m_df[d]) {
                if (y == nb || placed[y] || !m_dom.Dominates(nb, y))
                    continue;
                placed[y] = 1;
                params[y].push_back({f, G.AddParam(y, types[f])});
                if (!queued[y]) {
                    queued[y] = 1;
                    work.push_back(y);
                }
            }
        }
    }

    // Rename along the dominator tree from the allocation.
    std::vector<ValueId> zero(nf);
    for (u32 f = 0; f < nf; ++f)
        zero[f] = G.InsertBefore(n, types[f] == Type::Ref ? Op::ConstNull : Op::Const, types[f]);
    std::vector<ValueId> dead;
    std::unordered_map<BlockId, std::vector<std::vector<ValueId>>> extra; // block -> per successor extra args
    struct Item {
        BlockId block;
        std::vector<ValueId> cur;
    };
    std::vector<Item> stack{{nb, zero}};
    while (!stack.empty()) {
        Item it = std::move(stack.back());
        stack.pop_back();
        BlockId b = it.block;
        std::vector<ValueId>& cur = it.cur;
        if (auto p = params.find(b); p != params.end())
            for (auto [f, param] : p->second)
                cur[f] = param;
        ValueId start = b == nb ? G.V(n).next : G.B(b).first;
        for (ValueId v = start; v != NoIndex; v = G.V(v).next) {
            const Value& x = G.V(v);
            if (x.op == Op::ArrayLength && IsAlias(G.Operand(v, 0))) {
                G.ReplaceAllUses(v, G.Operand(n, 0));
                dead.push_back(v);
                continue;
            }
            bool access = x.op == Op::GetField || x.op == Op::PutField || x.op == Op::ArrayLoad || x.op == Op::ArrayStore;
            if (access && IsAlias(G.Operand(v, 0))) {
                u32 f = fieldIndex(KeyOf(c, v));
                if (x.op == Op::PutField || x.op == Op::ArrayStore) {
                    // A store truncates to the slot's type; do it here so every value cur holds is canonical.
                    ValueId val = G.Operand(v, x.op == Op::ArrayStore ? 2 : 1);
                    if (G.V(val).type != types[f] && IsSubInt(types[f]))
                        val = G.InsertBefore(v, Op::Narrow, types[f], std::span<const ValueId>(&val, 1));
                    cur[f] = val;
                    ++m_stats.stores;
                } else {
                    ValueId repl = cur[f];
                    if (G.V(repl).type != x.type)
                        repl = G.InsertBefore(v, Op::Narrow, x.type, std::span<const ValueId>(&repl, 1));
                    G.ReplaceAllUses(v, repl);
                    ++m_stats.loads;
                }
                dead.push_back(v);
            }
        }
        const auto& succs = G.B(b).succs;
        for (u32 s = 0; s < succs.size(); ++s) {
            auto p = params.find(succs[s].target);
            if (p == params.end())
                continue;
            auto& e = extra[b];
            e.resize(succs.size());
            for (auto [f, param] : p->second)
                e[s].push_back(cur[f]);
        }
        for (BlockId child : m_dom.Children(b))
            stack.push_back({child, cur});
    }

    // Append the new edge arguments by rebuilding the affected terminators.
    std::vector<ValueId> scratch;
    for (auto& [b, perSucc] : extra) {
        ValueId term = G.Terminator(b);
        Value t = G.V(term);
        const auto& succs = G.B(b).succs;
        u32 edgeArgs = 0;
        for (const Edge& e : succs)
            edgeArgs += e.argCount;
        std::vector<ValueId> fixed;
        for (u32 i = 0; i + edgeArgs < t.operandCount; ++i)
            fixed.push_back(G.Operand(term, i));
        std::vector<std::vector<ValueId>> args(succs.size());
        std::vector<BlockId> targets;
        for (u32 s = 0; s < succs.size(); ++s) {
            auto a = G.EdgeArgs(b, s, scratch);
            args[s].assign(a.begin(), a.end());
            if (s < perSucc.size())
                args[s].insert(args[s].end(), perSucc[s].begin(), perSucc[s].end());
            targets.push_back(succs[s].target);
        }
        G.Remove(term);
        std::vector<EdgeSpec> edges;
        for (u32 s = 0; s < targets.size(); ++s)
            edges.push_back({targets[s], args[s]});
        ValueId nt = G.Terminate(b, t.op, fixed, edges, t.aux);
        G.V(nt).bci = t.bci;
    }

    for (ValueId v : dead)
        G.Remove(v);
    for (usize i = c.aliases.size(); i-- > 1;) {
        ValueId a = c.aliases[i];
        G.ReplaceAllUses(a, n);
        G.Remove(a);
    }
    G.Remove(n);
    ++m_stats.allocations;
}

ScalarReplaceStats Replacer::Run() {
    std::vector<ValueId> allocs;
    for (BlockId b : m_dom.ReversePostOrder())
        G.ForEachValue(b, [&](ValueId v) {
            if (G.V(v).op == Op::New || G.V(v).op == Op::NewArray)
                allocs.push_back(v);
        });
    if (allocs.empty())
        return m_stats;
    ComputeFrontiers();
    for (ValueId n : allocs) {
        Candidate c;
        if (!Analyze(n, c))
            continue;
        Replace(c);
    }
    return m_stats;
}

} // namespace

ScalarReplaceStats ScalarReplace(Graph& g) {
    Replacer r(g);
    return r.Run();
}

} // namespace Rift::Opt
