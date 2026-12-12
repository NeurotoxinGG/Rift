#include "Rift/Opt/Widen.h"

#include "Rift/Analysis/Dominators.h"

#include <algorithm>
#include <bit>
#include <climits>
#include <unordered_map>

namespace Rift::Opt {

using namespace HIR;

namespace {

struct Range {
    i64 lo, hi;
};

constexpr Range Full32{INT32_MIN, INT32_MAX};

Range TypeRange(Type t) {
    switch (t) {
    case Type::Bool:
        return {0, 1};
    case Type::I8:
        return {-128, 127};
    case Type::U16:
        return {0, 65535};
    case Type::I16:
        return {-32768, 32767};
    default:
        return Full32;
    }
}

Range Clip(Range r) {
    if (r.lo < INT32_MIN || r.hi > INT32_MAX)
        return Full32;
    return r;
}

} // namespace

struct IntRanges::Impl {
    struct Induction {
        Range header;    // at the loop header, including the value that leaves the loop
        Range body;      // in blocks the body successor dominates
        BlockId bodyEntry;
    };

    const Graph& G;
    Analysis::Dominators dom;
    Analysis::LoopInfo loops;
    std::unordered_map<ValueId, Induction> ivs;
    std::vector<u8> loopHeader;

    explicit Impl(const Graph& g) : G(g), dom(g), loops(g, dom) {
        loopHeader.assign(G.BlockCount(), 0);
        for (const Analysis::Loop& l : loops.Loops())
            loopHeader[l.header] = 1;
        // Loops are found outer first, so an inner induction's bounds can rest on outer ones.
        for (const Analysis::Loop& l : loops.Loops())
            FindInductions(l);
    }

    std::vector<ValueId> Args(BlockId b, u32 succ) const {
        std::vector<ValueId> scratch;
        auto span = G.EdgeArgs(b, succ, scratch);
        return {span.begin(), span.end()};
    }

    bool InLoop(const Analysis::Loop& l, BlockId b) const {
        return std::find(l.blocks.begin(), l.blocks.end(), b) != l.blocks.end();
    }

    // A header parameter that only grows by a positive constant inside the loop, while "iv < limit" enters the body.
    void FindInductions(const Analysis::Loop& l) {
        BlockId h = l.header;
        ValueId term = G.Terminator(h);
        if (term == NoIndex || G.V(term).op != Op::Branch)
            return;
        const Block& hb = G.B(h);
        bool in0 = InLoop(l, hb.succs[0].target), in1 = InLoop(l, hb.succs[1].target);
        if (in0 == in1 || hb.succs[in0 ? 0 : 1].argCount)
            return;
        u32 bodySucc = in0 ? 0 : 1;
        ValueId cond = G.Operand(term, 0);
        if (G.V(cond).op != Op::Compare)
            return;
        Cond k = CompareCond(G.V(cond).aux);
        if (bodySucc == 1)
            k = Negate(k);
        ValueId a = G.Operand(cond, 0), b = G.Operand(cond, 1);
        ValueId iv, limit;
        bool inclusive;
        if (k == Cond::Lt || k == Cond::Le) {
            iv = a, limit = b, inclusive = k == Cond::Le;
        } else if (k == Cond::Gt || k == Cond::Ge) {
            iv = b, limit = a, inclusive = k == Cond::Ge;
        } else {
            return;
        }
        if (G.V(iv).op != Op::Param || G.V(iv).block != h || G.V(iv).type != Type::I32 || InLoop(l, G.V(limit).block))
            return;
        u32 index = u32(std::find(hb.params.begin(), hb.params.end(), iv) - hb.params.begin());
        Range init{INT64_MAX, INT64_MIN};
        i64 maxStep = 0;
        for (const PredEdge& pe : hb.preds) {
            BlockId p = pe.block;
            {
                ValueId arg = Args(p, pe.succIndex)[index];
                if (InLoop(l, p)) {
                    const Value& n = G.V(arg);
                    if (n.op != Op::Add)
                        return;
                    ValueId o = G.Operand(arg, 0) == iv ? G.Operand(arg, 1) : G.Operand(arg, 1) == iv ? G.Operand(arg, 0) : NoIndex;
                    if (o == NoIndex || G.V(o).op != Op::Const)
                        return;
                    i64 c = i32(u32(G.V(o).aux));
                    if (c <= 0)
                        return;
                    maxStep = std::max(maxStep, c);
                } else {
                    Range r = Eval(arg, p, 6);
                    init.lo = std::min(init.lo, r.lo);
                    init.hi = std::max(init.hi, r.hi);
                }
            }
        }
        if (!maxStep || init.lo > init.hi)
            return;
        Range lim = Eval(limit, h, 6);
        i64 top = inclusive ? lim.hi : lim.hi - 1;
        // The increment taken from the last body value must not wrap, or the bound would not hold.
        if (top + maxStep > INT32_MAX)
            return;
        Induction ind;
        ind.body = {init.lo, std::max(init.lo, top)};
        ind.header = {init.lo, std::max(init.hi, top + maxStep)};
        ind.bodyEntry = hb.succs[bodySucc].target;
        ivs[iv] = ind;
    }

