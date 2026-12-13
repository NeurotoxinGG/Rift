#include "Rift/Opt/Canonicalize.h"
#include "Rift/Opt/Boxes.h"

#include "Rift/HIR/Graph.h"
#include "Rift/Opt/Intrinsics.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>
#include <bit>
#include <functional>
#include <cmath>
#include <limits>
#include <optional>
#include <unordered_map>

namespace Rift::Opt {

using namespace HIR;

namespace {

bool IsCommutative(Op op) { return op == Op::Add || op == Op::Mul || op == Op::And || op == Op::Or || op == Op::Xor; }

template <typename To, typename From> To JavaFloatToInt(From f) {
    if (std::isnan(f))
        return 0;
    if (f >= From(std::numeric_limits<To>::max()))
        return std::numeric_limits<To>::max();
    if (f <= From(std::numeric_limits<To>::min()))
        return std::numeric_limits<To>::min();
    return To(f);
}

i64 Wrap(Type t, i64 v) {
    switch (t) {
    case Type::Bool:
        return v & 1;
    case Type::I8:
        return i8(v);
    case Type::U16:
        return u16(v);
    case Type::I16:
        return i16(v);
    case Type::I32:
        return i32(v);
    default:
        return v;
    }
}

bool CompareInts(Cond c, i64 a, i64 b) {
    switch (c) {
    case Cond::Eq:
        return a == b;
    case Cond::Ne:
        return a != b;
    case Cond::Lt:
        return a < b;
    case Cond::Ge:
        return a >= b;
    case Cond::Gt:
        return a > b;
    case Cond::Le:
        return a <= b;
    case Cond::Below:
        return u64(a) < u64(b);
    case Cond::AboveEq:
        return u64(a) >= u64(b);
    case Cond::Above:
        return u64(a) > u64(b);
    case Cond::BelowEq:
        return u64(a) <= u64(b);
    }
    return false;
}

bool CompareFloats(u64 aux, f64 a, f64 b) {
    if (std::isnan(a) || std::isnan(b))
        return (aux & CompareUnordered) || CompareCond(aux) == Cond::Ne;
    switch (CompareCond(aux)) {
    case Cond::Eq:
        return a == b;
    case Cond::Ne:
        return a != b;
    case Cond::Lt:
        return a < b;
    case Cond::Ge:
        return a >= b;
    case Cond::Gt:
        return a > b;
    case Cond::Le:
        return a <= b;
    default:
        return false;
    }
}

class Canonicalizer {
public:
    explicit Canonicalizer(Graph& g) : m_g(g), m_u(g.GetUniverse()) {}

    CanonicalizeStats Run();

private:
    bool IsConst(ValueId v) const { return m_g.V(v).op == Op::Const; }
    i64 IntOf(ValueId v) const { return Wrap(m_g.V(v).type, i64(m_g.V(v).aux)); }
    f64 FloatOf(ValueId v) const {
        const Value& x = m_g.V(v);
        return x.type == Type::F32 ? f64(std::bit_cast<f32>(u32(x.aux))) : std::bit_cast<f64>(x.aux);
    }
    bool IsConstInt(ValueId v, i64 c) const { return IsConst(v) && IsInt(m_g.V(v).type) && IntOf(v) == c; }
    bool IsNull(ValueId v) const { return m_g.V(v).op == Op::ConstNull || m_g.StampOf(v).IsAlwaysNull(); }
    bool NonNull(ValueId v) const { return m_g.StampOf(v).IsNonNull(); }

    ValueId MakeInt(ValueId at, Type t, i64 v);
    ValueId MatchRotate(ValueId v, ValueId a, ValueId b);
    ValueId MakeFloat(ValueId at, Type t, f64 v);
    ValueId MakeBool(ValueId at, bool b) { return MakeInt(at, Type::Bool, b); }

    void Track(ValueId v, u8 queued) {
        if (m_queued.size() <= v)
            m_queued.resize(usize(v) + 1, 0);
        m_queued[v] = queued;
    }
    void Push(ValueId v) {
        if (m_queued.size() <= v)
            m_queued.resize(usize(v) + 1, 0);
        if (!m_queued[v]) {
            m_queued[v] = 1;
            m_work.push_back(v);
        }
    }
    void PushUsers(ValueId v) {
        m_g.ForEachUse(v, [&](ValueId user, u32) { Push(user); });
    }
    void Replace(ValueId v, ValueId with);
    void Visit(ValueId v);
    ValueId Simplify(ValueId v);
    ValueId FoldBinary(ValueId v);
    ValueId SimplifyBinary(ValueId v);
    ValueId SimplifyCompare(ValueId v);
    ValueId CompareBox(ValueId v, ValueId box, ValueId other, Cond c);
    bool BoxEscapes(ValueId box) const;
    ValueId SimplifyGuard(ValueId v);
    ValueId FoldConvert(ValueId v);
    bool SimplifyTerminator(ValueId v);
    void CollapseTryJump(BlockId b);
    bool SimplifyParams();
    void MeetArgStamps(BlockId b, u32 i);
    std::optional<bool> InstanceOfResult(ValueId obj, JClass* c) const;
    bool MergeBlocks();
    bool ThreadJumps();

