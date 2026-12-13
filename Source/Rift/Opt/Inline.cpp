#include "Rift/Opt/Inline.h"

#include "Rift/ClassFile/Descriptor.h"
#include "Rift/HIR/Graph.h"
#include "Rift/HIR/GraphBuilder.h"
#include "Rift/HIR/Verifier.h"
#include "Rift/HIR/Printer.h"
#include "Rift/Opt/Kernels.h"
#include "Rift/Opt/Pipeline.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace Rift::Opt {

using namespace HIR;

namespace {

// Packages whose methods may inspect their caller's frame; a callee that calls into them keeps its own frame.
bool CallerSensitivePackage(std::string_view owner) {
    static constexpr std::string_view prefixes[] = {
        "java/lang/reflect/", "java/lang/invoke/",   "jdk/internal/reflect/", "sun/reflect/",
        "java/lang/Class",    "java/lang/ClassLoader", "java/lang/Thread",    "java/lang/Module",
        "java/lang/System",   "java/lang/Runtime",   "java/lang/Package",     "java/lang/StackWalker",
        "java/util/ResourceBundle", "java/util/ServiceLoader", "java/security/AccessController",
        "java/util/logging/", "java/sql/DriverManager", "jdk/internal/loader/", "java/lang/ModuleLayer",
    };
    for (std::string_view p : prefixes)
        if (owner.starts_with(p))
            return true;
    return false;
}

// Methods of those packages that never look at who called them.
bool CallerBlind(std::string_view owner, std::string_view name) {
    static constexpr std::pair<std::string_view, std::string_view> methods[] = {
        {"java/lang/System", "arraycopy"},     {"java/lang/System", "nanoTime"},
        {"java/lang/System", "currentTimeMillis"}, {"java/lang/System", "identityHashCode"},
        {"java/lang/Thread", "currentThread"}, {"java/lang/Class", "isInstance"},
        {"java/lang/Class", "isArray"},        {"java/lang/Class", "isPrimitive"},
        {"java/lang/Class", "getComponentType"}, {"java/lang/Class", "cast"},
        {"java/lang/Class", "isInterface"},    {"java/lang/Class", "getName"},
        {"java/lang/Class", "isAssignableFrom"}, {"java/lang/Class", "desiredAssertionStatus"},
        {"java/lang/Class", "getModifiers"},   {"java/lang/Class", "isHidden"},
    };
    for (auto [o, n] : methods)
        if (owner == o && name == n)
            return true;
    return false;
}

class Inliner {
public:
    Inliner(Graph& g, const InlineOptions& o) : G(g), O(o), U(g.GetUniverse()) {}

    InlineStats Run();

private:
    JMethod* Target(ValueId invoke);
    std::unique_ptr<Graph> Callee(JMethod* m, bool hot);
    bool InTryBlock(ValueId v) const {
        ValueId term = G.Terminator(G.V(v).block);
        return term != NoIndex && G.V(term).op == Op::TryJump;
    }
    void InlineAt(ValueId invoke, Graph& callee);
    bool GuardedDispatch(ValueId invoke, std::vector<ValueId>& sites);
    bool VarHandleAccess(ValueId invoke, std::vector<ValueId>& sites);
    std::unordered_set<ValueId> m_handles; // VarHandle accesses kept for other handle classes
    BlockId SplitAfter(ValueId v);

    Graph& G;
    const InlineOptions& O;
    Universe& U;
    InlineStats m_stats;
    u32 m_growth = 0;
    u32 m_budget = 0;
    u32 m_round = 0;
    std::unordered_map<JMethod*, bool> m_rejected;
    std::unordered_map<JMethod*, u32> m_size; // optimized size of callees too big for a cold call
    std::unordered_map<ValueId, i64> m_frequency;
    std::unordered_set<ValueId> m_fallbacks;
    // Direct calls for receiver classes the profile never saw: devirtualized, but not worth inlining.
    std::unordered_set<ValueId> m_unprofiled;
    // The method and bci an invoke copied from a callee came from.
    std::unordered_map<ValueId, std::pair<JMethod*, u32>> m_origin;

    // RIFT_VERIFY_HIR: verifies the graph after every step and reports the first one that breaks it.
    void Check(const char* step, JMethod* m) {
        static const bool on = std::getenv("RIFT_VERIFY_HIR") != nullptr;
        if (!on || m_broken)
            return;
        std::vector<std::string> errors;
        if (HIR::Verify(G, errors))
            return;
        m_broken = true;
        const auto& s = U.Symbols();
        std::fprintf(stderr, "[verify] %s.%s%s broken by %s %s.%s%s: %s\n", std::string(s.Str(G.Method()->owner->name)).c_str(),
                     std::string(s.Str(G.Method()->name)).c_str(), std::string(s.Str(G.Method()->desc)).c_str(), step,
                     std::string(s.Str(m->owner->name)).c_str(), std::string(s.Str(m->name)).c_str(),
                     std::string(s.Str(m->desc)).c_str(), errors.empty() ? "?" : errors[0].c_str());
    }
    bool m_broken = false;

