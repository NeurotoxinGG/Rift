#include "Rift/Opt/DivConst.h"

#include "Rift/Opt/Intrinsics.h"

#include <bit>

namespace Rift::Opt {

using namespace HIR;

namespace {

struct Magic {
    i64 m;
    u32 s;
};

// Hacker's Delight 10-1 for a W-bit signed divisor with |d| >= 2.
Magic SignedMagic(i64 d, u32 w) {
    const u64 mask = w == 64 ? ~0ull : (1ull << w) - 1;
    const u64 two = 1ull << (w - 1);
    u64 ad = (d < 0 ? u64(0) - u64(d) : u64(d)) & mask;
    u64 t = two + (d < 0 ? 1 : 0);
    u64 anc = t - 1 - t % ad;
    u32 p = w - 1;
    u64 q1 = two / anc, r1 = two - q1 * anc, q2 = two / ad, r2 = two - q2 * ad, delta;
    do {
        ++p;
        q1 = (2 * q1) & mask;
        r1 = (2 * r1) & mask;
        if (r1 >= anc) {
            q1 = (q1 + 1) & mask;
            r1 -= anc;
        }
        q2 = (2 * q2) & mask;
        r2 = (2 * r2) & mask;
        if (r2 >= ad) {
            q2 = (q2 + 1) & mask;
            r2 -= ad;
        }
        delta = ad - r2;
    } while (q1 < delta || (q1 == delta && r1 == 0));
    u64 m = (q2 + 1) & mask;
    if (d < 0)
        m = (u64(0) - m) & mask;
    i64 sm = w == 64 ? i64(m) : i64(i32(u32(m)));
    return {sm, p - w};
}

class Reducer {
public:
    explicit Reducer(Graph& g) : G(g) {}

    u32 Run() {
        std::vector<ValueId> work;
        for (BlockId b = 0; b < G.BlockCount(); ++b)
            if (!G.B(b).dead)
                G.ForEachValue(b, [&](ValueId v) {
                    const Value& x = G.V(v);
                    if ((x.op == Op::Div || x.op == Op::Rem) && (x.type == Type::I32 || x.type == Type::I64) &&
                        G.V(G.Operand(v, 1)).op == Op::Const)
                        work.push_back(v);
                });
        u32 n = 0;
        for (ValueId v : work)
            n += Reduce(v);
        return n;
    }

private:
    ValueId K(ValueId at, Type t, i64 c) {
        return G.InsertBefore(at, Op::Const, t, {}, t == Type::I32 ? u64(i64(i32(c))) : u64(c));
    }
    ValueId E(ValueId at, Op op, Type t, std::initializer_list<ValueId> ops, u64 aux = 0) {
        ValueId r = G.InsertBefore(at, op, t, ops, aux);
        G.V(r).bci = G.V(at).bci;
        return r;
    }

    bool Reduce(ValueId v) {
        const Value x = G.V(v);
        Type t = x.type;
        u32 w = t == Type::I32 ? 32 : 64;
        ValueId a = G.Operand(v, 0);
        i64 d = i64(G.V(G.Operand(v, 1)).aux);
        if (t == Type::I32)
            d = i64(i32(d));
        i64 min = w == 32 ? i64(INT32_MIN) : INT64_MIN;
        if (d == 0 || d == 1 || d == -1 || d == min)
            return false;
        u64 ad = d < 0 ? u64(0) - u64(d) : u64(d);
        ValueId q;
        if (std::has_single_bit(ad)) {
            u32 k = u32(std::countr_zero(ad));
            ValueId sign = E(v, Op::Shr, t, {a, K(v, Type::I32, w - 1)});
            ValueId bias = E(v, Op::UShr, t, {sign, K(v, Type::I32, w - k)});
            q = E(v, Op::Shr, t, {E(v, Op::Add, t, {a, bias}), K(v, Type::I32, k)});
            if (x.op == Op::Rem) {
                // x - (x + bias & -2^k) keeps the sign of x.
                ValueId rounded = E(v, Op::And, t, {E(v, Op::Add, t, {a, bias}), K(v, t, -i64(ad))});
                Finish(v, E(v, Op::Sub, t, {a, rounded}));
                return true;
            }
            if (d < 0)
                q = E(v, Op::Neg, t, {q});
        } else {
            Magic mg = SignedMagic(d, w);
            ValueId hi;
            if (w == 32) {
                ValueId wide = E(v, Op::Convert, Type::I64, {a});
                ValueId prod = E(v, Op::Mul, Type::I64, {wide, K(v, Type::I64, mg.m)});
                hi = E(v, Op::Convert, Type::I32, {E(v, Op::Shr, Type::I64, {prod, K(v, Type::I32, 32)})});
            } else {
                hi = E(v, Op::Intrinsic, Type::I64, {a, K(v, Type::I64, mg.m)}, u64(Intrinsic::MulHighL));
            }
            if (d > 0 && mg.m < 0)
                hi = E(v, Op::Add, t, {hi, a});
            else if (d < 0 && mg.m > 0)
                hi = E(v, Op::Sub, t, {hi, a});
            if (mg.s)
                hi = E(v, Op::Shr, t, {hi, K(v, Type::I32, mg.s)});
            q = E(v, Op::Add, t, {hi, E(v, Op::UShr, t, {hi, K(v, Type::I32, w - 1)})});
        }
        if (x.op == Op::Rem)
            q = E(v, Op::Sub, t, {a, E(v, Op::Mul, t, {q, K(v, t, d)})});
        Finish(v, q);
        return true;
    }

    void Finish(ValueId v, ValueId r) {
        G.ReplaceAllUses(v, r);
        G.Remove(v);
    }

    Graph& G;
};

} // namespace

u32 ReduceConstantDivision(Graph& g) { return Reducer(g).Run(); }

} // namespace Rift::Opt
