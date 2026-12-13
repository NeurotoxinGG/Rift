#include "Rift/Opt/GlobalValueNumbering.h"

#include "Rift/Analysis/Dominators.h"
#include "Rift/HIR/Graph.h"
#include "Rift/Support/Hash.h"
#include "Rift/Universe/Universe.h"

#include <unordered_map>

namespace Rift::Opt {

using namespace HIR;

namespace {

struct Key {
    Op op;
    Type type;
    u64 aux;
    ValueId operands[3];
    u32 count;

    bool operator==(const Key& o) const {
        if (op != o.op || type != o.type || aux != o.aux || count != o.count)
            return false;
        for (u32 i = 0; i < count; ++i)
            if (operands[i] != o.operands[i])
                return false;
        return true;
    }
};

struct KeyHash {
    usize operator()(const Key& k) const {
        u64 h = HashCombine(u64(k.op) << 8 | u64(k.type), k.aux);
        for (u32 i = 0; i < k.count; ++i)
            h = HashCombine(h, k.operands[i]);
        return usize(h);
    }
};

enum class FactKind : u8 { NonNull, Null, Type, Initialized, Value, Condition };

struct UndoEntry {
    FactKind kind;
    u64 key;
    u64 previous;
    bool existed;
};

class Gvn {
public:
    explicit Gvn(Graph& g) : m_g(g), m_u(g.GetUniverse()) {}

    GvnStats Run();

private:
    bool Numberable(const Value& v) const;
    bool MakeKey(ValueId v, Key& k) const;
    void Enter(BlockId b);
    void Leave(BlockId b);
    void EdgeFacts(BlockId b);
    void AssumeCondition(ValueId cond, bool truth);
    bool Eliminate(ValueId v);
    void Record(ValueId v);
    void Replace(ValueId v, ValueId with);

    void SetFact(std::unordered_map<u64, u64>& map, FactKind kind, u64 key, u64 value);
    ValueId NonNullRep(ValueId v) const {
        auto it = m_nonNull.find(v);
        return it == m_nonNull.end() ? NoIndex : ValueId(it->second);
    }
    JClass* KnownType(ValueId v) const {
        auto it = m_types.find(v);
        if (it != m_types.end())
            return reinterpret_cast<JClass*>(it->second);
        return m_g.StampOf(v).klass;
    }
    bool IsInitialized(JClass* c) const { return m_initialized.count(c->id) != 0; }
    void MarkInitialized(JClass* c);