    // Keeps counting the receivers of virtual call v in the code compiled now, so a later compile sees the classes
    // that run there by then rather than those of startup.
    void ProfileReceiver(ValueId v) {
        const Value& x = G.V(v);
        if (!O.receiverProfile || (x.op != Op::InvokeVirtual && x.op != Op::InvokeInterface) || m_profiled.count(v))
            return;
        m_profiled.insert(v);
        ValueId recv = G.Operand(v, 0);
        if (G.StampOf(recv).IsExact())
            return;
        auto it = m_origin.find(v);
        auto [method, bci] = it != m_origin.end() ? it->second : std::pair{G.Method(), x.bci};
        if (void* cache = O.receiverProfile(method, bci)) {
            // Inserting may move the values, x among them.
            u32 at = x.bci;
            ValueId p = G.InsertBefore(v, Op::ProfileReceiver, Type::Void, std::span<const ValueId>(&recv, 1),
                                       reinterpret_cast<u64>(cache));
            G.V(p).bci = at;
        }
    }
    std::unordered_set<ValueId> m_profiled;

    // Blocks every path from which ends in a throw.
    std::vector<u8> ColdBlocks(const std::vector<BlockId>& rpo) const {
        std::vector<u8> cold(G.BlockCount(), 0);
        for (bool changed = true; changed;) {
            changed = false;
            for (usize i = rpo.size(); i-- > 0;) {
                BlockId b = rpo[i];
                if (cold[b])
                    continue;
                ValueId term = G.Terminator(b);
                if (term == NoIndex)
                    continue;
                bool c = G.V(term).op == Op::Throw;
                if (!c && G.V(term).op != Op::Return && !G.B(b).succs.empty()) {
                    c = true;
                    for (const Edge& e : G.B(b).succs)
                        c &= cold[e.target] != 0;
                }
                if (c) {
                    cold[b] = 1;
                    changed = true;
                }
            }
        }
        return cold;
    }

