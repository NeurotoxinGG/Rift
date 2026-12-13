#include "Rift/Opt/Vectorize.h"

#include "Rift/Analysis/Dominators.h"
#include "Rift/Support/Vector.h"

#include <algorithm>
#include <climits>
#include <optional>
#include <unordered_map>

namespace Rift::Opt {

using namespace HIR;

namespace {

constexpr u32 Lanes = 8;

struct Reduction {
    u32 param;  // index among the header's parameters
    Op op;      // Add, And, Or or Xor
    ValueId next;
    ValueId x;  // the value combined in each iteration
};

struct Candidate {
    BlockId header, body;
    u32 bodySucc;
    u32 iv;     // index of the induction variable among the header's parameters
    ValueId limit;
    PredEdge pre;
    std::vector<Reduction> reductions;
    std::vector<ValueId> nullChecked;   // arrays the body null-checks
    std::vector<ValueId> boundsChecked; // arrays the body checks the induction variable against
};

// A vectorized value: eight int lanes in lo, or eight long lanes split over lo (lanes 0-3) and hi (lanes 4-7).
struct VVal {
    ValueId lo = NoIndex, hi = NoIndex;
};

class Vectorizer {
public:
    explicit Vectorizer(Graph& g) : G(g) {}

    VectorizeStats Run() {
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

    static bool IntLane(Type t) { return t == Type::I32 || t == Type::I64; }

    ValueId StripNull(ValueId v) const {
        while (G.V(v).op == Op::NullCheck || G.V(v).op == Op::Pi)
            v = G.Operand(v, 0);
        return v;
    }

    std::optional<Candidate> Match(const Analysis::Loop& loop) const {
        if (loop.blocks.size() != 2 || loop.latches.size() != 1)
            return std::nullopt;
        BlockId h = loop.header, l = loop.latches[0];
        const Block& hb = G.B(h);
        if (l == h || G.B(l).preds.size() != 1 || !G.B(l).params.empty() || hb.exceptional || hb.preds.size() != 2)
            return std::nullopt;
        ValueId term = G.Terminator(h), lterm = G.Terminator(l);
        if (term == NoIndex || G.V(term).op != Op::Branch || lterm == NoIndex || G.V(lterm).op != Op::Jump)
            return std::nullopt;
        u32 bodySucc = hb.succs[0].target == l ? 0 : hb.succs[1].target == l ? 1 : 2;
        if (bodySucc == 2 || hb.succs[bodySucc].argCount != 0 || hb.succs[0].target == hb.succs[1].target)
            return std::nullopt;
        ValueId cond = G.Operand(term, 0);
        if (G.V(cond).op != Op::Compare || G.V(cond).block != h || hb.first != cond || G.V(cond).next != term ||
            G.UseCount(cond) != 1)
            return std::nullopt;
        Cond k = CompareCond(G.V(cond).aux);
        if (bodySucc == 1)
            k = Negate(k);
        ValueId a = G.Operand(cond, 0), b = G.Operand(cond, 1);
        ValueId iv, limit;
        if (k == Cond::Lt)
            iv = a, limit = b;
        else if (k == Cond::Gt)
            iv = b, limit = a;
        else
            return std::nullopt;
        auto inLoop = [&](ValueId v) { return G.V(v).block == h || G.V(v).block == l; };
        if (G.V(iv).op != Op::Param || G.V(iv).block != h || G.V(iv).type != Type::I32 || inLoop(limit) ||
            G.V(limit).type != Type::I32)
            return std::nullopt;
        PredEdge pre = hb.preds[0].block == l ? hb.preds[1] : hb.preds[0];
        if (pre.block == l)
            return std::nullopt;

        Candidate c{h, l, bodySucc, 0, limit, pre, {}};
        std::vector<ValueId> latch = Args(l, 0);
        std::vector<u8> invariantParam(hb.params.size(), 0);
        for (u32 i = 0; i < hb.params.size(); ++i) {
            ValueId p = hb.params[i], next = latch[i];
            if (p == iv) {
                c.iv = i;
                const Value& n = G.V(next);
                if (n.op != Op::Add || n.block != l)
                    return std::nullopt;
                ValueId o = G.Operand(next, 0) == iv ? G.Operand(next, 1) : G.Operand(next, 1) == iv ? G.Operand(next, 0) : NoIndex;
                if (o == NoIndex || G.V(o).op != Op::Const || i32(u32(G.V(o).aux)) != 1)
                    return std::nullopt;
                continue;
            }
            if (next == p) {
                invariantParam[i] = 1;
                continue;
            }
            const Value& n = G.V(next);
            if (n.block != l || !IntLane(n.type) || (n.op != Op::Add && n.op != Op::And && n.op != Op::Or && n.op != Op::Xor) ||
                G.UseCount(next) != 1)
                return std::nullopt;
            ValueId x = G.Operand(next, 0) == p ? G.Operand(next, 1) : G.Operand(next, 1) == p ? G.Operand(next, 0) : NoIndex;
            if (x == NoIndex || x == p)
                return std::nullopt;
            // The accumulator feeds nothing in the loop but its own update.
            bool ok = true;
            G.ForEachUse(p, [&](ValueId user, u32) { ok &= user == next || user == term || !inLoop(user); });
            if (!ok)
                return std::nullopt;
            c.reductions.push_back({i, n.op, next, x});
        }
        auto isReductionNext = [&](ValueId v) {
            return std::any_of(c.reductions.begin(), c.reductions.end(), [&](const Reduction& r) { return r.next == v; });
        };
        // Operands must be the induction variable, values from outside the loop, or vectorizable body values.
        auto operandOk = [&](ValueId o) {
            if (o == iv || !inLoop(o))
                return true;
            if (G.V(o).block == h) {
                u32 idx = u32(std::find(hb.params.begin(), hb.params.end(), o) - hb.params.begin());
                return idx < hb.params.size() && invariantParam[idx];
            }
            return true;
        };
        u32 work = 0;
        // An array operand: a value from outside the loop, perhaps null-checked in the body.
        auto arrayOk = [&](ValueId a) { return !inLoop(StripNull(a)); };
        // An index: the induction variable, perhaps through a bounds check.
        auto indexOk = [&](ValueId i) { return i == iv || (G.V(i).op == Op::BoundsCheck && G.Operand(i, 1) == iv); };
        auto addUnique = [](std::vector<ValueId>& vs, ValueId v) {
            if (std::find(vs.begin(), vs.end(), v) == vs.end())
                vs.push_back(v);
        };
        for (ValueId v = G.B(l).first; v != lterm; v = G.V(v).next) {
            const Value& x = G.V(v);
            if (isReductionNext(v))
                continue;
            if (x.op == Op::NullCheck) {
                if (inLoop(G.Operand(v, 0)))
                    return std::nullopt;
                addUnique(c.nullChecked, G.Operand(v, 0));
                bool ok = true;
                G.ForEachUse(v, [&](ValueId user, u32 index) {
                    const Op o = G.V(user).op;
                    ok &= G.V(user).block == l && index == 0 &&
                          (o == Op::BoundsCheck || o == Op::ArrayLoad || o == Op::ArrayStore || o == Op::NullCheck);
                });
                if (!ok)
                    return std::nullopt;
                continue;
            }
            if (x.op == Op::BoundsCheck) {
                if (!arrayOk(G.Operand(v, 0)) || G.Operand(v, 1) != iv)
                    return std::nullopt;
                addUnique(c.boundsChecked, StripNull(G.Operand(v, 0)));
                bool ok = true;
                G.ForEachUse(v, [&](ValueId user, u32) { ok &= G.V(user).block == l; });
                if (!ok)
                    return std::nullopt;
                continue;
            }
            for (u32 i = 0; i < G.OperandCount(v); ++i) {
                ValueId o = G.Operand(v, i);
                bool arrayOperand = (x.op == Op::ArrayLoad || x.op == Op::ArrayStore) && i == 0;
                if (arrayOperand ? !arrayOk(o) : !(operandOk(o) || (G.V(o).op == Op::BoundsCheck && G.Operand(o, 1) == iv)))
                    return std::nullopt;
            }
            bool ok = false;
            switch (x.op) {
            case Op::Const:
                ok = true;
                break;
            case Op::ArrayLoad:
                ok = IntLane(x.type) && indexOk(G.Operand(v, 1));
                ++work;
                break;
            case Op::ArrayStore:
                ok = IntLane(Type(x.aux)) && indexOk(G.Operand(v, 1));
                ++work;
                break;
            case Op::Add:
            case Op::Sub:
            case Op::And:
            case Op::Or:
            case Op::Xor:
                ok = IntLane(x.type);
                break;
            case Op::Mul:
                ok = x.type == Type::I32;
                break;
            case Op::Shl:
            case Op::Shr:
            case Op::UShr:
                ok = G.V(G.Operand(v, 1)).op == Op::Const && (x.type == Type::I32 || (x.type == Type::I64 && x.op != Op::Shr));
                break;
            case Op::Convert:
                ok = x.type == Type::I64 && G.V(G.Operand(v, 0)).type == Type::I32;
                break;
            default:
                break;
            }
            if (!ok)
                return std::nullopt;
            // Body values feed only the body and the latch.
            G.ForEachUse(v, [&](ValueId user, u32) { ok &= G.V(user).block == l; });
            if (!ok)
                return std::nullopt;
        }
        if (!work && c.reductions.empty())
            return std::nullopt;
        // Sums of an affine function of the induction variable unroll and collapse into a few scalar operations,
        // which beats eight lanes.
        if (!work) {
            bool affine = true;
            for (ValueId v = G.B(l).first; v != lterm && affine; v = G.V(v).next) {
                const Value& x = G.V(v);
                auto invariant = [&](u32 i) { return !inLoop(G.Operand(v, i)) || G.V(G.Operand(v, i)).op == Op::Const; };
                switch (x.op) {
                case Op::Const:
                case Op::Add:
                case Op::Sub:
                case Op::Convert:
                    break;
                case Op::Shl:
                    affine = invariant(1);
                    break;
                case Op::Mul:
                    affine = invariant(0) || invariant(1);
                    break;
                default:
                    affine = false;
                    break;
                }
            }
            for (const Reduction& r : c.reductions)
                affine &= r.op == Op::Add;
            if (affine)
                return std::nullopt;
        }
        return c;
    }

    ValueId Vec(BlockId b, VecOp op, std::initializer_list<ValueId> ops, u8 count = 0, Type t = Type::V256) {
        return G.Append(b, Op::Vector, t, std::span<const ValueId>(ops.begin(), ops.size()), EncodeVec(op, count));
    }

    void Transform(const Candidate& c) {
        BlockId h = c.header, l = c.body;
        const std::vector<ValueId> params = G.B(h).params;
        ValueId ivParam = params[c.iv];
        BlockId s = G.SplitEdge(c.pre.block, c.pre.succIndex);
        std::vector<ValueId> entry = Args(s, 0);
        ValueId sterm = G.Terminator(s);
        u32 bci = G.V(sterm).bci;
        G.Remove(sterm);
        auto k32 = [&](i64 v) { return G.Append(s, Op::Const, Type::I32, {}, u64(u32(i32(v)))); };
        auto k64 = [&](i64 v) { return G.Append(s, Op::Const, Type::I64, {}, u64(v)); };

        // The vector loop runs while iv + 7 < limit; a limit too close to INT_MIN for the subtraction skips it.
        ValueId small = G.Append(s, Op::Compare, Type::Bool, {c.limit, k32(INT32_MIN + Lanes - 1)}, u64(Cond::Lt));
        ValueId sub = G.Append(s, Op::Sub, Type::I32, {c.limit, k32(Lanes - 1)});
        ValueId vlimit = G.Append(s, Op::Select, Type::I32, {small, k32(INT32_MIN), sub});
        // Checks the body makes move ahead of the vector loop: with a null array it is skipped, and it stops while
        // every index it touches is in bounds, so the original loop runs any iteration that throws, as before.
        BlockId pre = s;
        if (!c.nullChecked.empty()) {
            ValueId anyNull = NoIndex;
            for (ValueId a : c.nullChecked) {
                ValueId isNull = G.Append(s, Op::Compare, Type::Bool, {a, G.Append(s, Op::ConstNull, Type::Ref)}, u64(Cond::Eq));
                anyNull = anyNull == NoIndex ? isNull : G.Append(s, Op::Select, Type::Bool, {isNull, isNull, anyNull});
            }
            BlockId s2 = G.NewBlock();
            G.B(s2).bci = G.B(h).bci;
            EdgeSpec e[2] = {{h, entry}, {s2, {}}};
            G.V(G.Terminate(s, Op::Branch, std::span<const ValueId>(&anyNull, 1), std::span<const EdgeSpec>(e, 2))).bci = bci;
            s = s2;
        }
        (void)pre;
        if (!c.boundsChecked.empty()) {
            for (ValueId a : c.boundsChecked) {
                ValueId len = G.Append(s, Op::ArrayLength, Type::I32, {a});
                ValueId bound = G.Append(s, Op::Sub, Type::I32, {len, k32(Lanes - 1)});
                ValueId lower = G.Append(s, Op::Compare, Type::Bool, {bound, vlimit}, u64(Cond::Lt));
                vlimit = G.Append(s, Op::Select, Type::I32, {lower, bound, vlimit});
            }
            ValueId negative = G.Append(s, Op::Compare, Type::Bool, {entry[c.iv], k32(0)}, u64(Cond::Lt));
            vlimit = G.Append(s, Op::Select, Type::I32, {negative, k32(INT32_MIN), vlimit});
        }

        BlockId vh = G.NewBlock(), vl = G.NewBlock(), vx = G.NewBlock();
        G.B(vh).bci = G.B(vl).bci = G.B(vx).bci = G.B(h).bci;
        ValueId viv = G.AddParam(vh, Type::I32);
        std::vector<ValueId> vinit, accs;
        auto identity = [&](Op op, bool wide) {
            i64 id = op == Op::And ? -1 : 0;
            return wide ? Vec(s, VecOp::Splat64, {k64(id)}) : Vec(s, VecOp::Splat32, {k32(id)});
        };
        for (const Reduction& r : c.reductions) {
            bool wide = G.V(r.next).type == Type::I64;
            for (u32 half = 0; half < (wide ? 2u : 1u); ++half) {
                vinit.push_back(identity(r.op, wide));
                accs.push_back(G.AddParam(vh, Type::V256));
            }
        }

        std::unordered_map<ValueId, VVal> map;
        ValueId iota = NoIndex;
        auto get = [&](ValueId v) -> VVal {
            if (auto it = map.find(v); it != map.end())
                return it->second;
            VVal r;
            if (v == ivParam) {
                if (iota == NoIndex)
                    iota = Vec(s, VecOp::Iota32, {});
                r.lo = Vec(vl, VecOp::Add32, {Vec(vl, VecOp::Splat32, {viv}), iota});
            } else if (G.V(v).type == Type::I64) {
                r.lo = r.hi = Vec(s, VecOp::Splat64, {v});
            } else {
                r.lo = Vec(s, VecOp::Splat32, {v});
            }
            map[v] = r;
            return r;
        };
        auto isNext = [&](ValueId v) {
            return std::any_of(c.reductions.begin(), c.reductions.end(), [&](const Reduction& r) { return r.next == v; });
        };
        ValueId lterm = G.Terminator(l);
        for (ValueId v = G.B(l).first; v != lterm; v = G.V(v).next) {
            const Value x = G.V(v);
            if (isNext(v) || x.op == Op::Const || x.op == Op::NullCheck)
                continue;
            if (x.op == Op::BoundsCheck) {
                map[v] = get(ivParam);
                continue;
            }
            bool wide = x.type == Type::I64;
            VVal r;
            auto both = [&](VecOp op32, VecOp op64) {
                VVal a = get(G.Operand(v, 0)), b = get(G.Operand(v, 1));
                if (wide) {
                    r.lo = Vec(vl, op64, {a.lo, b.lo});
                    r.hi = Vec(vl, op64, {a.hi, b.hi});
                } else {
                    r.lo = Vec(vl, op32, {a.lo, b.lo});
                }
            };
            auto shift = [&](VecOp op32, VecOp op64) {
                VVal a = get(G.Operand(v, 0));
                u8 n = u8(G.V(G.Operand(v, 1)).aux & (wide ? 63 : 31));
                r.lo = Vec(vl, wide ? op64 : op32, {a.lo}, n);
                if (wide)
                    r.hi = Vec(vl, op64, {a.hi}, n);
            };
            switch (x.op) {
            case Op::ArrayLoad: {
                ValueId arr = StripNull(G.Operand(v, 0));
                r.lo = G.Append(vl, Op::VecLoad, Type::V256, {arr, viv}, u64(x.type));
                if (wide)
                    r.hi = G.Append(vl, Op::VecLoad, Type::V256, {arr, viv}, u64(x.type) | 4 << 8);
                break;
            }
            case Op::ArrayStore: {
                ValueId arr = StripNull(G.Operand(v, 0));
                VVal val = get(G.Operand(v, 2));
                G.Append(vl, Op::VecStore, Type::Void, {arr, viv, val.lo}, x.aux);
                if (Type(x.aux) == Type::I64)
                    G.Append(vl, Op::VecStore, Type::Void, {arr, viv, val.hi}, x.aux | 4 << 8);
                continue;
            }
            case Op::Add:
                both(VecOp::Add32, VecOp::Add64);
                break;
            case Op::Sub:
                both(VecOp::Sub32, VecOp::Sub64);
                break;
            case Op::Mul:
                both(VecOp::Mul32, VecOp::Mul32);
                break;
            case Op::And:
                both(VecOp::And, VecOp::And);
                break;
            case Op::Or:
                both(VecOp::Or, VecOp::Or);
                break;
            case Op::Xor:
                both(VecOp::Xor, VecOp::Xor);
                break;
            case Op::Shl:
                shift(VecOp::Shl32, VecOp::Shl64);
                break;
            case Op::Shr:
                shift(VecOp::Sar32, VecOp::Sar32);
                break;
            case Op::UShr:
                shift(VecOp::Shr32, VecOp::Shr64);
                break;
            case Op::Convert: {
                VVal a = get(G.Operand(v, 0));
                r.lo = Vec(vl, VecOp::SExtLo, {a.lo});
                r.hi = Vec(vl, VecOp::SExtHi, {a.lo});
                break;
            }
            default:
                break;
            }
            map[v] = r;
        }

        // Accumulate, step and loop.
        std::vector<ValueId> nextAccs;
        u32 ai = 0;
        for (const Reduction& r : c.reductions) {
            bool wide = G.V(r.next).type == Type::I64;
            VVal x = get(r.x);
            VecOp op = r.op == Op::Add ? (wide ? VecOp::Add64 : VecOp::Add32) : r.op == Op::And ? VecOp::And
                       : r.op == Op::Or ? VecOp::Or : VecOp::Xor;
            nextAccs.push_back(Vec(vl, op, {accs[ai++], x.lo}));
            if (wide)
                nextAccs.push_back(Vec(vl, op, {accs[ai++], x.hi}));
        }
        ValueId eight = G.Append(vl, Op::Const, Type::I32, {}, u64(Lanes));
        ValueId ivNext = G.Append(vl, Op::Add, Type::I32, {viv, eight});
        std::vector<ValueId> back{ivNext};
        back.insert(back.end(), nextAccs.begin(), nextAccs.end());
        G.V(G.Terminate(vl, Op::Jump, {}, {{vh, back}})).bci = G.V(lterm).bci;

        ValueId vc = G.Append(vh, Op::Compare, Type::Bool, {viv, vlimit}, u64(Cond::Lt));
        EdgeSpec edges[2] = {{vl, {}}, {vx, {}}};
        G.V(G.Terminate(vh, Op::Branch, std::span<const ValueId>(&vc, 1), std::span<const EdgeSpec>(edges, 2))).bci =
            G.V(G.Terminator(h)).bci;

        // Fold the lanes and hand the rest of the iterations to the original loop.
        std::vector<ValueId> rest = entry;
        rest[c.iv] = viv;
        ai = 0;
        for (const Reduction& r : c.reductions) {
            bool wide = G.V(r.next).type == Type::I64;
            ValueId acc = accs[ai++];
            VecOp red;
            if (wide) {
                VecOp comb = r.op == Op::Add ? VecOp::Add64 : r.op == Op::And ? VecOp::And : r.op == Op::Or ? VecOp::Or : VecOp::Xor;
                acc = Vec(vx, comb, {acc, accs[ai++]});
                red = r.op == Op::Add ? VecOp::RedAdd64 : r.op == Op::And ? VecOp::RedAnd64 : r.op == Op::Or ? VecOp::RedOr64 : VecOp::RedXor64;
            } else {
                red = r.op == Op::Add ? VecOp::RedAdd32 : r.op == Op::And ? VecOp::RedAnd : r.op == Op::Or ? VecOp::RedOr : VecOp::RedXor32;
            }
            Type t = G.V(r.next).type;
            ValueId folded = Vec(vx, red, {acc}, 0, t);
            rest[r.param] = G.Append(vx, r.op, t, {entry[r.param], folded});
        }
        G.V(G.Terminate(vx, Op::Jump, {}, {{h, rest}})).bci = bci;

        std::vector<ValueId> start{entry[c.iv]};
        start.insert(start.end(), vinit.begin(), vinit.end());
        G.V(G.Terminate(s, Op::Jump, {}, {{vh, start}})).bci = bci;
    }

    Graph& G;
    VectorizeStats m_stats;
};

} // namespace

VectorizeStats Vectorize(Graph& g) { return Vectorizer(g).Run(); }

} // namespace Rift::Opt