    Graph& m_g;
    Universe& m_u;
    std::vector<ValueId> m_work;
    std::vector<u8> m_queued;
    CanonicalizeStats m_stats;
    bool m_cfgChanged = false;
};

ValueId Canonicalizer::MakeInt(ValueId at, Type t, i64 v) {
    ValueId c = m_g.InsertBefore(at, Op::Const, t, {}, u64(Wrap(t, v)));
    Track(c, 1);
    return c;
}

ValueId Canonicalizer::MakeFloat(ValueId at, Type t, f64 v) {
    u64 bits = t == Type::F32 ? u64(std::bit_cast<u32>(f32(v))) : std::bit_cast<u64>(v);
    ValueId c = m_g.InsertBefore(at, Op::Const, t, {}, bits);
    Track(c, 1);
    return c;
}

void Canonicalizer::Replace(ValueId v, ValueId with) {
    PushUsers(v);
    m_g.ReplaceAllUses(v, with);
    BlockId b = m_g.V(v).block;
    bool throwing = MayThrow(m_g.V(v).op);
    for (u32 i = 0; i < m_g.OperandCount(v); ++i)
        Push(m_g.Operand(v, i));
    m_g.Remove(v);
    if (throwing)
        CollapseTryJump(b);
}

void Canonicalizer::CollapseTryJump(BlockId b) {
    if (m_g.CollapseTryJump(b))
        m_cfgChanged = true;
}

ValueId Canonicalizer::FoldBinary(ValueId v) {
    const Value& x = m_g.V(v);
    ValueId a = m_g.Operand(v, 0), b = m_g.Operand(v, 1);
    if (!IsConst(a) || !IsConst(b))
        return NoIndex;
    Type t = x.type;
    if (IsInt(t)) {
        i64 l = IntOf(a), r = IntOf(b);
        u32 mask = t == Type::I64 ? 63 : 31;
        i64 out;
        switch (x.op) {
        case Op::Add:
            out = i64(u64(l) + u64(r));
            break;
        case Op::Sub:
            out = i64(u64(l) - u64(r));
            break;
        case Op::Mul:
            out = i64(u64(l) * u64(r));
            break;
        case Op::Div:
        case Op::Rem: {
            if (r == 0)
                return NoIndex;
            i64 min = t == Type::I64 ? std::numeric_limits<i64>::min() : std::numeric_limits<i32>::min();
            if (l == min && r == -1)
                out = x.op == Op::Div ? min : 0;
            else
                out = x.op == Op::Div ? l / r : l % r;
            break;
        }
        case Op::And:
            out = l & r;
            break;
        case Op::Or:
            out = l | r;
            break;
        case Op::Xor:
            out = l ^ r;
            break;
        case Op::Shl:
            out = i64(u64(l) << (r & mask));
            break;
        case Op::Shr:
            out = l >> (r & mask);
            break;
        case Op::UShr:
            out = t == Type::I64 ? i64(u64(l) >> (r & mask)) : i64(u32(l) >> (r & mask));
            break;
        default:
            return NoIndex;
        }
        ++m_stats.folded;
        return MakeInt(v, t, out);
    }
    if (IsFloat(t)) {
        f64 l = FloatOf(a), r = FloatOf(b), out;
        if (t == Type::F32) {
            f32 fl = f32(l), fr = f32(r);
            switch (x.op) {
            case Op::Add: out = fl + fr; break;
            case Op::Sub: out = fl - fr; break;
            case Op::Mul: out = fl * fr; break;
            case Op::Div: out = fl / fr; break;
            case Op::Rem: out = std::fmod(fl, fr); break;
            default: return NoIndex;
            }
        } else {
            switch (x.op) {
            case Op::Add: out = l + r; break;
            case Op::Sub: out = l - r; break;
            case Op::Mul: out = l * r; break;
            case Op::Div: out = l / r; break;
            case Op::Rem: out = std::fmod(l, r); break;
            default: return NoIndex;
            }
        }
        ++m_stats.folded;
        return MakeFloat(v, t, out);
    }
    return NoIndex;
}

// Note: creating values may reallocate the value array; never hold a Value& across MakeInt/MakeFloat.
// (x << n) | (x >>> (w - n)), also joined by + or ^ since the bits never overlap, is a rotate left by n.
ValueId Canonicalizer::MatchRotate(ValueId v, ValueId a, ValueId b) {
    Type t = m_g.V(v).type;
    if (t != Type::I32 && t != Type::I64)
        return NoIndex;
    if (m_g.V(a).op == Op::UShr)
        std::swap(a, b);
    if (m_g.V(a).op != Op::Shl || m_g.V(b).op != Op::UShr)
        return NoIndex;
    ValueId x = m_g.Operand(a, 0);
    if (m_g.Operand(b, 0) != x)
        return NoIndex;
    ValueId n = m_g.Operand(a, 1), m = m_g.Operand(b, 1);
    u32 width = t == Type::I32 ? 32 : 64;
    bool match = false;
    if (IsConst(n) && IsConst(m)) {
        u32 l = u32(IntOf(n)) & (width - 1), r = u32(IntOf(m)) & (width - 1);
        match = l != 0 && (l + r) == width;
    } else if (m_g.V(m).op == Op::Neg && m_g.Operand(m, 0) == n) {
        match = true;
    } else if (m_g.V(m).op == Op::Sub && m_g.Operand(m, 1) == n && IsConst(m_g.Operand(m, 0)) &&
               (u32(IntOf(m_g.Operand(m, 0))) & (width - 1)) == 0) {
        match = true;
    }
    if (!match)
        return NoIndex;
    ValueId ops[2] = {x, n};
    ValueId r = m_g.InsertBefore(v, Op::Intrinsic, t, ops, u64(t == Type::I32 ? Intrinsic::RotlI : Intrinsic::RotlL));
    Track(r, 1);
    return r;
}

ValueId Canonicalizer::SimplifyBinary(ValueId v) {
    Value& x = m_g.V(v);
    if (IsCommutative(x.op) && IsConst(m_g.Operand(v, 0)) && !IsConst(m_g.Operand(v, 1))) {
        ValueId a = m_g.Operand(v, 0), b = m_g.Operand(v, 1);
        m_g.SetOperand(v, 0, b);
        m_g.SetOperand(v, 1, a);
    }
    if (ValueId f = FoldBinary(v); f != NoIndex)
        return f;
    ValueId a = m_g.Operand(v, 0), b = m_g.Operand(v, 1);
    Type t = x.type;
    if (!IsInt(t))
        return NoIndex;
    auto simplified = [&](ValueId r) {
        ++m_stats.simplified;
        return r;
    };
    switch (x.op) {
    case Op::Add:
    case Op::Or:
    case Op::Xor:
        if (IsConstInt(b, 0))
            return simplified(a);
        if (x.op == Op::Or && a == b)
            return simplified(a);
        if (x.op == Op::Xor && a == b)
            return simplified(MakeInt(v, t, 0));
        if (x.op == Op::Or && IsConstInt(b, -1))
            return simplified(b);
        if (ValueId r = MatchRotate(v, a, b); r != NoIndex)
            return simplified(r);
        // (x op c1) op c2 -> x op (c1 op c2): shortens chains such as unrolled induction variables.
        if (IsConst(b) && m_g.V(a).op == x.op && m_g.V(a).type == t && IsConst(m_g.Operand(a, 1))) {
            i64 c1 = IntOf(m_g.Operand(a, 1)), c2 = IntOf(b);
            i64 c = x.op == Op::Add ? i64(u64(c1) + u64(c2)) : x.op == Op::Or ? (c1 | c2) : (c1 ^ c2);
            m_g.SetOperand(v, 0, m_g.Operand(a, 0));
            m_g.SetOperand(v, 1, MakeInt(v, t, c));
            ++m_stats.simplified;
            Push(v);
            return NoIndex;
        }
        break;
    case Op::Sub:
        if (IsConstInt(b, 0))
            return simplified(a);
        if (a == b)
            return simplified(MakeInt(v, t, 0));
        if (IsConst(b)) {
            ValueId neg = MakeInt(v, t, i64(0 - u64(IntOf(b))));
            m_g.V(v).op = Op::Add;
            m_g.SetOperand(v, 1, neg);
            Push(v);
            return NoIndex;
        }
        break;
    case Op::Mul:
        if (IsConstInt(b, 1))
            return simplified(a);
        if (IsConstInt(b, 0))
            return simplified(b);
        if (IsConstInt(b, -1)) {
            ValueId n = m_g.InsertBefore(v, Op::Neg, t, std::span<const ValueId>(&a, 1));
            Push(n);
            return simplified(n);
        }
        if (IsConst(b) && IntOf(b) > 0 && std::has_single_bit(u64(IntOf(b)))) {
            ValueId sh = MakeInt(v, Type::I32, std::countr_zero(u64(IntOf(b))));
            m_g.V(v).op = Op::Shl;
            m_g.SetOperand(v, 1, sh);
            ++m_stats.simplified;
            Push(v);
            return NoIndex;
        }
        break;
    case Op::Div:
        if (IsConstInt(b, 1))
            return simplified(a);
        break;
    case Op::Rem:
        if (IsConstInt(b, 1) || IsConstInt(b, -1))
            return simplified(MakeInt(v, t, 0));
        break;
    case Op::And:
        if (IsConstInt(b, -1) || a == b)
            return simplified(a);
        if (IsConstInt(b, 0))
            return simplified(b);
        break;
    case Op::Shl:
    case Op::Shr:
    case Op::UShr: {
        if (!IsConst(b))
            break;
        i64 mask = t == Type::I64 ? 63 : 31;
        i64 amount = IntOf(b) & mask;
        if (amount == 0)
            return simplified(a);
        if (amount != IntOf(b)) {
            m_g.SetOperand(v, 1, MakeInt(v, Type::I32, amount));
            Push(v);
        }
        break;
    }
    default:
        break;
    }
    return NoIndex;
}

// Whether anything but reads of its value, comparisons and type tests sees the box, so its identity matters.
bool Canonicalizer::BoxEscapes(ValueId box) const {
    std::vector<ValueId> work{box};
    bool escapes = false;
    while (!work.empty() && !escapes) {
        ValueId a = work.back();
        work.pop_back();
        m_g.ForEachUse(a, [&](ValueId user, u32) {
            switch (m_g.V(user).op) {
            case Op::NullCheck:
            case Op::Pi:
                work.push_back(user);
                break;
            case Op::GetField:
            case Op::Compare:
            case Op::ClassIs:
            case Op::InstanceOf:
                break;
            default:
                escapes = true;
            }
        });
    }
    return escapes;
}

// A box nothing else can see equals another reference only if it came from the cache: then the other one is that
// cache entry. The box itself need not exist.
ValueId Canonicalizer::CompareBox(ValueId v, ValueId box, ValueId other, Cond c) {
    while (m_g.V(box).op == Op::NullCheck || m_g.V(box).op == Op::Pi)
        box = m_g.Operand(box, 0);
    BoxMethod bm;
    if (m_g.V(box).op != Op::Box || !FindBox(m_u, m_g.V(box).Ptr<JMethod>(), bm) || BoxEscapes(box))
        return NoIndex;
    ValueId o = other;
    while (m_g.V(o).op == Op::NullCheck || m_g.V(o).op == Op::Pi)
        o = m_g.Operand(o, 0);
    if (o == box)
        return NoIndex;
    ValueId x = m_g.Operand(box, 0);
    Type t = m_g.V(x).type == Type::I64 ? Type::I64 : Type::I32;
    auto emit = [&](Op op, Type type, std::initializer_list<ValueId> ops, u64 aux = 0) {
        ValueId r = m_g.InsertBefore(v, op, type, std::span<const ValueId>(ops.begin(), ops.size()), aux);
        Track(r, 1);
        return r;
    };
    if (m_g.V(x).type != t)
        x = emit(Op::Extend, t, {x});
    ValueId low = emit(Op::Const, t, {}, u64(i64(bm.low)));
    ValueId high = bm.cacheHigh ? emit(Op::GetStatic, Type::I32, {}, u64(bm.cacheHigh)) : emit(Op::Const, t, {}, u64(i64(bm.high)));
    if (m_g.V(high).type != t)
        high = emit(Op::Extend, t, {high});
    ValueId inRange = emit(Op::Select, Type::Bool, {emit(Op::Compare, Type::Bool, {x, low}, u64(Cond::Ge)),
                                                      emit(Op::Compare, Type::Bool, {x, high}, u64(Cond::Le)),
                                                      emit(Op::Const, Type::Bool, {}, 0)});
    ValueId index = emit(Op::Sub, t, {x, low});
    if (t == Type::I64)
        index = emit(Op::Narrow, Type::I32, {index});
    index = emit(Op::Select, Type::I32, {inRange, index, emit(Op::Const, Type::I32, {}, 0)});
    ValueId array = emit(Op::GetStatic, Type::Ref, {}, u64(bm.cacheArray));
    ValueId entry = emit(Op::ArrayLoad, Type::Ref, {array, index});
    ValueId same = emit(Op::Compare, Type::Bool, {other, entry}, u64(c));
    ++m_stats.simplified;
    return emit(Op::Select, Type::Bool, {inRange, same, emit(Op::Const, Type::Bool, {}, c == Cond::Ne ? 1 : 0)});
}

ValueId Canonicalizer::SimplifyCompare(ValueId v) {
    Value& x = m_g.V(v);
    ValueId a = m_g.Operand(v, 0), b = m_g.Operand(v, 1);
    Type t = m_g.V(a).type;
    Cond c = CompareCond(x.aux);
    if (IsConst(a) && !IsConst(b) && t != Type::Ref) {
        m_g.SetOperand(v, 0, b);
        m_g.SetOperand(v, 1, a);
        x.aux = u64(Swap(c)) | (x.aux & CompareUnordered);
        std::swap(a, b);
        c = CompareCond(x.aux);
    }
    if (t == Type::Ref) {
        if (a == b)
            return ++m_stats.folded, MakeBool(v, c == Cond::Eq);
        if ((IsNull(a) && NonNull(b)) || (IsNull(b) && NonNull(a)))
            return ++m_stats.folded, MakeBool(v, c == Cond::Ne);
        if (IsNull(a) && IsNull(b))
            return ++m_stats.folded, MakeBool(v, c == Cond::Eq);
        if (ValueId r = CompareBox(v, a, b, c); r != NoIndex)
            return r;
        return CompareBox(v, b, a, c);
    }
    if (IsConst(a) && IsConst(b)) {
        ++m_stats.folded;
        return MakeBool(v, IsFloat(t) ? CompareFloats(x.aux, FloatOf(a), FloatOf(b)) : CompareInts(c, IntOf(a), IntOf(b)));
    }
    if (IsInt(t) && a == b)
        return ++m_stats.folded, MakeBool(v, c == Cond::Eq || c == Cond::Ge || c == Cond::Le || c == Cond::AboveEq ||
                                                 c == Cond::BelowEq);
    Op inner = m_g.V(a).op;
    if (t == Type::I32 && IsConstInt(b, 0) && (inner == Op::LCmp || inner == Op::FCmpL || inner == Op::FCmpG)) {
        ValueId l = m_g.Operand(a, 0), r = m_g.Operand(a, 1);
        u64 aux = u64(c);
        if (inner != Op::LCmp) {
            i64 nanResult = inner == Op::FCmpL ? -1 : 1;
            if (CompareInts(c, nanResult, 0) && c != Cond::Ne)
                aux |= CompareUnordered;
        }
        m_g.SetOperand(v, 0, l);
        m_g.SetOperand(v, 1, r);
        x.aux = aux;
        Push(a);
        Push(v);
        ++m_stats.simplified;
        return NoIndex;
    }
    if (t == Type::I32 && inner == Op::Extend && m_g.V(m_g.Operand(a, 0)).type == Type::Bool && IsConst(b) &&
        (c == Cond::Eq || c == Cond::Ne)) {
        i64 k = IntOf(b);
        ValueId flag = m_g.Operand(a, 0);
        if (k != 0 && k != 1)
            return ++m_stats.folded, MakeBool(v, c == Cond::Ne);
        if ((k == 1) == (c == Cond::Eq))
            return ++m_stats.simplified, flag;
    }
    // A select of two constants compared with a constant: the select's own condition, or its negation.
    if (IsInt(t) && inner == Op::Select && IsConst(b) && IsConst(m_g.Operand(a, 1)) && IsConst(m_g.Operand(a, 2))) {
        ValueId cond = m_g.Operand(a, 0);
        bool onTrue = CompareInts(c, IntOf(m_g.Operand(a, 1)), IntOf(b));
        bool onFalse = CompareInts(c, IntOf(m_g.Operand(a, 2)), IntOf(b));
        if (onTrue == onFalse)
            return ++m_stats.folded, MakeBool(v, onTrue);
        if (onTrue)
            return ++m_stats.simplified, cond;
        const Value& cv = m_g.V(cond);
        if (cv.op == Op::Compare && !IsFloat(m_g.V(m_g.Operand(cond, 0)).type)) {
            ValueId ops[] = {m_g.Operand(cond, 0), m_g.Operand(cond, 1)};
            ValueId n = m_g.InsertBefore(v, Op::Compare, Type::Bool, ops, u64(Negate(CompareCond(cv.aux))));
            Track(n, 1);
            return ++m_stats.simplified, n;
        }
    }
    return NoIndex;
}

std::optional<bool> Canonicalizer::InstanceOfResult(ValueId obj, JClass* c) const {
    if (IsNull(obj))
        return false;
    const Stamp& st = m_g.StampOf(obj);
    if (!st.klass)
        return std::nullopt;
    if (st.IsNonNull() && m_u.IsAssignable(st.klass, c))
        return true;
    if (st.IsExact()) {
        if (!m_u.IsAssignable(st.klass, c))
            return false;
        return st.IsNonNull() ? std::optional<bool>(true) : std::nullopt;
    }
    if (!c->IsInterface() && !st.klass->IsInterface() && !st.klass->IsArray() && !c->IsArray() &&
        !m_u.IsSubclassOf(st.klass, c) && !m_u.IsSubclassOf(c, st.klass))
        return false;
    return std::nullopt;
}

ValueId Canonicalizer::SimplifyGuard(ValueId v) {
    const Value& x = m_g.V(v);
    ValueId a = x.operandCount ? m_g.Operand(v, 0) : NoIndex;
    auto removed = [&](ValueId r) {
        ++m_stats.guardsRemoved;
        return r;
    };
    switch (x.op) {
    case Op::NullCheck:
        if (NonNull(a))
            return removed(a);
        for (ValueId p = x.prev; p != NoIndex; p = m_g.V(p).prev)
            if (m_g.V(p).op == Op::NullCheck && m_g.Operand(p, 0) == a)
                return removed(p);
        // Inlining or a loop parameter may have given the operand a sharper class than the check was built with.
        if (const Stamp& in = m_g.StampOf(a); in.klass) {
            Stamp& out = m_g.StampOf(v);
            bool sharper = !out.klass || (in.klass != out.klass && m_u.IsAssignable(in.klass, out.klass));
            bool exact = in.klass == out.klass && (in.flags & Stamp::Exact) && !(out.flags & Stamp::Exact);
            if (sharper || exact) {
                out.klass = in.klass;
                out.flags = u8((out.flags & ~Stamp::Exact) | (in.flags & Stamp::Exact));
                PushUsers(v);
            }
        }
        break;
    case Op::DivZeroCheck:
        if (IsConst(a) && IntOf(a) != 0)
            return removed(a);
        break;
    case Op::NegativeSizeCheck:
        if (IsConst(a) && IntOf(a) >= 0)
            return removed(a);
        break;
    case Op::CheckCast: {
        if (IsNull(a))
            return removed(a);
        const Stamp& st = m_g.StampOf(a);
        if (st.klass && m_u.IsAssignable(st.klass, x.Ptr<JClass>()))
            return removed(a);
        break;
    }
    case Op::ArrayStoreCheck: {
        // Safe when the array's actual component type is known (an exact array, or one whose component has no
        // subclasses) and the value is null or of that type.
        ValueId val = m_g.Operand(v, 1);
        const Stamp& arr = m_g.StampOf(a);
        if (IsNull(val) || (arr.klass && arr.klass->IsArray() && arr.klass->component &&
                            ((arr.flags & Stamp::Exact) || arr.klass->component->IsLeaf()) &&
                            m_g.StampOf(val).klass &&
                            m_u.IsAssignable(m_g.StampOf(val).klass, arr.klass->component))) {
            ++m_stats.guardsRemoved;
            BlockId b = x.block;
            m_g.Remove(v);
            CollapseTryJump(b);
            return NoIndex;
        }
        break;
    }
    case Op::BoundsCheck: {
        ValueId idx = m_g.Operand(v, 1);
        const Value& arr = m_g.V(a);
        if (IsConst(idx) && arr.op == Op::NewArray && IsConst(m_g.Operand(a, 0))) {
            i64 i = IntOf(idx), n = IntOf(m_g.Operand(a, 0));
            if (i >= 0 && i < n)
                return removed(idx);
        }
        break;
    }
    case Op::ClassInit:
        if (!m_u.NeedsInitialization(x.Ptr<JClass>()) || (m_u.initialized && m_u.initialized(x.Ptr<JClass>()))) {
            ++m_stats.guardsRemoved;
            BlockId b = x.block;
            m_g.Remove(v);
            CollapseTryJump(b);
            return NoIndex;
        }
        for (ValueId p = x.prev; p != NoIndex; p = m_g.V(p).prev)
            if (m_g.V(p).op == Op::ClassInit && m_g.V(p).aux == x.aux) {
                ++m_stats.guardsRemoved;
                BlockId b = x.block;
                m_g.Remove(v);
                CollapseTryJump(b);
                return NoIndex;
            }
        break;
    default:
        break;
    }
    return NoIndex;
}

ValueId Canonicalizer::FoldConvert(ValueId v) {
    const Value& x = m_g.V(v);
    ValueId a = m_g.Operand(v, 0);
    Type from = m_g.V(a).type, to = x.type;
    if (x.op == Op::Narrow) {
        const Value& in = m_g.V(a);
        if (in.op == Op::Extend && m_g.V(m_g.Operand(a, 0)).type == to)
            return ++m_stats.simplified, m_g.Operand(a, 0);
        if (in.op == Op::Narrow && BitWidth(m_g.V(m_g.Operand(a, 0)).type) >= BitWidth(in.type) &&
            BitWidth(in.type) >= BitWidth(to)) {
            m_g.SetOperand(v, 0, m_g.Operand(a, 0));
            Push(a);
            Push(v);
            return NoIndex;
        }
        if (IsConst(a))
            return ++m_stats.folded, MakeInt(v, to, IntOf(a));
        return NoIndex;
    }
    if (x.op == Op::Extend) {
        if (IsConst(a))
            return ++m_stats.folded, MakeInt(v, to, IntOf(a));
        return NoIndex;
    }
    if (!IsConst(a))
        return NoIndex;
    ++m_stats.folded;
    if (IsInt(from) && IsInt(to))
        return MakeInt(v, to, IntOf(a));
    if (IsInt(from))
        return MakeFloat(v, to, to == Type::F32 ? f64(f32(IntOf(a))) : f64(IntOf(a)));
    f64 f = FloatOf(a);
    if (to == Type::I32)
        return MakeInt(v, to, JavaFloatToInt<i32>(f));
    if (to == Type::I64)
        return MakeInt(v, to, JavaFloatToInt<i64>(f));
    return MakeFloat(v, to, to == Type::F32 ? f64(f32(f)) : f);
}

ValueId Canonicalizer::Simplify(ValueId v) {
    const Value& x = m_g.V(v);
    switch (x.op) {
    case Op::Add:
    case Op::Sub:
    case Op::Mul:
    case Op::Div:
    case Op::Rem:
    case Op::And:
    case Op::Or:
    case Op::Xor:
    case Op::Shl:
    case Op::Shr:
    case Op::UShr:
        return SimplifyBinary(v);
    case Op::Neg: {
        ValueId a = m_g.Operand(v, 0);
        if (m_g.V(a).op == Op::Neg && IsInt(x.type))
            return ++m_stats.simplified, m_g.Operand(a, 0);
        if (IsConst(a)) {
            ++m_stats.folded;
            return IsInt(x.type) ? MakeInt(v, x.type, i64(0 - u64(IntOf(a)))) : MakeFloat(v, x.type, -FloatOf(a));
        }
        return NoIndex;
    }
    case Op::LCmp:
    case Op::FCmpL:
    case Op::FCmpG: {
        ValueId a = m_g.Operand(v, 0), b = m_g.Operand(v, 1);
        if (!IsConst(a) || !IsConst(b))
            return NoIndex;
        ++m_stats.folded;
        if (x.op == Op::LCmp)
            return MakeInt(v, Type::I32, IntOf(a) < IntOf(b) ? -1 : IntOf(a) > IntOf(b));
        f64 l = FloatOf(a), r = FloatOf(b);
        if (std::isnan(l) || std::isnan(r))
            return MakeInt(v, Type::I32, x.op == Op::FCmpL ? -1 : 1);
        return MakeInt(v, Type::I32, l < r ? -1 : l > r);
    }
    case Op::Compare:
        return SimplifyCompare(v);
    case Op::Convert:
    case Op::Extend:
    case Op::Narrow:
        return FoldConvert(v);
    case Op::Select: {
        ValueId c = m_g.Operand(v, 0), a = m_g.Operand(v, 1), b = m_g.Operand(v, 2);
        if (a == b)
            return ++m_stats.simplified, a;
        if (IsConst(c))
            return ++m_stats.folded, (m_g.V(c).aux & 1) ? a : b;
        return NoIndex;
    }
    case Op::Intrinsic:
    case Op::IntrinsicGuard: {
        u64 args[4];
        u32 n = m_g.OperandCount(v);
        if (n > 4)
            return NoIndex;
        for (u32 i = 0; i < n; ++i) {
            ValueId o = m_g.Operand(v, i);
            if (!IsConst(o))
                return NoIndex;
            args[i] = m_g.V(o).aux;
        }
        auto r = FoldIntrinsic(Intrinsic(x.aux), std::span<const u64>(args, n));
        if (!r)
            return NoIndex;
        ++m_stats.folded;
        if (IsFloat(x.type)) {
            ValueId c = m_g.InsertBefore(v, Op::Const, x.type, {}, x.type == Type::F32 ? u64(u32(*r)) : *r);
            Track(c, 1);
            return c;
        }
        return MakeInt(v, x.type, i64(*r));
    }
    case Op::InstanceOf: {
        auto r = InstanceOfResult(m_g.Operand(v, 0), x.Ptr<JClass>());
        if (!r)
            return NoIndex;
        ++m_stats.folded;
        return MakeBool(v, *r);
    }
    case Op::ClassIs: {
        const Stamp& s = m_g.StampOf(m_g.Operand(v, 0));
        if (m_g.V(m_g.Operand(v, 0)).op == Op::ConstNull)
            return ++m_stats.folded, MakeBool(v, false);
        if (s.klass && s.IsExact() && s.IsNonNull())
            return ++m_stats.folded, MakeBool(v, s.klass == x.Ptr<JClass>());
        if (s.klass && s.IsExact() && s.klass != x.Ptr<JClass>())
            return ++m_stats.folded, MakeBool(v, false);
        if (s.klass && s.IsExact()) {
            // The class is known, so only null fails the test.
            ValueId null = m_g.InsertBefore(v, Op::ConstNull, Type::Ref);
            Track(null, 1);
            ValueId ops[] = {m_g.Operand(v, 0), null};
            ValueId c = m_g.InsertBefore(v, Op::Compare, Type::Bool, ops, u64(Cond::Ne));
            Track(c, 1);
            return ++m_stats.folded, c;
        }
        return NoIndex;
    }
    case Op::GetStatic: {
        const JField* f = x.Ptr<JField>();
        if (!f->IsFinal() || f->IsVolatile() || x.type == Type::Ref)
            return NoIndex;
        Universe& u = m_g.GetUniverse();
        // Rift never enables assertions, so every class reads its own flag as true.
        if (x.type == Type::Bool && (f->access & AccSynthetic) && u.Symbols().Str(f->name) == "$assertionsDisabled")
            return ++m_stats.folded, MakeBool(v, true);
        if (!u.constantStatic)
            return NoIndex;
        auto bits = u.constantStatic(f);
        if (!bits)
            return NoIndex;
        ++m_stats.folded;
        if (IsFloat(x.type)) {
            ValueId c = m_g.InsertBefore(v, Op::Const, x.type, {}, *bits);
            Track(c, 1);
            return c;
        }
        return MakeInt(v, x.type, i64(*bits));
    }
    case Op::GetField: {
        ValueId o = m_g.Operand(v, 0);
        while (m_g.V(o).op == Op::NullCheck || m_g.V(o).op == Op::Pi)
            o = m_g.Operand(o, 0);
        BoxMethod box;
        if (m_g.V(o).op != Op::Box || !FindBox(m_u, m_g.V(o).Ptr<JMethod>(), box) || x.Ptr<JField>() != box.value)
            return NoIndex;
        ValueId value = m_g.Operand(o, 0);
        if (m_g.V(value).type != x.type) {
            value = m_g.InsertBefore(v, Op::Narrow, x.type, std::span<const ValueId>(&value, 1));
            Track(value, 1);
        }
        return ++m_stats.simplified, value;
    }
    case Op::ArrayLoad: {
        // An element has the array's component class, which may have sharpened since the load was built: a loop's
        // parameters only learn their classes here.
        if (x.type != Type::Ref)
            return NoIndex;
        const Stamp& as = m_g.StampOf(m_g.Operand(v, 0));
        JClass* component = as.klass && as.klass->IsArray() ? as.klass->component : nullptr;
        Stamp& s = m_g.StampOf(v);
        if (component && component != s.klass && (!s.klass || m_u.IsAssignable(component, s.klass))) {
            s.klass = component;
            PushUsers(v);
        }
        return NoIndex;
    }
    case Op::ArrayLength: {
        ValueId arr = m_g.Operand(v, 0);
        while (m_g.V(arr).op == Op::NullCheck)
            arr = m_g.Operand(arr, 0);
        if (m_g.V(arr).op == Op::NewArray)
            return ++m_stats.simplified, m_g.Operand(arr, 0);
        return NoIndex;
    }
    default:
        if (IsGuard(x.op) || x.op == Op::ClassInit)
            return SimplifyGuard(v);
        return NoIndex;
    }
}

bool Canonicalizer::SimplifyTerminator(ValueId v) {
    const Value& x = m_g.V(v);
    BlockId b = x.block;
    if (x.op == Op::Branch) {
        ValueId c = m_g.Operand(v, 0);
        const Value& cv = m_g.V(c);
        if (cv.op == Op::Compare && (CompareCond(cv.aux) == Cond::Eq || CompareCond(cv.aux) == Cond::Ne)) {
            ValueId a = m_g.Operand(c, 0), k = m_g.Operand(c, 1);
            if (m_g.V(a).op == Op::Extend && m_g.V(m_g.Operand(a, 0)).type == Type::Bool && IsConst(k) &&
                (IntOf(k) == 0 || IntOf(k) == 1)) {
                bool negated = (IntOf(k) == 1) != (CompareCond(cv.aux) == Cond::Eq);
                ValueId flag = m_g.Operand(a, 0);
                if (negated)
                    m_g.SwapBranchTargets(b);
                ValueId t = m_g.Terminator(b);
                m_g.SetOperand(t, 0, flag);
                Push(c);
                Push(t);
                ++m_stats.simplified;
                return false;
            }
        }
        if (IsConst(c)) {
            m_g.FoldToJump(b, IntOf(c) ? 0 : 1);
            ++m_stats.branchesFolded;
            return true;
        }
        const auto& succs = m_g.B(b).succs;
        if (succs[0].target == succs[1].target && succs[0].argCount == 0 && succs[1].argCount == 0) {
            m_g.FoldToJump(b, 0);
            ++m_stats.branchesFolded;
            return true;
        }
    } else if (x.op == Op::Switch) {
        ValueId key = m_g.Operand(v, 0);
        if (IsConst(key)) {
            const SwitchTable* table = x.Ptr<SwitchTable>();
            i64 k = IntOf(key);
            u32 succ = 0;
            for (u32 i = 0; i < table->count; ++i)
                if (table->keys[i] == k)
                    succ = i + 1;
            m_g.FoldToJump(b, succ);
            ++m_stats.branchesFolded;
            return true;
        }
    }
    return false;
}

// A reference parameter whose arguments all have one class has it too, and is non-null or exact when they all are.
void Canonicalizer::MeetArgStamps(BlockId b, u32 i) {
    Block& blk = m_g.B(b);
    ValueId param = blk.params[i];
    if (m_g.V(param).type != Type::Ref)
        return;
    JClass* klass = nullptr;
    u8 flags = Stamp::NonNull | Stamp::Exact;
    for (const PredEdge& p : blk.preds) {
        const Edge& e = m_g.B(p.block).succs[p.succIndex];
        ValueId arg = m_g.Operand(m_g.Terminator(p.block), e.argBegin + i);
        if (arg == param)
            continue;
        const Stamp& s = m_g.StampOf(arg);
        if (s.IsAlwaysNull()) {
            flags &= ~Stamp::NonNull;
            continue;
        }
        if (!s.klass || (klass && s.klass != klass))
            return;
        klass = s.klass;
        flags &= (s.flags & Stamp::NonNull) | (s.IsExact() ? Stamp::Exact : 0);
    }
    Stamp& ps = m_g.StampOf(param);
    if (!klass || (ps.klass && ps.klass != klass) || (ps.klass == klass && (ps.flags | flags) == ps.flags))
        return;
    ps.klass = klass;
    ps.flags |= flags;
    PushUsers(param);
}

bool Canonicalizer::SimplifyParams() {
    bool changed = false;
    std::vector<ValueId> scratch;
    for (BlockId b = 1; b < m_g.BlockCount(); ++b) {
        Block& blk = m_g.B(b);
        if (blk.dead || blk.preds.empty())
            continue;
        for (u32 i = 0; i < blk.params.size();) {
            ValueId param = blk.params[i];
            ValueId same = NoIndex;
            bool unique = true;
            for (const PredEdge& p : blk.preds) {
                const Edge& e = m_g.B(p.block).succs[p.succIndex];
                ValueId arg = m_g.Operand(m_g.Terminator(p.block), e.argBegin + i);
                if (arg == param || arg == same)
                    continue;
                if (same != NoIndex) {
                    unique = false;
                    break;
                }
                same = arg;
            }
            if (!unique || same == NoIndex) {
                if (!unique)
                    MeetArgStamps(b, i);
                ++i;
                continue;
            }
            PushUsers(param);
            m_g.ReplaceAllUses(param, same);
            m_g.RemoveParam(b, i);
            ++m_stats.paramsRemoved;
            changed = true;
        }
    }
    return changed;
}

// A block that only decides a branch from its parameters, entered by a jump with constant arguments, is skipped:
// the jump goes straight to the successor the constants pick.
bool Canonicalizer::ThreadJumps() {
    bool changed = false;
    std::vector<ValueId> scratch;
    // A block that only decides a branch: a few narrowings and compares of its parameters, used only there.
    auto decides = [&](BlockId c) {
        const Block& cb = m_g.B(c);
        ValueId term = m_g.Terminator(c);
        if (cb.dead || c == m_g.Entry() || cb.exceptional || term == NoIndex || m_g.V(term).op != Op::Branch)
            return false;
        bool ok = true;
        u32 n = 0;
        for (ValueId v = cb.first; v != term && ok; v = m_g.V(v).next) {
            Op op = m_g.V(v).op;
            ok = (op == Op::Narrow || op == Op::Compare) && ++n <= 4;
            m_g.ForEachUse(v, [&](ValueId user, u32) { ok &= m_g.V(user).block == c; });
        }
        for (ValueId p : cb.params)
            m_g.ForEachUse(p, [&](ValueId user, u32) { ok &= m_g.V(user).block == c; });
        for (u32 s = 0; s < 2 && ok; ++s) {
            ok = cb.succs[s].target != c;
            auto argSpan = m_g.EdgeArgs(c, s, scratch);
            for (ValueId a : argSpan)
                ok &= m_g.V(a).block != c || m_g.V(a).op == Op::Param;
        }
        return ok;
    };
    // Tail duplication: a jump into a deciding block with several predecessors takes a copy of the decision, so
    // constants flowing along the jump can then pick the branch. Never a loop header's decision: copied into the
    // entry or a latch, it lets the loop be entered past the header, and the loop stops being reducible.
    std::vector<BlockId> rpo = m_g.ReversePostOrder();
    std::vector<u32> rpoIndex(m_g.BlockCount(), NoIndex);
    for (u32 i = 0; i < rpo.size(); ++i)
        rpoIndex[rpo[i]] = i;
    for (BlockId b : rpo) {
        if (m_g.B(b).dead)
            continue;
        ValueId jt = m_g.Terminator(b);
        if (jt == NoIndex || m_g.V(jt).op != Op::Jump)
            continue;
        BlockId c = m_g.B(b).succs[0].target;
        if (c == b || m_g.B(c).preds.size() < 2 || !decides(c))
            continue;
        bool header = false;
        for (const PredEdge& p : m_g.B(c).preds)
            header |= rpoIndex[p.block] == NoIndex || rpoIndex[c] <= rpoIndex[p.block];
        if (header)
            continue;
        auto argSpan = m_g.EdgeArgs(b, 0, scratch);
        std::vector<ValueId> args(argSpan.begin(), argSpan.end());
        std::unordered_map<ValueId, ValueId> map;
        const Block& cb = m_g.B(c);
        for (usize i = 0; i < cb.params.size(); ++i)
            map[cb.params[i]] = args[i];
        auto mapped = [&](ValueId v) {
            auto it = map.find(v);
            return it == map.end() ? v : it->second;
        };
        u32 bci = m_g.V(jt).bci;
        ValueId cterm = m_g.Terminator(c);
        std::vector<std::pair<ValueId, std::vector<ValueId>>> body;
        for (ValueId v = cb.first; v != cterm; v = m_g.V(v).next) {
            std::vector<ValueId> ops;
            for (u32 i = 0; i < m_g.OperandCount(v); ++i)
                ops.push_back(m_g.Operand(v, i));
            body.push_back({v, ops});
        }
        std::vector<ValueId> edgeArgs[2];
        BlockId targets[2];
        for (u32 s = 0; s < 2; ++s) {
            targets[s] = m_g.B(c).succs[s].target;
            auto e = m_g.EdgeArgs(c, s, scratch);
            edgeArgs[s].assign(e.begin(), e.end());
        }
        ValueId cond = m_g.Operand(cterm, 0);
        m_g.Remove(jt);
        for (auto& [v, ops] : body) {
            for (ValueId& o : ops)
                o = mapped(o);
            const Value x = m_g.V(v);
            ValueId nv = m_g.Append(b, x.op, x.type, ops, x.aux);
            m_g.V(nv).bci = bci;
            m_g.StampOf(nv) = m_g.StampOf(v);
            map[v] = nv;
        }
        for (auto& e : edgeArgs)
            for (ValueId& a : e)
                a = mapped(a);
        ValueId nc = mapped(cond);
        ValueId br = m_g.Terminate(b, Op::Branch, std::span<const ValueId>(&nc, 1),
                                   {{targets[0], edgeArgs[0]}, {targets[1], edgeArgs[1]}});
        m_g.V(br).bci = bci;
        ++m_stats.simplified;
        changed = true;
    }
    for (BlockId b : m_g.ReversePostOrder()) {
        const Block& blk = m_g.B(b);
        if (blk.dead || b == m_g.Entry() || blk.exceptional || blk.preds.size() < 2)
            continue;
        ValueId term = m_g.Terminator(b);
        if (term == NoIndex || m_g.V(term).op != Op::Branch)
            continue;
        ValueId cond = m_g.Operand(term, 0);
        // The body: narrowings and compares of the parameters, used only here.
        bool local = true;
        for (ValueId v = blk.first; v != term && local; v = m_g.V(v).next) {
            Op op = m_g.V(v).op;
            local = op == Op::Narrow || op == Op::Compare;
            m_g.ForEachUse(v, [&](ValueId user, u32) { local &= m_g.V(user).block == b; });
        }
        for (ValueId p : blk.params)
            m_g.ForEachUse(p, [&](ValueId user, u32) { local &= m_g.V(user).block == b; });
        for (u32 s = 0; s < 2; ++s)
            if (blk.succs[s].target == b)
                local = false;
        if (!local)
            continue;
        auto paramIndex = [&](ValueId v) -> i32 {
            if (m_g.V(v).op != Op::Param || m_g.V(v).block != b)
                return -1;
            return i32(std::find(blk.params.begin(), blk.params.end(), v) - blk.params.begin());
        };
        std::vector<PredEdge> preds = blk.preds;
        for (const PredEdge& pe : preds) {
            ValueId pt = m_g.Terminator(pe.block);
            if (pt == NoIndex || m_g.V(pt).op != Op::Jump || pe.block == b)
                continue;
            auto argSpan = m_g.EdgeArgs(pe.block, 0, scratch);
            std::vector<ValueId> args(argSpan.begin(), argSpan.end());
            // The value of v when entered from this predecessor, if its arguments decide it.
            std::function<bool(ValueId, i64&)> eval = [&](ValueId v, i64& out) {
                if (i32 i = paramIndex(v); i >= 0)
                    v = args[usize(i)];
                const Value& x = m_g.V(v);
                if (x.block != b) {
                    if (x.op != Op::Const || !(IsInt(x.type) || x.type == Type::Bool))
                        return false;
                    out = IntOf(v);
                    return true;
                }
                i64 a, c;
                if (x.op == Op::Narrow && eval(m_g.Operand(v, 0), a)) {
                    out = x.type == Type::Bool ? (a & 1) : Wrap(x.type, a);
                    return true;
                }
                if (x.op == Op::Compare && IsInt(m_g.V(m_g.Operand(v, 0)).type) && eval(m_g.Operand(v, 0), a) &&
                    eval(m_g.Operand(v, 1), c)) {
                    out = CompareInts(CompareCond(x.aux), a, c);
                    return true;
                }
                return false;
            };
            i64 taken;
            if (!eval(cond, taken))
                continue;
            u32 succ = taken ? 0 : 1;
            BlockId to = m_g.B(b).succs[succ].target;
            auto outSpan = m_g.EdgeArgs(b, succ, scratch);
            std::vector<ValueId> out;
            bool ok = true;
            for (ValueId a : outSpan) {
                if (i32 i = paramIndex(a); i >= 0)
                    out.push_back(args[usize(i)]);
                else if (m_g.V(a).block == b)
                    ok = false;
                else
                    out.push_back(a);
            }
            if (!ok)
                continue;
            u32 bci = m_g.V(pt).bci;
            m_g.Remove(pt);
            ValueId j = m_g.Terminate(pe.block, Op::Jump, {}, {{to, out}});
            m_g.V(j).bci = bci;
            for (ValueId p : m_g.B(to).params)
                PushUsers(p);
            ++m_stats.simplified;
            changed = true;
        }
    }
    if (changed)
        m_g.RemoveUnreachableBlocks();
    return changed;
}

bool Canonicalizer::MergeBlocks() {
    bool changed = false;
    for (BlockId b : m_g.ReversePostOrder()) {
        if (m_g.B(b).dead)
            continue;
        while (true) {
            ValueId t = m_g.Terminator(b);
            if (t == NoIndex || m_g.V(t).op != Op::Jump)
                break;
            BlockId to = m_g.B(b).succs[0].target;
            for (ValueId p : m_g.B(to).params)
                PushUsers(p);
            if (!m_g.MergeIntoPredecessor(b, to))
                break;
            ++m_stats.blocksMerged;
            changed = true;
        }
    }
    return changed;
}

void Canonicalizer::Visit(ValueId v) {
    const Value& x = m_g.V(v);
    if (x.op == Op::Nop || x.block == NoIndex || x.op == Op::Param)
        return;
    if (IsTerminator(x.op)) {
        if (SimplifyTerminator(v))
            m_cfgChanged = true;
        return;
    }
    bool removable = (IsPure(x.op) && !MayThrow(x.op)) || x.op == Op::GetField || x.op == Op::GetStatic ||
                     x.op == Op::ArrayLoad || x.op == Op::ArrayLength || x.op == Op::Pi || x.op == Op::Box;
    if (removable && !m_g.HasUses(v)) {
        for (u32 i = 0; i < x.operandCount; ++i)
            Push(m_g.Operand(v, i));
        m_g.Remove(v);
        ++m_stats.deadRemoved;
        return;
    }
    ValueId r = Simplify(v);
    if (r != NoIndex && r != v) {
        Push(r);
        Replace(v, r);
    }
}

CanonicalizeStats Canonicalizer::Run() {
    for (int round = 0; round < 8; ++round) {
        m_queued.assign(m_g.ValueCount(), 0);
        for (BlockId b : m_g.ReversePostOrder())
            m_g.ForEachValue(b, [&](ValueId v) { Push(v); });
        m_cfgChanged = false;
        while (!m_work.empty()) {
            ValueId v = m_work.back();
            m_work.pop_back();
            Track(v, 0);
            Visit(v);
        }
        if (m_cfgChanged)
            m_g.RemoveUnreachableBlocks();
        bool params = SimplifyParams();
        bool threaded = ThreadJumps();
        bool merged = MergeBlocks();
        if (!m_cfgChanged && !params && !merged && !threaded)
            break;
    }
    return m_stats;
}

} // namespace

CanonicalizeStats Canonicalize(Graph& g) { return Canonicalizer(g).Run(); }

} // namespace Rift::Opt