    void Trace(JMethod* m, const char* why, u32 size) const {
        static const bool on = std::getenv("RIFT_INLINE_TRACE") != nullptr;
        if (!on)
            return;
        const auto& s = U.Symbols();
        std::fprintf(stderr, "[inline] %s.%s: %s %s.%s%s (%u values, round %u)\n", std::string(s.Str(G.Method()->owner->name)).c_str(),
                     std::string(s.Str(G.Method()->name)).c_str(), why, std::string(s.Str(m->owner->name)).c_str(),
                     std::string(s.Str(m->name)).c_str(), std::string(s.Str(m->desc)).c_str(), size, m_round);
    }
};

JMethod* Inliner::Target(ValueId invoke) {
    const Value& x = G.V(invoke);
    auto* m = x.Ptr<JMethod>();
    switch (x.op) {
    case Op::InvokeStatic:
    case Op::InvokeSpecial:
        return m;
    case Op::InvokeVirtual:
    case Op::InvokeInterface: {
        if (x.op == Op::InvokeVirtual && (m->IsFinal() || m->IsPrivate() || m->owner->IsFinal()) && !m->IsAbstract())
            return m;
        const Stamp& s = G.StampOf(G.Operand(invoke, 0));
        if (s.klass && s.IsExact() && O.dispatch) {
            JMethod* t = O.dispatch(s.klass, m);
            if (t)
                ++m_stats.devirtualized;
            return t;
        }
        return nullptr;
    }
    default:
        return nullptr;
    }
}

constexpr u32 TinyLeaf = 12;
constexpr u32 ExtraLeafRounds = 3;

bool HasLoop(const Graph& g) {
    std::vector<u32> order(g.BlockCount(), NoIndex);
    auto rpo = g.ReversePostOrder();
    for (u32 i = 0; i < rpo.size(); ++i)
        order[rpo[i]] = i;
    for (BlockId b : rpo)
        for (const Edge& e : g.B(b).succs)
            if (order[e.target] <= order[b])
                return true;
    return false;
}

// The blocks of the graph's natural loops.
std::vector<u8> LoopBlocks(const Graph& g) {
    std::vector<u8> in(g.BlockCount(), 0);
    std::vector<u32> order(g.BlockCount(), NoIndex);
    auto rpo = g.ReversePostOrder();
    for (u32 i = 0; i < rpo.size(); ++i)
        order[rpo[i]] = i;
    std::vector<BlockId> work;
    for (BlockId b : rpo)
        for (const Edge& e : g.B(b).succs) {
            BlockId h = e.target;
            if (order[h] > order[b])
                continue;
            in[h] = 1;
            work.assign(1, b);
            std::vector<u8> seen(g.BlockCount(), 0);
            seen[h] = 1;
            while (!work.empty()) {
                BlockId x = work.back();
                work.pop_back();
                if (seen[x])
                    continue;
                seen[x] = 1;
                in[x] = 1;
                for (const PredEdge& p : g.B(x).preds)
                    if (order[p.block] != NoIndex)
                        work.push_back(p.block);
            }
        }
    return in;
}

std::unique_ptr<Graph> Inliner::Callee(JMethod* m, bool hot) {
    if (m->IsNative() || m->IsAbstract() || !m->info || !m->info->code)
        return nullptr;
    if ((m == G.Method() && m_round > 1) || (O.allow && !O.allow(m)))
        return nullptr;
    if (Kernel k; FindKernel(U, m, k)) {
        Trace(m, "kernel", 0);
        return nullptr;
    }
    if (auto it = m_rejected.find(m); it != m_rejected.end() && it->second)
        return nullptr;
    if (auto it = m_size.find(m); it != m_size.end() && !hot)
        return nullptr;
    std::string err;
    auto g = BuildGraph(U, m, {}, err);
    if (!g) {
        m_rejected[m] = true;
        return nullptr;
    }
    PipelineStats st;
    Optimize(*g, st);
    static const bool verify = std::getenv("RIFT_VERIFY_HIR") != nullptr;
    if (verify) {
        std::vector<std::string> errors;
        if (!HIR::Verify(*g, errors))
            std::fprintf(stderr, "[verify] callee %s.%s%s: %s\n", std::string(U.Symbols().Str(m->owner->name)).c_str(),
                         std::string(U.Symbols().Str(m->name)).c_str(), std::string(U.Symbols().Str(m->desc)).c_str(),
                         errors[0].c_str());
    }
    u32 size = 0;
    bool ok = true, leaf = true;
    for (BlockId b : g->ReversePostOrder())
        g->ForEachValue(b, [&](ValueId v) {
            const Value& x = g->V(v);
            if (x.op == Op::Nop || x.op == Op::Param || x.op == Op::Const)
                return;
            ++size;
            leaf &= !IsInvoke(x.op);
            switch (x.op) {
            case Op::InvokeHandle:
            case Op::InvokeDynamic:
            case Op::ConstMethodType:
            case Op::ConstMethodHandle:
            case Op::ConstDynamic:
                ok = false; // resolved against the frame's own method and bytecode index
                break;
            default:
                if (IsInvoke(x.op)) {
                    JMethod* c = x.Ptr<JMethod>();
                    std::string_view owner = U.Symbols().Str(c->owner->name);
                    if (CallerSensitivePackage(owner) && !CallerBlind(owner, U.Symbols().Str(c->name)))
                        ok = false;
                }
                break;
            }
        });
    if (!ok || size > std::max(O.maxCalleeSize, O.maxHotCalleeSize)) {
        Trace(m, ok ? "too big" : "frame-bound", size);
        m_rejected[m] = true;
        return nullptr;
    }
    if (size > O.maxCalleeSize) {
        m_size[m] = size;
        if (!hot)
            return Trace(m, "too big for a cold call", size), nullptr;
    }
    // Past the regular depth only tiny leaves go in, such as the empty constructors at the bottom of a chain of
    // constructors, which would otherwise keep every object along the chain from being scalar replaced.
    if (m_round >= O.rounds && (!leaf || size > TinyLeaf))
        return Trace(m, "too deep", size), nullptr;
    if (m_growth + size > m_budget)
        return Trace(m, "over budget", size), nullptr;
    m_growth += size;
    return g;
}

// Moves the values after v and the block's edges into a new block and returns it.
BlockId Inliner::SplitAfter(ValueId v) {
    BlockId b = G.V(v).block;
    BlockId post = G.NewBlock();
    G.B(post).speculated = G.B(b).speculated;
    Block& from = G.B(b);
    Block& to = G.B(post);
    ValueId first = G.V(v).next;
    to.first = first;
    to.last = first == NoIndex ? NoIndex : from.last;
    for (ValueId x = first; x != NoIndex; x = G.V(x).next)
        G.V(x).block = post;
    if (first != NoIndex)
        G.V(first).prev = NoIndex;
    G.V(v).next = NoIndex;
    from.last = v;
    to.succs = std::move(from.succs);
    from.succs.clear();
    for (u32 i = 0; i < to.succs.size(); ++i)
        for (PredEdge& p : G.B(to.succs[i].target).preds)
            if (p.block == b && p.succIndex == i)
                p.block = post;
    to.bci = G.V(v).bci;
    return post;
}

void Inliner::InlineAt(ValueId invoke, Graph& C) {
    Value inv = G.V(invoke);
    BlockId b = inv.block;
    std::vector<ValueId> args;
    for (u32 i = 0; i < inv.operandCount; ++i)
        args.push_back(G.Operand(invoke, i));
    Stamp resultStamp = G.StampOf(invoke);
    // Calls copied from the callee run in its frames. The callee's own frame, at the bci of the call there, is
    // called from the invoke's frame (or the graph's method); frames the callee inlined hang below it.
    u32 invokeFrame = G.InlineOf(invoke);
    std::unordered_map<u64, u32> frameMap;
    std::function<u32(u32, u32)> frameOf = [&](u32 calleeFrame, u32 rootBci) -> u32 {
        u64 key = u64(calleeFrame) << 32 | rootBci;
        if (auto it = frameMap.find(key); it != frameMap.end())
            return it->second;
        u32 id;
        if (calleeFrame == 0) {
            id = G.AddInlineFrame(C.Method(), rootBci, invokeFrame);
        } else {
            const Graph::InlineFrame f = C.inlineFrames[calleeFrame - 1];
            u32 parent = frameOf(f.parent, rootBci);
            id = G.AddInlineFrame(f.method, f.bci, parent);
        }
        frameMap.emplace(key, id);
        return id;
    };

    BlockId post = SplitAfter(invoke);
    ValueId result = NoIndex;
    if (inv.type != Type::Void) {
        result = G.AddParam(post, inv.type);
        G.StampOf(result) = resultStamp;
        G.ReplaceAllUses(invoke, result);
    }
    G.Remove(invoke);

    std::vector<BlockId> rpo = C.ReversePostOrder();
    std::vector<BlockId> bmap(C.BlockCount(), NoIndex);
    std::vector<ValueId> vmap(C.ValueCount(), NoIndex);
    for (BlockId cb : rpo) {
        BlockId nb = G.NewBlock();
        bmap[cb] = nb;
        G.B(nb).bci = inv.bci;
        G.B(nb).exceptional = C.B(cb).exceptional;
        G.B(nb).speculated = G.B(inv.block).speculated;
        for (ValueId p : C.B(cb).params) {
            vmap[p] = G.AddParam(nb, C.V(p).type);
            G.StampOf(vmap[p]) = C.StampOf(p);
        }
    }
    std::vector<ValueId> ops, scratch;
    for (BlockId cb : rpo) {
        BlockId nb = bmap[cb];
        ValueId term = C.Terminator(cb);
        for (ValueId v = C.B(cb).first; v != NoIndex; v = C.V(v).next) {
            const Value& x = C.V(v);
            if (v == term)
                break;
            ops.clear();
            for (u32 i = 0; i < x.operandCount; ++i)
                ops.push_back(vmap[C.Operand(v, i)]);
            ValueId nv = G.Append(nb, x.op, x.type, ops, x.aux);
            G.V(nv).bci = inv.bci;
            if (IsInvoke(x.op))
                m_origin[nv] = {C.Method(), x.bci};
            if (IsInvoke(x.op) || x.op == Op::New || x.op == Op::Throw)
                G.inlineOf[nv] = frameOf(C.InlineOf(v), x.bci);
            G.StampOf(nv) = C.StampOf(v);
            vmap[v] = nv;
        }
        const Value& t = C.V(term);
        if (t.op == Op::Return) {
            std::vector<ValueId> ret;
            if (result != NoIndex && t.operandCount) {
                ValueId rv = vmap[C.Operand(term, 0)];
                if (G.V(rv).type != inv.type)
                    rv = G.Append(nb, Op::Narrow, inv.type, {rv});
                ret.push_back(rv);
            }
            ValueId j = G.Terminate(nb, Op::Jump, {}, {{post, ret}});
            G.V(j).bci = inv.bci;
            continue;
        }
        const auto& succs = C.B(cb).succs;
        u32 edgeArgs = 0;
        for (const Edge& e : succs)
            edgeArgs += e.argCount;
        std::vector<ValueId> fixed;
        for (u32 i = 0; i + edgeArgs < t.operandCount; ++i)
            fixed.push_back(vmap[C.Operand(term, i)]);
        std::vector<std::vector<ValueId>> edgeVals(succs.size());
        std::vector<EdgeSpec> edges;
        for (u32 s = 0; s < succs.size(); ++s) {
            for (ValueId a : C.EdgeArgs(cb, s, scratch))
                edgeVals[s].push_back(vmap[a]);
        }
        for (u32 s = 0; s < succs.size(); ++s)
            edges.push_back({bmap[succs[s].target], edgeVals[s]});
        u64 aux = t.aux;
        if (t.op == Op::Switch) {
            auto* src = t.Ptr<SwitchTable>();
            auto* keys = static_cast<i32*>(G.GetArena().Allocate(sizeof(i32) * std::max<u32>(src->count, 1), alignof(i32)));
            std::copy(src->keys, src->keys + src->count, keys);
            aux = reinterpret_cast<u64>(G.GetArena().New<SwitchTable>(SwitchTable{src->count, keys}));
        }
        ValueId nt = G.Terminate(nb, t.op, fixed, edges, aux);
        G.V(nt).bci = inv.bci;
    }
    ValueId j = G.Terminate(b, Op::Jump, {}, {{bmap[C.Entry()], args}});
    G.V(j).bci = inv.bci;
    ++m_stats.inlined;
}

// Splits a virtual call into exact class tests, each running a direct call of that class's target, with the
// virtual call kept for receivers of any other class.
bool Inliner::GuardedDispatch(ValueId invoke, std::vector<ValueId>& sites) {
    const Value inv = G.V(invoke);
    if (!O.receivers || (inv.op != Op::InvokeVirtual && inv.op != Op::InvokeInterface) || m_fallbacks.count(invoke))
        return false;
    auto* m = inv.Ptr<JMethod>();
    ValueId recv = G.Operand(invoke, 0);
    // The call may name a subclass of what the receiver's stamp says, once a guard has narrowed it.
    JClass* bound = G.StampOf(recv).klass ? G.StampOf(recv).klass : m->owner;
    if (!m->owner->IsInterface() && U.IsAssignable(m->owner, bound))
        bound = m->owner;
    auto cands = O.receivers(bound, m, O.maxReceivers);
    auto it = m_origin.find(invoke);
    auto [method, bci] = it != m_origin.end() ? it->second : std::pair{G.Method(), inv.bci};
    std::vector<JClass*> seen = O.profile ? O.profile(method, bci) : std::vector<JClass*>{};
    // The classes the profile saw are tested first, hottest first. The others stay: the profile may predate them.
    if (!cands.empty() && !seen.empty()) {
        std::vector<std::pair<JClass*, JMethod*>> ordered;
        for (JClass* k : seen)
            for (auto& c : cands)
                if (c.first == k)
                    ordered.push_back(c);
        for (auto& c : cands)
            if (std::find(seen.begin(), seen.end(), c.first) == seen.end())
                ordered.push_back(c);
        cands = std::move(ordered);
    }
    if (cands.empty() && O.dispatch) {
        for (JClass* k : seen) {
            if (!U.IsAssignable(k, bound) || (!m->owner->IsInterface() && !U.IsAssignable(k, m->owner)))
                return false;
            cands.push_back({k, O.dispatch(k, m)});
        }
        if (!cands.empty())
            ++m_stats.profiled;
    }
    if (cands.empty())
        return false;
    std::vector<JMethod*> targets;
    for (auto& [k, t] : cands) {
        if (!t || t->IsAbstract())
            return false;
        if (std::find(targets.begin(), targets.end(), t) == targets.end())
            targets.push_back(t);
    }
    if (targets.size() > 2 && !seen.empty() && O.unrankedWideTarget != ~0u)
        for (JMethod* t : targets)
            if (!t->info || !t->info->code || t->info->code->bytecode.size() > O.unrankedWideTarget)
                return false;
    std::vector<ValueId> args;
    for (u32 i = 0; i < inv.operandCount; ++i)
        args.push_back(G.Operand(invoke, i));
    Stamp resultStamp = G.StampOf(invoke);
    BlockId b = inv.block;
    BlockId post = SplitAfter(invoke);
    G.B(post).bci = inv.bci;
    ValueId result = NoIndex;
    if (inv.type != Type::Void) {
        result = G.AddParam(post, inv.type);
        G.StampOf(result) = resultStamp;
        G.ReplaceAllUses(invoke, result);
    }
    G.Remove(invoke);
    auto origin = m_origin.find(invoke);
    std::optional<std::pair<JMethod*, u32>> from;
    if (origin != m_origin.end())
        from = origin->second;
    auto call = [&](BlockId into, Op op, JMethod* target, JClass* narrow = nullptr, bool exact = false) {
        std::vector<ValueId> ops = args;
        if (narrow && (!G.StampOf(recv).klass || (exact ? U.IsAssignable(narrow, G.StampOf(recv).klass)
                                                       : narrow != G.StampOf(recv).klass &&
                                                             U.IsAssignable(narrow, G.StampOf(recv).klass)))) {
            // The arm's receiver carries what the class test proved, for the code inlined there.
            ValueId pi = G.Append(into, Op::Pi, Type::Ref, {recv});
            G.V(pi).bci = inv.bci;
            Stamp st = G.StampOf(recv);
            st.klass = narrow;
            st.flags = u8((st.flags & ~Stamp::Exact) | Stamp::NonNull | (exact ? Stamp::Exact : 0));
            G.StampOf(pi) = st;
            ops[0] = pi;
        }
        ValueId c = G.Append(into, op, inv.type, ops, reinterpret_cast<u64>(target));
        G.V(c).bci = inv.bci;
        if (from)
            m_origin[c] = *from;
        G.StampOf(c) = resultStamp;
        std::vector<ValueId> out;
        if (result != NoIndex)
            out.push_back(c);
        ValueId j = G.Terminate(into, Op::Jump, {}, {{post, out}});
        G.V(j).bci = inv.bci;
        return c;
    };
    std::vector<BlockId> arms;
    for (JMethod* t : targets) {
        BlockId a = G.NewBlock();
        G.B(a).bci = inv.bci;
        JClass* only = nullptr;
        u32 classes = 0;
        for (auto& [k, target] : cands)
            if (target == t) {
                only = k;
                ++classes;
            }
        ValueId c = classes == 1 ? call(a, Op::InvokeSpecial, t, only, true) : call(a, Op::InvokeSpecial, t, t->owner);
        bool profiled = seen.empty();
        for (auto& [k, target] : cands)
            profiled |= target == t && std::find(seen.begin(), seen.end(), k) != seen.end();
        if (profiled)
            sites.push_back(c);
        else
            m_unprofiled.insert(c);
        arms.push_back(a);
    }
    BlockId fallback = G.NewBlock();
    G.B(fallback).bci = inv.bci;
    m_fallbacks.insert(call(fallback, inv.op, m));
    BlockId cur = b;
    for (usize i = 0; i < cands.size(); ++i) {
        ValueId test = G.Append(cur, Op::ClassIs, Type::Bool, {recv}, reinterpret_cast<u64>(cands[i].first));
        G.V(test).bci = inv.bci;
        BlockId arm = arms[std::find(targets.begin(), targets.end(), cands[i].second) - targets.begin()];
        BlockId next = fallback;
        if (i + 1 < cands.size()) {
            next = G.NewBlock();
            G.B(next).bci = inv.bci;
        }
        ValueId br = G.Terminate(cur, Op::Branch, std::span<const ValueId>(&test, 1), {{arm, {}}, {next, {}}});
        G.V(br).bci = inv.bci;
        cur = next;
    }
    ++m_stats.guarded;
    return true;
}

// An access through a VarHandle of a known class: a class test, then a direct call of the implementation's static
// method of the same name (what the runtime would run), with the generic access kept for any other handle.
bool Inliner::VarHandleAccess(ValueId invoke, std::vector<ValueId>& sites) {
    const Value inv = G.V(invoke);
    if (inv.op != Op::InvokeHandle || m_handles.count(invoke))
        return false;
    auto* m = inv.Ptr<JMethod>();
    const SymbolTable& sym = U.Symbols();
    if (m->owner->name != U.Names().javaLangInvokeVarHandle || inv.operandCount == 0)
        return false;
    ValueId recv = G.Operand(invoke, 0), from = recv;
    while (G.V(from).op == Op::NullCheck || G.V(from).op == Op::Pi)
        from = G.Operand(from, 0);
    const Value& src = G.V(from);
    // The handle's class when a static final names it, else every handle class that implements the access.
    std::vector<JClass*> classes;
    if (src.op == Op::GetStatic && src.Ptr<JField>()->IsFinal() && O.varHandleClass)
        if (JClass* k = O.varHandleClass(src.Ptr<JField>()))
            classes.push_back(k);
    if (classes.empty() && O.receivers)
        for (auto& [k, unused] : O.receivers(m->owner, m, 64))
            classes.push_back(k);
    // Only signatures that match without boxing: references pass as they are.
    auto implementation = [&](JClass* k) -> JMethod* {
        JMethod* target = nullptr;
        for (JClass* c = k; c && !target; c = c->super)
            for (JMethod& cand : c->methods)
                if (cand.name == m->name && cand.IsStatic() && cand.info && cand.info->code &&
                    sym.Str(cand.desc).starts_with("(Ljava/lang/invoke/VarHandle;")) {
                    target = &cand;
                    break;
                }
        if (!target)
            return nullptr;
        MethodDescIterator want(sym.Str(target->desc));
        TypeDesc wt;
        want.Next(wt);
        for (u32 i = 1; i < inv.operandCount; ++i)
            if (!want.Next(wt) || FromBasicType(wt.type) != G.V(G.Operand(invoke, i)).type)
                return nullptr;
        if (want.Next(wt) || FromBasicType(want.Return().type) != inv.type)
            return nullptr;
        return target;
    };
    std::vector<std::pair<JClass*, JMethod*>> arms;
    for (JClass* k : classes)
        if (JMethod* t = implementation(k))
            arms.push_back({k, t});
    if (arms.empty() || arms.size() > 4)
        return false;
    std::vector<ValueId> args;
    for (u32 i = 0; i < inv.operandCount; ++i)
        args.push_back(G.Operand(invoke, i));
    Stamp resultStamp = G.StampOf(invoke);
    BlockId b = inv.block;
    BlockId post = SplitAfter(invoke);
    G.B(post).bci = inv.bci;
    ValueId result = NoIndex;
    if (inv.type != Type::Void) {
        result = G.AddParam(post, inv.type);
        G.StampOf(result) = resultStamp;
        G.ReplaceAllUses(invoke, result);
    }
    G.Remove(invoke);
    auto origin = m_origin.find(invoke);
    auto call = [&](BlockId into, Op op, JMethod* t) {
        ValueId c = G.Append(into, op, inv.type, args, reinterpret_cast<u64>(t));
        G.V(c).bci = inv.bci;
        if (origin != m_origin.end())
            m_origin[c] = origin->second;
        G.StampOf(c) = resultStamp;
        std::vector<ValueId> out;
        if (result != NoIndex)
            out.push_back(c);
        ValueId j = G.Terminate(into, Op::Jump, {}, {{post, out}});
        G.V(j).bci = inv.bci;
        return c;
    };
    // A chain of class tests, each leading to its implementation; the generic call takes what is left.
    BlockId test = b;
    for (auto [k, target] : arms) {
        BlockId arm = G.NewBlock(), next = G.NewBlock();
        G.B(arm).bci = G.B(next).bci = inv.bci;
        ValueId pi = G.Append(arm, Op::Pi, Type::Ref, {recv});
        G.V(pi).bci = inv.bci;
        G.StampOf(pi) = Stamp{k, Stamp::NonNull | Stamp::Exact};
        args[0] = pi;
        sites.push_back(call(arm, Op::InvokeStatic, target));
        ValueId is = G.Append(test, Op::ClassIs, Type::Bool, {recv}, reinterpret_cast<u64>(k));
        G.V(is).bci = inv.bci;
        ValueId br = G.Terminate(test, Op::Branch, std::span<const ValueId>(&is, 1), {{arm, {}}, {next, {}}});
        G.V(br).bci = inv.bci;
        test = next;
    }
    args[0] = recv;
    m_handles.insert(call(test, Op::InvokeHandle, m));
    ++m_stats.guarded;
    return true;
}

InlineStats Inliner::Run() {
    m_budget = O.maxGrowth;
    if (O.growthFactor || O.sizeLimit) {
        u32 size = 0;
        for (BlockId b : G.ReversePostOrder())
            G.ForEachValue(b, [&](ValueId) { ++size; });
        if (O.growthFactor)
            m_budget = std::min(O.maxGrowth, std::max(O.minGrowth, size * O.growthFactor));
        if (O.sizeLimit)
            m_budget = std::min(m_budget, O.sizeLimit > size ? O.sizeLimit - size : 0);
    }
    Check("entering the inliner", G.Method());
    for (u32 round = 0; round < O.rounds + ExtraLeafRounds; ++round) {
        m_round = round;
        std::vector<ValueId> sites;
        std::vector<BlockId> rpo = G.ReversePostOrder();
        for (BlockId b : rpo)
            G.ForEachValue(b, [&](ValueId v) {
                if (IsInvoke(G.V(v).op) && !InTryBlock(v) && !m_unprofiled.count(v) && (!O.sites || O.sites(b)))
                    sites.push_back(v);
            });
        std::vector<u8> cold = ColdBlocks(rpo);
        std::vector<u8> loops = O.loopsAreHot ? LoopBlocks(G) : std::vector<u8>();
        // Calls on the way to a throw, such as building its message, stay calls unless the profile saw them run.
        auto freq = [&](ValueId v) -> i64 {
            if (!O.frequency)
                return -1;
            auto it = m_origin.find(v);
            auto [method, bci] = it != m_origin.end() ? it->second : std::pair{G.Method(), G.V(v).bci};
            return O.frequency(method, bci);
        };
        std::erase_if(sites, [&](ValueId v) {
            if (!cold[G.V(v).block])
                return false;
            i64 f = freq(v);
            m_frequency[v] = f;
            if (f > 0)
                return false;
            Trace(G.V(v).Ptr<JMethod>(), "throw path", 0);
            return true;
        });
        if (O.frequency) {
            std::vector<std::pair<i64, ValueId>> ranked;
            for (ValueId v : sites) {
                // A call that never ran while profiled may just not have been reached yet, so it goes last.
                i64 f = freq(v);
                ranked.push_back({f < 0 ? 1 : f, v});
                m_frequency[v] = f;
            }
            std::stable_sort(ranked.begin(), ranked.end(), [](auto& a, auto& b) { return a.first > b.first; });
            sites.clear();
            for (auto& [f, v] : ranked)
                sites.push_back(v);
        }
        u32 before = m_stats.inlined;
        for (usize i = 0; i < sites.size(); ++i) {
            ValueId v = sites[i];
            ProfileReceiver(v);
            JMethod* m = Target(v);
            if (!m) {
                JMethod* r = G.V(v).Ptr<JMethod>();
                if (VarHandleAccess(v, sites))
                    Check("var handle access", r);
                else if (GuardedDispatch(v, sites))
                    Check("guarded dispatch", r);
                continue;
            }
            // A call of a method already on its chain of inlined frames stays a call: each level of recursion would
            // multiply the code by the number of targets every guarded call in it has.
            bool recursive = m == G.Method();
            for (u32 f = G.InlineOf(v); f && !recursive; f = G.inlineFrames[f - 1].parent)
                recursive = G.inlineFrames[f - 1].method == m;
            if (recursive) {
                Trace(m, "recursive", 0);
                continue;
            }
            auto fit = m_frequency.find(v);
            bool hot = fit != m_frequency.end() && (fit->second >= O.hotCount || (fit->second < 0 && O.unknownIsHot));
            hot |= O.loopsAreHot && G.V(v).block < loops.size() && loops[G.V(v).block];
            auto callee = Callee(m, hot);
            if (!callee || callee->B(callee->Entry()).params.size() != G.OperandCount(v))
                continue;
            // A call the profile never reached, from code entered in the middle of a loop: a callee with loops of
            // its own is better compiled on its own than grown into that code.
            if (fit != m_frequency.end() && fit->second < 0 && HasLoop(*callee)) {
                Trace(m, "unprofiled loop", 0);
                continue;
            }
            static const char* dump = std::getenv("RIFT_VERIFY_DUMP");
            std::string before = dump && !m_broken && U.Symbols().Str(m->name) == dump ? HIR::Print(G) : std::string();
            InlineAt(v, *callee);
            Check("inlining", m);
            if (m_broken && !before.empty()) {
                FILE* f = std::fopen("verify-dump.txt", "w");
                std::fprintf(f, "=== callee\n%s\n=== before\n%s\n=== after\n%s\n", HIR::Print(*callee).c_str(), before.c_str(),
                             HIR::Print(G).c_str());
                std::fclose(f);
            }
        }
        if (m_stats.inlined == before)
            break;
        PipelineStats st;
        Optimize(G, st);
        Check("optimizing after inlining", G.Method());
    }
    // Virtual calls with one possible target that stayed calls become direct calls: no inline cache or vtable load,
    // and a native target is called straight. Receivers are null-checked before every invoke.
    for (BlockId b : G.ReversePostOrder())
        G.ForEachValue(b, [&](ValueId v) {
            Value& x = G.V(v);
            if (x.op != Op::InvokeVirtual && x.op != Op::InvokeInterface)
                return;
            if (JMethod* t = Target(v); t && !t->IsAbstract()) {
                G.V(v).op = Op::InvokeSpecial;
                G.V(v).aux = reinterpret_cast<u64>(t);
            }
        });
    return m_stats;
}

} // namespace

InlineStats Inline(Graph& g, const InlineOptions& options) {
    Inliner in(g, options);
    return in.Run();
}

} // namespace Rift::Opt
