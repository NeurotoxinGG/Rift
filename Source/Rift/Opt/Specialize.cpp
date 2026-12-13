#include "Rift/Opt/Specialize.h"

#include "Rift/Analysis/Dominators.h"
#include "Rift/HIR/Graph.h"
#include "Rift/HIR/GraphBuilder.h"
#include "Rift/Opt/Pipeline.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace Rift::Opt {

using namespace HIR;

namespace {

constexpr u32 MaxDepth = 4;

bool Dispatching(const Value& x) {
    if (x.op == Op::InvokeInterface)
        return true;
    if (x.op != Op::InvokeVirtual)
        return false;
    auto* m = x.Ptr<JMethod>();
    return !m->IsFinal() && !m->IsPrivate() && !m->owner->IsFinal();
}

ValueId Strip(const Graph& g, ValueId v) {
    while (g.V(v).op == Op::NullCheck || g.V(v).op == Op::Pi || g.V(v).op == Op::CheckCast)
        v = g.Operand(v, 0);
    return v;
}

i32 EntryIndex(const Graph& g, ValueId v) {
    const auto& params = g.B(g.Entry()).params;
    auto it = std::find(params.begin(), params.end(), v);
    return it == params.end() ? -1 : i32(it - params.begin());
}

} // namespace

Specializer::Specializer(Universe& u, SpecializeOptions options) : U(u), O(std::move(options)) {}

Specializer::~Specializer() = default;

// Whether start decides a dispatch in a loop of the method: a virtual call on it or on an element of it, a class test,
// or the same in a method it is passed on to. With loads, also collects the final reference fields read from start
// itself, and with fields the fields of it the callees it is passed to dispatch on.
bool Specializer::Decides(const Graph& G, ValueId start, JMethod* m, u32 depth, const std::vector<u8>& loopBlocks,
                          std::vector<ValueId>* loads, std::vector<JField*>* fields) {
    auto inLoop = [&](ValueId v) { return loopBlocks[G.V(v).block] != 0; };
    std::vector<std::pair<ValueId, bool>> work{{start, true}}; // a value and whether it is start itself
    std::vector<u8> seen(G.ValueCount(), 0);
    seen[start] = 1;
    bool useful = false;
    while (!work.empty()) {
        auto [v, self] = work.back();
        work.pop_back();
        auto push = [&](ValueId u, bool s) {
            if (!(seen[u] & (s ? 2 : 1))) {
                seen[u] |= s ? 2 : 1;
                work.push_back({u, s});
            }
        };
        G.ForEachUse(v, [&](ValueId user, u32 k) {
            const Value& x = G.V(user);
            switch (x.op) {
            case Op::Pi:
            case Op::NullCheck:
            case Op::CheckCast:
                push(user, self);
                break;
            case Op::ArrayLoad:
                if (k == 0 && x.type == Type::Ref)
                    push(user, false);
                break;
            case Op::GetField: {
                auto* f = x.Ptr<JField>();
                if (self && loads && k == 0 && x.type == Type::Ref && f->IsFinal() && !f->IsStatic())
                    loads->push_back(user);
                break;
            }
            case Op::ClassIs:
            case Op::InstanceOf:
                useful |= inLoop(user);
                break;
            case Op::InvokeVirtual:
            case Op::InvokeInterface:
            case Op::InvokeStatic:
            case Op::InvokeSpecial: {
                if (Dispatching(x)) {
                    useful |= k == 0 && inLoop(user);
                    break;
                }
                // A call with one target, such as a private method's, passes what it learns on.
                if (x.Ptr<JMethod>() == m)
                    break;
                const Facts& cf = FactsOf(x.Ptr<JMethod>(), depth + 1);
                if (k < cf.uses.size()) {
                    useful |= cf.uses[k].self;
                    if (self && fields)
                        fields->insert(fields->end(), cf.uses[k].fields.begin(), cf.uses[k].fields.end());
                }
                break;
            }
            default:
                if (IsTerminator(x.op))
                    for (const Edge& e : G.B(x.block).succs)
                        if (k >= e.argBegin && k < u32(e.argBegin) + e.argCount)
                            push(G.B(e.target).params[k - e.argBegin], self);
                break;
            }
        });
    }
    return useful;
}

