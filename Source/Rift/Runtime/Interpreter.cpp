#include "Rift/Runtime/Interpreter.h"

#include <cstdio>

#include <unordered_map>

#include "Rift/Opt/Intrinsics.h"

#include "Rift/HIR/GraphBuilder.h"
#include "Rift/Opt/Pipeline.h"
#include "Rift/Runtime/Heap.h"
#include "Rift/Runtime/Jit.h"
#include "Rift/Lib/Natives/Natives.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <format>
#include <limits>

namespace Rift::Runtime {

using namespace HIR;

namespace {

inline i32 I32(u64 v) { return i32(u32(v)); }
inline i64 I64(u64 v) { return i64(v); }
inline f32 F32(u64 v) { return std::bit_cast<f32>(u32(v)); }
inline f64 F64(u64 v) { return std::bit_cast<f64>(v); }
inline u64 OfI32(i32 v) { return u64(i64(v)); }
inline u64 OfF32(f32 v) { return u64(std::bit_cast<u32>(v)); }
inline u64 OfF64(f64 v) { return std::bit_cast<u64>(v); }
inline Object* Ref(u64 v) { return reinterpret_cast<Object*>(v); }
inline u64 OfRef(const void* p) { return reinterpret_cast<u64>(p); }

// Reads a value of type t as a canonical (sign- or zero-extended) slot value.
inline u64 Canon(Type t, u64 v) {
    switch (t) {
    case Type::Bool:
        return v & 1;
    case Type::I8:
        return u64(i64(i8(v)));
    case Type::U16:
        return u64(u16(v));
    case Type::I16:
        return u64(i64(i16(v)));
    case Type::I32:
        return u64(i64(i32(v)));
    case Type::F32:
        return u64(u32(v));
    default:
        return v;
    }
}

template <typename To, typename From> To FloatToInt(From f) {
    if (std::isnan(f))
        return 0;
    if (f >= From(std::numeric_limits<To>::max()))
        return std::numeric_limits<To>::max();
    if (f <= From(std::numeric_limits<To>::min()))
        return std::numeric_limits<To>::min();
    return To(f);
}

u64 Load(Type t, const u8* p) {
    switch (t) {
    case Type::Bool:
        return *p & 1;
    case Type::I8:
        return u64(i64(*reinterpret_cast<const i8*>(p)));
    case Type::U16:
        return *reinterpret_cast<const u16*>(p);
    case Type::I16:
        return u64(i64(*reinterpret_cast<const i16*>(p)));
    case Type::I32:
        return OfI32(*reinterpret_cast<const i32*>(p));
    case Type::F32:
        return *reinterpret_cast<const u32*>(p);
    default:
        return *reinterpret_cast<const u64*>(p);
    }
}

void Store(Type t, u8* p, u64 v) {
    switch (t) {
    case Type::Bool:
    case Type::I8:
        *p = u8(v);
        break;
    case Type::U16:
    case Type::I16:
        *reinterpret_cast<u16*>(p) = u16(v);
        break;
    case Type::I32:
    case Type::F32:
        *reinterpret_cast<u32*>(p) = u32(v);
        break;
    default:
        *reinterpret_cast<u64*>(p) = v;
        break;
    }
}

u32 TypeShift(Type t) {
    switch (t) {
    case Type::Bool:
    case Type::I8:
        return 0;
    case Type::U16:
    case Type::I16:
        return 1;
    case Type::I32:
    case Type::F32:
        return 2;
    default:
        return 3;
    }
}

bool CompareInt(Cond c, Type t, u64 x, u64 y) {
    bool wide = t == Type::I64;
    i64 a = wide ? I64(x) : I64(Canon(t, x)), b = wide ? I64(y) : I64(Canon(t, y));
    u64 ua = wide ? x : u64(u32(x)), ub = wide ? y : u64(u32(y));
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
        return ua < ub;
    case Cond::AboveEq:
        return ua >= ub;
    case Cond::Above:
        return ua > ub;
    case Cond::BelowEq:
        return ua <= ub;
    }
    return false;
}

bool CompareFloat(u64 aux, f64 a, f64 b) {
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

std::string JavaName(std::string_view internal) {
    std::string s(internal);
    std::replace(s.begin(), s.end(), '/', '.');
    return s;
}

Symbol CallSiteDescriptor(JMethod* m, u32 bci) {
    const Code* c = m->info ? m->info->code : nullptr;
    if (!c || bci + 2 >= c->bytecode.size())
        return m->desc;
    u16 index = u16(c->bytecode[bci + 1] << 8 | c->bytecode[bci + 2]);
    MemberRef ref;
    if (!m->owner->file->pool.Member(index, ref))
        return m->desc;
    return ref.desc;
}

} // namespace

Interpreter::Interpreter(Vm& vm) : m_vm(vm), m_jit(std::make_unique<Jit>(vm)) {
    if (m_jit->Options().enabled)
        m_threshold = m_jit->Options().threshold;
}

Interpreter::~Interpreter() = default;

// Counts an invocation of m and compiles it once hot. Returns its compiled entry, if any.
SiteProfile Interpreter::Profile(JMethod* m, u32 bci) const {
    SiteProfile out;
    if (m->id >= m_codes.size() || !m_codes[m->id])
        return out;
    const MethodCode& code = *m_codes[m->id];
    out.known = true;
    for (const Insn& in : code.insns) {
        if (in.bci != bci || in.op < HIR::Op::InvokeStatic || in.op > HIR::Op::InvokeInterface)
            continue;
        const SiteCache& c = code.caches[in.c];
        out.count += c.count;
        if (in.op == HIR::Op::InvokeVirtual || in.op == HIR::Op::InvokeInterface) {
            u32 total = 0;
            for (u32 h : c.hits)
                total += h;
            if (c.mega)
                out.classes.clear();
            else
            {
                u32 order[SiteClasses];
                for (u32 i = 0; i < SiteClasses; ++i)
                    order[i] = i;
                std::sort(order, order + SiteClasses, [&](u32 x, u32 y) { return c.hits[x] > c.hits[y]; });
                for (u32 i : order) // hottest first, so its guard is tested first
                    if (c.seen[i] && u64(c.hits[i]) * 8 >= total)
                        out.classes.push_back(c.seen[i]);
            }
        }
    }
    return out;
}

SiteCache* Interpreter::VirtualSite(JMethod* m, u32 bci) {
    if (m->id >= m_codes.size() || !m_codes[m->id])
        return nullptr;
    MethodCode& code = *m_codes[m->id];
    for (const Insn& in : code.insns)
        if (in.bci == bci && (in.op == HIR::Op::InvokeVirtual || in.op == HIR::Op::InvokeInterface))
            return &code.caches[in.c];
    return nullptr;
}

JitEntry Interpreter::Tier(VmThread& t, JMethod* m) {
    if (m->id >= Jit::TableSize)
        return nullptr;
    if (JitEntry e = m_jit->Table()[m->id])
        return e; // compiled by the JIT or installed from an image
    if (JitEntry e = m_jit->FromImage(t, m))
        return e;
#ifdef RIFT_RUNTIME_ONLY
    return nullptr;
#else
    if (m_threshold == ~0u)
        return nullptr;
    if (m_hotness.size() <= m->id)
        m_hotness.resize(usize(m->id) + 4096, 0);
    u32& h = m_hotness[m->id];
    if (h == ~0u || ++h < m_threshold)
        return nullptr;
    h = ~0u;
    JitEntry e = m_jit->Compile(t, m);
    m_jit->SetEntry(m, e);
    return e;
#endif
}

MethodCode* Interpreter::Code(VmThread& t, JMethod* m) {
    if (m_codes.size() <= m->id) {
        m_codes.resize(usize(m->id) + 1, nullptr);
        m_failed.resize(usize(m->id) + 1, 0);
    }
    if (MethodCode* c = m_codes[m->id])
        return c;
    if (m_failed[m->id])
        return nullptr;
#ifdef RIFT_RUNTIME_ONLY
    constexpr bool closedWorld = true;
#else
    bool closedWorld = m_closedWorld;
#endif
    if (closedWorld) {
        m_failed[m->id] = 1;
        m_vm.Throw(t, "java/lang/InternalError",
                   std::format("closed world: {}.{}{} was not compiled ahead of time; name what loads it in a "
                               "--reflect rules file",
                               m_vm.Sym().Str(m->owner->name), m_vm.Sym().Str(m->name), m_vm.Sym().Str(m->desc)));
        return nullptr;
    }
#ifdef RIFT_RUNTIME_ONLY
    return nullptr;
#else
    MethodCode* c = Compile(t, m);
    static const bool trace = std::getenv("RIFT_INTERP_TRACE") != nullptr;
    if (trace)
        std::fprintf(stderr, "[interp] %s.%s%s\n", m_vm.U().Symbols().Str(m->owner->name).data(),
                     m_vm.U().Symbols().Str(m->name).data(), m_vm.U().Symbols().Str(m->desc).data());
    if (!c)
        m_failed[m->id] = 1;
    else
        m_codes[m->id] = c;
    return c;
#endif
}

MethodCode* Interpreter::Compile(VmThread& t, JMethod* m) {
    std::string err;
    HIR::BuildOptions bo;
    bo.osrPoints = m_threshold != ~0u;
    auto g = BuildGraph(m_vm.U(), m, bo, err);
    if (!g) {
        m_vm.Throw(t, "java/lang/LinkageError", err);
        return nullptr;
    }
    static const bool optimize = !std::getenv("RIFT_NO_OPT");
    if (optimize) {
        Opt::PipelineStats st;
        Opt::Optimize(*g, st);
    }
    Graph& G = *g;
    auto* code = new MethodCode();
    code->method = m;
    code->slotCount = G.ValueCount();
    code->refSlotStore.assign(code->slotCount, 0);
    for (ValueId v = 0; v < G.ValueCount(); ++v)
        code->refSlotStore[v] = G.V(v).type == Type::Ref;
    code->params.assign(G.B(G.Entry()).params.begin(), G.B(G.Entry()).params.end());
    std::vector<u32> blockStart(G.BlockCount(), NoIndex);
    std::vector<BlockId> edgeBlocks;
    std::vector<ValueId> scratch;
    auto makeEdge = [&](BlockId b, u32 succ) {
        const Edge& e = G.B(b).succs[succ];
        EdgeInfo info{e.target, u32(code->moves.size()), 0};
        auto args = G.EdgeArgs(b, succ, scratch);
        const auto& params = G.B(e.target).params;
        for (u32 i = 0; i < args.size(); ++i) {
            if (args[i] == params[i])
                continue;
            code->moves.push_back(args[i]);
            code->moves.push_back(params[i]);
            ++info.moveCount;
        }
        code->edges.push_back(info);
        edgeBlocks.push_back(e.target);
        return u32(code->edges.size() - 1);
    };
    bool ok = true;
    for (BlockId b : G.ReversePostOrder()) {
        blockStart[b] = u32(code->insns.size());
        ValueId term = G.Terminator(b);
        bool tryBlock = term != NoIndex && G.V(term).op == Op::TryJump;
        u32 handler = tryBlock ? makeEdge(b, 1) : NoIndex;
        for (ValueId v = G.B(b).first; v != NoIndex && ok; v = G.V(v).next) {
            const Value& x = G.V(v);
            Insn in{};
            in.op = x.op;
            in.type = x.type;
            in.dst = v;
            in.handler = NoIndex;
            in.bci = x.bci;
            in.aux = x.aux;
            in.a = x.operandCount > 0 ? G.Operand(v, 0) : NoIndex;
            in.b = x.operandCount > 1 ? G.Operand(v, 1) : NoIndex;
            in.c = x.operandCount > 2 ? G.Operand(v, 2) : NoIndex;
            in.sub = x.operandCount > 0 ? G.V(G.Operand(v, 0)).type : Type::Void;
            if (MayThrow(x.op) && tryBlock && v != term)
                in.handler = handler;
            switch (x.op) {
            case Op::Const:
                in.aux = Canon(x.type, x.aux);
                break;
            case Op::GetField:
            case Op::PutField:
                in.c = m_vm.FieldOffset(x.Ptr<JField>());
                if (x.op == Op::PutField)
                    in.sub = G.V(G.Operand(v, 1)).type;
                break;
            case Op::GetStatic:
            case Op::PutStatic:
                in.aux = OfRef(m_vm.StaticAddress(x.Ptr<JField>()));
                break;
            case Op::New:
            case Op::NewArray:
            case Op::NewMultiArray:
            case Op::CheckCast:
            case Op::InstanceOf:
            case Op::ClassIs:
            case Op::ClassInit:
                in.aux = OfRef(m_vm.Class(x.Ptr<JClass>()));
                if (x.op == Op::NewMultiArray) {
                    in.a = u32(code->operands.size());
                    in.b = x.operandCount;
                    for (u32 i = 0; i < x.operandCount; ++i)
                        code->operands.push_back(G.Operand(v, i));
                }
                break;
            case Op::ConstString:
                in.aux = OfRef(m_vm.ConstantString(t, Symbol{u32(x.aux)}));
                break;
            case Op::ConstClass:
                in.aux = OfRef(m_vm.Mirror(t, m_vm.Class(x.Ptr<JClass>())));
                break;
            case Op::InvokeStatic:
            case Op::InvokeSpecial:
            case Op::InvokeVirtual:
            case Op::InvokeInterface:
            case Op::InvokeHandle:
            case Op::InvokeDynamic:
                in.a = u32(code->operands.size());
                in.b = x.operandCount;
                for (u32 i = 0; i < x.operandCount; ++i)
                    code->operands.push_back(G.Operand(v, i));
                if (x.op != Op::InvokeHandle && x.op != Op::InvokeDynamic) {
                    in.c = u32(code->caches.size());
                    code->caches.emplace_back();
                }
                if (x.op == Op::InvokeHandle)
                    in.c = CallSiteDescriptor(m, x.bci).id;
                break;
            case Op::OsrPoint: {
                auto* info = x.Ptr<HIR::OsrLocals>();
                OsrPoint p;
                p.bci = info->bci;
                p.locals.assign(info->locals, info->locals + info->count);
                in.a = u32(code->operands.size());
                in.b = x.operandCount;
                in.c = u32(code->osr.size());
                for (u32 i = 0; i < x.operandCount; ++i) {
                    code->operands.push_back(G.Operand(v, i));
                    p.types.push_back(G.V(G.Operand(v, i)).type);
                }
                code->osr.push_back(std::move(p));
                break;
            }
            case Op::Jump:
            case Op::TryJump:
                in.op = Op::Jump;
                in.a = makeEdge(b, 0);
                break;
            case Op::Branch:
                in.b = makeEdge(b, 0);
                in.c = makeEdge(b, 1);
                break;
            case Op::Switch: {
                auto* table = x.Ptr<SwitchTable>();
                in.aux = code->switchKeys.size();
                in.c = table->count;
                code->switchKeys.insert(code->switchKeys.end(), table->keys, table->keys + table->count);
                in.b = u32(code->edges.size());
                for (u32 i = 0; i < G.B(b).succs.size(); ++i)
                    makeEdge(b, i);
                break;
            }
            case Op::Throw:
                in.handler = G.B(b).succs.empty() ? NoIndex : makeEdge(b, 0);
                break;
            case Op::Return:
                if (!x.operandCount)
                    in.a = NoIndex;
                break;
            default:
                break;
            }
            if (t.exception) {
                ok = false;
                break;
            }
            code->insns.push_back(in);
        }
        if (!ok)
            break;
    }
    if (!ok) {
        delete code;
        return nullptr;
    }
    for (usize i = 0; i < code->edges.size(); ++i)
        code->edges[i].target = blockStart[edgeBlocks[i]];
    code->Publish();
    return code;
}

u64 Interpreter::Invoke(VmThread& t, JMethod* m, const u64* args, u32 argc) {
    if (NativeFn fn = m_vm.Native().Find(m)) {
        if (!m->IsNative())
            return fn(t, args);
        NativeFrame frame(t, m);
        return fn(t, args);
    }
    if (m->IsNative()) {
        NativeFrame frame(t, m);
        return m_vm.Native().CallUnbound(t, m, args, argc);
    }
    if (m->IsAbstract()) {
        m_vm.Throw(t, "java/lang/AbstractMethodError",
                   std::format("{}.{}", m_vm.Sym().Str(m->owner->name), m_vm.Sym().Str(m->name)));
        return 0;
    }
    if (JitEntry e = Tier(t, m)) {
        JavaScope java(t);
        return e(&t, argc > 0 ? args[0] : 0, argc > 1 ? args[1] : 0, argc > 2 ? args[2] : 0, args + 3);
    }
    if (u64 r; Natives::CallSpun(t, m, args, argc, r))
        return r;
    MethodCode* code = Code(t, m);
    if (!code) {
        if (!t.exception)
            m_vm.Throw(t, "java/lang/LinkageError",
                       std::format("cannot compile {}.{}{}", m_vm.Sym().Str(m->owner->name), m_vm.Sym().Str(m->name),
                                   m_vm.Sym().Str(m->desc)));
        return 0;
    }
#ifdef RIFT_RUNTIME_ONLY
    return 0;
#else
    return Execute(t, *code, args, argc);
#endif
}

usize Interpreter::CodeBytes() const {
    usize n = 0;
    for (const MethodCode* c : m_codes)
        if (c)
            n += sizeof(MethodCode) + c->insns.capacity() * sizeof(Insn) + c->operands.capacity() * 4 +
                 c->edges.capacity() * sizeof(EdgeInfo) + c->moves.capacity() * 4 + c->params.capacity() * 4 +
                 c->refSlotStore.capacity() + c->caches.capacity() * 16 + c->switchKeys.capacity() * 4;
    return n;
}

usize Interpreter::CodeCount() const {
    return usize(std::count_if(m_codes.begin(), m_codes.end(), [](const MethodCode* c) { return c != nullptr; }));
}

void Interpreter::ForEachFrameRoot(VmThread& t, const std::function<void(Object*&)>& f) {
    for (Frame* fr = t.top; fr; fr = fr->parent)
        for (u32 i = 0; i < fr->code->slotCount; ++i)
            if (fr->code->refSlots[i] && fr->slots[i])
                f(*reinterpret_cast<Object**>(&fr->slots[i]));
}

namespace {

// RIFT_INTERP_PROFILE: invocation counts of interpreted methods, printed at exit.
struct InterpProfile {
    std::unordered_map<JMethod*, u64> counts;
    Vm* vm = nullptr;
    static InterpProfile* Get() {
        static InterpProfile* p = [] {
            if (!std::getenv("RIFT_INTERP_PROFILE"))
                return static_cast<InterpProfile*>(nullptr);
            auto* q = new InterpProfile();
            std::atexit([] { Get()->Dump(); });
            return q;
        }();
        return p;
    }
    u64 total = 0;
    void Dump() {
        FILE* out = std::fopen(std::getenv("RIFT_INTERP_PROFILE"), "w");
        if (!out)
            return;
        std::vector<std::pair<u64, JMethod*>> top;
        for (auto& [m, n] : counts)
            top.push_back({n, m});
        std::sort(top.rbegin(), top.rend());
        for (usize i = 0; i < top.size() && i < 40; ++i)
            std::fprintf(out, "%12llu %s.%s%s\n", (unsigned long long)top[i].first,
                         std::string(vm->Sym().Str(top[i].second->owner->name)).c_str(),
                         std::string(vm->Sym().Str(top[i].second->name)).c_str(),
                         std::string(vm->Sym().Str(top[i].second->desc)).c_str());
        std::fclose(out);
    }
};

} // namespace

u64 Interpreter::Execute(VmThread& t, MethodCode& code, const u64* args, u32 argc) {
    if (InterpProfile* p = InterpProfile::Get()) {
        p->vm = &m_vm;
        ++p->counts[code.method];
        if ((++p->total & ((1u << 22) - 1)) == 0)
            p->Dump();
    }
    usize base = t.sp;
    if (base + code.slotCount + 64 > t.stack.size() || ++t.nativeDepth > 4000) {
        --t.nativeDepth;
        m_vm.Throw(t, "java/lang/StackOverflowError");
        return 0;
    }
    u64* s = t.stack.data() + base;
    std::memset(s, 0, code.slotCount * sizeof(u64));
    t.sp += code.slotCount;
    Frame frame{t.top, &code, s, 0};
    t.top = &frame;
    for (u32 i = 0; i < code.params.size() && i < argc; ++i)
        s[code.params[i]] = args[i];
    const Insn* insns = code.insns.data();
    const Insn* ip = insns;
    u64 result = 0;
    u64 argv[32];
    std::vector<u64> bigArgs;
    auto takeEdge = [&](u32 e) {
        const EdgeInfo& E = code.edges[e];
        const u32* mv = code.moves.data() + E.moveBegin;
        if (E.moveCount == 1) {
            s[mv[1]] = s[mv[0]];
        } else if (E.moveCount) {
            u64 tmp[64];
            std::vector<u64> big;
            u64* buf = E.moveCount <= 64 ? tmp : (big.resize(E.moveCount), big.data());
            for (u32 i = 0; i < E.moveCount; ++i)
                buf[i] = s[mv[2 * i]];
            for (u32 i = 0; i < E.moveCount; ++i)
                s[mv[2 * i + 1]] = buf[i];
        }
        const Insn* next = insns + E.target;
        if (next <= ip) {
            if (m_threshold != ~0u && code.method->id < m_hotness.size() && m_hotness[code.method->id] < m_threshold)
                m_hotness[code.method->id] += 16;
            if (m_vm.Lock().Contended())
                m_vm.YieldLock(t);
        }
        ip = next;
    };
    // A handler owns the exception from here on, whether or not its ExceptionObject survived optimization.
    auto catchException = [&] {
        t.caught = t.exception;
        t.exception = nullptr;
    };
#define THROW_CHECK                                                                                                    \
    if (t.exception) {                                                                                                 \
        if (in.handler != NoIndex) {                                                                                   \
            catchException();                                                                                          \
            takeEdge(in.handler);                                                                                      \
            continue;                                                                                                  \
        }                                                                                                              \
        goto unwind;                                                                                                   \
    }
#define THROW_NEW(cls, msg)                                                                                            \
    {                                                                                                                  \
        m_vm.Throw(t, cls, msg);                                                                                       \
        THROW_CHECK                                                                                                    \
    }
    for (;;) {
        const Insn& in = *ip;
        frame.pc = u32(ip - insns);
        ++ip;
        u64* d = &s[in.dst];
        switch (in.op) {
        case Op::Nop:
        case Op::Param:
            break;
        case Op::Const:
            *d = in.aux;
            break;
        case Op::ConstNull:
            *d = 0;
            break;
        case Op::ConstString:
        case Op::ConstClass:
            *d = in.aux;
            break;
        case Op::ConstMethodType:
        case Op::ConstMethodHandle:
        case Op::ConstDynamic:
            *d = m_vm.Native().ResolveConstant(t, code.method, in.op, in.aux);
            THROW_CHECK
            break;
        case Op::ExceptionObject:
            *d = OfRef(t.caught);
            t.caught = nullptr;
            break;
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
        case Op::UShr: {
            u64 x = s[in.a], y = s[in.b];
            switch (in.type) {
            case Type::I32: {
                i32 a = I32(x), b = I32(y);
                i32 r;
                switch (in.op) {
                case Op::Add: r = i32(u32(a) + u32(b)); break;
                case Op::Sub: r = i32(u32(a) - u32(b)); break;
                case Op::Mul: r = i32(u32(a) * u32(b)); break;
                case Op::Div: r = b == -1 ? i32(0u - u32(a)) : b ? a / b : 0; break;
                case Op::Rem: r = b == -1 || !b ? 0 : a % b; break;
                case Op::And: r = a & b; break;
                case Op::Or: r = a | b; break;
                case Op::Xor: r = a ^ b; break;
                case Op::Shl: r = i32(u32(a) << (b & 31)); break;
                case Op::Shr: r = a >> (b & 31); break;
                default: r = i32(u32(a) >> (b & 31)); break;
                }
                *d = OfI32(r);
                break;
            }
            case Type::I64: {
                i64 a = I64(x), b = I64(y);
                i64 r;
                switch (in.op) {
                case Op::Add: r = i64(u64(a) + u64(b)); break;
                case Op::Sub: r = i64(u64(a) - u64(b)); break;
                case Op::Mul: r = i64(u64(a) * u64(b)); break;
                case Op::Div: r = b == -1 ? i64(0 - u64(a)) : b ? a / b : 0; break;
                case Op::Rem: r = b == -1 || !b ? 0 : a % b; break;
                case Op::And: r = a & b; break;
                case Op::Or: r = a | b; break;
                case Op::Xor: r = a ^ b; break;
                case Op::Shl: r = i64(u64(a) << (y & 63)); break;
                case Op::Shr: r = a >> (y & 63); break;
                default: r = i64(u64(a) >> (y & 63)); break;
                }
                *d = u64(r);
                break;
            }
            case Type::F32: {
                f32 a = F32(x), b = F32(y), r;
                switch (in.op) {
                case Op::Add: r = a + b; break;
                case Op::Sub: r = a - b; break;
                case Op::Mul: r = a * b; break;
                case Op::Div: r = a / b; break;
                default: r = std::fmod(a, b); break;
                }
                *d = OfF32(r);
                break;
            }
            case Type::F64: {
                f64 a = F64(x), b = F64(y), r;
                switch (in.op) {
                case Op::Add: r = a + b; break;
                case Op::Sub: r = a - b; break;
                case Op::Mul: r = a * b; break;
                case Op::Div: r = a / b; break;
                default: r = std::fmod(a, b); break;
                }
                *d = OfF64(r);
                break;
            }
            default: {
                u64 r;
                switch (in.op) {
                case Op::And: r = x & y; break;
                case Op::Or: r = x | y; break;
                case Op::Xor: r = x ^ y; break;
                default: r = x + y; break;
                }
                *d = Canon(in.type, r);
                break;
            }
            }
            break;
        }
        case Op::Neg:
            switch (in.type) {
            case Type::I32: *d = OfI32(i32(0u - u32(s[in.a]))); break;
            case Type::I64: *d = 0 - s[in.a]; break;
            case Type::F32: *d = OfF32(-F32(s[in.a])); break;
            default: *d = OfF64(-F64(s[in.a])); break;
            }
            break;
        case Op::LCmp: {
            i64 a = I64(s[in.a]), b = I64(s[in.b]);
            *d = OfI32(a < b ? -1 : a > b);
            break;
        }
        case Op::FCmpL:
        case Op::FCmpG: {
            f64 a = in.sub == Type::F32 ? F32(s[in.a]) : F64(s[in.a]);
            f64 b = in.sub == Type::F32 ? F32(s[in.b]) : F64(s[in.b]);
            *d = OfI32(std::isnan(a) || std::isnan(b) ? (in.op == Op::FCmpL ? -1 : 1) : a < b ? -1 : a > b);
            break;
        }
        case Op::Compare:
        case Op::RefCompare: {
            bool r;
            if (in.sub == Type::F32)
                r = CompareFloat(in.aux, F32(s[in.a]), F32(s[in.b]));
            else if (in.sub == Type::F64)
                r = CompareFloat(in.aux, F64(s[in.a]), F64(s[in.b]));
            else if (in.sub == Type::Ref)
                r = (s[in.a] == s[in.b]) == (CompareCond(in.aux) == Cond::Eq);
            else
                r = CompareInt(CompareCond(in.aux), in.sub, s[in.a], s[in.b]);
            *d = r;
            break;
        }
        case Op::Convert: {
            u64 x = s[in.a];
            Type from = in.sub, to = in.type;
            if (IsInt(from) && IsInt(to)) {
                *d = Canon(to, from == Type::I64 ? x : Canon(from, x));
            } else if (IsInt(from)) {
                i64 v = from == Type::I64 ? I64(x) : I64(Canon(from, x));
                *d = to == Type::F32 ? OfF32(f32(v)) : OfF64(f64(v));
            } else {
                f64 f = from == Type::F32 ? F32(x) : F64(x);
                if (to == Type::I32)
                    *d = OfI32(from == Type::F32 ? FloatToInt<i32>(F32(x)) : FloatToInt<i32>(f));
                else if (to == Type::I64)
                    *d = u64(from == Type::F32 ? FloatToInt<i64>(F32(x)) : FloatToInt<i64>(f));
                else if (to == Type::F32)
                    *d = OfF32(f32(f));
                else
                    *d = OfF64(f);
            }
            break;
        }
        case Op::Extend:
            *d = Canon(in.sub, s[in.a]);
            break;
        case Op::Narrow:
            *d = Canon(in.type, s[in.a]);
            break;
        case Op::Select:
            *d = (s[in.a] & 1) ? s[in.b] : s[in.c];
            break;
        case Op::Intrinsic:
        case Op::IntrinsicGuard: {
            u64 args[3];
            u32 n = 0;
            for (u32 o : {in.a, in.b, in.c})
                if (o != NoIndex)
                    args[n++] = s[o];
            auto id = Opt::Intrinsic(in.aux);
            auto r = Opt::FoldIntrinsic(id, std::span<const u64>(args, n));
            if (!r) {
                using enum Opt::Intrinsic;
                bool div = id == FloorDivI || id == FloorDivL || id == FloorModI || id == FloorModL ||
                           id == DivideUnsignedI || id == DivideUnsignedL || id == RemainderUnsignedI ||
                           id == RemainderUnsignedL;
                std::string msg = div                  ? "/ by zero"
                                  : id == AbsExactI    ? "Overflow to represent absolute value of Integer.MIN_VALUE"
                                  : id == AbsExactL    ? "Overflow to represent absolute value of Long.MIN_VALUE"
                                  : in.sub == Type::I64 && id != ToIntExact ? "long overflow"
                                                                            : "integer overflow";
                THROW_NEW("java/lang/ArithmeticException", msg)
            }
            *d = Canon(in.type, *r);
            break;
        }
        case Op::Pi:
            *d = s[in.a];
            break;
        case Op::NullCheck:
            if (!s[in.a])
                THROW_NEW("java/lang/NullPointerException", {})
            *d = s[in.a];
            break;
        case Op::BoundsCheck: {
            auto* arr = static_cast<Array*>(Ref(s[in.a]));
            i32 idx = I32(s[in.b]);
            if (u32(idx) >= u32(arr->length))
                THROW_NEW("java/lang/ArrayIndexOutOfBoundsException",
                          std::format("Index {} out of bounds for length {}", idx, arr->length))
            *d = OfI32(idx);
            break;
        }
        case Op::DivZeroCheck:
            if ((in.sub == Type::I64 ? s[in.a] : u64(u32(s[in.a]))) == 0)
                THROW_NEW("java/lang/ArithmeticException", "/ by zero")
            *d = s[in.a];
            break;
        case Op::NegativeSizeCheck:
            if (I32(s[in.a]) < 0)
                THROW_NEW("java/lang/NegativeArraySizeException", std::to_string(I32(s[in.a])))
            *d = s[in.a];
            break;
        case Op::CheckCast: {
            Object* o = Ref(s[in.a]);
            auto* target = reinterpret_cast<RClass*>(in.aux);
            if (o && !m_vm.IsAssignable(o->klass, target))
                THROW_NEW("java/lang/ClassCastException", m_vm.CastMessage(t, o->klass, target))
            *d = s[in.a];
            break;
        }
        case Op::ArrayStoreCheck: {
            auto* arr = static_cast<Array*>(Ref(s[in.a]));
            Object* v = Ref(s[in.b]);
            if (v && !m_vm.IsAssignable(v->klass, arr->klass->component))
                THROW_NEW("java/lang/ArrayStoreException", JavaName(v->klass->Name()))
            break;
        }
        case Op::LinkError: {
            std::string_view what = m_vm.Sym().Str(Symbol{u32(in.aux)});
            usize nl = what.find('\n');
            THROW_NEW(what.substr(0, nl), what.substr(nl + 1))
        }
        case Op::ClassInit: {
            auto* c = reinterpret_cast<RClass*>(in.aux);
            if (c->init != InitState::Initialized) {
                m_vm.Initialize(t, c);
                THROW_CHECK
            }
            break;
        }
        case Op::InstanceOf: {
            Object* o = Ref(s[in.a]);
            *d = o && m_vm.IsAssignable(o->klass, reinterpret_cast<RClass*>(in.aux));
            break;
        }
        case Op::ClassIs: {
            Object* o = Ref(s[in.a]);
            *d = o && o->klass == reinterpret_cast<RClass*>(in.aux);
            break;
        }
        case Op::ArrayLength:
            *d = OfI32(static_cast<Array*>(Ref(s[in.a]))->length);
            break;
        case Op::GetField:
            *d = Load(in.type, reinterpret_cast<u8*>(Ref(s[in.a])) + in.c);
            break;
        case Op::PutField:
            Store(in.sub, reinterpret_cast<u8*>(Ref(s[in.a])) + in.c, s[in.b]);
            break;
        case Op::GetStatic:
            *d = Load(in.type, reinterpret_cast<u8*>(in.aux));
            break;
        case Op::PutStatic:
            Store(in.sub, reinterpret_cast<u8*>(in.aux), s[in.a]);
            break;
        case Op::ArrayLoad: {
            auto* arr = static_cast<Array*>(Ref(s[in.a]));
            *d = Load(in.type, arr->Data() + (u64(u32(s[in.b])) << TypeShift(in.type)));
            break;
        }
        case Op::ArrayStore: {
            auto* arr = static_cast<Array*>(Ref(s[in.a]));
            Type et = Type(in.aux);
            Store(et, arr->Data() + (u64(u32(s[in.b])) << TypeShift(et)), s[in.c]);
            break;
        }
        case Op::New: {
            auto* c = reinterpret_cast<RClass*>(in.aux);
            if (c->jc->IsAbstract() || c->jc->IsInterface())
                THROW_NEW("java/lang/InstantiationError", std::string(c->Name()))
            *d = OfRef(m_vm.New(t, c));
            THROW_CHECK
            break;
        }
        case Op::NewArray:
            *d = OfRef(m_vm.NewArray(t, reinterpret_cast<RClass*>(in.aux), I32(s[in.a])));
            THROW_CHECK
            break;
        case Op::NewMultiArray: {
            std::vector<i32> dims;
            for (u32 i = 0; i < in.b; ++i)
                dims.push_back(I32(s[code.operands[in.a + i]]));
            *d = OfRef(m_vm.Native().NewMultiArray(t, reinterpret_cast<RClass*>(in.aux), dims));
            THROW_CHECK
            break;
        }
        case Op::InvokeStatic:
        case Op::InvokeSpecial:
        case Op::InvokeVirtual:
        case Op::InvokeInterface:
        case Op::InvokeHandle:
        case Op::InvokeDynamic: {
            u64* av = argv;
            if (in.b > 32) {
                bigArgs.resize(in.b);
                av = bigArgs.data();
            }
            for (u32 i = 0; i < in.b; ++i)
                av[i] = s[code.operands[in.a + i]];
            auto* m = reinterpret_cast<JMethod*>(in.aux);
            u64 r;
            if (in.op == Op::InvokeVirtual || in.op == Op::InvokeInterface) {
                Object* recv = Ref(av[0]);
                if (!recv)
                    THROW_NEW("java/lang/NullPointerException", {})
                auto& cache = code.caches[in.c];
                ++cache.count;
                JMethod* target;
                if (cache.klass == recv->klass) {
                    target = cache.target;
                    ++cache.hits[cache.current];
                } else {
                    target = m_vm.Dispatch(recv->klass, m);
                    if (!target)
                        THROW_NEW("java/lang/AbstractMethodError",
                                  std::format("{}.{}", recv->klass->Name(), m_vm.Sym().Str(m->name)))
                    cache.klass = recv->klass;
                    cache.target = target;
                    if (!cache.mega) {
                        u32 i = 0;
                        while (i < SiteClasses && cache.seen[i] && cache.seen[i] != recv->klass)
                            ++i;
                        if (i == SiteClasses) {
                            cache.mega = true;
                        } else {
                            cache.seen[i] = recv->klass;
                            cache.current = u8(i);
                            ++cache.hits[i];
                        }
                    }
                }
                r = Invoke(t, target, av, in.b);
            } else if (in.op == Op::InvokeHandle) {
                r = m_vm.Native().InvokeHandle(t, m, Symbol{in.c}, av, in.b);
            } else {
                if (in.op != Op::InvokeDynamic)
                    ++code.caches[in.c].count;
                r = Invoke(t, m, av, in.b);
            }
            THROW_CHECK
            *d = in.type == Type::Void ? 0 : Canon(in.type, r);
            break;
        }
        case Op::MonitorEnter:
            if (!s[in.a])
                THROW_NEW("java/lang/NullPointerException", {})
            m_vm.MonitorEnter(t, Ref(s[in.a]));
            break;
        case Op::MonitorExit:
            if (!m_vm.MonitorExit(t, Ref(s[in.a])))
                THROW_NEW("java/lang/IllegalMonitorStateException", {})
            break;
        case Op::OsrPoint: {
            OsrPoint& p = code.osr[in.c];
            if (++p.count < m_jit->Options().osr || p.failed)
                break;
            if (!p.entry) {
                Object* pending = t.exception;
                t.exception = nullptr;
                p.entry = m_jit->CompileOsr(t, code.method, p.bci, p.locals, p.types);
                t.exception = pending;
                if (!p.entry) {
                    p.failed = true;
                    break;
                }
            }
            u64 a[RegisterArgs] = {};
            std::vector<u64> rest(in.b > RegisterArgs ? in.b - RegisterArgs : 0);
            for (u32 i = 0; i < in.b; ++i)
                (i < RegisterArgs ? a[i] : rest[i - RegisterArgs]) = s[code.operands[in.a + i]];
            {
                JavaScope java(t);
                result = p.entry(&t, a[0], a[1], a[2], rest.data());
            }
            if (t.exception)
                goto unwind;
            goto done;
        }
        case Op::Jump:
            takeEdge(in.a);
            break;
        case Op::Branch:
            takeEdge((s[in.a] & 1) ? in.b : in.c);
            break;
        case Op::Switch: {
            const i32* keys = code.switchKeys.data() + in.aux;
            i32 key = I32(s[in.a]);
            u32 succ = 0;
            for (u32 i = 0; i < in.c; ++i)
                if (keys[i] == key) {
                    succ = i + 1;
                    break;
                }
            takeEdge(in.b + succ);
            break;
        }
        case Op::Return:
            result = in.a == NoIndex ? 0 : s[in.a];
            goto done;
        case Op::Throw: {
            Object* e = Ref(s[in.a]);
            if (!e)
                m_vm.Throw(t, "java/lang/NullPointerException");
            else
                t.exception = e;
            if (in.handler != NoIndex) {
                catchException();
                takeEdge(in.handler);
                continue;
            }
            goto unwind;
        }
        case Op::Unreachable:
            THROW_NEW("java/lang/InternalError", "reached unreachable code")
            break;
        default:
            THROW_NEW("java/lang/InternalError", std::format("unsupported op {}", u32(in.op)))
            break;
        }
    }
#undef THROW_CHECK
#undef THROW_NEW
unwind:
    result = 0;
done:
    t.top = frame.parent;
    t.sp = base;
    --t.nativeDepth;
    return result;
}

} // namespace Rift::Runtime
