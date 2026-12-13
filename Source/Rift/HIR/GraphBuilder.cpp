#include "Rift/HIR/GraphBuilder.h"

#include "Rift/ClassFile/JsrInliner.h"
#include "Rift/ClassFile/Opcodes.h"
#include "Rift/Support/BitVector.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>
#include <bit>
#include <map>

namespace Rift::HIR {

namespace {

u16 U2(const u8* p) { return u16(p[0] << 8 | p[1]); }
i16 S2(const u8* p) { return i16(U2(p)); }
i32 S4(const u8* p) { return i32(u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]); }

struct BcBlock {
    u32 start = 0;
    u32 end = 0;
    BlockId block = NoIndex;
    bool entered = false;
    std::vector<ValueId> localParams;
    u32 stackDepth = 0;
    std::vector<u32> succs;
    BitVector gen, kill, liveIn, liveOut;
};

struct State {
    std::vector<ValueId> locals;
    std::vector<ValueId> stack;
};

struct Dispatch {
    BlockId block = NoIndex;
    std::vector<u32> slots;
};

class Builder {
public:
    Builder(Universe& u, JMethod* m, const BuildOptions& o, std::string& error)
        : m_u(u), m_symbols(u.Symbols()), m_method(m), m_options(o), m_error(error) {}

    std::unique_ptr<Graph> Run();
    std::unique_ptr<Graph> BuildOsr();

private:
    // Inside bytecode, a reference that does not resolve throws when reached, as the JVM resolves lazily.
    bool LinkFail(std::string_view errorClass, std::string msg) {
        if (!m_lazyLinking)
            return Fail(std::move(msg));
        if (m_linkError.empty())
            m_linkError = std::string(errorClass) + "\n" + msg;
        return false;
    }

    bool Fail(std::string msg) {
        if (m_error.empty())
            m_error = std::string(m_symbols.Str(m_method->owner->name)) + "." +
                      std::string(m_symbols.Str(m_method->name)) + std::string(m_symbols.Str(m_method->desc)) +
                      " @" + std::to_string(m_pc) + ": " + msg;
        return false;
    }

    bool DiscoverBlocks();
    void ComputeHandlerChains();
    void ComputeLiveness();
    u32 BlockAt(u32 pc) const { return m_blockOf[pc]; }

    std::vector<ValueId> EnterBlock(BlockId from, const State& s, u32 target);
    std::vector<ValueId> DispatchArgs(BlockId from, const State& s, Dispatch& d);
    Dispatch& GetDispatch(u32 chain, const State& s);
    void BuildDispatch(u32 chain, Dispatch& d);
    ValueId DefaultValue(BlockId b, Type t);
    bool ProcessBlock(u32 index);
    bool Interpret(State& s, u32 pc, u32 len, bool& terminated);

    ValueId Emit(Op op, Type t, std::initializer_list<ValueId> operands, u64 aux = 0);
    ValueId EmitN(Op op, Type t, std::span<const ValueId> operands, u64 aux = 0);
    void AfterThrowing(const State& s);
    ValueId EmitChecked(const State& s, Op op, Type t, std::initializer_list<ValueId> operands, u64 aux = 0);
    ValueId EmitCheckedN(const State& s, Op op, Type t, std::span<const ValueId> operands, u64 aux = 0);
    ValueId NullCheck(const State& s, ValueId v);
    ValueId ToStack(ValueId v);
    ValueId FromStack(ValueId v, Type t);
    void SetDeclaredStamp(ValueId v, std::string_view desc);
    // Narrows v to exactly c (when c is set and fits what v is declared as).
    void SetExactStamp(ValueId v, JClass* c);
    void ClassInit(const State& s, JClass* c);

    void Push(State& s, ValueId v) { s.stack.push_back(v); }
    ValueId Pop(State& s) {
        ValueId v = s.stack.back();
        s.stack.pop_back();
        return v;
    }
    u32 Category(ValueId v) const { return IsWide(m_g->V(v).type) ? 2 : 1; }
    void Load(State& s, u32 idx) { Push(s, s.locals[idx]); }
    void Store(State& s, u32 idx, ValueId v);

    JClass* ResolveClass(Symbol name);
    JField* ResolveField(u16 cpIndex, bool isStatic);
    JMethod* ResolveMethod(u16 cpIndex, Bc op, Symbol& callDesc);
    bool Ldc(State& s, u16 index);
    bool Invoke(State& s, Bc op, u16 index);
    bool Branch(State& s, Cond c, ValueId a, ValueId b, u32 target, u32 fallthrough);

