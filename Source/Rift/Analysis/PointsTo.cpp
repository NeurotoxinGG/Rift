#include "Rift/Analysis/PointsTo.h"

#include "Rift/HIR/GraphBuilder.h"
#include "Rift/Opt/Pipeline.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>
#include <iterator>
#include <unordered_map>
#include <unordered_set>

namespace Rift::Analysis {

using namespace HIR;

namespace {

struct Node {
    std::vector<u32> types;
    std::vector<u32> pending;
    std::vector<u32> succs;
    std::vector<u32> observers;
    JClass* filter = nullptr;
    JClass* declared = nullptr;
    u32 cone = NoIndex;
    bool queued = false;
    bool isCone = false;
};

// Sets larger than this collapse to every instantiated subtype of the node's declared type.
constexpr usize SaturationLimit = 40;

enum class SiteKind : u8 { Virtual, ArrayLoad, ArrayStore, UnsafeLoad, UnsafeStore, ArrayCopy };

struct Site {
    SiteKind kind;
    u32 a;
    u32 b;
};

struct CallSite {
    JMethod* resolved;
    std::vector<u32> args;
    u32 result;
    std::vector<JMethod*> targets;
    ReachableMethod* method;
    ValueId value;
};

bool IsRefArray(const JClass* c) { return c->IsArray() && c->component && !c->component->isPrimitive; }

} // namespace

struct PointsTo::State {
    explicit State(Universe& universe) : u(universe), sym(universe.Symbols()) {
        thrown = NewNode(u.Lookup("java/lang/Throwable"));
        unsafe = NewNode(nullptr, u.Object());
    }

    Universe& u;
    SymbolTable& sym;
    std::vector<Node> nodes;
    std::vector<Site> sites;
    std::vector<CallSite> calls;
    std::unordered_set<u64> edges;
    std::vector<u32> work;
    std::unordered_map<JMethod*, ReachableMethod*> methodIndex;
    std::vector<std::unique_ptr<ReachableMethod>> methods;
    std::vector<ReachableMethod*> toBuild;
    std::vector<u32> fieldNodes;
    std::unordered_map<u32, u32> elemNodes;
    std::vector<std::pair<JClass*, u32>> declared;
    std::unordered_map<u32, u32> declaredIndex;
    std::vector<u8> instantiated;
    std::vector<JClass*> instantiatedList;
    std::vector<u8> initialized;
    std::unordered_set<u32> unsafeFields;
    std::unordered_set<JMethod*> nativeSet;
    std::vector<JMethod*> natives;
    std::vector<std::string> errors;
    std::unordered_map<u32, std::vector<u8>> assignable;
    u32 saturated = 0;
    u32 thrown;
    u32 unsafe;
    u64 propagations = 0;
    u32 buildFailures = 0;

    JClass* ClassOf(u32 id) const { return u.Classes()[id]; }

    u32 NewNode(JClass* filter, JClass* declaredType = nullptr) {
        nodes.emplace_back();
        nodes.back().filter = filter;
        nodes.back().declared = filter ? filter : declaredType;
        return u32(nodes.size() - 1);
    }

    u32 Rep(u32 n) const { return n != NoIndex && nodes[n].cone != NoIndex ? nodes[n].cone : n; }

    bool Assignable(JClass* c, JClass* to) {
        auto& cache = assignable[to->id];
        if (cache.size() <= c->id)
            cache.resize(usize(c->id) + 1, 0);
        u8& e = cache[c->id];
        if (!e)
            e = u.IsAssignable(c, to) ? 1 : 2;
        return e == 1;
    }

    void Saturate(u32 n) {
        u32 cone = Declared(nodes[n].declared);
        if (cone == n)
            return;
        Node& node = nodes[n];
        node.cone = cone;
        std::vector<u32> succs = std::move(node.succs), observers = std::move(node.observers);
        node.types = {};
        node.pending = {};
        node.succs = {};
        node.observers = {};
        ++saturated;
        for (u32 to : succs)
            AddEdge(cone, to);
        for (u32 o : observers)
            Observe(cone, o);
    }