const Specializer::Facts& Specializer::FactsOf(JMethod* m, u32 depth) {
    // Too deep counts as dispatching on nothing, without deciding for shallower calls.
    static const Facts none;
    if (depth > MaxDepth) {
        auto it = m_facts.find(m);
        return it != m_facts.end() ? it->second : none;
    }
    auto [it, fresh] = m_facts.try_emplace(m);
    Facts& f = it->second;
    // A method still being looked at (recursion) counts as dispatching on nothing.
    if (!fresh)
        return f;
    if (!m->info || !m->info->code || m->IsNative() || m->IsAbstract() || (O.allow && !O.allow(m)))
        return f;
    std::string err;
    auto g = BuildGraph(U, m, {}, err);
    if (!g)
        return f;
    PipelineStats st;
    Optimize(*g, st);
    const Graph& G = *g;
    // Only dispatches in loops repay a copy: the method runs them many times per call.
    Analysis::Dominators dom(G);
    Analysis::LoopInfo loops(G, dom);
    std::vector<u8> loopBlocks(G.BlockCount(), 0);
    for (BlockId b = 0; b < G.BlockCount(); ++b)
        loopBlocks[b] = loops.Depth(b) > 0;
    const auto& params = G.B(G.Entry()).params;
    std::vector<ParamUse> uses(params.size());
    std::vector<JClass*> known(params.size(), nullptr);
    for (u32 i = 0; i < params.size(); ++i) {
        ValueId p = params[i];
        if (G.V(p).type != Type::Ref)
            continue;
        const Stamp& s = G.StampOf(p);
        if (s.klass && s.IsExact())
            known[i] = s.klass;
        std::vector<ValueId> loads;
        std::vector<JField*> fields;
        uses[i].self = Decides(G, p, m, depth, loopBlocks, &loads, &fields);
        for (ValueId l : loads) {
            auto* fl = G.V(l).Ptr<JField>();
            // Classes the whole program already pins down need no copy.
            if (std::find(fields.begin(), fields.end(), fl) == fields.end() && !(U.exactField && U.exactField(fl)) &&
                Decides(G, l, m, depth, loopBlocks, nullptr, nullptr))
                fields.push_back(fl);
        }
        std::sort(fields.begin(), fields.end());
        fields.erase(std::unique(fields.begin(), fields.end()), fields.end());
        uses[i].fields = std::move(fields);
    }
    f.uses = std::move(uses);
    f.known = std::move(known);
    return f;
}

const std::vector<std::pair<JField*, u32>>& Specializer::StoresOf(JMethod* constructor) {
    auto [it, fresh] = m_stores.try_emplace(constructor);
    if (!fresh || !constructor->info || !constructor->info->code)
        return it->second;
    std::string err;
    auto g = BuildGraph(U, constructor, {}, err);
    if (!g)
        return it->second;
    PipelineStats st;
    Optimize(*g, st);
    const auto& params = g->B(g->Entry()).params;
    std::vector<std::pair<JField*, u32>> out;
    std::vector<JField*> bad;
    for (BlockId b : g->ReversePostOrder())
        g->ForEachValue(b, [&](ValueId v) {
            const Value& x = g->V(v);
            if (x.op != Op::PutField)
                return;
            auto* f = x.Ptr<JField>();
            i32 from = EntryIndex(*g, Strip(*g, g->Operand(v, 1)));
            bool again = std::find_if(out.begin(), out.end(), [&](auto& p) { return p.first == f; }) != out.end();
            if (!f->IsFinal() || g->V(g->Operand(v, 1)).type != Type::Ref || Strip(*g, g->Operand(v, 0)) != params[0] ||
                from < 0 || again)
                bad.push_back(f);
            else
                out.push_back({f, u32(from)});
        });
    std::erase_if(out, [&](auto& p) { return std::find(bad.begin(), bad.end(), p.first) != bad.end(); });
    return it->second = std::move(out);
}

// The one exact class field f of object holds, when the code shows it: the store that initialized a new object, the
// argument its constructor stored, or what this copy's callers promised of its parameter.
JClass* Specializer::FieldClass(const Graph& g, ValueId object, JField* f) {
    ValueId o = Strip(g, object);
    if (g.V(o).op == Op::New) {
        JClass* k = nullptr;
        u32 stores = 0;
        for (BlockId b : g.ReversePostOrder())
            g.ForEachValue(b, [&](ValueId v) {
                const Value& x = g.V(v);
                ValueId from = NoIndex;
                if (x.op == Op::PutField && x.Ptr<JField>() == f && Strip(g, g.Operand(v, 0)) == o) {
                    from = g.Operand(v, 1);
                } else if (x.op == Op::InvokeSpecial && x.operandCount && Strip(g, g.Operand(v, 0)) == o &&
                           U.Symbols().Str(x.Ptr<JMethod>()->name) == "<init>") {
                    for (auto& [field, index] : StoresOf(x.Ptr<JMethod>()))
                        if (field == f && index < x.operandCount)
                            from = g.Operand(v, index);
                    if (from == NoIndex)
                        return;
                } else {
                    return;
                }
                ++stores;
                const Stamp& s = g.StampOf(from);
                k = s.klass && s.IsExact() ? s.klass : nullptr;
            });
        return stores == 1 ? k : nullptr;
    }
    i32 index = EntryIndex(g, o);
    auto it = m_of.find(g.Method());
    if (index < 0 || it == m_of.end() || u32(index) >= it->second.args.size())
        return nullptr;
    for (auto& [field, k] : it->second.args[index].fields)
        if (field == f)
            return k;
    return nullptr;
}