    Range Eval(ValueId v, BlockId at, u32 depth) const {
        const Value& x = G.V(v);
        if (x.type != Type::I32)
            return TypeRange(x.type);
        if (depth == 0)
            return Full32;
        auto in = [&](u32 i) { return Eval(G.Operand(v, i), at, depth - 1); };
        auto cst = [&](u32 i, i64& c) {
            ValueId o = G.Operand(v, i);
            if (G.V(o).op != Op::Const)
                return false;
            c = i32(u32(G.V(o).aux));
            return true;
        };
        i64 c;
        switch (x.op) {
        case Op::Const: {
            i64 k = i32(u32(x.aux));
            return {k, k};
        }
        case Op::ArrayLength:
            return {0, INT32_MAX};
        case Op::BoundsCheck: {
            Range len = Eval(G.Operand(v, 0), at, depth - 1);
            return {0, std::max<i64>(0, len.hi - 1)};
        }
        case Op::Add: {
            Range a = in(0), b = in(1);
            return Clip({a.lo + b.lo, a.hi + b.hi});
        }
        case Op::Sub: {
            Range a = in(0), b = in(1);
            return Clip({a.lo - b.hi, a.hi - b.lo});
        }
        case Op::And: {
            Range a = in(0), b = in(1);
            if (a.lo >= 0 && b.lo >= 0)
                return {0, std::min(a.hi, b.hi)};
            if (a.lo >= 0)
                return {0, a.hi};
            if (b.lo >= 0)
                return {0, b.hi};
            return Full32;
        }
        case Op::UShr:
            if (cst(1, c) && (c & 31))
                return {0, i64(u32(INT32_MAX) >> ((c & 31) - 1)) >> 1};
            return Full32;
        case Op::Shr:
            if (cst(1, c)) {
                Range a = in(0);
                return {a.lo >> (c & 31), a.hi >> (c & 31)};
            }
            return Full32;
        case Op::Select: {
            Range a = in(1), b = in(2);
            // select(p > q, q, p) is min(p, q), select(p > q, p, q) is max(p, q), and so on.
            ValueId c0 = G.Operand(v, 0);
            if (G.V(c0).op == Op::Compare) {
                ValueId p = G.Operand(c0, 0), q = G.Operand(c0, 1);
                ValueId t = G.Operand(v, 1), f = G.Operand(v, 2);
                Cond k = CompareCond(G.V(c0).aux);
                bool greater = k == Cond::Gt || k == Cond::Ge, less = k == Cond::Lt || k == Cond::Le;
                bool swapped = t == q && f == p, same = t == p && f == q;
                if ((swapped && greater) || (same && less))
                    return {std::min(a.lo, b.lo), std::min(a.hi, b.hi)};
                if ((swapped && less) || (same && greater))
                    return {std::max(a.lo, b.lo), std::max(a.hi, b.hi)};
            }
            return {std::min(a.lo, b.lo), std::max(a.hi, b.hi)};
        }
        case Op::Extend:
        case Op::Narrow:
        case Op::Convert:
            if (G.V(G.Operand(v, 0)).type != Type::I64 && IsInt(G.V(G.Operand(v, 0)).type))
                return in(0);
            return Full32;
        case Op::Param: {
            if (auto it = ivs.find(v); it != ivs.end())
                return dom.Dominates(it->second.bodyEntry, at) ? it->second.body : it->second.header;
            BlockId b = x.block;
            if (b == G.Entry() || loopHeader[b])
                return Full32;
            const Block& blk = G.B(b);
            u32 index = u32(std::find(blk.params.begin(), blk.params.end(), v) - blk.params.begin());
            Range r{INT64_MAX, INT64_MIN};
            for (const PredEdge& pe : blk.preds) {
                if (G.B(pe.block).succs[pe.succIndex].argCount <= index)
                    return Full32;
                Range a = Eval(Args(pe.block, pe.succIndex)[index], pe.block, depth - 1);
                r.lo = std::min(r.lo, a.lo);
                r.hi = std::max(r.hi, a.hi);
            }
            return r.lo > r.hi ? Full32 : r;
        }
        default:
            return Full32;
        }
    }
};

IntRanges::IntRanges(const Graph& g) : m_impl(new Impl(g)) {}
IntRanges::~IntRanges() { delete m_impl; }

void IntRanges::Get(ValueId v, BlockId at, i64& lo, i64& hi) const {
    Range r = m_impl->Eval(v, at, 8);
    lo = r.lo;
    hi = r.hi;
}

namespace {

// Rewrites a long add tree as a sum of distinct terms times constants plus one constant, when that needs fewer
// operations: the unrolled copies of a loop body often add up multiples of the same induction variable.
void Linearize(Graph& g, WidenStats& stats) {
    auto constOf = [&](ValueId v, i64& c) {
        if (g.V(v).op != Op::Const || g.V(v).type != Type::I64)
            return false;
        c = i64(g.V(v).aux);
        return true;
    };
    auto isAdd = [&](ValueId v) { return g.V(v).op == Op::Add && g.V(v).type == Type::I64; };
    std::vector<ValueId> roots;
    for (BlockId b = 0; b < g.BlockCount(); ++b)
        for (ValueId v = g.B(b).first; v != NoIndex; v = g.V(v).next) {
            if (!isAdd(v))
                continue;
            bool inner = false;
            g.ForEachUse(v, [&](ValueId user, u32) { inner |= isAdd(user) && g.V(user).block == b; });
            if (!inner)
                roots.push_back(v);
        }
    for (ValueId root : roots) {
        BlockId b = g.V(root).block;
        std::vector<std::pair<ValueId, i64>> terms;
        i64 constant = 0;
        u32 leaves = 0, ops = 0;
        bool ok = true;
        std::vector<std::pair<ValueId, i64>> stack{{root, 1}};
        while (!stack.empty() && ok) {
            auto [v, m] = stack.back();
            stack.pop_back();
            i64 c;
            const Value& x = g.V(v);
            if (constOf(v, c)) {
                constant = i64(u64(constant) + u64(c) * u64(m));
                ++leaves;
            } else if (isAdd(v) && x.block == b) {
                ops += v == root || g.UseCount(v) == 1;
                stack.push_back({g.Operand(v, 0), m});
                stack.push_back({g.Operand(v, 1), m});
            } else if (x.type == Type::I64 && x.block == b && (x.op == Op::Shl || x.op == Op::Mul) &&
                       g.V(g.Operand(v, 1)).op == Op::Const) {
                const Value& k = g.V(g.Operand(v, 1));
                c = k.type == Type::I64 ? i64(k.aux) : i64(i32(u32(k.aux)));
                ops += g.UseCount(v) == 1;
                i64 f = x.op == Op::Shl ? i64(u64(1) << (c & 63)) : c;
                stack.push_back({g.Operand(v, 0), i64(u64(m) * u64(f))});
            } else {
                ++leaves;
                auto it = std::find_if(terms.begin(), terms.end(), [&](auto& t) { return t.first == v; });
                if (it == terms.end())
                    terms.push_back({v, m});
                else
                    it->second = i64(u64(it->second) + u64(m));
            }
            if (terms.size() > 16)
                ok = false;
        }
        std::erase_if(terms, [](auto& t) { return t.second == 0; });
        u32 needed = u32(terms.size()) + (constant != 0);
        for (auto& [t, m] : terms)
            needed += m != 1;
        if (!ok || terms.empty() || needed >= ops)
            continue;
        // Loop-carried values go last, so the chain through the loop stays one addition long.
        std::stable_partition(terms.begin(), terms.end(), [&](auto& t) { return g.V(t.first).op != Op::Param; });
        ValueId sum = NoIndex;
        for (auto& [t, m] : terms) {
            ValueId part = t;
            if (m != 1) {
                bool pow2 = m > 0 && (m & (m - 1)) == 0;
                ValueId k = pow2 ? g.InsertBefore(root, Op::Const, Type::I32, {}, u64(std::countr_zero(u64(m))))
                                 : g.InsertBefore(root, Op::Const, Type::I64, {}, u64(m));
                part = g.InsertBefore(root, pow2 ? Op::Shl : Op::Mul, Type::I64, {t, k});
            }
            if (sum == NoIndex && constant != 0) {
                ValueId k = g.InsertBefore(root, Op::Const, Type::I64, {}, u64(constant));
                sum = g.InsertBefore(root, Op::Add, Type::I64, {part, k});
            } else {
                sum = sum == NoIndex ? part : g.InsertBefore(root, Op::Add, Type::I64, {sum, part});
            }
        }
        g.ReplaceAllUses(root, sum);
        g.Remove(root);
        ++stats.distributed;
    }
}

} // namespace

WidenStats WidenConversions(Graph& g) {
    WidenStats stats;
    IntRanges ranges(g);
    auto constOf = [&](ValueId v, i64& c) {
        if (g.V(v).op != Op::Const)
            return false;
        c = g.V(v).type == Type::I64 ? i64(g.V(v).aux) : i64(i32(u32(g.V(v).aux)));
        return true;
    };
    bool changed = true;
    for (u32 round = 0; changed && round < 8; ++round) {
        changed = false;
        std::vector<ValueId> work;
        for (BlockId b = 0; b < g.BlockCount(); ++b)
            for (ValueId v = g.B(b).first; v != NoIndex; v = g.V(v).next)
                work.push_back(v);
        for (ValueId v : work) {
            const Value& x = g.V(v);
            if (x.op == Op::Convert && x.type == Type::I64 && g.V(g.Operand(v, 0)).type == Type::I32) {
                // sext(y + c) == sext(y) + c when y + c stays in int range where v is.
                ValueId a = g.Operand(v, 0);
                const Value& ax = g.V(a);
                if (ax.op != Op::Add && ax.op != Op::Sub)
                    continue;
                ValueId y = g.Operand(a, 0);
                i64 c;
                if (constOf(g.Operand(a, 1), c)) {
                    if (ax.op == Op::Sub)
                        c = -c;
                } else if (ax.op == Op::Add && constOf(y, c)) {
                    y = g.Operand(a, 1);
                } else {
                    continue;
                }
                i64 lo, hi;
                ranges.Get(y, x.block, lo, hi);
                if (lo + c < INT32_MIN || hi + c > INT32_MAX)
                    continue;
                ValueId wide = g.InsertBefore(v, Op::Convert, Type::I64, {y});
                ValueId k = g.InsertBefore(v, Op::Const, Type::I64, {}, u64(c));
                ValueId sum = g.InsertBefore(v, Op::Add, Type::I64, {wide, k});
                g.ReplaceAllUses(v, sum);
                g.Remove(v);
                ++stats.conversions;
                changed = true;
            } else if ((x.op == Op::Shl || x.op == Op::Mul) && x.type == Type::I64) {
                // (y + c) << k == (y << k) + (c << k) and (y + c) * m == y * m + c * m, modulo 2^64.
                ValueId a = g.Operand(v, 0);
                i64 k, c;
                if (g.V(a).op != Op::Add || g.UseCount(a) != 1 || !constOf(g.Operand(v, 1), k) ||
                    !constOf(g.Operand(a, 1), c))
                    continue;
                ValueId y = g.Operand(a, 0);
                i64 scaled = x.op == Op::Shl ? i64(u64(c) << (k & 63)) : i64(u64(c) * u64(k));
                ValueId part = g.InsertBefore(v, x.op, Type::I64, {y, g.Operand(v, 1)});
                ValueId sc = g.InsertBefore(v, Op::Const, Type::I64, {}, u64(scaled));
                ValueId sum = g.InsertBefore(v, Op::Add, Type::I64, {part, sc});
                g.ReplaceAllUses(v, sum);
                g.Remove(v);
                ++stats.distributed;
                changed = true;
            }
        }
    }
    return stats;
}

u32 ModuloInductions(Graph& g) {
    struct Site {
        ValueId rem, iv;
        i32 c;
    };
    std::vector<Site> sites;
    {
        IntRanges ranges(g);
        Analysis::Dominators dom(g);
        Analysis::LoopInfo loops(g, dom);
        if (loops.HasIrreducible())
            return 0;
        for (BlockId b = 0; b < g.BlockCount(); ++b)
            for (ValueId v = g.B(b).first; v != NoIndex; v = g.V(v).next) {
                const Value& x = g.V(v);
                if (x.op != Op::Rem || x.type != Type::I32)
                    continue;
                ValueId p = g.Operand(v, 0), k = g.Operand(v, 1);
                if (g.V(k).op != Op::Const || i32(u32(g.V(k).aux)) <= 1 || g.V(p).op != Op::Param)
                    continue;
                BlockId h = g.V(p).block;
                if (!loops.IsHeader(h) || loops.Loops()[loops.LoopOf(h)].latches.size() != 1)
                    continue;
                // Counting up by one from a non-negative start, without wrapping.
                i64 lo, hi;
                ranges.Get(p, h, lo, hi);
                if (lo < 0)
                    continue;
                BlockId latch = loops.Loops()[loops.LoopOf(h)].latches[0];
                u32 index = u32(std::find(g.B(h).params.begin(), g.B(h).params.end(), p) - g.B(h).params.begin());
                bool step1 = false;
                for (const PredEdge& pe : g.B(h).preds)
                    if (pe.block == latch) {
                        std::vector<ValueId> scratch;
                        ValueId next = g.EdgeArgs(pe.block, pe.succIndex, scratch)[index];
                        const Value& n = g.V(next);
                        if (n.op == Op::Add) {
                            ValueId o = g.Operand(next, 0) == p ? g.Operand(next, 1) : g.Operand(next, 1) == p ? g.Operand(next, 0) : NoIndex;
                            step1 = o != NoIndex && g.V(o).op == Op::Const && i32(u32(g.V(o).aux)) == 1;
                        }
                    }
                if (step1)
                    sites.push_back({v, p, i32(u32(g.V(k).aux))});
            }
    }
    std::vector<std::tuple<ValueId, i32, ValueId>> made;
    for (const Site& s : sites) {
        ValueId r = NoIndex;
        for (auto [iv, c, rr] : made)
            if (iv == s.iv && c == s.c)
                r = rr;
        if (r == NoIndex) {
            BlockId h = g.V(s.iv).block;
            r = g.AddParam(h, Type::I32);
            std::vector<PredEdge> preds = g.B(h).preds;
            u32 index = u32(std::find(g.B(h).params.begin(), g.B(h).params.end(), s.iv) - g.B(h).params.begin());
            for (const PredEdge& pe : preds) {
                std::vector<ValueId> scratch;
                ValueId arg = g.EdgeArgs(pe.block, pe.succIndex, scratch)[index];
                ValueId at = g.Terminator(pe.block);
                ValueId c = g.InsertBefore(at, Op::Const, Type::I32, {}, u64(u32(s.c)));
                ValueId in;
                if (g.V(arg).op == Op::Add && (g.Operand(arg, 0) == s.iv || g.Operand(arg, 1) == s.iv)) {
                    ValueId one = g.InsertBefore(at, Op::Const, Type::I32, {}, 1);
                    ValueId zero = g.InsertBefore(at, Op::Const, Type::I32, {}, 0);
                    ValueId up = g.InsertBefore(at, Op::Add, Type::I32, {r, one});
                    ValueId wrap = g.InsertBefore(at, Op::Compare, Type::Bool, {up, c}, u64(Cond::Eq));
                    in = g.InsertBefore(at, Op::Select, Type::I32, {wrap, zero, up});
                } else {
                    in = g.InsertBefore(at, Op::Rem, Type::I32, {arg, c});
                }
                g.AppendEdgeArgs(pe.block, pe.succIndex, std::span<const ValueId>(&in, 1));
            }
            made.push_back({s.iv, s.c, r});
        }
        g.ReplaceAllUses(s.rem, r);
        g.Remove(s.rem);
    }
    return u32(sites.size());
}

u32 LinearizeSums(Graph& g) {
    WidenStats stats;
    Linearize(g, stats);
    return stats.distributed;
}

} // namespace Rift::Opt