    void Add(u32 n, std::span<const u32> types) {
        if (n == NoIndex || types.empty() || nodes[n].cone != NoIndex)
            return;
        std::vector<u32> fresh;
        {
            const Node& node = nodes[n];
            for (u32 t : types)
                if ((!node.filter || Assignable(ClassOf(t), node.filter)) &&
                    !std::binary_search(node.types.begin(), node.types.end(), t))
                    fresh.push_back(t);
        }
        if (fresh.empty())
            return;
        Node& node = nodes[n];
        std::vector<u32> merged;
        merged.reserve(node.types.size() + fresh.size());
        std::merge(node.types.begin(), node.types.end(), fresh.begin(), fresh.end(), std::back_inserter(merged));
        node.types = std::move(merged);
        if (node.pending.empty()) {
            node.pending = std::move(fresh);
        } else {
            std::vector<u32> p;
            std::merge(node.pending.begin(), node.pending.end(), fresh.begin(), fresh.end(), std::back_inserter(p));
            node.pending = std::move(p);
        }
        if (!node.queued) {
            node.queued = true;
            work.push_back(n);
        }
        if (node.types.size() > SaturationLimit && !node.isCone)
            Saturate(n);
    }

    void AddOne(u32 n, JClass* c) {
        u32 id = c->id;
        Add(n, std::span<const u32>(&id, 1));
    }

    void AddEdge(u32 from, u32 to) {
        from = Rep(from);
        if (from == NoIndex || to == NoIndex || from == to || nodes[to].cone != NoIndex)
            return;
        if (!edges.insert(u64(from) << 32 | to).second)
            return;
        nodes[from].succs.push_back(to);
        if (!nodes[from].types.empty()) {
            std::vector<u32> copy = nodes[from].types;
            Add(to, copy);
        }
    }

    void Observe(u32 node, u32 site) {
        node = Rep(node);
        if (node == NoIndex)
            return;
        nodes[node].observers.push_back(site);
        if (!nodes[node].types.empty()) {
            std::vector<u32> copy = nodes[node].types;
            HandleSite(site, node, copy);
        }
    }

    u32 NewSite(SiteKind kind, u32 a, u32 b = NoIndex) {
        sites.push_back({kind, a, b});
        return u32(sites.size() - 1);
    }

    u32 FieldNode(JField* f) {
        if (fieldNodes.size() <= f->id)
            fieldNodes.resize(usize(f->id) + 1, NoIndex);
        if (fieldNodes[f->id] != NoIndex)
            return fieldNodes[f->id];
        JClass* type = u.FromDescriptor(sym.Str(f->desc));
        u32 n = NewNode(type);
        fieldNodes[f->id] = n;
        if (f->IsStatic() && f->info && f->info->constantValue && type && type->name == u.Names().javaLangString)
            Instantiate(type), AddOne(n, type);
        return n;
    }

    u32 ElemNode(JClass* arr) {
        if (auto it = elemNodes.find(arr->id); it != elemNodes.end())
            return it->second;
        u32 n = NewNode(arr->component);
        elemNodes.emplace(arr->id, n);
        return n;
    }

    u32 Declared(JClass* c) {
        if (!c)
            c = u.Object();
        if (auto it = declaredIndex.find(c->id); it != declaredIndex.end())
            return it->second;
        u32 n = NewNode(nullptr, c);
        nodes[n].isCone = true;
        declaredIndex.emplace(c->id, n);
        declared.push_back({c, n});
        std::vector<u32> types;
        for (JClass* k : instantiatedList)
            if (Assignable(k, c))
                types.push_back(k->id);
        std::sort(types.begin(), types.end());
        Add(n, types);
        return n;
    }

    void Initialize(JClass* c) {
        if (!c || c->IsArray() || c->isPrimitive)
            return;
        if (initialized.size() <= c->id)
            initialized.resize(usize(c->id) + 1, 0);
        if (initialized[c->id])
            return;
        initialized[c->id] = 1;
        Initialize(c->super);
        if (JMethod* clinit = c->DeclaredMethod(u.Names().clinit, sym.Intern("()V")))
            Reach(clinit);
    }

    void Instantiate(JClass* c) {
        if (!c)
            return;
        if (instantiated.size() <= c->id)
            instantiated.resize(usize(c->id) + 1, 0);
        if (instantiated[c->id])
            return;
        instantiated[c->id] = 1;
        instantiatedList.push_back(c);
        Initialize(c);
        for (auto [d, n] : std::vector(declared))
            if (Assignable(c, d))
                AddOne(n, c);
        if (!c->IsArray() && c != u.Object()) {
            JMethod* base = u.Object()->DeclaredMethod(sym.Intern("finalize"), sym.Intern("()V"));
            JMethod* fin = base ? u.LookupVirtual(c, base) : nullptr;
            if (fin && fin->owner != u.Object() && !fin->IsAbstract()) {
                ReachableMethod* rm = Reach(fin);
                AddOne(rm->params[0], c);
            }
        }
    }