    Graph& m_g;
    Universe& m_u;
    std::unordered_map<Key, ValueId, KeyHash> m_table;
    std::unordered_map<u64, u64> m_nonNull;
    std::unordered_map<u64, u64> m_null;
    std::unordered_map<u64, u64> m_types;
    std::unordered_map<u64, u64> m_initialized;
    std::unordered_map<u64, u64> m_conditions; // branch conditions known on every path here: 1 true, 0 false
    std::vector<Key> m_keyLog;
    std::vector<UndoEntry> m_undo;
    std::vector<std::pair<usize, usize>> m_marks;
    std::vector<BlockId> m_touched;
    GvnStats m_stats;
};

bool Gvn::Numberable(const Value& v) const {
    switch (v.op) {
    case Op::Param:
    case Op::ExceptionObject:
    case Op::Nop:
        return false;
    case Op::ArrayLength:
        return true;
    default:
        return IsPure(v.op) && !IsTerminator(v.op);
    }
}

bool Gvn::MakeKey(ValueId id, Key& k) const {
    const Value& v = m_g.V(id);
    if (v.operandCount > 3)
        return false;
    k.op = v.op;
    k.type = v.type;
    k.aux = v.aux;
    k.count = v.operandCount;
    for (u32 i = 0; i < 3; ++i)
        k.operands[i] = i < v.operandCount ? m_g.Operand(id, i) : 0;
    return true;
}

void Gvn::SetFact(std::unordered_map<u64, u64>& map, FactKind kind, u64 key, u64 value) {
    auto it = map.find(key);
    m_undo.push_back({kind, key, it == map.end() ? 0 : it->second, it != map.end()});
    map[key] = value;
}

void Gvn::MarkInitialized(JClass* c) {
    for (JClass* k = c; k && !IsInitialized(k); k = k->super)
        SetFact(m_initialized, FactKind::Initialized, k->id, 1);
}

void Gvn::Replace(ValueId v, ValueId with) {
    BlockId b = m_g.V(v).block;
    bool throwing = MayThrow(m_g.V(v).op);
    m_g.ReplaceAllUses(v, with);
    m_g.Remove(v);
    if (throwing)
        m_touched.push_back(b);
}

void Gvn::AssumeCondition(ValueId cond, bool truth) {
    SetFact(m_conditions, FactKind::Condition, cond, truth);
    const Value& c = m_g.V(cond);
    if (c.op == Op::InstanceOf) {
        if (truth) {
            ValueId obj = m_g.Operand(cond, 0);
            SetFact(m_nonNull, FactKind::NonNull, obj, obj);
            JClass* known = KnownType(obj);
            JClass* tested = c.Ptr<JClass>();
            if (!known || m_u.IsAssignable(tested, known))
                SetFact(m_types, FactKind::Type, obj, reinterpret_cast<u64>(tested));
        }
        return;
    }
    if (c.op != Op::Compare)
        return;
    ValueId a = m_g.Operand(cond, 0), b = m_g.Operand(cond, 1);
    Cond cc = CompareCond(c.aux);
    if (cc != Cond::Eq && cc != Cond::Ne)
        return;
    bool equal = (cc == Cond::Eq) == truth;
    Type t = m_g.V(a).type;
    if (t == Type::Ref) {
        bool bNull = m_g.V(b).op == Op::ConstNull;
        bool aNull = m_g.V(a).op == Op::ConstNull;
        ValueId x = bNull ? a : aNull ? b : NoIndex;
        if (x != NoIndex) {
            if (equal)
                SetFact(m_null, FactKind::Null, x, 1);
            else
                SetFact(m_nonNull, FactKind::NonNull, x, x);
        } else if (equal) {
            if (NonNullRep(a) != NoIndex || m_g.StampOf(a).IsNonNull())
                SetFact(m_nonNull, FactKind::NonNull, b, b);
            if (NonNullRep(b) != NoIndex || m_g.StampOf(b).IsNonNull())
                SetFact(m_nonNull, FactKind::NonNull, a, a);
        }
        return;
    }
    if (t == Type::I32 && m_g.V(a).op == Op::Extend && m_g.V(m_g.Operand(a, 0)).type == Type::Bool &&
        m_g.V(b).op == Op::Const) {
        i64 k = i64(i32(u32(m_g.V(b).aux)));
        if (k == 0 || k == 1)
            AssumeCondition(m_g.Operand(a, 0), equal == (k == 1));
    }
}

void Gvn::EdgeFacts(BlockId b) {
    const Block& blk = m_g.B(b);
    if (blk.preds.size() != 1)
        return;
    const PredEdge& p = blk.preds[0];
    ValueId term = m_g.Terminator(p.block);
    if (term != NoIndex && m_g.V(term).op == Op::TryJump && p.succIndex == 0) {
        for (ValueId v = m_g.B(p.block).first; v != term; v = m_g.V(v).next)
            if (MayThrow(m_g.V(v).op))
                Record(v);
        return;
    }
    if (term == NoIndex || m_g.V(term).op != Op::Branch)
        return;
    const auto& succs = m_g.B(p.block).succs;
    if (succs[0].target == succs[1].target)
        return;
    AssumeCondition(m_g.Operand(term, 0), p.succIndex == 0);
}

bool Gvn::Eliminate(ValueId v) {
    const Value& x = m_g.V(v);
    switch (x.op) {
    case Op::NullCheck:
        if (ValueId rep = NonNullRep(m_g.Operand(v, 0)); rep != NoIndex) {
            ++m_stats.guardsEliminated;
            Replace(v, rep);
            return true;
        }
        break;
    case Op::CheckCast: {
        ValueId obj = m_g.Operand(v, 0);
        JClass* known = KnownType(obj);
        if (m_null.count(obj) || (known && m_u.IsAssignable(known, x.Ptr<JClass>()))) {
            ++m_stats.guardsEliminated;
            Replace(v, obj);
            return true;
        }
        break;
    }
    case Op::ClassInit:
        if (IsInitialized(x.Ptr<JClass>())) {
            ++m_stats.classInitsEliminated;
            BlockId b = x.block;
            m_g.Remove(v);
            m_touched.push_back(b);
            return true;
        }
        return false;
    case Op::InstanceOf: {
        ValueId obj = m_g.Operand(v, 0);
        JClass* known = KnownType(obj);
        bool nonNull = NonNullRep(obj) != NoIndex || m_g.StampOf(obj).IsNonNull();
        int result = m_null.count(obj) ? 0 : nonNull && known && m_u.IsAssignable(known, x.Ptr<JClass>()) ? 1 : -1;
        if (result >= 0) {
            ++m_stats.conditionsFolded;
            Replace(v, m_g.InsertBefore(v, Op::Const, Type::Bool, {}, u64(result)));
            return true;
        }
        break;
    }
    case Op::Compare: {
        ValueId a = m_g.Operand(v, 0), b = m_g.Operand(v, 1);
        Cond cc = CompareCond(x.aux);
        if (m_g.V(a).type == Type::Ref && (cc == Cond::Eq || cc == Cond::Ne) && m_g.V(b).op == Op::ConstNull) {
            int known = NonNullRep(a) != NoIndex ? 0 : m_null.count(a) ? 1 : -1;
            if (known >= 0) {
                ++m_stats.conditionsFolded;
                bool result = (known == 1) == (cc == Cond::Eq);
                Replace(v, m_g.InsertBefore(v, Op::Const, Type::Bool, {}, result));
                return true;
            }
        }
        break;
    }
    default:
        break;
    }
    const Value& y = m_g.V(v);
    bool guard = IsGuard(y.op);
    Key k;
    if ((!Numberable(y) && !guard) || !MakeKey(v, k))
        return false;
    auto it = m_table.find(k);
    if (it == m_table.end())
        return false;
    ++(guard ? m_stats.guardsEliminated : m_stats.valuesNumbered);
    Replace(v, it->second);
    return true;
}

void Gvn::Record(ValueId v) {
    const Value& x = m_g.V(v);
    switch (x.op) {
    case Op::NullCheck:
        SetFact(m_nonNull, FactKind::NonNull, m_g.Operand(v, 0), v);
        SetFact(m_nonNull, FactKind::NonNull, v, v);
        break;
    case Op::CheckCast:
        SetFact(m_types, FactKind::Type, m_g.Operand(v, 0), reinterpret_cast<u64>(x.Ptr<JClass>()));
        break;
    case Op::ClassInit:
        MarkInitialized(x.Ptr<JClass>());
        return;
    default:
        break;
    }
    Key k;
    if ((!Numberable(x) && !IsGuard(x.op)) || !MakeKey(v, k))
        return;
    if (m_table.emplace(k, v).second)
        m_keyLog.push_back(k);
}

void Gvn::Enter(BlockId b) {
    m_marks.push_back({m_keyLog.size(), m_undo.size()});
    EdgeFacts(b);
    ValueId term = m_g.Terminator(b);
    bool tryBlock = term != NoIndex && m_g.V(term).op == Op::TryJump;
    for (ValueId v = m_g.B(b).first; v != NoIndex;) {
        ValueId next = m_g.V(v).next;
        const Value& x = m_g.V(v);
        // The throwing op of a try block only holds on the normal edge; EdgeFacts records it there.
        if (!IsTerminator(x.op) && !Eliminate(v) && !(tryBlock && MayThrow(m_g.V(v).op)))
            Record(v);
        v = next;
    }
    // A branch on a condition a dominating branch already decided takes the same way; the canonicalizer folds it.
    if (term != NoIndex && m_g.V(term).op == Op::Branch)
        if (auto it = m_conditions.find(m_g.Operand(term, 0)); it != m_conditions.end()) {
            ++m_stats.conditionsFolded;
            m_g.SetOperand(term, 0, m_g.InsertBefore(term, Op::Const, Type::Bool, {}, it->second));
        }
}

void Gvn::Leave(BlockId) {
    auto [keys, undo] = m_marks.back();
    m_marks.pop_back();
    while (m_keyLog.size() > keys) {
        m_table.erase(m_keyLog.back());
        m_keyLog.pop_back();
    }
    while (m_undo.size() > undo) {
        UndoEntry& e = m_undo.back();
        auto& map = e.kind == FactKind::NonNull     ? m_nonNull
                    : e.kind == FactKind::Null      ? m_null
                    : e.kind == FactKind::Type      ? m_types
                    : e.kind == FactKind::Condition ? m_conditions
                                                    : m_initialized;
        if (e.existed)
            map[e.key] = e.previous;
        else
            map.erase(e.key);
        m_undo.pop_back();
    }
}

GvnStats Gvn::Run() {
    Analysis::Dominators dom(m_g);
    std::vector<std::pair<BlockId, u32>> stack{{m_g.Entry(), 0}};
    Enter(m_g.Entry());
    while (!stack.empty()) {
        auto& [b, i] = stack.back();
        const auto& children = dom.Children(b);
        if (i < children.size()) {
            BlockId c = children[i++];
            Enter(c);
            stack.push_back({c, 0});
        } else {
            Leave(b);
            stack.pop_back();
        }
    }
    bool cfg = false;
    for (BlockId b : m_touched)
        cfg |= m_g.CollapseTryJump(b);
    if (cfg)
        m_g.RemoveUnreachableBlocks();
    return m_stats;
}

} // namespace

GvnStats GlobalValueNumbering(Graph& g) { return Gvn(g).Run(); }

} // namespace Rift::Opt