JMethod* Specializer::CopyFor(JMethod* m, const std::vector<ArgFacts>& args) {
    auto key = std::make_pair(m, args);
    if (auto it = m_index.find(key); it != m_index.end())
        return it->second;
    u32& count = m_perMethod[m];
    if (count >= O.maxPerMethod || m_copies.size() >= O.maxCopies)
        return nullptr;
    // What the analysis knows of the other parameters holds for the copy too.
    std::vector<JClass*> params(args.size(), nullptr);
    for (u32 i = 0; i < args.size(); ++i)
        params[i] = args[i].exact ? args[i].exact : U.exactParam ? U.exactParam(m, i) : nullptr;
    JMethod& c = m_copies.emplace_back(*m);
    c.clone = u16(++count);
    c.jni = nullptr;
    m_index.emplace(key, &c);
    m_of.emplace(&c, Copy{m, args, std::move(params)});
    static const bool trace = std::getenv("RIFT_SPECIALIZE_TRACE") != nullptr;
    if (trace) {
        auto name = [&](const JClass* k) { return std::string(U.Symbols().Str(k->name)); };
        std::string s;
        for (const ArgFacts& a : args) {
            s += a.exact ? " " + name(a.exact) : " -";
            for (auto& [f, k] : a.fields)
                s += "{" + std::string(U.Symbols().Str(f->name)) + ":" + name(k) + "}";
        }
        std::fprintf(stderr, "[specialize] %s.%s%s #%u:%s\n", name(m->owner).c_str(),
                     std::string(U.Symbols().Str(m->name)).c_str(), std::string(U.Symbols().Str(m->desc)).c_str(),
                     c.clone, s.c_str());
    }
    return &c;
}

u32 Specializer::Run(Graph& g) {
    u32 n = 0;
    if (O.root && !m_of.count(g.Method()) && !O.root(g.Method()))
        return n;
    std::vector<ArgFacts> args;
    for (BlockId b : g.ReversePostOrder())
        g.ForEachValue(b, [&](ValueId v) {
            const Value& x = g.V(v);
            if (x.op != Op::InvokeStatic && x.op != Op::InvokeSpecial)
                return;
            auto* m = x.Ptr<JMethod>();
            if (m->clone || !m->info || !m->info->code || m->IsNative() || m->IsAbstract() ||
                m->info->code->bytecode.size() > O.maxBytecode || (O.allow && !O.allow(m)))
                return;
            // Cheap tests first: an argument with an exact class, or a call from a copy that knows fields.
            bool any = m_of.count(g.Method()) != 0;
            for (u32 i = 0; i < g.OperandCount(v) && !any; ++i) {
                const Stamp& s = g.StampOf(g.Operand(v, i));
                any = s.klass && s.IsExact() && g.V(g.Operand(v, i)).type == Type::Ref;
                any |= g.V(Strip(g, g.Operand(v, i))).op == Op::New;
            }
            if (!any)
                return;
            const Facts& f = FactsOf(m, 0);
            args.assign(g.OperandCount(v), ArgFacts{});
            any = false;
            for (u32 i = 0; i < args.size() && i < f.uses.size(); ++i) {
                ValueId a = g.Operand(v, i);
                if (g.V(a).type != Type::Ref)
                    continue;
                const ParamUse& u = f.uses[i];
                const Stamp& s = g.StampOf(a);
                if (u.self && s.klass && s.IsExact() && s.klass != f.known[i])
                    args[i].exact = s.klass;
                for (JField* fl : u.fields)
                    if (JClass* k = FieldClass(g, a, fl))
                        args[i].fields.push_back({fl, k});
                any |= !args[i].Empty();
            }
            if (!any)
                return;
            // A copy calling itself with what it was made for stays in itself.
            auto self = m_of.find(g.Method());
            if (self != m_of.end() && self->second.original == m && self->second.args == args) {
                g.V(v).aux = reinterpret_cast<u64>(g.Method());
                return;
            }
            if (JMethod* c = CopyFor(m, args)) {
                g.V(v).aux = reinterpret_cast<u64>(c);
                ++n;
            }
        });
    return n;
}

u32 Specializer::Apply(Graph& g) const {
    auto it = m_of.find(g.Method());
    if (it == m_of.end())
        return 0;
    const Copy& c = it->second;
    u32 n = 0;
    for (BlockId b : g.ReversePostOrder())
        g.ForEachValue(b, [&](ValueId v) {
            const Value& x = g.V(v);
            if (x.op != Op::GetField)
                return;
            i32 index = EntryIndex(g, Strip(g, g.Operand(v, 0)));
            if (index < 0 || u32(index) >= c.args.size())
                return;
            for (auto& [f, k] : c.args[index].fields) {
                Stamp& s = g.StampOf(v);
                if (f != x.Ptr<JField>() || (s.klass == k && s.IsExact()) || (s.klass && !U.IsAssignable(k, s.klass)))
                    continue;
                s.klass = k;
                s.flags |= Stamp::Exact;
                ++n;
            }
        });
    return n;
}

JMethod* Specializer::Next() { return m_handed < m_copies.size() ? &m_copies[m_handed++] : nullptr; }

const std::vector<JClass*>& Specializer::ParamsOf(const JMethod* copy) const { return m_of.at(copy).params; }

JMethod* Specializer::Original(const JMethod* m) const {
    auto it = m_of.find(m);
    return it != m_of.end() ? it->second.original : const_cast<JMethod*>(m);
}

} // namespace Rift::Opt