    ReachableMethod* Reach(JMethod* m) {
        if (auto it = methodIndex.find(m); it != methodIndex.end())
            return it->second;
        auto rm = std::make_unique<ReachableMethod>();
        rm->method = m;
        std::string_view desc = sym.Str(m->desc);
        if (!m->IsStatic())
            rm->params.push_back(NewNode(nullptr, m->owner));
        MethodDescIterator it(desc);
        TypeDesc t;
        while (it.Next(t))
            rm->params.push_back(IsReference(t.type) ? NewNode(u.FromDescriptor(t.text)) : NoIndex);
        TypeDesc r = it.Return();
        if (IsReference(r.type))
            rm->ret = NewNode(nullptr, u.FromDescriptor(r.text));
        ReachableMethod* p = rm.get();
        methodIndex.emplace(m, p);
        methods.push_back(std::move(rm));
        toBuild.push_back(p);
        return p;
    }

    void LinkDirect(JMethod* target, const std::vector<u32>& args, u32 result, bool receiverExact, JClass* receiver) {
        if (target->IsNative()) {
            ApplyNative(target, args, result);
            return;
        }
        if (target->IsAbstract())
            return;
        ReachableMethod* rm = Reach(target);
        for (usize i = 0; i < args.size() && i < rm->params.size(); ++i) {
            if (i == 0 && receiverExact)
                AddOne(rm->params[0], receiver);
            else
                AddEdge(args[i], rm->params[i]);
        }
        AddEdge(rm->ret, result);
    }

    void HandleSite(u32 siteIndex, u32 node, std::span<const u32> delta) {
        Site site = sites[siteIndex];
        for (u32 t : delta) {
            JClass* k = ClassOf(t);
            switch (site.kind) {
            case SiteKind::Virtual: {
                JMethod* target = u.LookupVirtual(k, calls[site.a].resolved);
                if (!target || target->IsAbstract())
                    break;
                CallSite& cs = calls[site.a];
                if (std::find(cs.targets.begin(), cs.targets.end(), target) == cs.targets.end())
                    cs.targets.push_back(target);
                std::vector<u32> args = calls[site.a].args;
                LinkDirect(target, args, calls[site.a].result, true, k);
                break;
            }
            case SiteKind::ArrayLoad:
                if (IsRefArray(k))
                    AddEdge(ElemNode(k), site.a);
                break;
            case SiteKind::ArrayStore:
                if (IsRefArray(k))
                    AddEdge(site.a, ElemNode(k));
                break;
            case SiteKind::UnsafeLoad:
                AddEdge(IsRefArray(k) ? ElemNode(k) : unsafe, site.a);
                break;
            case SiteKind::UnsafeStore:
                AddEdge(site.a, IsRefArray(k) ? ElemNode(k) : unsafe);
                break;
            case SiteKind::ArrayCopy: {
                if (!IsRefArray(k))
                    break;
                bool isSrc = node == site.a;
                std::vector<u32> others = nodes[isSrc ? site.b : site.a].types;
                for (u32 o : others) {
                    JClass* ok = ClassOf(o);
                    if (IsRefArray(ok))
                        AddEdge(ElemNode(isSrc ? k : ok), ElemNode(isSrc ? ok : k));
                }
                break;
            }
            }
        }
    }

    void ApplyNative(JMethod* m, const std::vector<u32>& args, u32 result) {
        if (nativeSet.insert(m).second)
            natives.push_back(m);
        std::string_view owner = sym.Str(m->owner->name), name = sym.Str(m->name), desc = sym.Str(m->desc);
        if (name == "clone" && owner == "java/lang/Object") {
            AddEdge(args[0], result);
            return;
        }
        if (name == "arraycopy" && owner == "java/lang/System") {
            u32 s = NewSite(SiteKind::ArrayCopy, args[0], args[2]);
            Observe(args[0], s);
            Observe(args[2], s);
            return;
        }
        if (name == "start0" && owner == "java/lang/Thread") {
            if (JMethod* run = m->owner->DeclaredMethod(sym.Intern("run"), sym.Intern("()V")))
                VirtualCall(run, {args[0]}, NoIndex);
            return;
        }
        if (owner == "jdk/internal/misc/Unsafe" && name.find("Reference") != std::string_view::npos && args.size() > 1) {
            u32 obj = args[1];
            for (usize i = 2; i < args.size(); ++i)
                if (args[i] != NoIndex) {
                    AddEdge(args[i], unsafe);
                    Observe(obj, NewSite(SiteKind::UnsafeStore, args[i]));
                }
            if (result != NoIndex)
                Observe(obj, NewSite(SiteKind::UnsafeLoad, result));
            return;
        }
        if (result != NoIndex)
            AddEdge(Declared(u.FromDescriptor(MethodDescIterator(desc).Return().text)), result);
    }