    Universe& m_u;
    SymbolTable& m_symbols;
    JMethod* m_method;
    const BuildOptions& m_options;
    std::string& m_error;
    std::unique_ptr<Graph> m_g;
    const Code* m_code = nullptr;
    const ClassFile* m_cf = nullptr;
    const u8* m_bc = nullptr;
    u32 m_len = 0;
    u32 m_maxLocals = 0;
    u32 m_pc = 0;
    bool m_lazyLinking = false;
    std::string m_linkError;
    BlockId m_cur = NoIndex;
    std::vector<BcBlock> m_blocks;
    std::vector<u8> m_loopHead; // by block index: the target of a backward branch
    std::vector<u32> m_blockOf;
    std::vector<u32> m_chainOf;
    std::vector<std::vector<u32>> m_chains;
    std::vector<Dispatch> m_dispatch;
    std::vector<u32> m_worklist;
    ValueId m_lock = NoIndex;
    u32 m_syncHandler = NoIndex;
};

bool Builder::DiscoverBlocks() {
    std::vector<u8> leader(m_len + 1, 0);
    std::vector<u8> start(m_len + 1, 0);
    leader[0] = 1;
    for (u32 pc = 0; pc < m_len;) {
        m_pc = pc;
        u32 n = InstructionLength(m_bc, pc, m_len);
        if (!n)
            return Fail("malformed bytecode");
        start[pc] = 1;
        Bc op = Bc(m_bc[pc]);
        auto target = [&](i32 off) {
            i64 t = i64(pc) + off;
            if (t < 0 || t >= m_len)
                return false;
            leader[t] = 1;
            return true;
        };
        switch (op) {
        case Bc::IfEq:
        case Bc::IfNe:
        case Bc::IfLt:
        case Bc::IfGe:
        case Bc::IfGt:
        case Bc::IfLe:
        case Bc::IfICmpEq:
        case Bc::IfICmpNe:
        case Bc::IfICmpLt:
        case Bc::IfICmpGe:
        case Bc::IfICmpGt:
        case Bc::IfICmpLe:
        case Bc::IfACmpEq:
        case Bc::IfACmpNe:
        case Bc::IfNull:
        case Bc::IfNonNull:
        case Bc::Goto:
            if (!target(S2(m_bc + pc + 1)))
                return Fail("branch out of range");
            leader[pc + n] = 1;
            break;
        case Bc::GotoW:
            if (!target(S4(m_bc + pc + 1)))
                return Fail("branch out of range");
            leader[pc + n] = 1;
            break;
        case Bc::Jsr:
        case Bc::JsrW:
        case Bc::Ret:
            return Fail("jsr/ret must be inlined before graph building");
        case Bc::TableSwitch:
        case Bc::LookupSwitch: {
            u32 base = (pc + 4) & ~3u;
            if (!target(S4(m_bc + base)))
                return Fail("switch target out of range");
            if (op == Bc::TableSwitch) {
                i32 lo = S4(m_bc + base + 4), hi = S4(m_bc + base + 8);
                for (i64 k = 0; k <= i64(hi) - lo; ++k)
                    if (!target(S4(m_bc + base + 12 + u32(k) * 4)))
                        return Fail("switch target out of range");
            } else {
                u32 count = u32(S4(m_bc + base + 4));
                for (u32 k = 0; k < count; ++k)
                    if (!target(S4(m_bc + base + 12 + k * 8)))
                        return Fail("switch target out of range");
            }
            leader[pc + n] = 1;
            break;
        }
        case Bc::IReturn:
        case Bc::LReturn:
        case Bc::FReturn:
        case Bc::DReturn:
        case Bc::AReturn:
        case Bc::Return:
        case Bc::AThrow:
            leader[pc + n] = 1;
            break;
        default:
            break;
        }
        pc += n;
    }
    for (const ExceptionHandler& h : m_code->handlers) {
        if (h.startPc >= h.endPc || h.endPc > m_len || h.handlerPc >= m_len || !start[h.startPc] ||
            !start[h.handlerPc] || (h.endPc < m_len && !start[h.endPc]))
            return Fail("bad exception handler range");
        leader[h.startPc] = leader[h.endPc] = leader[h.handlerPc] = 1;
    }
    m_blockOf.assign(m_len, NoIndex);
    for (u32 pc = 0; pc < m_len; ++pc) {
        if (!start[pc])
            continue;
        if (leader[pc]) {
            if (!m_blocks.empty())
                m_blocks.back().end = pc;
            m_blocks.emplace_back().start = pc;
        }
        m_blockOf[pc] = u32(m_blocks.size() - 1);
    }
    for (u32 pc = 0; pc < m_len; ++pc)
        if (leader[pc] && !start[pc])
            return Fail("branch into middle of instruction");
    m_blocks.back().end = m_len;
    return true;
}

void Builder::ComputeHandlerChains() {
    m_chainOf.assign(m_len, NoIndex);
    bool sync = m_method->IsSynchronized();
    if (sync)
        m_syncHandler = u32(m_code->handlers.size());
    std::map<std::vector<u32>, u32> ids;
    std::vector<u32> chain;
    for (u32 pc = 0; pc < m_len; ++pc) {
        chain.clear();
        for (u32 i = 0; i < m_code->handlers.size(); ++i) {
            const ExceptionHandler& h = m_code->handlers[i];
            if (pc >= h.startPc && pc < h.endPc)
                chain.push_back(i);
        }
        if (sync)
            chain.push_back(m_syncHandler);
        if (chain.empty())
            continue;
        auto [it, inserted] = ids.emplace(chain, u32(m_chains.size()));
        if (inserted)
            m_chains.push_back(chain);
        m_chainOf[pc] = it->second;
    }
    m_dispatch.resize(m_chains.size());
}

void Builder::ComputeLiveness() {
    u32 n = u32(m_blocks.size());
    for (u32 b = 0; b < n; ++b) {
        BcBlock& blk = m_blocks[b];
        blk.gen.Resize(m_maxLocals);
        blk.kill.Resize(m_maxLocals);
        blk.liveIn.Resize(m_maxLocals);
        blk.liveOut.Resize(m_maxLocals);
        auto use = [&](u32 l) {
            if (l < m_maxLocals && !blk.kill.Get(l))
                blk.gen.Set(l);
        };
        auto def = [&](u32 l, bool wide) {
            if (l < m_maxLocals)
                blk.kill.Set(l);
            if (wide && l + 1 < m_maxLocals)
                blk.kill.Set(l + 1);
        };
        Bc last = Bc::Nop;
        u32 lastPc = blk.start;
        for (u32 pc = blk.start; pc < blk.end;) {
            u8 op = m_bc[pc];
            bool wide = op == u8(Bc::Wide);
            u8 real = wide ? m_bc[pc + 1] : op;
            u32 idx = wide ? U2(m_bc + pc + 2) : (pc + 1 < m_len ? m_bc[pc + 1] : 0);
            if (real >= u8(Bc::ILoad) && real <= u8(Bc::ALoad))
                use(idx);
            else if (real >= u8(Bc::ILoad0) && real <= u8(Bc::ALoad3))
                use((real - u8(Bc::ILoad0)) & 3);
            else if (real >= u8(Bc::IStore) && real <= u8(Bc::AStore))
                def(idx, real == u8(Bc::LStore) || real == u8(Bc::DStore));
            else if (real >= u8(Bc::IStore0) && real <= u8(Bc::AStore3)) {
                u32 k = real - u8(Bc::IStore0);
                def(k & 3, (k >> 2) == 1 || (k >> 2) == 3);
            } else if (real == u8(Bc::IInc)) {
                use(idx);
                def(idx, false);
            }
            last = Bc(op);
            lastPc = pc;
            pc += InstructionLength(m_bc, pc, m_len);
        }
        auto add = [&](i64 t) { blk.succs.push_back(m_blockOf[u32(t)]); };
        switch (last) {
        case Bc::Goto:
            add(i64(lastPc) + S2(m_bc + lastPc + 1));
            break;
        case Bc::GotoW:
            add(i64(lastPc) + S4(m_bc + lastPc + 1));
            break;
        case Bc::TableSwitch:
        case Bc::LookupSwitch: {
            u32 base = (lastPc + 4) & ~3u;
            add(i64(lastPc) + S4(m_bc + base));
            if (last == Bc::TableSwitch) {
                i32 lo = S4(m_bc + base + 4), hi = S4(m_bc + base + 8);
                for (i64 k = 0; k <= i64(hi) - lo; ++k)
                    add(i64(lastPc) + S4(m_bc + base + 12 + u32(k) * 4));
            } else {
                u32 count = u32(S4(m_bc + base + 4));
                for (u32 k = 0; k < count; ++k)
                    add(i64(lastPc) + S4(m_bc + base + 12 + k * 8));
            }
            break;
        }
        case Bc::IReturn:
        case Bc::LReturn:
        case Bc::FReturn:
        case Bc::DReturn:
        case Bc::AReturn:
        case Bc::Return:
        case Bc::AThrow:
            break;
        default:
            if (last >= Bc::IfEq && last <= Bc::IfACmpNe || last == Bc::IfNull || last == Bc::IfNonNull)
                add(i64(lastPc) + S2(m_bc + lastPc + 1));
            if (blk.end < m_len)
                add(blk.end);
            break;
        }
    }
    std::vector<std::vector<u32>> handlerBlocks(n);
    for (u32 b = 0; b < n; ++b) {
        u32 chain = m_chainOf[m_blocks[b].start];
        if (chain == NoIndex)
            continue;
        for (u32 h : m_chains[chain])
            if (h != m_syncHandler)
                handlerBlocks[b].push_back(m_blockOf[m_code->handlers[h].handlerPc]);
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (u32 b = n; b-- > 0;) {
            BcBlock& blk = m_blocks[b];
            for (u32 s : blk.succs)
                blk.liveOut.Merge(m_blocks[s].liveIn);
            BitVector in = blk.liveOut;
            in.Subtract(blk.kill);
            in.Merge(blk.gen);
            for (u32 h : handlerBlocks[b])
                in.Merge(m_blocks[h].liveIn);
            if (!(in == blk.liveIn)) {
                blk.liveIn = std::move(in);
                changed = true;
            }
        }
    }
}

ValueId Builder::DefaultValue(BlockId b, Type t) {
    if (t == Type::Ref)
        return m_g->Append(b, Op::ConstNull, Type::Ref);
    return m_g->Append(b, Op::Const, t, {}, 0);
}

std::vector<ValueId> Builder::EnterBlock(BlockId from, const State& s, u32 target) {
    BcBlock& t = m_blocks[target];
    if (!t.entered) {
        t.entered = true;
        t.block = m_g->NewBlock();
        m_g->B(t.block).bci = t.start;
        t.localParams.assign(m_maxLocals, NoIndex);
        for (u32 l = 0; l < m_maxLocals; ++l)
            if (t.liveIn.Get(l) && s.locals[l] != NoIndex)
                t.localParams[l] = m_g->AddParam(t.block, m_g->V(s.locals[l]).type);
        t.stackDepth = u32(s.stack.size());
        for (ValueId v : s.stack)
            m_g->AddParam(t.block, m_g->V(v).type);
        m_worklist.push_back(target);
    }
    std::vector<ValueId> args;
    const auto& params = m_g->B(t.block).params;
    args.reserve(params.size());
    u32 p = 0;
    for (u32 l = 0; l < m_maxLocals; ++l) {
        if (t.localParams[l] == NoIndex)
            continue;
        ValueId v = s.locals[l];
        Type want = m_g->V(params[p]).type;
        args.push_back(v != NoIndex && m_g->V(v).type == want ? v : DefaultValue(from, want));
        ++p;
    }
    if (s.stack.size() != t.stackDepth) {
        Fail("inconsistent stack depth at merge");
        args.resize(params.size(), NoIndex);
        return args;
    }
    for (ValueId v : s.stack) {
        Type want = m_g->V(params[p]).type;
        args.push_back(m_g->V(v).type == want ? v : DefaultValue(from, want));
        ++p;
    }
    return args;
}

Dispatch& Builder::GetDispatch(u32 chain, const State& s) {
    Dispatch& d = m_dispatch[chain];
    if (d.block != NoIndex)
        return d;
    BitVector live(m_maxLocals);
    for (u32 h : m_chains[chain])
        if (h != m_syncHandler)
            live.Merge(m_blocks[m_blockOf[m_code->handlers[h].handlerPc]].liveIn);
    d.block = m_g->NewBlock();
    m_g->B(d.block).exceptional = true;
    for (u32 l = 0; l < m_maxLocals; ++l)
        if (live.Get(l) && s.locals[l] != NoIndex) {
            d.slots.push_back(l);
            m_g->AddParam(d.block, m_g->V(s.locals[l]).type);
        }
    BuildDispatch(chain, d);
    return d;
}

std::vector<ValueId> Builder::DispatchArgs(BlockId from, const State& s, Dispatch& d) {
    std::vector<ValueId> args;
    const auto& params = m_g->B(d.block).params;
    for (u32 i = 0; i < d.slots.size(); ++i) {
        ValueId v = s.locals[d.slots[i]];
        Type want = m_g->V(params[i]).type;
        args.push_back(v != NoIndex && m_g->V(v).type == want ? v : DefaultValue(from, want));
    }
    return args;
}

void Builder::BuildDispatch(u32 chain, Dispatch& d) {
    BlockId b = d.block;
    State hs;
    hs.locals.assign(m_maxLocals, NoIndex);
    const auto& params = m_g->B(b).params;
    for (u32 i = 0; i < d.slots.size(); ++i)
        hs.locals[d.slots[i]] = params[i];
    ValueId exc = m_g->Append(b, Op::ExceptionObject, Type::Ref);
    m_g->StampOf(exc) = {m_u.Lookup(m_u.Names().javaLangThrowable), Stamp::NonNull};
    hs.stack.push_back(exc);
    for (u32 h : m_chains[chain]) {
        if (h == m_syncHandler) {
            m_g->Append(b, Op::MonitorExit, Type::Void, {m_lock});
            m_g->Terminate(b, Op::Throw, std::span<const ValueId>(&exc, 1), {});
            return;
        }
        const ExceptionHandler& eh = m_code->handlers[h];
        u32 target = m_blockOf[eh.handlerPc];
        if (!eh.catchType) {
            auto args = EnterBlock(b, hs, target);
            m_g->Terminate(b, Op::Jump, {}, {{m_blocks[target].block, args}});
            return;
        }
        // No instance of a class missing from the closed world can be thrown, so its handler never matches.
        JClass* c = m_u.Lookup(eh.catchType);
        if (!c)
            continue;
        ValueId test = m_g->Append(b, Op::InstanceOf, Type::Bool, {exc}, u64(c));
        auto args = EnterBlock(b, hs, target);
        BlockId next = m_g->NewBlock();
        m_g->B(next).exceptional = true;
        m_g->Terminate(b, Op::Branch, std::span<const ValueId>(&test, 1),
                       {{m_blocks[target].block, args}, {next, {}}});
        b = next;
    }
    m_g->Terminate(b, Op::Throw, std::span<const ValueId>(&exc, 1), {});
}

ValueId Builder::Emit(Op op, Type t, std::initializer_list<ValueId> operands, u64 aux) {
    ValueId v = m_g->Append(m_cur, op, t, operands, aux);
    m_g->V(v).bci = m_pc;
    return v;
}

ValueId Builder::EmitN(Op op, Type t, std::span<const ValueId> operands, u64 aux) {
    ValueId v = m_g->Append(m_cur, op, t, operands, aux);
    m_g->V(v).bci = m_pc;
    return v;
}

void Builder::AfterThrowing(const State& s) {
    u32 chain = m_chainOf[m_pc];
    if (chain == NoIndex)
        return;
    Dispatch& d = GetDispatch(chain, s);
    auto args = DispatchArgs(m_cur, s, d);
    BlockId cont = m_g->NewBlock();
    m_g->Terminate(m_cur, Op::TryJump, {}, {{cont, {}}, {d.block, args}});
    m_cur = cont;
}

ValueId Builder::EmitChecked(const State& s, Op op, Type t, std::initializer_list<ValueId> operands, u64 aux) {
    ValueId v = Emit(op, t, operands, aux);
    AfterThrowing(s);
    return v;
}

ValueId Builder::EmitCheckedN(const State& s, Op op, Type t, std::span<const ValueId> operands, u64 aux) {
    ValueId v = EmitN(op, t, operands, aux);
    AfterThrowing(s);
    return v;
}

ValueId Builder::NullCheck(const State& s, ValueId v) {
    const Stamp& st = m_g->StampOf(v);
    if (st.IsNonNull())
        return v;
    Stamp refined = st;
    ValueId r = EmitChecked(s, Op::NullCheck, Type::Ref, {v});
    refined.flags |= Stamp::NonNull;
    m_g->StampOf(r) = refined;
    return r;
}

ValueId Builder::ToStack(ValueId v) {
    Type t = m_g->V(v).type;
    return IsSubInt(t) ? Emit(Op::Extend, Type::I32, {v}) : v;
}

ValueId Builder::FromStack(ValueId v, Type t) { return IsSubInt(t) ? Emit(Op::Narrow, t, {v}) : v; }

void Builder::SetDeclaredStamp(ValueId v, std::string_view desc) {
    if (JClass* c = m_u.FindLoadedDescriptor(desc))
        m_g->StampOf(v).klass = c;
}

void Builder::SetExactStamp(ValueId v, JClass* c) {
    if (!c)
        return;
    Stamp& s = m_g->StampOf(v);
    if (s.klass && !m_u.IsAssignable(c, s.klass))
        return;
    s.klass = c;
    s.flags |= Stamp::Exact;
}

void Builder::Store(State& s, u32 idx, ValueId v) {
    if (idx > 0 && s.locals[idx - 1] != NoIndex && IsWide(m_g->V(s.locals[idx - 1]).type))
        s.locals[idx - 1] = NoIndex;
    s.locals[idx] = v;
    if (IsWide(m_g->V(v).type) && idx + 1 < m_maxLocals)
        s.locals[idx + 1] = NoIndex;
}

JClass* Builder::ResolveClass(Symbol name) {
    JClass* c = m_u.Lookup(name);
    if (!c)
        LinkFail("java/lang/NoClassDefFoundError", std::string(m_symbols.Str(name)));
    return c;
}

JField* Builder::ResolveField(u16 index, bool isStatic) {
    MemberRef ref;
    if (!m_cf->pool.Member(index, ref) || m_cf->pool.Tag(index) != CpTag::Fieldref) {
        Fail("bad field reference");
        return nullptr;
    }
    JClass* c = ResolveClass(ref.owner);
    if (!c)
        return nullptr;
    JField* f = m_u.ResolveField(c, ref.name, ref.desc);
    if (!f) {
        LinkFail("java/lang/NoSuchFieldError", std::string(m_symbols.Str(ref.owner)) + "." + std::string(m_symbols.Str(ref.name)));
        return nullptr;
    }
    if (f->IsStatic() != isStatic) {
        LinkFail("java/lang/IncompatibleClassChangeError", "field access changed static-ness");
        return nullptr;
    }
    return f;
}

JMethod* Builder::ResolveMethod(u16 index, Bc op, Symbol& callDesc) {
    MemberRef ref;
    if (!m_cf->pool.Member(index, ref) || m_cf->pool.Tag(index) == CpTag::Fieldref) {
        Fail("bad method reference");
        return nullptr;
    }
    callDesc = ref.desc;
    JClass* c = ResolveClass(ref.owner);
    if (!c)
        return nullptr;
    JMethod* m;
    if (op == Bc::InvokeInterface || (ref.isInterface && op != Bc::InvokeVirtual))
        m = c->IsInterface() ? m_u.ResolveInterfaceMethod(c, ref.name, ref.desc) : nullptr;
    else
        m = m_u.ResolveMethod(c, ref.name, ref.desc);
    if (!m) {
        LinkFail("java/lang/NoSuchMethodError", std::string(m_symbols.Str(ref.owner)) + "." +
             std::string(m_symbols.Str(ref.name)) + std::string(m_symbols.Str(ref.desc)));
        return nullptr;
    }
    if (m->IsStatic() != (op == Bc::InvokeStatic)) {
        LinkFail("java/lang/IncompatibleClassChangeError", "invoke changed static-ness");
        return nullptr;
    }
    return m;
}

void Builder::ClassInit(const State& s, JClass* c) {
    JClass* self = m_method->owner;
    if (c == self || (!c->IsInterface() && !self->IsInterface() && m_u.IsSubclassOf(self, c)))
        return;
    EmitChecked(s, Op::ClassInit, Type::Void, {}, u64(c));
}

bool Builder::Ldc(State& s, u16 index) {
    const ConstantPool& cp = m_cf->pool;
    ValueId v;
    switch (cp.Tag(index)) {
    case CpTag::Integer:
        v = Emit(Op::Const, Type::I32, {}, u64(u32(cp.Int(index))));
        break;
    case CpTag::Float:
        v = Emit(Op::Const, Type::F32, {}, std::bit_cast<u32>(cp.Float(index)));
        break;
    case CpTag::Long:
        v = Emit(Op::Const, Type::I64, {}, u64(cp.Long(index)));
        break;
    case CpTag::Double:
        v = Emit(Op::Const, Type::F64, {}, std::bit_cast<u64>(cp.Double(index)));
        break;
    case CpTag::String:
        v = Emit(Op::ConstString, Type::Ref, {}, cp.String(index).id);
        m_g->StampOf(v) = {m_u.Lookup(m_u.Names().javaLangString), Stamp::NonNull | Stamp::Exact};
        break;
    case CpTag::Class: {
        JClass* c = ResolveClass(cp.ClassName(index));
        if (!c)
            return false;
        v = Emit(Op::ConstClass, Type::Ref, {}, u64(c));
        m_g->StampOf(v) = {m_u.Lookup(m_u.Names().javaLangClass), Stamp::NonNull | Stamp::Exact};
        break;
    }
    case CpTag::MethodType:
        v = Emit(Op::ConstMethodType, Type::Ref, {}, cp.MethodType(index).id);
        m_g->StampOf(v).flags = Stamp::NonNull;
        break;
    case CpTag::MethodHandle:
        v = Emit(Op::ConstMethodHandle, Type::Ref, {}, index);
        m_g->StampOf(v).flags = Stamp::NonNull;
        break;
    case CpTag::Dynamic: {
        u16 bootstrap;
        Symbol name, desc;
        if (!cp.Dynamic(index, bootstrap, name, desc))
            return Fail("bad dynamic constant");
        std::string_view d = m_u.Symbols().Str(desc);
        Type t = d == "J" ? Type::I64 : d == "F" ? Type::F32 : d == "D" ? Type::F64
                 : d.size() == 1 ? Type::I32 : Type::Ref;
        v = Emit(Op::ConstDynamic, t, {}, index);
        break;
    }
    default:
        return Fail("unsupported ldc constant");
    }
    Push(s, v);
    return true;
}

bool Builder::Invoke(State& s, Bc op, u16 index) {
    Symbol callDesc;
    JMethod* m;
    if (op == Bc::InvokeDynamic) {
        std::string err;
        m = m_u.InvokeDynamicTarget(m_method->owner, index, err);
        if (!m)
            return Fail("invokedynamic: " + err);
        callDesc = m->desc;
        op = Bc::InvokeStatic;
    } else {
        m = ResolveMethod(index, op, callDesc);
    }
    if (!m)
        return false;
    std::string_view d = m_symbols.Str(callDesc);
    MethodDescIterator it(d);
    std::vector<Type> types;
    TypeDesc td;
    while (it.Next(td))
        types.push_back(FromBasicType(td.type));
    bool hasReceiver = op != Bc::InvokeStatic;
    usize argc = types.size() + hasReceiver;
    if (s.stack.size() < argc)
        return Fail("stack underflow");
    std::vector<ValueId> args(s.stack.end() - argc, s.stack.end());
    s.stack.resize(s.stack.size() - argc);
    for (usize i = 0; i < types.size(); ++i)
        args[i + hasReceiver] = FromStack(args[i + hasReceiver], types[i]);
    if (op == Bc::InvokeStatic)
        ClassInit(s, m->owner);
    Op hop = op == Bc::InvokeStatic    ? Op::InvokeStatic
             : op == Bc::InvokeSpecial ? Op::InvokeSpecial
             : op == Bc::InvokeVirtual ? Op::InvokeVirtual
                                       : Op::InvokeInterface;
    if (m->signaturePolymorphic)
        hop = Op::InvokeHandle;
    if (hasReceiver)
        args[0] = NullCheck(s, args[0]);
    Type rt = FromBasicType(it.Return().type);
    ValueId v = EmitCheckedN(s, hop, rt, args, u64(m));
    if (rt == Type::Ref) {
        SetDeclaredStamp(v, it.Return().text);
        if (m_u.exactReturn && (hop == Op::InvokeStatic || hop == Op::InvokeSpecial))
            SetExactStamp(v, m_u.exactReturn(m));
    }
    if (rt != Type::Void)
        Push(s, ToStack(v));
    return true;
}

bool Builder::Branch(State& s, Cond c, ValueId a, ValueId b, u32 target, u32 fallthrough) {
    ValueId cond = Emit(Op::Compare, Type::Bool, {a, b}, u64(c));
    if (target >= m_len || m_blockOf[target] == NoIndex || fallthrough >= m_len)
        return Fail("bad branch target");
    u32 tb = m_blockOf[target], fb = m_blockOf[fallthrough];
    auto targs = EnterBlock(m_cur, s, tb);
    auto fargs = EnterBlock(m_cur, s, fb);
    m_g->Terminate(m_cur, Op::Branch, std::span<const ValueId>(&cond, 1),
                   {{m_blocks[tb].block, targs}, {m_blocks[fb].block, fargs}});
    return true;
}

bool Builder::ProcessBlock(u32 index) {
    BcBlock& blk = m_blocks[index];
    m_cur = blk.block;
    State s;
    s.locals.assign(m_maxLocals, NoIndex);
    const auto& params = m_g->B(blk.block).params;
    u32 p = 0;
    for (u32 l = 0; l < m_maxLocals; ++l)
        if (blk.localParams[l] != NoIndex)
            s.locals[l] = params[p++];
    for (; p < params.size(); ++p)
        s.stack.push_back(params[p]);
    if (m_options.osrPoints && m_loopHead[index] && s.stack.empty() && !m_method->IsSynchronized()) {
        std::vector<ValueId> live;
        std::vector<u16> locals;
        for (u32 l = 0; l < m_maxLocals; ++l)
            if (blk.liveIn.Get(l) && s.locals[l] != NoIndex) {
                live.push_back(s.locals[l]);
                locals.push_back(u16(l));
            }
        auto* info = static_cast<OsrLocals*>(
            m_g->GetArena().Allocate(sizeof(OsrLocals) + locals.size() * sizeof(u16), alignof(OsrLocals)));
        info->bci = blk.start;
        info->count = u32(locals.size());
        std::copy(locals.begin(), locals.end(), info->locals);
        m_pc = blk.start;
        EmitN(Op::OsrPoint, Type::Void, live, reinterpret_cast<u64>(info));
    }
    bool terminated = false;
    m_lazyLinking = true;
    bool ok = Interpret(s, blk.start, blk.end, terminated);
    m_lazyLinking = false;
    if (!ok) {
        if (m_linkError.empty() || !m_error.empty())
            return false;
        EmitChecked(s, Op::LinkError, Type::Void, {}, m_symbols.Intern(m_linkError).id);
        m_linkError.clear();
        m_g->Terminate(m_cur, Op::Unreachable, {}, {});
        return true;
    }
    if (!terminated) {
        m_pc = blk.end;
        if (blk.end >= m_len)
            return Fail("falls off end of code");
        u32 next = m_blockOf[blk.end];
        auto args = EnterBlock(m_cur, s, next);
        m_g->Terminate(m_cur, Op::Jump, {}, {{m_blocks[next].block, args}});
    }
    return m_error.empty();
}

// Enters at a loop header with the locals the interpreter had there; the code before it is never built.
std::unique_ptr<Graph> Builder::BuildOsr() {
    u32 bci = m_options.osrBci;
    if (bci >= m_len || m_blockOf[bci] == NoIndex || m_blocks[m_blockOf[bci]].start != bci ||
        m_method->IsSynchronized() || m_options.osrLocals.size() != m_options.osrTypes.size()) {
        Fail("no loop header to enter at");
        return nullptr;
    }
    BlockId entry = m_g->NewBlock();
    m_cur = entry;
    m_pc = bci;
    State s;
    s.locals.assign(m_maxLocals, NoIndex);
    for (usize i = 0; i < m_options.osrLocals.size(); ++i) {
        u16 l = m_options.osrLocals[i];
        if (l >= m_maxLocals) {
            Fail("local out of range");
            return nullptr;
        }
        s.locals[l] = m_g->AddParam(entry, m_options.osrTypes[i]);
    }
    u32 target = m_blockOf[bci];
    auto args = EnterBlock(entry, s, target);
    m_g->Terminate(entry, Op::Jump, {}, {{m_blocks[target].block, args}});
    while (!m_worklist.empty() && m_error.empty()) {
        u32 b = m_worklist.back();
        m_worklist.pop_back();
        if (!ProcessBlock(b))
            break;
    }
    if (!m_error.empty())
        return nullptr;
    return std::move(m_g);
}

std::unique_ptr<Graph> Builder::Run() {
    const MethodInfo* info = m_method->info;
    if (!info || !info->code) {
        Fail("method has no code");
        return nullptr;
    }
    m_g = std::make_unique<Graph>(m_u, m_method);
    m_code = info->code;
    if (HasSubroutines(*m_code)) {
        std::string why;
        m_code = InlineSubroutines(*info->code, m_g->GetArena(), why);
        if (!m_code) {
            Fail("cannot inline subroutines: " + why);
            return nullptr;
        }
    }
    m_cf = m_method->owner->file;
    m_bc = m_code->bytecode.data();
    m_len = u32(m_code->bytecode.size());
    m_maxLocals = m_code->maxLocals;
    if (m_method->argSlots > m_maxLocals) {
        Fail("max_locals smaller than arguments");
        return nullptr;
    }
    if (!DiscoverBlocks())
        return nullptr;
    ComputeHandlerChains();
    ComputeLiveness();
    m_loopHead.assign(m_blocks.size(), 0);
    for (const BcBlock& b : m_blocks)
        for (u32 succ : b.succs)
            if (m_blocks[succ].start <= b.start)
                m_loopHead[succ] = 1;
    if (m_options.osrBci != NoIndex)
        return BuildOsr();

    BlockId entry = m_g->NewBlock();
    m_cur = entry;
    m_pc = 0;
    State s;
    s.locals.assign(m_maxLocals, NoIndex);
    u32 slot = 0;
    if (!m_method->IsStatic()) {
        ValueId self = m_g->AddParam(entry, Type::Ref);
        m_g->StampOf(self) = {m_method->owner, Stamp::NonNull};
        if (m_u.exactParam)
            SetExactStamp(self, m_u.exactParam(m_method, 0));
        if (!m_options.paramExact.empty())
            SetExactStamp(self, m_options.paramExact[0]);
        s.locals[slot++] = self;
    }
    MethodDescIterator it(m_symbols.Str(m_method->desc));
    TypeDesc td;
    u32 paramIndex = m_method->IsStatic() ? 0 : 1;
    while (it.Next(td)) {
        Type t = FromBasicType(td.type);
        ValueId v = m_g->AddParam(entry, t);
        if (t == Type::Ref) {
            SetDeclaredStamp(v, td.text);
            if (m_u.exactParam)
                SetExactStamp(v, m_u.exactParam(m_method, paramIndex));
            if (paramIndex < m_options.paramExact.size())
                SetExactStamp(v, m_options.paramExact[paramIndex]);
        }
        ++paramIndex;
        Store(s, slot, ToStack(v));
        slot += SlotCount(td.type);
    }
    if (m_method->IsSynchronized()) {
        if (m_method->IsStatic()) {
            m_lock = Emit(Op::ConstClass, Type::Ref, {}, u64(m_method->owner));
            m_g->StampOf(m_lock) = {m_u.Lookup(m_u.Names().javaLangClass), Stamp::NonNull | Stamp::Exact};
        } else {
            m_lock = s.locals[0];
        }
        Emit(Op::MonitorEnter, Type::Void, {m_lock});
    }
    auto args = EnterBlock(entry, s, 0);
    m_g->Terminate(entry, Op::Jump, {}, {{m_blocks[0].block, args}});
    while (!m_worklist.empty() && m_error.empty()) {
        u32 b = m_worklist.back();
        m_worklist.pop_back();
        if (!ProcessBlock(b))
            break;
    }
    if (!m_error.empty())
        return nullptr;
    return std::move(m_g);
}

bool Builder::Interpret(State& s, u32 pc, u32 end, bool& terminated) {
    auto need = [&](usize n) {
        if (s.stack.size() < n)
            return Fail("stack underflow");
        return true;
    };
    auto binary = [&](Op op, Type t) {
        if (!need(2))
            return false;
        ValueId b = Pop(s), a = Pop(s);
        Push(s, Emit(op, t, {a, b}));
        return true;
    };
    auto divide = [&](Op op, Type t) {
        if (!need(2))
            return false;
        ValueId b = Pop(s), a = Pop(s);
        b = EmitChecked(s, Op::DivZeroCheck, t, {b});
        Push(s, Emit(op, t, {a, b}));
        return true;
    };
    auto convert = [&](Type to) {
        if (!need(1))
            return false;
        Push(s, Emit(Op::Convert, to, {Pop(s)}));
        return true;
    };
    auto narrowInt = [&](Type to) {
        if (!need(1))
            return false;
        ValueId n = Emit(Op::Narrow, to, {Pop(s)});
        Push(s, Emit(Op::Extend, Type::I32, {n}));
        return true;
    };
    auto arrayLoad = [&](Type t) {
        if (!need(2))
            return false;
        ValueId idx = Pop(s), arr = NullCheck(s, Pop(s));
        JClass* ac = m_g->StampOf(arr).klass;
        if (t == Type::I8 && ac && ac->IsArray() && ac->elementType == BasicType::Boolean && ac->dimensions == 1)
            t = Type::Bool;
        idx = EmitChecked(s, Op::BoundsCheck, Type::I32, {arr, idx});
        ValueId v = Emit(Op::ArrayLoad, t, {arr, idx});
        if (t == Type::Ref && ac && ac->IsArray())
            m_g->StampOf(v).klass = ac->component;
        Push(s, ToStack(v));
        return true;
    };
    auto arrayStore = [&](Type t) {
        if (!need(3))
            return false;
        ValueId val = Pop(s), idx = Pop(s), arr = NullCheck(s, Pop(s));
        JClass* ac = m_g->StampOf(arr).klass;
        if (t == Type::I8 && ac && ac->IsArray() && ac->elementType == BasicType::Boolean && ac->dimensions == 1)
            t = Type::Bool;
        idx = EmitChecked(s, Op::BoundsCheck, Type::I32, {arr, idx});
        if (t == Type::Ref)
            EmitChecked(s, Op::ArrayStoreCheck, Type::Void, {arr, val});
        Emit(Op::ArrayStore, Type::Void, {arr, idx, FromStack(val, t)}, u64(t));
        return true;
    };
    auto ret = [&](Type t) {
        ValueId v = NoIndex;
        if (t != Type::Void) {
            if (!need(1))
                return false;
            v = FromStack(Pop(s), FromBasicType(m_method->returnType));
        }
        if (m_lock != NoIndex)
            Emit(Op::MonitorExit, Type::Void, {m_lock});
        m_g->Terminate(m_cur, Op::Return, v == NoIndex ? std::span<const ValueId>{} : std::span<const ValueId>(&v, 1),
                       {});
        terminated = true;
        return true;
    };
    auto newArray = [&](JClass* arrayClass) {
        if (!need(1))
            return false;
        ValueId len = EmitChecked(s, Op::NegativeSizeCheck, Type::I32, {Pop(s)});
        ValueId v = EmitChecked(s, Op::NewArray, Type::Ref, {len}, u64(arrayClass));
        m_g->StampOf(v) = {arrayClass, Stamp::NonNull | Stamp::Exact};
        Push(s, v);
        return true;
    };

    while (pc < end) {
        m_pc = pc;
        const u8* p = m_bc + pc;
        u32 len = InstructionLength(m_bc, pc, m_len);
        Bc op = Bc(*p);
        u32 next = pc + len;
        bool ok = true;
        switch (op) {
        case Bc::Nop:
            break;
        case Bc::AConstNull: {
            ValueId v = Emit(Op::ConstNull, Type::Ref, {});
            m_g->StampOf(v).flags = Stamp::AlwaysNull;
            Push(s, v);
            break;
        }
        case Bc::IConstM1:
        case Bc::IConst0:
        case Bc::IConst1:
        case Bc::IConst2:
        case Bc::IConst3:
        case Bc::IConst4:
        case Bc::IConst5:
            Push(s, Emit(Op::Const, Type::I32, {}, u64(u32(i32(op) - i32(Bc::IConst0)))));
            break;
        case Bc::LConst0:
        case Bc::LConst1:
            Push(s, Emit(Op::Const, Type::I64, {}, u64(op) - u64(Bc::LConst0)));
            break;
        case Bc::FConst0:
        case Bc::FConst1:
        case Bc::FConst2:
            Push(s, Emit(Op::Const, Type::F32, {}, std::bit_cast<u32>(f32(u8(op) - u8(Bc::FConst0)))));
            break;
        case Bc::DConst0:
        case Bc::DConst1:
            Push(s, Emit(Op::Const, Type::F64, {}, std::bit_cast<u64>(f64(u8(op) - u8(Bc::DConst0)))));
            break;
        case Bc::BIPush:
            Push(s, Emit(Op::Const, Type::I32, {}, u64(u32(i32(i8(p[1]))))));
            break;
        case Bc::SIPush:
            Push(s, Emit(Op::Const, Type::I32, {}, u64(u32(i32(S2(p + 1))))));
            break;
        case Bc::Ldc:
            ok = Ldc(s, p[1]);
            break;
        case Bc::LdcW:
        case Bc::Ldc2W:
            ok = Ldc(s, U2(p + 1));
            break;
        case Bc::ILoad:
        case Bc::LLoad:
        case Bc::FLoad:
        case Bc::DLoad:
        case Bc::ALoad:
            if (p[1] >= m_maxLocals || s.locals[p[1]] == NoIndex)
                return Fail("load of undefined local");
            Load(s, p[1]);
            break;
        case Bc::IStore:
        case Bc::LStore:
        case Bc::FStore:
        case Bc::DStore:
        case Bc::AStore:
            if (p[1] >= m_maxLocals || !need(1))
                return Fail("bad store");
            Store(s, p[1], Pop(s));
            break;
        case Bc::IInc: {
            u32 idx = p[1];
            if (idx >= m_maxLocals || s.locals[idx] == NoIndex)
                return Fail("iinc of undefined local");
            ValueId c = Emit(Op::Const, Type::I32, {}, u64(u32(i32(i8(p[2])))));
            Store(s, idx, Emit(Op::Add, Type::I32, {s.locals[idx], c}));
            break;
        }
        case Bc::Wide: {
            Bc real = Bc(p[1]);
            u32 idx = U2(p + 2);
            if (idx >= m_maxLocals)
                return Fail("wide local out of range");
            if (real == Bc::IInc) {
                if (s.locals[idx] == NoIndex)
                    return Fail("iinc of undefined local");
                ValueId c = Emit(Op::Const, Type::I32, {}, u64(u32(i32(S2(p + 4)))));
                Store(s, idx, Emit(Op::Add, Type::I32, {s.locals[idx], c}));
            } else if (real >= Bc::ILoad && real <= Bc::ALoad) {
                if (s.locals[idx] == NoIndex)
                    return Fail("load of undefined local");
                Load(s, idx);
            } else if (real >= Bc::IStore && real <= Bc::AStore) {
                if (!need(1))
                    return false;
                Store(s, idx, Pop(s));
            } else {
                return Fail("bad wide instruction");
            }
            break;
        }
        case Bc::IALoad:
            ok = arrayLoad(Type::I32);
            break;
        case Bc::LALoad:
            ok = arrayLoad(Type::I64);
            break;
        case Bc::FALoad:
            ok = arrayLoad(Type::F32);
            break;
        case Bc::DALoad:
            ok = arrayLoad(Type::F64);
            break;
        case Bc::AALoad:
            ok = arrayLoad(Type::Ref);
            break;
        case Bc::BALoad:
            ok = arrayLoad(Type::I8);
            break;
        case Bc::CALoad:
            ok = arrayLoad(Type::U16);
            break;
        case Bc::SALoad:
            ok = arrayLoad(Type::I16);
            break;
        case Bc::IAStore:
            ok = arrayStore(Type::I32);
            break;
        case Bc::LAStore:
            ok = arrayStore(Type::I64);
            break;
        case Bc::FAStore:
            ok = arrayStore(Type::F32);
            break;
        case Bc::DAStore:
            ok = arrayStore(Type::F64);
            break;
        case Bc::AAStore:
            ok = arrayStore(Type::Ref);
            break;
        case Bc::BAStore:
            ok = arrayStore(Type::I8);
            break;
        case Bc::CAStore:
            ok = arrayStore(Type::U16);
            break;
        case Bc::SAStore:
            ok = arrayStore(Type::I16);
            break;
        case Bc::Pop:
            ok = need(1);
            if (ok)
                s.stack.pop_back();
            break;
        case Bc::Pop2:
            if (!need(1))
                return false;
            if (Category(Pop(s)) == 1) {
                if (!need(1))
                    return false;
                s.stack.pop_back();
            }
            break;
        case Bc::Dup:
            if (!need(1))
                return false;
            Push(s, s.stack.back());
            break;
        case Bc::DupX1: {
            if (!need(2))
                return false;
            ValueId a = Pop(s), b = Pop(s);
            Push(s, a), Push(s, b), Push(s, a);
            break;
        }
        case Bc::DupX2: {
            if (!need(2))
                return false;
            ValueId a = Pop(s), b = Pop(s);
            if (Category(b) == 2) {
                Push(s, a), Push(s, b), Push(s, a);
            } else {
                if (!need(1))
                    return false;
                ValueId c = Pop(s);
                Push(s, a), Push(s, c), Push(s, b), Push(s, a);
            }
            break;
        }
        case Bc::Dup2: {
            if (!need(1))
                return false;
            ValueId a = Pop(s);
            if (Category(a) == 2) {
                Push(s, a), Push(s, a);
            } else {
                if (!need(1))
                    return false;
                ValueId b = Pop(s);
                Push(s, b), Push(s, a), Push(s, b), Push(s, a);
            }
            break;
        }
        case Bc::Dup2X1: {
            if (!need(2))
                return false;
            ValueId a = Pop(s);
            if (Category(a) == 2) {
                ValueId b = Pop(s);
                Push(s, a), Push(s, b), Push(s, a);
            } else {
                if (!need(2))
                    return false;
                ValueId b = Pop(s), c = Pop(s);
                Push(s, b), Push(s, a), Push(s, c), Push(s, b), Push(s, a);
            }
            break;
        }
        case Bc::Dup2X2: {
            if (!need(2))
                return false;
            ValueId a = Pop(s);
            if (Category(a) == 2) {
                ValueId b = Pop(s);
                if (Category(b) == 2) {
                    Push(s, a), Push(s, b), Push(s, a);
                } else {
                    if (!need(1))
                        return false;
                    ValueId c = Pop(s);
                    Push(s, a), Push(s, c), Push(s, b), Push(s, a);
                }
            } else {
                ValueId b = Pop(s);
                if (!need(1))
                    return false;
                ValueId c = Pop(s);
                if (Category(c) == 2) {
                    Push(s, b), Push(s, a), Push(s, c), Push(s, b), Push(s, a);
                } else {
                    if (!need(1))
                        return false;
                    ValueId d = Pop(s);
                    Push(s, b), Push(s, a), Push(s, d), Push(s, c), Push(s, b), Push(s, a);
                }
            }
            break;
        }
        case Bc::Swap: {
            if (!need(2))
                return false;
            ValueId a = Pop(s), b = Pop(s);
            Push(s, a), Push(s, b);
            break;
        }
        case Bc::IAdd: ok = binary(Op::Add, Type::I32); break;
        case Bc::LAdd: ok = binary(Op::Add, Type::I64); break;
        case Bc::FAdd: ok = binary(Op::Add, Type::F32); break;
        case Bc::DAdd: ok = binary(Op::Add, Type::F64); break;
        case Bc::ISub: ok = binary(Op::Sub, Type::I32); break;
        case Bc::LSub: ok = binary(Op::Sub, Type::I64); break;
        case Bc::FSub: ok = binary(Op::Sub, Type::F32); break;
        case Bc::DSub: ok = binary(Op::Sub, Type::F64); break;
        case Bc::IMul: ok = binary(Op::Mul, Type::I32); break;
        case Bc::LMul: ok = binary(Op::Mul, Type::I64); break;
        case Bc::FMul: ok = binary(Op::Mul, Type::F32); break;
        case Bc::DMul: ok = binary(Op::Mul, Type::F64); break;
        case Bc::IDiv: ok = divide(Op::Div, Type::I32); break;
        case Bc::LDiv: ok = divide(Op::Div, Type::I64); break;
        case Bc::FDiv: ok = binary(Op::Div, Type::F32); break;
        case Bc::DDiv: ok = binary(Op::Div, Type::F64); break;
        case Bc::IRem: ok = divide(Op::Rem, Type::I32); break;
        case Bc::LRem: ok = divide(Op::Rem, Type::I64); break;
        case Bc::FRem: ok = binary(Op::Rem, Type::F32); break;
        case Bc::DRem: ok = binary(Op::Rem, Type::F64); break;
        case Bc::INeg:
        case Bc::LNeg:
        case Bc::FNeg:
        case Bc::DNeg: {
            if (!need(1))
                return false;
            ValueId a = Pop(s);
            Push(s, Emit(Op::Neg, m_g->V(a).type, {a}));
            break;
        }
        case Bc::IShl: ok = binary(Op::Shl, Type::I32); break;
        case Bc::LShl: ok = binary(Op::Shl, Type::I64); break;
        case Bc::IShr: ok = binary(Op::Shr, Type::I32); break;
        case Bc::LShr: ok = binary(Op::Shr, Type::I64); break;
        case Bc::IUShr: ok = binary(Op::UShr, Type::I32); break;
        case Bc::LUShr: ok = binary(Op::UShr, Type::I64); break;
        case Bc::IAnd: ok = binary(Op::And, Type::I32); break;
        case Bc::LAnd: ok = binary(Op::And, Type::I64); break;
        case Bc::IOr: ok = binary(Op::Or, Type::I32); break;
        case Bc::LOr: ok = binary(Op::Or, Type::I64); break;
        case Bc::IXor: ok = binary(Op::Xor, Type::I32); break;
        case Bc::LXor: ok = binary(Op::Xor, Type::I64); break;
        case Bc::I2L: case Bc::F2L: case Bc::D2L: ok = convert(Type::I64); break;
        case Bc::I2F: case Bc::L2F: case Bc::D2F: ok = convert(Type::F32); break;
        case Bc::I2D: case Bc::L2D: case Bc::F2D: ok = convert(Type::F64); break;
        case Bc::L2I: case Bc::F2I: case Bc::D2I: ok = convert(Type::I32); break;
        case Bc::I2B: ok = narrowInt(Type::I8); break;
        case Bc::I2C: ok = narrowInt(Type::U16); break;
        case Bc::I2S: ok = narrowInt(Type::I16); break;
        case Bc::LCmp: ok = binary(Op::LCmp, Type::I32); break;
        case Bc::FCmpL: case Bc::DCmpL: ok = binary(Op::FCmpL, Type::I32); break;
        case Bc::FCmpG: case Bc::DCmpG: ok = binary(Op::FCmpG, Type::I32); break;
        case Bc::IfEq: case Bc::IfNe: case Bc::IfLt: case Bc::IfGe: case Bc::IfGt: case Bc::IfLe: {
            if (!need(1))
                return false;
            ValueId a = Pop(s);
            ValueId zero = Emit(Op::Const, Type::I32, {}, 0);
            ok = Branch(s, Cond(u8(op) - u8(Bc::IfEq)), a, zero, u32(i32(pc) + S2(p + 1)), next);
            terminated = true;
            break;
        }
        case Bc::IfICmpEq: case Bc::IfICmpNe: case Bc::IfICmpLt: case Bc::IfICmpGe: case Bc::IfICmpGt:
        case Bc::IfICmpLe: case Bc::IfACmpEq: case Bc::IfACmpNe: {
            if (!need(2))
                return false;
            ValueId b = Pop(s), a = Pop(s);
            Cond c = op >= Bc::IfACmpEq ? Cond(u8(op) - u8(Bc::IfACmpEq)) : Cond(u8(op) - u8(Bc::IfICmpEq));
            ok = Branch(s, c, a, b, u32(i32(pc) + S2(p + 1)), next);
            terminated = true;
            break;
        }
        case Bc::IfNull: case Bc::IfNonNull: {
            if (!need(1))
                return false;
            ValueId a = Pop(s);
            ValueId null = Emit(Op::ConstNull, Type::Ref, {});
            m_g->StampOf(null).flags = Stamp::AlwaysNull;
            ok = Branch(s, op == Bc::IfNull ? Cond::Eq : Cond::Ne, a, null, u32(i32(pc) + S2(p + 1)), next);
            terminated = true;
            break;
        }
        case Bc::Goto:
        case Bc::GotoW: {
            u32 target = u32(i32(pc) + (op == Bc::Goto ? S2(p + 1) : S4(p + 1)));
            u32 tb = m_blockOf[target];
            auto args = EnterBlock(m_cur, s, tb);
            m_g->Terminate(m_cur, Op::Jump, {}, {{m_blocks[tb].block, args}});
            terminated = true;
            break;
        }
        case Bc::TableSwitch:
        case Bc::LookupSwitch: {
            if (!need(1))
                return false;
            ValueId key = Pop(s);
            u32 base = (pc + 4) & ~3u;
            std::vector<i32> keys;
            std::vector<u32> targets;
            targets.push_back(u32(i32(pc) + S4(m_bc + base)));
            if (op == Bc::TableSwitch) {
                i32 lo = S4(m_bc + base + 4), hi = S4(m_bc + base + 8);
                for (i64 k = lo; k <= hi; ++k) {
                    keys.push_back(i32(k));
                    targets.push_back(u32(i32(pc) + S4(m_bc + base + 12 + u32(k - lo) * 4)));
                }
            } else {
                u32 count = u32(S4(m_bc + base + 4));
                for (u32 k = 0; k < count; ++k) {
                    keys.push_back(S4(m_bc + base + 8 + k * 8));
                    targets.push_back(u32(i32(pc) + S4(m_bc + base + 12 + k * 8)));
                }
            }
            auto* table = m_g->GetArena().New<SwitchTable>();
            i32* k = static_cast<i32*>(m_g->GetArena().Allocate(keys.size() * sizeof(i32) + 1, alignof(i32)));
            std::copy(keys.begin(), keys.end(), k);
            table->count = u32(keys.size());
            table->keys = k;
            std::vector<std::vector<ValueId>> argStore;
            argStore.reserve(targets.size());
            std::vector<EdgeSpec> edges;
            for (u32 t : targets) {
                u32 tb = m_blockOf[t];
                argStore.push_back(EnterBlock(m_cur, s, tb));
                edges.push_back({m_blocks[tb].block, argStore.back()});
            }
            m_g->Terminate(m_cur, Op::Switch, std::span<const ValueId>(&key, 1), edges, u64(table));
            terminated = true;
            break;
        }
        case Bc::IReturn: ok = ret(Type::I32); break;
        case Bc::LReturn: ok = ret(Type::I64); break;
        case Bc::FReturn: ok = ret(Type::F32); break;
        case Bc::DReturn: ok = ret(Type::F64); break;
        case Bc::AReturn: ok = ret(Type::Ref); break;
        case Bc::Return: ok = ret(Type::Void); break;
        case Bc::GetStatic:
        case Bc::PutStatic: {
            JField* f = ResolveField(U2(p + 1), true);
            if (!f)
                return false;
            ClassInit(s, f->owner);
            Type t = FromBasicType(f->type);
            if (op == Bc::GetStatic) {
                ValueId v = Emit(Op::GetStatic, t, {}, u64(f));
                if (t == Type::Ref) {
                    SetDeclaredStamp(v, m_symbols.Str(f->desc));
                    if (m_u.exactField)
                        SetExactStamp(v, m_u.exactField(f));
                }
                Push(s, ToStack(v));
            } else {
                if (!need(1))
                    return false;
                Emit(Op::PutStatic, Type::Void, {FromStack(Pop(s), t)}, u64(f));
            }
            break;
        }
        case Bc::GetField: {
            JField* f = ResolveField(U2(p + 1), false);
            if (!f || !need(1))
                return false;
            ValueId obj = NullCheck(s, Pop(s));
            Type t = FromBasicType(f->type);
            ValueId v = Emit(Op::GetField, t, {obj}, u64(f));
            if (t == Type::Ref) {
                SetDeclaredStamp(v, m_symbols.Str(f->desc));
                if (m_u.exactField)
                    SetExactStamp(v, m_u.exactField(f));
            }
            Push(s, ToStack(v));
            break;
        }
        case Bc::PutField: {
            JField* f = ResolveField(U2(p + 1), false);
            if (!f || !need(2))
                return false;
            Type t = FromBasicType(f->type);
            ValueId val = FromStack(Pop(s), t);
            ValueId obj = NullCheck(s, Pop(s));
            Emit(Op::PutField, Type::Void, {obj, val}, u64(f));
            break;
        }
        case Bc::InvokeVirtual:
        case Bc::InvokeSpecial:
        case Bc::InvokeStatic:
        case Bc::InvokeInterface:
        case Bc::InvokeDynamic:
            ok = Invoke(s, op, U2(p + 1));
            break;
        case Bc::New: {
            JClass* c = ResolveClass(m_cf->pool.ClassName(U2(p + 1)));
            if (!c)
                return false;
            if (c->IsInterface() || c->IsAbstract())
                return Fail("instantiation of abstract class");
            ClassInit(s, c);
            ValueId v = EmitChecked(s, Op::New, Type::Ref, {}, u64(c));
            m_g->StampOf(v) = {c, Stamp::NonNull | Stamp::Exact};
            Push(s, v);
            break;
        }
        case Bc::NewArray: {
            static constexpr BasicType codes[] = {BasicType::Boolean, BasicType::Char,  BasicType::Float,
                                                  BasicType::Double,  BasicType::Byte,  BasicType::Short,
                                                  BasicType::Int,     BasicType::Long};
            if (p[1] < 4 || p[1] > 11)
                return Fail("bad newarray type");
            ok = newArray(m_u.ArrayOf(m_u.Primitive(codes[p[1] - 4])));
            break;
        }
        case Bc::ANewArray: {
            JClass* c = ResolveClass(m_cf->pool.ClassName(U2(p + 1)));
            ok = c && newArray(m_u.ArrayOf(c));
            break;
        }
        case Bc::MultiANewArray: {
            JClass* c = ResolveClass(m_cf->pool.ClassName(U2(p + 1)));
            u32 dims = p[3];
            if (!c || !dims || dims > c->dimensions || !need(dims))
                return Fail("bad multianewarray");
            std::vector<ValueId> lens(s.stack.end() - dims, s.stack.end());
            s.stack.resize(s.stack.size() - dims);
            for (ValueId& l : lens)
                l = EmitChecked(s, Op::NegativeSizeCheck, Type::I32, {l});
            ValueId v = EmitCheckedN(s, Op::NewMultiArray, Type::Ref, lens, u64(c));
            m_g->StampOf(v) = {c, Stamp::NonNull | Stamp::Exact};
            Push(s, v);
            break;
        }
        case Bc::ArrayLength: {
            if (!need(1))
                return false;
            ValueId arr = NullCheck(s, Pop(s));
            Push(s, Emit(Op::ArrayLength, Type::I32, {arr}));
            break;
        }
        case Bc::AThrow: {
            if (!need(1))
                return false;
            ValueId exc = NullCheck(s, Pop(s));
            u32 chain = m_chainOf[pc];
            if (chain == NoIndex) {
                m_g->Terminate(m_cur, Op::Throw, std::span<const ValueId>(&exc, 1), {});
            } else {
                Dispatch& d = GetDispatch(chain, s);
                auto args = DispatchArgs(m_cur, s, d);
                m_g->Terminate(m_cur, Op::Throw, std::span<const ValueId>(&exc, 1), {{d.block, args}});
            }
            terminated = true;
            break;
        }
        case Bc::CheckCast: {
            JClass* c = ResolveClass(m_cf->pool.ClassName(U2(p + 1)));
            if (!c || !need(1))
                return false;
            ValueId obj = Pop(s);
            const Stamp& st = m_g->StampOf(obj);
            if (st.klass && m_u.IsAssignable(st.klass, c)) {
                Push(s, obj);
                break;
            }
            ValueId v = EmitChecked(s, Op::CheckCast, Type::Ref, {obj}, u64(c));
            m_g->StampOf(v) = {c, u8(m_g->StampOf(obj).flags & ~Stamp::Exact)};
            Push(s, v);
            break;
        }
        case Bc::InstanceOf: {
            JClass* c = ResolveClass(m_cf->pool.ClassName(U2(p + 1)));
            if (!c || !need(1))
                return false;
            ValueId t = Emit(Op::InstanceOf, Type::Bool, {Pop(s)}, u64(c));
            Push(s, Emit(Op::Extend, Type::I32, {t}));
            break;
        }
        case Bc::MonitorEnter:
        case Bc::MonitorExit: {
            if (!need(1))
                return false;
            ValueId obj = NullCheck(s, Pop(s));
            EmitChecked(s, op == Bc::MonitorEnter ? Op::MonitorEnter : Op::MonitorExit, Type::Void, {obj});
            break;
        }
        case Bc::Jsr:
        case Bc::JsrW:
        case Bc::Ret:
            return Fail("jsr/ret must be inlined before graph building");
        default:
            if (op >= Bc::ILoad0 && op <= Bc::ALoad3) {
                u32 idx = (u8(op) - u8(Bc::ILoad0)) & 3;
                if (idx >= m_maxLocals || s.locals[idx] == NoIndex)
                    return Fail("load of undefined local");
                Load(s, idx);
            } else if (op >= Bc::IStore0 && op <= Bc::AStore3) {
                u32 idx = (u8(op) - u8(Bc::IStore0)) & 3;
                if (idx >= m_maxLocals || !need(1))
                    return Fail("bad store");
                Store(s, idx, Pop(s));
            } else {
                return Fail("unknown opcode");
            }
            break;
        }
        if (!ok || !m_error.empty())
            return m_linkError.empty() ? Fail("failed to translate instruction") : false;
        pc = next;
        if (terminated && pc < end)
            return Fail("unreachable code after terminator in block");
    }
    return true;
}

} // namespace

std::unique_ptr<Graph> BuildGraph(Universe& universe, JMethod* method, const BuildOptions& options, std::string& error) {
    Builder b(universe, method, options, error);
    return b.Run();
}

} // namespace Rift::HIR
