#include <set>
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

enum class SiteKind : u8 {
    Virtual,
    ArrayLoad,
    ArrayStore,
    UnsafeLoad,
    UnsafeStore,
    ArrayCopy,
    GetClass,
    Reflect,
    Group,
    ConeArrays
};

// Class objects are tracked as abstract values: this bit marks the id of the class they mirror.
constexpr u32 ClassObjectBit = 0x80000000u;

enum class ReflectApi : u8 { Methods, PublicMethods, Constructors, NewInstance, Fields };

bool IsInternalReflectionCaller(std::string_view owner) {
    return owner == "java/lang/Class" || owner.starts_with("java/lang/reflect/") ||
           owner.starts_with("jdk/internal/reflect/") || owner.starts_with("java/lang/invoke/") ||
           owner.starts_with("sun/reflect/");
}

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

// Call sites whose receiver saturated to the same cone share one dispatch computation.
struct DispatchGroup {
    JMethod* resolved;
    std::vector<u32> members;
    std::vector<JMethod*> targets;
};

bool IsRefArray(const JClass* c) { return c->IsArray() && c->component && !c->component->isPrimitive; }

} // namespace

struct PointsTo::State {
    explicit State(Universe& universe) : u(universe), sym(universe.Symbols()) {
        javaLangClass = u.Lookup(u.Names().javaLangClass);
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
    JClass* javaLangClass = nullptr;
    std::vector<u32> classObjects;
    std::unordered_set<u32> classObjectSet;
    JMethod* current = nullptr;                             // the method being processed
    std::unordered_map<JMethod*, JMethod*> reachedFrom;     // the method whose code first reached each
    std::unordered_set<u64> coneReflects; // api << 32 | member name of reflection on unknown classes
    std::unordered_set<u64> reflected;
    std::unordered_map<u64, JMethod*> dispatch;
    std::vector<DispatchGroup> groups;
    std::unordered_map<u64, u32> groupIndex;
    std::unordered_map<u32, std::pair<u32, u32>> coneArrays;
    u32 reflectiveRoots = 0;
    u32 dynamicLoads = 0;
    u32 openReflectionSites = 0;
    u32 thrown;
    u32 unsafe;
    u64 propagations = 0;
    u32 buildFailures = 0;

    JClass* ClassOf(u32 id) const { return id & ClassObjectBit ? javaLangClass : u.Classes()[id]; }

    // Feeds a new instantiated type (or class object) into the cones of all its supertypes.
    void FeedCones(JClass* k, u32 id) {
        std::vector<JClass*> stack{k};
        std::unordered_set<u32> seen;
        while (!stack.empty()) {
            JClass* c = stack.back();
            stack.pop_back();
            if (!c || !seen.insert(c->id).second)
                continue;
            if (auto it = declaredIndex.find(c->id); it != declaredIndex.end())
                Add(it->second, std::span<const u32>(&id, 1));
            stack.push_back(c->super);
            for (JClass* i : c->interfaces)
                stack.push_back(i);
            if (c->IsArray()) {
                if (JClass* comp = c->component; comp && !comp->isPrimitive)
                    for (JClass* sup : ArraySupers(comp))
                        stack.push_back(sup);
                if (JClass* o = u.Object())
                    stack.push_back(o);
                if (JClass* cl = u.Lookup(u.Names().javaLangCloneable))
                    stack.push_back(cl);
                if (JClass* se = u.Lookup(u.Names().javaIoSerializable))
                    stack.push_back(se);
            }
        }
    }

    // Arrays of a component's supertypes, which an array of that component is assignable to.
    std::vector<JClass*> ArraySupers(JClass* comp) {
        std::vector<JClass*> out;
        std::vector<JClass*> stack{comp};
        std::unordered_set<u32> seen;
        while (!stack.empty()) {
            JClass* c = stack.back();
            stack.pop_back();
            if (!c || !seen.insert(c->id).second)
                continue;
            if (c != comp)
                out.push_back(u.ArrayOf(c));
            if (c->IsArray() && c->component && !c->component->isPrimitive)
                for (JClass* sup : ArraySupers(c->component))
                    out.push_back(u.ArrayOf(sup));
            stack.push_back(c->super);
            for (JClass* i : c->interfaces)
                stack.push_back(i);
        }
        return out;
    }

    void AddClassObject(u32 n, JClass* mirrored) {
        if (!mirrored || n == NoIndex)
            return;
        u32 id = mirrored->id | ClassObjectBit;
        if (classObjectSet.insert(id).second) {
            Instantiate(javaLangClass);
            classObjects.push_back(id);
            FeedCones(javaLangClass, id);
            for (u64 r : std::vector<u64>(coneReflects.begin(), coneReflects.end())) {
                JMethod* saved = edgeFrom;
                edgeFrom = coneReflectOwner[r];
                Reflect(mirrored, ReflectApi(r >> 32), Symbol{u32(r)});
                edgeFrom = saved;
            }
        }
        Add(n, std::span<const u32>(&id, 1));
    }

    u32 NewNode(JClass* filter, JClass* declaredType = nullptr) {
        nodes.emplace_back();
        nodes.back().filter = filter;
        nodes.back().declared = filter ? filter : declaredType;
        return u32(nodes.size() - 1);
    }

    u32 Rep(u32 n) const { return n != NoIndex && nodes[n].cone != NoIndex ? nodes[n].cone : n; }

    // The single class a node's values have, unless it saturated, holds class objects or has none or several.
    JClass* Exact(u32 n) const {
        n = Rep(n);
        if (n == NoIndex || nodes[n].isCone || nodes[n].types.size() != 1 || (nodes[n].types[0] & ClassObjectBit))
            return nullptr;
        return ClassOf(nodes[n].types[0]);
    }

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
        if (types.size() == 1) {
            Node& node = nodes[n];
            u32 t = types[0];
            auto pos = std::lower_bound(node.types.begin(), node.types.end(), t);
            if (pos != node.types.end() && *pos == t)
                return;
            if (node.filter && !Assignable(ClassOf(t), node.filter))
                return;
            Node& nn = nodes[n];
            nn.types.insert(std::lower_bound(nn.types.begin(), nn.types.end(), t), t);
            nn.pending.insert(std::lower_bound(nn.pending.begin(), nn.pending.end(), t), t);
            if (!nn.queued) {
                nn.queued = true;
                work.push_back(n);
            }
            if (nn.types.size() > SaturationLimit && !nn.isCone)
                Saturate(n);
            return;
        }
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

    void LinkMember(u32 call, JMethod* target) {
        CallSite& cs = calls[call];
        // A target the call reached with exact receivers before its receiver saturated still takes the whole cone.
        if (std::find(cs.targets.begin(), cs.targets.end(), target) == cs.targets.end())
            cs.targets.push_back(target);
        else if (target->IsNative())
            return;
        std::vector<u32> args = cs.args;
        u32 result = cs.result;
        edgeFrom = cs.method ? cs.method->method : nullptr;
        LinkDirect(target, args, result, false, nullptr);
        edgeFrom = nullptr;
    }

    std::pair<u32, u32> ConeArrays(u32 cone) {
        auto it = coneArrays.find(cone);
        if (it != coneArrays.end())
            return it->second;
        u32 load = NewNode(nullptr, u.Object()), store = NewNode(nullptr, u.Object());
        coneArrays.emplace(cone, std::pair{load, store});
        u32 site = NewSite(SiteKind::ConeArrays, load, store);
        nodes[cone].observers.push_back(site);
        std::vector<u32> copy = nodes[cone].types;
        HandleSite(site, cone, copy);
        return {load, store};
    }

    bool ObserveCone(u32 cone, u32 siteIndex) {
        Site site = sites[siteIndex];
        switch (site.kind) {
        case SiteKind::Virtual: {
            JMethod* resolved = calls[site.a].resolved;
            u64 key = u64(cone) << 32 | resolved->id;
            auto [it, inserted] = groupIndex.try_emplace(key, u32(groups.size()));
            u32 g = it->second;
            if (inserted) {
                groups.push_back({resolved, {}, {}});
                u32 gs = NewSite(SiteKind::Group, g);
                nodes[cone].observers.push_back(gs);
                std::vector<u32> copy = nodes[cone].types;
                HandleSite(gs, cone, copy);
            }
            groups[g].members.push_back(site.a);
            std::vector<JMethod*> targets = groups[g].targets;
            for (JMethod* t : targets)
                LinkMember(site.a, t);
            return true;
        }
        case SiteKind::Reflect:
            // A member asked for by a constant name, on a class not known here: every class whose Class object
            // the program has can answer it.
            coneReflectOwner.try_emplace(u64(site.a) << 32 | site.b, siteOwner[siteIndex]);
            if (site.b != 0 && site.b != NoIndex && coneReflects.insert(u64(site.a) << 32 | site.b).second)
                for (u32 id : std::vector<u32>(classObjects))
                    Reflect(u.Classes()[id & ~ClassObjectBit], ReflectApi(site.a), Symbol{site.b});
            ++openReflectionSites;
            return true;
        case SiteKind::ArrayLoad:
            AddEdge(ConeArrays(cone).first, site.a);
            return true;
        case SiteKind::ArrayStore:
            AddEdge(site.a, ConeArrays(cone).second);
            return true;
        case SiteKind::UnsafeLoad:
            AddEdge(ConeArrays(cone).first, site.a);
            AddEdge(unsafe, site.a);
            return true;
        case SiteKind::UnsafeStore:
            AddEdge(site.a, ConeArrays(cone).second);
            AddEdge(site.a, unsafe);
            return true;
        default:
            return false;
        }
    }

    void Observe(u32 node, u32 site) {
        node = Rep(node);
        if (node == NoIndex)
            return;
        if (nodes[node].isCone && ObserveCone(node, site))
            return;
        nodes[node].observers.push_back(site);
        if (!nodes[node].types.empty()) {
            std::vector<u32> copy = nodes[node].types;
            HandleSite(site, node, copy);
        }
    }

    std::vector<JMethod*> siteOwner; // the method whose code made each site, for the call graph dump
    std::unordered_map<u64, JMethod*> coneReflectOwner;

    u32 NewSite(SiteKind kind, u32 a, u32 b = NoIndex) {
        siteOwner.push_back(current);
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
        if (javaLangClass && Assignable(javaLangClass, c))
            types.insert(types.end(), classObjects.begin(), classObjects.end());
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
        FeedCones(c, c->id);
        if (!c->IsArray() && c != u.Object()) {
            JMethod* base = u.Object()->DeclaredMethod(sym.Intern("finalize"), sym.Intern("()V"));
            JMethod* fin = base ? u.LookupVirtual(c, base) : nullptr;
            if (fin && fin->owner != u.Object() && !fin->IsAbstract()) {
                ReachableMethod* rm = Reach(fin);
                AddOne(rm->params[0], c);
            }
        }
    }

    // RIFT_CALLGRAPH: every edge the analysis follows, caller then callee, for offline dominator analysis.
    std::FILE* graphOut = [] {
        const char* p = std::getenv("RIFT_CALLGRAPH");
        return p ? std::fopen(p, "w") : nullptr;
    }();
    JMethod* edgeFrom = nullptr;
    std::unordered_set<u64> graphEdges;

    void RecordEdge(JMethod* to) {
        JMethod* from = edgeFrom ? edgeFrom : current;
        if (!graphOut || !graphEdges.insert(u64(from ? from->id + 1 : 0) << 32 | to->id).second)
            return;
        auto name = [&](JMethod* m) {
            return m ? std::string(sym.Str(m->owner->name)) + "." + std::string(sym.Str(m->name)) +
                           std::string(sym.Str(m->desc))
                     : std::string("ROOT");
        };
        std::fprintf(graphOut, "%s %s\n", name(from).c_str(), name(to).c_str());
    }

    ReachableMethod* Reach(JMethod* m) {
        RecordEdge(m);
        if (auto it = methodIndex.find(m); it != methodIndex.end())
            return it->second;
        auto rm = std::make_unique<ReachableMethod>();
        rm->method = m;
        reachedFrom.emplace(m, edgeFrom ? edgeFrom : current);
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
        JMethod* savedFrom = edgeFrom;
        if (!edgeFrom)
            edgeFrom = siteOwner[siteIndex];
        struct Restore {
            JMethod*& slot;
            JMethod* value;
            ~Restore() { slot = value; }
        } restore{edgeFrom, savedFrom};
        for (u32 t : delta) {
            JClass* k = ClassOf(t);
            switch (site.kind) {
            case SiteKind::Virtual: {
                JMethod* resolved = calls[site.a].resolved;
                if (!(t & ClassObjectBit) && !resolved->owner->IsInterface() && !Assignable(k, resolved->owner))
                    break;
                JMethod* target = Dispatch(k, resolved);
                if (!target || target->IsAbstract())
                    break;
                CallSite& cs = calls[site.a];
                if (std::find(cs.targets.begin(), cs.targets.end(), target) == cs.targets.end())
                    cs.targets.push_back(target);
                std::vector<u32> args = calls[site.a].args;
                edgeFrom = cs.method ? cs.method->method : nullptr;
                LinkDirect(target, args, calls[site.a].result, true, k);
                edgeFrom = nullptr;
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
            case SiteKind::Group: {
                DispatchGroup& grp = groups[site.a];
                if (!(t & ClassObjectBit) && !grp.resolved->owner->IsInterface() && !Assignable(k, grp.resolved->owner))
                    break;
                JMethod* target = Dispatch(k, grp.resolved);
                if (!target || target->IsAbstract() ||
                    std::find(grp.targets.begin(), grp.targets.end(), target) != grp.targets.end())
                    break;
                groups[site.a].targets.push_back(target);
                std::vector<u32> members = groups[site.a].members;
                for (u32 c : members)
                    LinkMember(c, target);
                break;
            }
            case SiteKind::ConeArrays:
                if (IsRefArray(k)) {
                    AddEdge(ElemNode(k), site.a);
                    AddEdge(site.b, ElemNode(k));
                }
                break;
            case SiteKind::GetClass:
                AddClassObject(site.a, t & ClassObjectBit ? javaLangClass : k);
                break;
            case SiteKind::Reflect:
                if (t & ClassObjectBit)
                    Reflect(u.Classes()[t & ~ClassObjectBit], ReflectApi(site.a), Symbol{site.b});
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

    JMethod* Dispatch(JClass* k, JMethod* resolved) {
        auto [it, inserted] = dispatch.try_emplace(u64(k->id) << 32 | resolved->id, nullptr);
        if (inserted)
            it->second = u.LookupVirtual(k, resolved);
        return it->second;
    }

    void ReflectiveRoot(JMethod* m) {
        if (m->IsAbstract())
            return;
        ++reflectiveRoots;
        ReachableMethod* rm = Reach(m);
        usize i = 0;
        if (!m->IsStatic())
            AddEdge(Declared(m->owner), rm->params[i++]);
        MethodDescIterator it(sym.Str(m->desc));
        TypeDesc t;
        for (; it.Next(t); ++i)
            if (IsReference(t.type))
                AddEdge(Declared(u.FromDescriptor(t.text)), rm->params[i]);
    }

    void Reflect(JClass* c, ReflectApi api, Symbol name) {
        if (!c || c->IsArray() || c->isPrimitive)
            return;
        if (!reflected.insert(u64(c->id) << 32 | u64(name.id) << 3 | u64(api)).second)
            return;
        Symbol init = u.Names().init;
        switch (api) {
        case ReflectApi::NewInstance:
        case ReflectApi::Constructors:
            if (!c->IsAbstract() && !c->IsInterface())
                Instantiate(c);
            for (JMethod& m : c->methods)
                if (m.name == init && (api == ReflectApi::Constructors || m.desc == sym.Intern("()V")))
                    ReflectiveRoot(&m);
            break;
        case ReflectApi::Methods:
        case ReflectApi::PublicMethods:
            for (JClass* k = c; k; k = api == ReflectApi::PublicMethods ? k->super : nullptr) {
                for (JMethod& m : k->methods)
                    if ((!name.id || m.name == name) && m.name != init && m.name != u.Names().clinit)
                        ReflectiveRoot(&m);
                if (api == ReflectApi::PublicMethods)
                    for (JClass* i : k->interfaces)
                        Reflect(i, api, name);
            }
            Initialize(c);
            break;
        case ReflectApi::Fields:
            for (JClass* k = c; k; k = k->super)
                for (JField& f : k->fields)
                    if (!name.id || f.name == name)
                        if (unsafeFields.insert(f.id).second) {
                            u32 n = FieldNode(&f);
                            AddEdge(n, unsafe);
                            AddEdge(unsafe, n);
                        }
            Initialize(c);
            break;
        }
    }

    // Methods that load a class by a name they are passed: the parameter, and the node the loaded class flows to.
    std::unordered_map<JMethod*, std::vector<std::pair<u32, u32>>> nameParams;
    struct Invoke {
        ReachableMethod* caller;
        ValueId value;
        JMethod* target;
    };
    std::vector<Invoke> invokes;
    std::set<std::tuple<usize, u32, u32>> namesDone;
    // Methods that look up a member by a name they are passed: the parameter, the api and the class node.
    struct MemberParam {
        u32 param;
        ReflectApi api;
        u32 classNode;
    };
    std::unordered_map<JMethod*, std::vector<MemberParam>> memberParams;
    std::set<std::tuple<usize, u32, u32, u32>> membersDone;

    void MemberOperand(const Graph& G, ValueId name, ReflectApi api, u32 classNode, JMethod* caller) {
        const Value& a = G.V(name);
        if (a.op == Op::ConstString) {
            Observe(classNode, NewSite(SiteKind::Reflect, u32(api), u32(a.aux)));
            return;
        }
        const auto& params = G.B(G.Entry()).params;
        if (auto it = std::find(params.begin(), params.end(), name); it != params.end())
            memberParams[caller].push_back({u32(it - params.begin()), api, classNode});
    }

    // A class name reaching a loader: a constant resolves now; a parameter makes the caller a loader by name too.
    void NameOperand(const Graph& G, ValueId name, u32 result, JMethod* caller) {
        const Value& a = G.V(name);
        if (a.op == Op::ConstString) {
            std::string internal(sym.Str(Symbol{u32(a.aux)}));
            std::replace(internal.begin(), internal.end(), '.', '/');
            if (internal.find('[') == std::string::npos)
                if (JClass* c = u.Lookup(internal)) {
                    Initialize(c);
                    AddClassObject(result, c);
                }
            return;
        }
        const auto& params = G.B(G.Entry()).params;
        if (auto it = std::find(params.begin(), params.end(), name); it != params.end())
            nameParams[caller].push_back({u32(it - params.begin()), result});
    }

    // Constant names passed to loaders by name, through any number of calls. Returns whether anything was added.
    bool ResolveNames() {
        bool changed = false;
        auto visit = [&](usize key, ReachableMethod* caller, ValueId value, JMethod* target) {
            if (auto mt = memberParams.find(target); mt != memberParams.end() && caller && caller->graph) {
                std::vector<MemberParam> list = mt->second;
                const Graph& G = *caller->graph;
                for (const MemberParam& p : list)
                    if (p.param < G.V(value).operandCount &&
                        membersDone.insert({key, p.param, u32(p.api), p.classNode}).second) {
                        MemberOperand(G, G.Operand(value, p.param), p.api, p.classNode, caller->method);
                        changed = true;
                    }
            }
            auto it = nameParams.find(target);
            if (it == nameParams.end() || !caller || !caller->graph)
                return;
            std::vector<std::pair<u32, u32>> list = it->second;
            const Graph& G = *caller->graph;
            for (auto [k, result] : list)
                if (k < G.V(value).operandCount && namesDone.insert({key, k, result}).second) {
                    NameOperand(G, G.Operand(value, k), result, caller->method);
                    changed = true;
                }
        };
        for (usize i = 0; i < invokes.size(); ++i)
            visit(i, invokes[i].caller, invokes[i].value, invokes[i].target);
        for (usize i = 0; i < calls.size(); ++i)
            for (JMethod* t : calls[i].targets)
                visit(invokes.size() + i, calls[i].method, calls[i].value, t);
        return changed;
    }

    // The classes a value can only be: class literals and Class.forName of constant names, through block params.
    bool ConstClasses(const Graph& G, ValueId value, std::vector<JClass*>& out, u32 depth) {
        const Value& a = G.V(value);
        if ((a.op == Op::NullCheck || a.op == Op::CheckCast) && a.operandCount && depth <= 8)
            return ConstClasses(G, G.Operand(value, 0), out, depth + 1);
        if (a.op == Op::ConstClass) {
            out.push_back(a.Ptr<JClass>());
            return true;
        }
        if (a.op == Op::InvokeStatic && a.operandCount >= 1 && a.Ptr<JMethod>()->owner == javaLangClass &&
            sym.Str(a.Ptr<JMethod>()->name) == "forName") {
            const Value& n = G.V(G.Operand(value, 0));
            if (n.op != Op::ConstString)
                return false;
            std::string internal(sym.Str(Symbol{u32(n.aux)}));
            std::replace(internal.begin(), internal.end(), '.', '/');
            JClass* c = internal.find('[') == std::string::npos ? u.Lookup(internal) : nullptr;
            if (c)
                out.push_back(c);
            return c != nullptr;
        }
        if (depth > 8)
            return false;
        const Block& b = G.B(a.block);
        auto it = std::find(b.params.begin(), b.params.end(), value);
        if (it == b.params.end() || b.preds.empty() || a.block == G.Entry())
            return false;
        u32 index = u32(it - b.params.begin());
        std::vector<ValueId> scratch;
        for (const PredEdge& p : b.preds) {
            std::span<const ValueId> edgeArgs = G.EdgeArgs(p.block, p.succIndex, scratch);
            if (index >= edgeArgs.size() || edgeArgs[index] == value ||
                !ConstClasses(G, edgeArgs[index], out, depth + 1))
                return false;
        }
        return true;
    }

    void ReflectionCall(JMethod* target, const Graph& G, ValueId v, const std::vector<u32>& args, u32 result,
                        JMethod* caller, ReachableMethod* rm) {
        invokes.push_back({rm, v, target});
        if (IsInternalReflectionCaller(sym.Str(caller->owner->name)))
            return;
        if (sym.Str(target->name) == "loadClass" && G.V(v).operandCount >= 2 &&
            sym.Str(target->desc).starts_with("(Ljava/lang/String;")) {
            for (JClass* c = target->owner; c; c = c->super)
                if (sym.Str(c->name) == "java/lang/ClassLoader") {
                    NameOperand(G, G.Operand(v, 1), result, caller);
                    break;
                }
            return;
        }
        std::string_view name = sym.Str(target->name);
        auto constString = [&](u32 operand) -> Symbol {
            if (operand >= G.V(v).operandCount)
                return {};
            const Value& a = G.V(G.Operand(v, operand));
            return a.op == Op::ConstString ? Symbol{u32(a.aux)} : Symbol{};
        };
        // Method handle lookups reach their members as reflection does: Lookup.findX(Class, String, ...).
        if (sym.Str(target->owner->name) == "java/lang/invoke/MethodHandles$Lookup" && args.size() > 1 &&
            args[1] != NoIndex) {
            Symbol member = constString(2);
            if (name == "findVirtual" || name == "findStatic" || name == "findSpecial") {
                Observe(args[1], NewSite(SiteKind::Reflect, u32(ReflectApi::Methods), member.id));
                Observe(args[1], NewSite(SiteKind::Reflect, u32(ReflectApi::PublicMethods), member.id));
            } else if (name == "findConstructor") {
                Observe(args[1], NewSite(SiteKind::Reflect, u32(ReflectApi::Constructors), 0));
            } else if (name.starts_with("findGetter") || name.starts_with("findSetter") ||
                       name.starts_with("findStaticGetter") || name.starts_with("findStaticSetter")) {
                Observe(args[1], NewSite(SiteKind::Reflect, u32(ReflectApi::Fields), member.id));
            }
            return;
        }
        if (target->owner != javaLangClass)
            return;
        if (name == "forName") {
            Symbol cls = constString(0);
            if (!cls.id) {
                ++dynamicLoads;
                if (G.V(v).operandCount)
                    NameOperand(G, G.Operand(v, 0), result, caller);
                return;
            }
            std::string internal(sym.Str(cls));
            std::replace(internal.begin(), internal.end(), '.', '/');
            if (JClass* c = u.Lookup(internal)) {
                Initialize(c);
                AddClassObject(result, c);
            }
            return;
        }
        ReflectApi api;
        Symbol member{};
        if (name == "getMethod" || name == "getMethods")
            api = ReflectApi::PublicMethods, member = name == "getMethod" ? constString(1) : Symbol{};
        else if (name == "getDeclaredMethod" || name == "getDeclaredMethods")
            api = ReflectApi::Methods, member = name == "getDeclaredMethod" ? constString(1) : Symbol{};
        else if (name == "getConstructor" || name == "getDeclaredConstructor" || name == "getConstructors" ||
                 name == "getDeclaredConstructors")
            api = ReflectApi::Constructors;
        else if (name == "newInstance")
            api = ReflectApi::NewInstance;
        else if (name == "getField" || name == "getDeclaredField")
            api = ReflectApi::Fields, member = constString(1);
        else if (name == "getFields" || name == "getDeclaredFields")
            api = ReflectApi::Fields;
        else
            return;
        // A receiver that is a known class is resolved here: its node may have merged into the cone of all classes.
        std::vector<JClass*> known;
        if (G.V(v).operandCount && ConstClasses(G, G.Operand(v, 0), known, 0))
            for (JClass* c : known)
                Reflect(c, api, member);
        if (!args.empty())
            Observe(args[0], NewSite(SiteKind::Reflect, u32(api), member.id));
        // A member name passed in resolves at the callers that pass a constant.
        if (!member.id && !args.empty() && args[0] != NoIndex && G.V(v).operandCount > 1 &&
            (name == "getMethod" || name == "getDeclaredMethod" || name == "getField" || name == "getDeclaredField"))
            MemberOperand(G, G.Operand(v, 1), api, args[0], caller);
    }

    void ApplyNative(JMethod* m, const std::vector<u32>& args, u32 result) {
        if (nativeSet.insert(m).second)
            natives.push_back(m);
        std::string_view owner = sym.Str(m->owner->name), name = sym.Str(m->name), desc = sym.Str(m->desc);
        if (name == "getClass" && owner == "java/lang/Object") {
            Observe(args[0], NewSite(SiteKind::GetClass, result));
            return;
        }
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
        // The standard streams are set by natives.
        if (owner == "java/lang/System" && (name == "setOut0" || name == "setErr0" || name == "setIn0") &&
            !args.empty()) {
            std::string_view field = name == "setOut0" ? "out" : name == "setErr0" ? "err" : "in";
            std::string_view type = name == "setIn0" ? "Ljava/io/InputStream;" : "Ljava/io/PrintStream;";
            if (JField* f = m->owner->DeclaredField(sym.Intern(field), sym.Intern(type)))
                AddEdge(args[0], FieldNode(f));
            return;
        }
        // A reference's referent, which the collector keeps for get0.
        if (owner == "java/lang/ref/Reference" && name == "get0" && result != NoIndex) {
            if (JField* f = m->owner->DeclaredField(sym.Intern("referent"), sym.Intern("Ljava/lang/Object;")))
                AddEdge(FieldNode(f), result);
            return;
        }
        // Natives that make library objects.
        if (name == "getConstantPool" && result != NoIndex)
            if (JClass* pool = u.Lookup("jdk/internal/reflect/ConstantPool")) {
                Instantiate(pool);
                AddEdge(Declared(pool), result);
                return;
            }
        if (owner == "java/net/NetworkInterface" && result != NoIndex)
            if (JClass* ni = u.Lookup("java/net/NetworkInterface"))
                Instantiate(ni);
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

// Class library code that only spins classes at run time, which a closed world cannot run: Rift has its own method
// handles and lambdas, so the library never needs it. Kept out of the analysis, it keeps the class file API out of
// every executable.
bool ReplacedByRuntime(std::string_view owner, std::string_view name) {
    return (owner == "java/lang/reflect/ProxyGenerator" && name == "generateProxyClass") ||
           (owner == "java/security/SecureRandom" && name == "getSeed");
}

bool NeverRuns(std::string_view owner, std::string_view name) {
    if (const char* x = std::getenv("RIFT_EXPERIMENT_DEAD")) {
        std::string_view list(x);
        for (usize at = 0; at < list.size();) {
            usize end = list.find(',', at);
            std::string_view item = list.substr(at, end == std::string_view::npos ? std::string_view::npos : end - at);
            usize dot = item.rfind('.');
            if (dot != std::string_view::npos && item.substr(0, dot) == owner && item.substr(dot + 1) == name)
                return true;
            if (end == std::string_view::npos)
                break;
            at = end + 1;
        }
    }
    return (owner == "java/lang/invoke/LambdaForm" && name == "compileToBytecode") ||
           owner == "java/lang/invoke/InvokerBytecodeGenerator" ||
           owner == "jdk/internal/foreign/abi/BindingSpecializer" ||
           (owner == "java/lang/reflect/ProxyGenerator" && name == "<clinit>") ||
           (owner == "java/lang/invoke/MethodHandleImpl$BindCaller" && name == "generateInvokerTemplate") ||
           (owner == "java/lang/invoke/InnerClassLambdaMetafactory" && name == "spinInnerClass") ||
           (owner == "java/lang/invoke/MethodHandles$Lookup" &&
            (name == "makeHiddenClassDefiner" || name == "validateAndFindInternalName"));
}

void PointsTo::State::Process(ReachableMethod& rm) {
    JMethod* m = rm.method;
    if (NeverRuns(sym.Str(m->owner->name), sym.Str(m->name))) {
        rm.neverRuns = true;
        return;
    }
    // Java methods the runtime replaces with its own, all returning a new byte array.
    if (ReplacedByRuntime(sym.Str(m->owner->name), sym.Str(m->name))) {
        rm.neverRuns = true;
        if (JClass* bytes = u.Lookup("[B")) {
            Instantiate(bytes);
            AddEdge(Declared(bytes), rm.ret);
        }
        return;
    }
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
            if (x.op == Op::NullCheck || x.op == Op::Pi)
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
                AddClassObject(n, x.Ptr<JClass>());
                break;
            case Op::ConstMethodType:
                AddEdge(Declared(u.Lookup("java/lang/invoke/MethodType")), n);
                break;
            case Op::ConstMethodHandle:
                AddEdge(Declared(u.Lookup("java/lang/invoke/MethodHandle")), n);
                break;
            case Op::ConstDynamic:
                if (x.type == Type::Ref)
                    AddEdge(Declared(u.Lookup("java/lang/Object")), n);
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
            case Op::Pi:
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
                ReflectionCall(target, G, v, args, result, m, &rm);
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
                } else if (x.type == Type::Ref && n != NoIndex && x.op != Op::NullCheck && x.op != Op::Pi && x.op != Op::Param) {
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
            current = rm->method;
            Process(*rm);
            current = nullptr;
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
        ++tick;
        if (progress && (tick & 4095) == 0)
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
    s.reflectiveRoots = reflectiveRoots;
    s.dynamicLoads = dynamicLoads;
    s.openReflectionSites = openReflectionSites;
    s.classObjects = u32(classObjects.size());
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
        "java/lang/UnsatisfiedLinkError", "java/lang/InternalError", "java/lang/InterruptedException"};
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
    // Reference fields the runtime writes: any object of the field's type may be there, and those it creates
    // itself are instantiated.
    static constexpr std::string_view RuntimeFields[][3] = {
        {"java/lang/Class", "module", "Ljava/lang/Module;"},
        {"java/lang/Class", "classLoader", "Ljava/lang/ClassLoader;"},
        {"java/lang/Class", "componentType", "Ljava/lang/Class;"},
        {"java/lang/Class", "name", "Ljava/lang/String;"},
        {"java/lang/Throwable", "backtrace", "Ljava/lang/Object;"},
        {"java/lang/StackTraceElement", "declaringClassObject", "Ljava/lang/Class;"},
        {"java/lang/StackTraceElement", "declaringClass", "Ljava/lang/String;"},
        {"java/lang/StackTraceElement", "methodName", "Ljava/lang/String;"},
        {"java/lang/StackTraceElement", "fileName", "Ljava/lang/String;"},
    };
    for (const auto& f : RuntimeFields)
        if (JClass* c = s.u.Lookup(f[0]))
            if (JField* field = c->DeclaredField(s.sym.Intern(f[1]), s.sym.Intern(f[2]))) {
                JClass* type = s.u.FromDescriptor(f[2]);
                if (type && f[2] == "Ljava/lang/Module;")
                    s.Instantiate(type);
                s.AddEdge(s.Declared(type), s.FieldNode(field));
            }
    // Methods the runtime itself calls.
    static constexpr std::string_view Upcalls[][3] = {
        {"java/lang/ClassLoader", "getSystemClassLoader", "()Ljava/lang/ClassLoader;"},
        {"java/lang/Class", "resetArchivedStates", "()V"},
        {"java/lang/ClassLoader", "resetArchivedStates", "()V"},
        {"java/security/SecureClassLoader", "resetArchivedStates", "()V"},
        {"jdk/internal/loader/BuiltinClassLoader", "resetArchivedStates", "()V"},
        {"java/util/ArrayList", "<init>", "()V"},
        {"java/lang/Thread", "<init>", "(Ljava/lang/ThreadGroup;Ljava/lang/String;)V"},
        {"java/lang/Thread", "run", "()V"},
        {"java/lang/ThreadGroup", "<init>", "()V"},
        {"java/lang/ThreadGroup", "<init>", "(Ljava/lang/ThreadGroup;Ljava/lang/String;)V"},
        {"java/lang/Throwable", "getMessage", "()Ljava/lang/String;"},
        {"java/lang/Throwable", "printStackTrace", "()V"},
        {"java/lang/invoke/MethodType", "toMethodDescriptorString", "()Ljava/lang/String;"},
        {"java/lang/reflect/Constructor", "<init>",
         "(Ljava/lang/Class;[Ljava/lang/Class;[Ljava/lang/Class;IILjava/lang/String;[B[B)V"},
        {"java/lang/reflect/Field", "<init>", "(Ljava/lang/Class;Ljava/lang/String;Ljava/lang/Class;IZILjava/lang/String;[B)V"},
        {"java/lang/reflect/Method", "<init>",
         "(Ljava/lang/Class;Ljava/lang/String;[Ljava/lang/Class;Ljava/lang/Class;[Ljava/lang/Class;IILjava/lang/String;[B[B[B)V"},
        {"java/lang/reflect/InvocationTargetException", "<init>", "(Ljava/lang/Throwable;)V"},
        // Class.getRecordComponents0 makes these and fills their fields in.
        {"java/lang/reflect/RecordComponent", "<init>", "()V"},
        {"java/net/InetAddress", "getAddress", "()[B"},
        {"java/net/InetSocketAddress", "<init>", "(Ljava/net/InetAddress;I)V"},
        {"java/net/NetworkInterface", "<init>", "(Ljava/lang/String;I[Ljava/net/InetAddress;)V"},
        {"java/nio/ByteBuffer", "allocate", "(I)Ljava/nio/ByteBuffer;"},
        {"java/nio/DirectByteBuffer", "<init>", "(JJ)V"},
        {"sun/nio/fs/WindowsException", "<init>", "(I)V"},
    };
    for (const auto& u : Upcalls)
        if (JClass* c = s.u.Lookup(u[0]))
            for (JMethod& m : c->methods)
                if (s.sym.Str(m.name) == u[1] && s.sym.Str(m.desc) == u[2])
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

void PointsTo::Run(const std::function<void(const PointsToStats&)>& progress) {
    do
        m_s->Run(progress);
    while (m_s->ResolveNames());
}
PointsToStats PointsTo::Stats() const { return m_s->Stats(); }
JMethod* PointsTo::ReachedFrom(JMethod* m) const {
    auto it = m_s->reachedFrom.find(m);
    return it == m_s->reachedFrom.end() ? nullptr : it->second;
}
std::span<const std::unique_ptr<ReachableMethod>> PointsTo::Methods() const { return m_s->methods; }
std::span<JClass* const> PointsTo::Instantiated() const { return m_s->instantiatedList; }
std::span<JMethod* const> PointsTo::ReachedNatives() const { return m_s->natives; }
const std::vector<std::string>& PointsTo::Errors() const { return m_s->errors; }

JClass* PointsTo::ExactField(const JField* f) const {
    State& s = *m_s;
    return f->id < s.fieldNodes.size() ? s.Exact(s.fieldNodes[f->id]) : nullptr;
}

JClass* PointsTo::ExactReturn(const JMethod* m) const {
    State& s = *m_s;
    auto it = s.methodIndex.find(const_cast<JMethod*>(m));
    return it == s.methodIndex.end() ? nullptr : s.Exact(it->second->ret);
}

JClass* PointsTo::ExactParam(const JMethod* m, u32 i) const {
    State& s = *m_s;
    auto it = s.methodIndex.find(const_cast<JMethod*>(m));
    if (it == s.methodIndex.end() || i >= it->second->params.size())
        return nullptr;
    return s.Exact(it->second->params[i]);
}

std::vector<JClass*> PointsTo::SiteReceivers(const JMethod* m, u32 bci, u32 limit) const {
    State& s = *m_s;
    auto it = s.methodIndex.find(const_cast<JMethod*>(m));
    if (it == s.methodIndex.end() || !it->second->graph)
        return {};
    const ReachableMethod& rm = *it->second;
    const HIR::Graph& g = *rm.graph;
    std::vector<JClass*> out;
    for (HIR::ValueId v = 0; v < g.ValueCount(); ++v) {
        const HIR::Value& x = g.V(v);
        if ((x.op != HIR::Op::InvokeVirtual && x.op != HIR::Op::InvokeInterface) || x.bci != bci || !x.operandCount)
            continue;
        HIR::ValueId r = g.Operand(v, 0);
        if (r >= rm.nodeOf.size() || rm.nodeOf[r] == NoIndex)
            return {};
        const auto& n = s.nodes[s.Rep(rm.nodeOf[r])];
        if (n.isCone || n.types.size() > limit)
            return {};
        for (u32 t : n.types) {
            if (t & ClassObjectBit)
                return {};
            out.push_back(s.ClassOf(t));
        }
        return out;
    }
    return {};
}

std::span<const u32> PointsTo::TypesOf(const ReachableMethod& m, ValueId v) const {
    if (v >= m.nodeOf.size() || m.nodeOf[v] == NoIndex)
        return {};
    return m_s->nodes[m_s->Rep(m.nodeOf[v])].types;
}

} // namespace Rift::Analysis