    void VirtualCall(JMethod* resolved, std::vector<u32> args, u32 result, ReachableMethod* in = nullptr,
                     ValueId value = NoIndex) {
        calls.push_back({resolved, std::move(args), result, {}, in, value});
        u32 s = NewSite(SiteKind::Virtual, u32(calls.size() - 1));
        Observe(calls.back().args[0], s);
    }

    void MarkUnsafeField(JClass* c, Symbol name) {
        for (JClass* k = c; k; k = k->super)
            for (JField& f : k->fields)
                if (f.name == name) {
                    if (unsafeFields.insert(f.id).second) {
                        u32 n = FieldNode(&f);
                        AddEdge(n, unsafe);
                        AddEdge(unsafe, n);
                    }
                    return;
                }
    }

    void Process(ReachableMethod& rm);
    void Run(const std::function<void(const PointsToStats&)>& progress);
    PointsToStats Stats() const;
};

void PointsTo::State::Process(ReachableMethod& rm) {
    JMethod* m = rm.method;
    if (m->IsNative()) {
        if (nativeSet.insert(m).second)
            natives.push_back(m);
        return;
    }
    if (!m->info || !m->info->code)
        return;
    std::string err;
    auto g = BuildGraph(u, m, {}, err);
    if (!g) {
        ++buildFailures;
        errors.push_back(std::move(err));
        AddEdge(Declared(u.FromDescriptor(MethodDescIterator(sym.Str(m->desc)).Return().text)), rm.ret);
        return;
    }
    Opt::PipelineStats ps;
    Opt::Optimize(*g, ps);
    Graph& G = *g;
    rm.nodeOf.assign(G.ValueCount(), NoIndex);
    const auto& entryParams = G.B(G.Entry()).params;
    for (usize i = 0; i < entryParams.size() && i < rm.params.size(); ++i)
        rm.nodeOf[entryParams[i]] = rm.params[i];
    std::vector<BlockId> rpo = G.ReversePostOrder();
    auto nodeOf = [&](ValueId v) { return rm.nodeOf[v]; };
    for (BlockId b : rpo) {
        if (b != G.Entry())
            for (ValueId p : G.B(b).params)
                if (G.V(p).type == Type::Ref)
                    rm.nodeOf[p] = NewNode(nullptr, G.StampOf(p).klass);
        G.ForEachValue(b, [&](ValueId v) {
            const Value& x = G.V(v);
            if (x.type != Type::Ref || x.op == Op::ConstNull)
                return;
            if (x.op == Op::NullCheck)
                rm.nodeOf[v] = rm.nodeOf[G.Operand(v, 0)];
            else
                rm.nodeOf[v] = NewNode(x.op == Op::CheckCast ? x.Ptr<JClass>() : nullptr, G.StampOf(v).klass);
        });
    }
    auto refArgs = [&](ValueId v, u32 begin, u32 count) {
        std::vector<u32> out;
        for (u32 i = begin; i < begin + count; ++i) {
            ValueId a = G.Operand(v, i);
            out.push_back(G.V(a).type == Type::Ref ? nodeOf(a) : NoIndex);
        }
        return out;
    };
    for (BlockId b : rpo) {
        G.ForEachValue(b, [&](ValueId v) {
            const Value& x = G.V(v);
            u32 n = rm.nodeOf[v];
            switch (x.op) {
            case Op::New:
                Instantiate(x.Ptr<JClass>());
                AddOne(n, x.Ptr<JClass>());
                break;
            case Op::NewArray:
                Instantiate(x.Ptr<JClass>());
                AddOne(n, x.Ptr<JClass>());
                break;
            case Op::NewMultiArray: {
                JClass* c = x.Ptr<JClass>();
                AddOne(n, c);
                for (u32 d = 0; c && c->IsArray() && d < x.operandCount; ++d, c = c->component) {
                    Instantiate(c);
                    if (d + 1 < x.operandCount && c->component) {
                        Instantiate(c->component);
                        AddOne(ElemNode(c), c->component);
                    }
                }
                break;
            }
            case Op::ConstString:
                if (JClass* s = u.Lookup(u.Names().javaLangString)) {
                    Instantiate(s);
                    AddOne(n, s);
                }
                break;
            case Op::ConstClass:
                if (JClass* c = u.Lookup(u.Names().javaLangClass)) {
                    Instantiate(c);
                    AddOne(n, c);
                }
                break;
            case Op::ConstMethodType:
                AddEdge(Declared(u.Lookup("java/lang/invoke/MethodType")), n);
                break;
            case Op::ConstMethodHandle:
                AddEdge(Declared(u.Lookup("java/lang/invoke/MethodHandle")), n);
                break;
            case Op::GetField:
            case Op::GetStatic:
                if (x.type == Type::Ref)
                    AddEdge(FieldNode(x.Ptr<JField>()), n);
                break;
            case Op::PutField:
            case Op::PutStatic: {
                ValueId val = G.Operand(v, x.op == Op::PutField ? 1 : 0);
                if (G.V(val).type == Type::Ref)
                    AddEdge(nodeOf(val), FieldNode(x.Ptr<JField>()));
                break;
            }
            case Op::ArrayLoad:
                if (x.type == Type::Ref)
                    Observe(nodeOf(G.Operand(v, 0)), NewSite(SiteKind::ArrayLoad, n));
                break;
            case Op::ArrayStore: {
                ValueId val = G.Operand(v, 2);
                if (G.V(val).type == Type::Ref)
                    Observe(nodeOf(G.Operand(v, 0)), NewSite(SiteKind::ArrayStore, nodeOf(val)));
                break;
            }
            case Op::CheckCast:
                AddEdge(nodeOf(G.Operand(v, 0)), n);
                break;
            case Op::Select:
                if (x.type == Type::Ref) {
                    AddEdge(nodeOf(G.Operand(v, 1)), n);
                    AddEdge(nodeOf(G.Operand(v, 2)), n);
                }
                break;
            case Op::ExceptionObject:
                AddEdge(thrown, n);
                break;
            case Op::Throw:
                AddEdge(nodeOf(G.Operand(v, 0)), thrown);
                break;
            case Op::Return:
                if (x.operandCount && G.V(G.Operand(v, 0)).type == Type::Ref)
                    AddEdge(nodeOf(G.Operand(v, 0)), rm.ret);
                break;
            case Op::ClassInit:
                Initialize(x.Ptr<JClass>());
                break;
            case Op::InvokeStatic:
            case Op::InvokeSpecial:
            case Op::InvokeVirtual:
            case Op::InvokeInterface:
            case Op::InvokeHandle: {
                JMethod* target = x.Ptr<JMethod>();
                std::vector<u32> args = refArgs(v, 0, x.operandCount);
                u32 result = x.type == Type::Ref ? n : NoIndex;
                std::string_view tname = sym.Str(target->name);
                if (tname == "objectFieldOffset" || tname == "findVarHandle" || tname == "findStaticVarHandle" ||
                    tname == "newUpdater") {
                    JClass* cls = nullptr;
                    Symbol field{};
                    for (u32 i = 0; i < x.operandCount; ++i) {
                        const Value& a = G.V(G.Operand(v, i));
                        if (a.op == Op::ConstClass && !cls)
                            cls = a.Ptr<JClass>();
                        else if (a.op == Op::ConstString)
                            field = Symbol{u32(a.aux)};
                    }
                    if (cls && field.id)
                        MarkUnsafeField(cls, field);
                }
                if (x.op == Op::InvokeHandle) {
                    bool varHandle = target->owner->name == u.Names().javaLangInvokeVarHandle;
                    u32 obj = NoIndex;
                    for (usize i = 1; i < args.size(); ++i) {
                        if (args[i] == NoIndex)
                            continue;
                        if (varHandle) {
                            AddEdge(args[i], unsafe);
                            if (obj == NoIndex)
                                obj = args[i];
                            else
                                Observe(obj, NewSite(SiteKind::UnsafeStore, args[i]));
                        }
                    }
                    if (result != NoIndex) {
                        if (varHandle) {
                            AddEdge(unsafe, result);
                            if (obj != NoIndex)
                                Observe(obj, NewSite(SiteKind::UnsafeLoad, result));
                        } else {
                            AddEdge(Declared(nullptr), result);
                        }
                    }
                    break;
                }
                if (x.op == Op::InvokeVirtual || x.op == Op::InvokeInterface) {
                    if (target->IsPrivate())
                        LinkDirect(target, args, result, false, nullptr);
                    else
                        VirtualCall(target, std::move(args), result, &rm, v);
                } else {
                    LinkDirect(target, args, result, false, nullptr);
                }
                break;
            }
            default:
                if (IsTerminator(x.op)) {
                    const Block& blk = G.B(b);
                    for (const Edge& e : blk.succs) {
                        const auto& params = G.B(e.target).params;
                        for (u32 i = 0; i < e.argCount; ++i) {
                            ValueId a = G.Operand(v, e.argBegin + i);
                            if (G.V(a).type == Type::Ref)
                                AddEdge(nodeOf(a), rm.nodeOf[params[i]]);
                        }
                    }
                } else if (x.type == Type::Ref && n != NoIndex && x.op != Op::NullCheck && x.op != Op::Param) {
                    AddEdge(Declared(G.StampOf(v).klass), n);
                }
                break;
            }
        });
    }
    rm.graph = std::move(g);
}

void PointsTo::State::Run(const std::function<void(const PointsToStats&)>& progress) {
    u64 tick = 0;
    while (!work.empty() || !toBuild.empty()) {
        if (!toBuild.empty()) {
            ReachableMethod* rm = toBuild.back();
            toBuild.pop_back();
            Process(*rm);
        } else {
            u32 n = work.back();
            work.pop_back();
            nodes[n].queued = false;
            std::vector<u32> delta = std::move(nodes[n].pending);
            nodes[n].pending.clear();
            ++propagations;
            for (usize i = 0; i < nodes[n].succs.size(); ++i)
                Add(nodes[n].succs[i], delta);
            for (usize i = 0; i < nodes[n].observers.size(); ++i)
                HandleSite(nodes[n].observers[i], n, delta);
        }
        if (progress && (++tick & 4095) == 0)
            progress(Stats());
    }
}

PointsToStats PointsTo::State::Stats() const {
    PointsToStats s;
    s.methods = u32(methods.size());
    for (const auto& m : methods)
        s.withCode += m->graph != nullptr;
    s.natives = u32(natives.size());
    s.buildFailures = buildFailures;
    s.instantiated = u32(instantiatedList.size());
    s.nodes = u32(nodes.size());
    s.edges = edges.size();
    for (const Node& n : nodes)
        s.typeEntries += n.types.size();
    s.propagations = propagations;
    s.saturated = saturated;
    for (const CallSite& c : calls) {
        ++s.virtualSites;
        usize t = c.targets.size();
        (t == 0 ? s.deadSites : t == 1 ? s.monomorphic : t == 2 ? s.bimorphic : s.polymorphic)++;
    }
    return s;
}

PointsTo::PointsTo(Universe& u) : m_s(std::make_unique<State>(u)) {}
PointsTo::~PointsTo() = default;

bool PointsTo::AddMain(JClass* c, std::string& error) {
    State& s = *m_s;
    JMethod* main = c->DeclaredMethod(s.sym.Intern("main"), s.sym.Intern("([Ljava/lang/String;)V"));
    if (!main || !main->IsStatic()) {
        error = "no static main(String[]) in " + std::string(s.sym.Str(c->name));
        return false;
    }
    JClass* str = s.u.Lookup(s.u.Names().javaLangString);
    JClass* arr = str ? s.u.ArrayOf(str) : nullptr;
    if (!arr) {
        error = "java/lang/String is unavailable";
        return false;
    }
    s.Initialize(c);
    ReachableMethod* rm = s.Reach(main);
    s.Instantiate(str);
    s.Instantiate(arr);
    s.AddOne(s.ElemNode(arr), str);
    s.AddOne(rm->params[0], arr);
    return true;
}

void PointsTo::AddRoot(JMethod* m) {
    State& s = *m_s;
    s.Initialize(m->owner);
    if (!m->IsStatic() && !m->owner->IsAbstract() && !m->owner->IsInterface())
        s.Instantiate(m->owner);
    ReachableMethod* rm = s.Reach(m);
    usize i = 0;
    if (!m->IsStatic())
        s.AddEdge(s.Declared(m->owner), rm->params[i++]);
    MethodDescIterator it(s.sym.Str(m->desc));
    TypeDesc t;
    for (; it.Next(t); ++i)
        if (IsReference(t.type))
            s.AddEdge(s.Declared(s.u.FromDescriptor(t.text)), rm->params[i]);
}

void PointsTo::AddRuntimeRoots() {
    State& s = *m_s;
    static constexpr std::string_view Instantiated[] = {
        "java/lang/Thread", "java/lang/ThreadGroup", "java/lang/NullPointerException",
        "java/lang/ArrayIndexOutOfBoundsException", "java/lang/ClassCastException", "java/lang/ArithmeticException",
        "java/lang/NegativeArraySizeException", "java/lang/ArrayStoreException", "java/lang/OutOfMemoryError",
        "java/lang/StackOverflowError", "java/lang/ExceptionInInitializerError",
        "java/lang/IllegalMonitorStateException", "java/lang/NoClassDefFoundError", "java/lang/AbstractMethodError",
        "java/lang/UnsatisfiedLinkError", "java/lang/InternalError"};
    for (std::string_view name : Instantiated)
        if (JClass* c = s.u.Lookup(name)) {
            s.Instantiate(c);
            s.AddOne(s.thrown, c);
            for (JMethod& m : c->methods)
                if (m.name == s.u.Names().init)
                    AddRoot(&m);
        }
    static constexpr std::pair<std::string_view, std::string_view> Entry[] = {
        {"java/lang/System", "initPhase1"},
        {"java/lang/System", "initPhase2"},
        {"java/lang/System", "initPhase3"},
        {"java/lang/Thread", "dispatchUncaughtException"},
        {"java/lang/Thread", "exit"},
        {"java/lang/Shutdown", "shutdown"},
        {"java/lang/ref/Reference", "processPendingReferences"},
    };
    for (auto [owner, name] : Entry)
        if (JClass* c = s.u.Lookup(owner))
            for (JMethod& m : c->methods)
                if (s.sym.Str(m.name) == name)
                    AddRoot(&m);
}

ApplyStats PointsTo::Apply() {
    State& s = *m_s;
    ApplyStats st;
    for (const CallSite& c : s.calls) {
        if (!c.method || !c.method->graph || c.targets.size() != 1)
            continue;
        Value& x = c.method->graph->V(c.value);
        if (x.op != Op::InvokeVirtual && x.op != Op::InvokeInterface)
            continue;
        x.op = Op::InvokeSpecial;
        x.aux = u64(c.targets[0]);
        ++st.devirtualized;
    }
    for (const auto& rm : s.methods) {
        if (!rm->graph)
            continue;
        Graph& g = *rm->graph;
        for (ValueId v = 0; v < rm->nodeOf.size(); ++v) {
            u32 n = s.Rep(rm->nodeOf[v]);
            if (n == NoIndex || s.nodes[n].isCone || s.nodes[n].types.size() != 1 || g.V(v).op == Op::Nop)
                continue;
            Stamp& stamp = g.StampOf(v);
            if (stamp.IsExact())
                continue;
            stamp.klass = s.ClassOf(s.nodes[n].types[0]);
            stamp.flags |= Stamp::Exact;
            ++st.stampsTightened;
        }
    }
    return st;
}

void PointsTo::Run(const std::function<void(const PointsToStats&)>& progress) { m_s->Run(progress); }
PointsToStats PointsTo::Stats() const { return m_s->Stats(); }
std::span<const std::unique_ptr<ReachableMethod>> PointsTo::Methods() const { return m_s->methods; }
std::span<JClass* const> PointsTo::Instantiated() const { return m_s->instantiatedList; }
std::span<JMethod* const> PointsTo::ReachedNatives() const { return m_s->natives; }
const std::vector<std::string>& PointsTo::Errors() const { return m_s->errors; }

std::span<const u32> PointsTo::TypesOf(const ReachableMethod& m, ValueId v) const {
    if (v >= m.nodeOf.size() || m.nodeOf[v] == NoIndex)
        return {};
    return m_s->nodes[m_s->Rep(m.nodeOf[v])].types;
}

} // namespace Rift::Analysis
